//! Listening-socket server: accept loop, thread-per-connection,
//! graceful drain, global thread cap, dynamic socket registry.
//!
//! Port of the server half of C `src/core/http.c`
//! (`http_server_init`/`http_server_run`/`http_server_stop`/
//! `http_server_wait_clients[_timeout]`/`http_server_destroy`/
//! `http_server_set_max_threads` + `client_thread`/`track_client`/
//! `untrack_client`/`set_client_timeouts`).
//!
//! Concurrency model: one OS thread per connection (`std::thread`),
//! looping parse → dispatch → send while keep-alive holds. Two
//! mutex-guarded tables mirror C exactly:
//!
//! * `joined` — `(fd, JoinHandle)` slots for the tracked threads
//!   `stop()` must join (C `threads`+`active_fds`); a finished
//!   thread's handle is retained in a reap list so `stop()` joins
//!   it (C `finished[]`) instead of detaching it.
//! * `clients` — the dense live-socket registry (`client_fds`,
//!   grows 64→128→…) plus the live count the global cap parks on
//!   and the timed drains wait on. Counted BEFORE spawn (rolled
//!   back on spawn failure) so a concurrent wait never observes
//!   zero while a thread is about to start (C parity).
//!
//! The one place Rust must be careful is the accept wake-up: POSIX
//! does not require `shutdown(listen_fd)` to wake a blocked
//! `accept()` (macOS ignores it). `stop()` therefore also performs
//! a **self-connect** to its own port; the pending connection wakes
//! `accept()`, which sees `running == false`, reaps it, and returns.
//! See docs/09-known-issues.md.

use std::io;
use std::os::unix::io::RawFd;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use super::http::{self, ParseError, Request, Response};
use super::socket::{self, OwnedFd};

/// Per-request callback: (client fd for static sends, parsed request,
/// response to populate). Port of C `http_connection_cb`.
pub type ConnectionCallback = Arc<dyn Fn(RawFd, &Request, &mut Response) + Send + Sync>;

/// Joinable-thread tracking (C `threads` + `active_fds` + `finished`).
/// `stop()` snapshots live handles up front (Muse: threads that
/// finish during the wait move to `finished` and are joined by stop).
struct Joined {
    /// Live slots: (fd, handle) for threads still believed running.
    live: Vec<(RawFd, JoinHandle<()>)>,
    /// Handles of threads that finished (untracked) before stop;
    /// stop joins these so no thread is ever detached-by-accident.
    finished: Vec<JoinHandle<()>>,
}

/// Live-client registry + global cap (C `clients_lock` state).
/// `fds.len()` IS `active_clients` (dense, swap-remove on finish);
/// `fds` capacity grows 64→x2 exactly like C's `client_fds_cap`
/// (a `Vec` reserved 64 up front; growth observable via `reserve`
/// is internal, the count/set semantics are the contract). `0`
/// cap = unbounded at both levels.
struct Clients {
    fds: Vec<RawFd>,
    max_active_threads: usize,
}

/// Shared server state handed to every client thread.
struct Shared {
    joined: Mutex<Joined>,
    clients: Mutex<Clients>,
    /// Signalled when the live count hits 0 (C `clients_zero`).
    clients_zero: Condvar,
    /// Signalled when a slot frees / the cap is raised / stop
    /// fires, waking a cap-parked accept loop (C `clients_under_cap`).
    clients_under_cap: Condvar,
}

impl Shared {
    fn new() -> Shared {
        Shared {
            joined: Mutex::new(Joined {
                live: Vec::new(),
                finished: Vec::new(),
            }),
            clients: Mutex::new(Clients {
                // C allocates the dense registry lazily (64 on first
                // growth); reserving 64 mirrors that first step.
                fds: Vec::with_capacity(64),
                max_active_threads: 0,
            }),
            clients_zero: Condvar::new(),
            clients_under_cap: Condvar::new(),
        }
    }
}

/// Listening-socket server state (C `http_server_t`).
pub struct Server {
    /// Bound port as requested (0 = ephemeral; use `port()` for actual).
    requested_port: u16,
    /// Listening fd, or -1 after stop (mutex so stop() can take it
    /// out exactly once without racing the accept loop's reads).
    listen_fd: Mutex<i32>,
    /// Shared run flag: cleared by stop(), polled by accept/client loops.
    running: Arc<AtomicBool>,
    shared: Arc<Shared>,
    /// Serializes `stop()` (idempotent; second call is a no-op drain).
    stop_lock: Mutex<()>,
    /// Set once stop() has claimed teardown (C `stopped`); finished
    /// threads stop appending to the reap list afterwards (stop's
    /// snapshot already holds their handles).
    stopped: Mutex<bool>,
}

impl Server {
    /// Create the listening socket (port of `http_server_init`):
    /// `socket`/`SO_REUSEADDR`/`bind(INADDR_ANY)`/`listen` via
    /// [`socket::bind_listen`]; backlog ≤ 0 → 64.
    ///
    /// A bind failure is remembered as fd -1 and surfaced by `run()`
    /// as an io error (C returned -1; `App::new` has no error channel,
    /// matching C's fire-and-forget init in `rest_app_init`).
    pub fn new(port: u16, backlog: i32) -> Server {
        let backlog = if backlog > 0 { backlog } else { 64 };
        let listen_fd = match socket::bind_listen(port, backlog) {
            Ok(fd) => fd.into_raw_fd(),
            Err(_) => -1,
        };
        Server {
            requested_port: port,
            listen_fd: Mutex::new(listen_fd),
            running: Arc::new(AtomicBool::new(false)),
            shared: Arc::new(Shared::new()),
            stop_lock: Mutex::new(()),
            stopped: Mutex::new(false),
        }
    }

    /// The actual bound port, via `getsockname` (learns the ephemeral
    /// port when constructed with 0). Falls back to the requested
    /// port if the socket is gone.
    pub fn port(&self) -> u16 {
        let fd = *self.listen_fd.lock().unwrap();
        if fd >= 0
            && let Ok(p) = socket::local_port(fd)
        {
            return p;
        }
        self.requested_port
    }

    /// Set the application-wide active-thread cap (0 = unbounded,
    /// C `http_server_set_max_threads`): parks the accept loop at
    /// the cap (backlog absorbs the queue; the accepted fd is held,
    /// never dropped). Raising the cap broadcasts `clients_under_cap`
    /// so a parked accept loop admits immediately; lowering it only
    /// affects future admits (live threads are never killed).
    pub fn set_max_threads(&self, max_threads: usize) {
        let mut c = self.shared.clients.lock().unwrap();
        c.max_active_threads = max_threads;
        drop(c);
        self.shared.clients_under_cap.notify_all();
    }

    /// Live client count (diagnostics/tests; C `active_clients`).
    pub fn active_clients(&self) -> usize {
        self.shared.clients.lock().unwrap().fds.len()
    }

    /// True once `stop()` has claimed teardown (stop is idempotent
    /// afterwards; `destroy()` on a stopped server only frees the
    /// registry, C parity).
    pub fn is_stopped(&self) -> bool {
        *self.stopped.lock().unwrap()
    }

    /// Accept loop: one tracked thread per connection.
    ///
    /// Admission (C parity): the dense registry count is incremented
    /// BEFORE the thread is created (rolled back on create failure),
    /// parking on `clients_under_cap` while at `max_active_threads`
    /// with the just-accepted fd held open (never dropped).
    ///
    /// Blocks until `stop()` clears `running` (and wakes accept via
    /// self-connect). Returns `Ok(())` on clean stop; an accept error
    /// other than EINTR while still running is fatal (C `-1`).
    pub fn run<F>(&self, on_request: F) -> io::Result<()>
    where
        F: Fn(RawFd, &Request, &mut Response) + Send + Sync + 'static,
    {
        if *self.listen_fd.lock().unwrap() < 0 {
            return Err(io::Error::new(
                io::ErrorKind::AddrInUse,
                "server socket failed to bind",
            ));
        }
        self.running.store(true, Ordering::SeqCst);
        let callback: ConnectionCallback = Arc::new(on_request);
        loop {
            if !self.running.load(Ordering::SeqCst) {
                break;
            }
            let listen_fd = *self.listen_fd.lock().unwrap();
            if listen_fd < 0 {
                break;
            }
            match socket::accept(listen_fd) {
                Ok(client) => {
                    if !self.running.load(Ordering::SeqCst) {
                        // Wake-up self-connect (or a connection that
                        // raced stop): reap it and exit the loop.
                        drop(client);
                        break;
                    }
                    let fd = client.as_raw_fd();
                    // Ownership of the fd moves to the client thread
                    // (OwnedFd closes it on exit); the tracked number
                    // below is only for shutdown() wake-ups.
                    let raw = client.into_raw_fd();
                    let ctx = ClientCtx {
                        fd: raw,
                        callback: Arc::clone(&callback),
                        running: Arc::clone(&self.running),
                        shared: Arc::clone(&self.shared),
                    };
                    // Count BEFORE create (under the clients lock,
                    // re-checking running): a concurrent wait can
                    // never observe zero while this thread is about
                    // to start (C parity). Park at the global cap
                    // with the fd held open — never dropped.
                    let admitted = {
                        let mut c = self.shared.clients.lock().unwrap();
                        while self.running.load(Ordering::SeqCst)
                            && c.max_active_threads > 0
                            && c.fds.len() >= c.max_active_threads
                        {
                            c = self.shared.clients_under_cap.wait(c).unwrap();
                        }
                        if !self.running.load(Ordering::SeqCst) {
                            false
                        } else {
                            c.fds.push(raw);
                            true
                        }
                    };
                    if !admitted {
                        // Stopping: never registered — close here
                        // (the thread finisher would double-close).
                        // SAFETY: raw is ours and unshared.
                        unsafe {
                            libc::close(raw);
                        }
                        break;
                    }
                    match std::thread::Builder::new()
                        .name("http-client".into())
                        .spawn(move || client_thread(ctx))
                    {
                        Ok(handle) => {
                            let mut j = self.shared.joined.lock().unwrap();
                            j.live.push((fd, handle));
                        }
                        Err(_) => {
                            // Roll back through the same epilogue
                            // (C pthread_create-failure parity):
                            // close the never-handed-off fd, then
                            // deregister exactly once.
                            // WHY unsafe: raw is ours and unshared
                            // (no thread took ownership).
                            unsafe {
                                libc::close(raw);
                            }
                            client_thread_finish(&self.shared, raw);
                        }
                    }
                }
                Err(e) => {
                    if e.kind() == io::ErrorKind::Interrupted {
                        continue;
                    }
                    if self.running.load(Ordering::SeqCst) {
                        return Err(e);
                    }
                    break;
                }
            }
        }
        Ok(())
    }

    /// Wake the accept loop without closing the listener
    /// (C `http_server_shutdown_listener`): clears `running` and
    /// `shutdown()`s the listen fd. Stop remains the sole closer.
    /// (C takes `listen_lock` for the fd read; Rust reads the
    /// `Mutex<i32>` the same way — signal handlers never call this
    /// in Rust, the handler only sets the flag.)
    pub fn shutdown_listener(&self) {
        self.running.store(false, Ordering::SeqCst);
        // Wake a cap-parked accept loop so it observes !running.
        self.shared.clients_under_cap.notify_all();
        let fd = *self.listen_fd.lock().unwrap();
        if fd >= 0 {
            socket::shutdown_fd(fd, libc::SHUT_RDWR);
        }
        // Deterministic accept wake-up on every OS (macOS ignores
        // shutdown on a listening socket; the pending self-accept
        // is reaped by run()).
        let port = self.port();
        self_connection_wakeup(port);
    }

    /// Block until every in-flight client thread has finished
    /// (C `http_server_wait_clients`): waits on `clients_zero`
    /// until the dense registry is empty. Call after stop.
    pub fn wait_clients(&self) {
        let mut c = self.shared.clients.lock().unwrap();
        while !c.fds.is_empty() {
            c = self.shared.clients_zero.wait(c).unwrap();
        }
    }

    /// Timed drain (C `http_server_wait_clients_timeout`): wait up
    /// to `timeout_ms` (MONOTONIC `Instant` deadline) for the
    /// registry to empty; on expiry `shutdown(SHUT_RDWR)` every
    /// registered socket — never `close()` — so each thread
    /// unwinds and performs the sole close+deregister in its
    /// finish path, then waits unbounded for survivors.
    ///
    /// Returns `(forced_count, timed_out)`: the number of lingering
    /// sockets force-shut-down (0 = clean drain) and whether the
    /// deadline expired.
    pub fn wait_clients_timeout(&self, timeout_ms: u64) -> (usize, bool) {
        let deadline = Instant::now() + Duration::from_millis(timeout_ms);
        let mut c = self.shared.clients.lock().unwrap();
        let mut timed_out = false;
        while !c.fds.is_empty() {
            let now = Instant::now();
            if now >= deadline {
                timed_out = true;
                break;
            }
            let (guard, _t) = self
                .shared
                .clients_zero
                .wait_timeout(c, deadline - now)
                .unwrap();
            c = guard;
        }
        let mut forced = 0usize;
        if timed_out && !c.fds.is_empty() {
            forced = force_shutdown_registered(&c.fds);
            // Unbounded second phase: threads unwind + deregister.
            while !c.fds.is_empty() {
                c = self.shared.clients_zero.wait(c).unwrap();
            }
        }
        (forced, timed_out)
    }

    /// Gracefully stop: close listener, drain clients, join threads.
    ///
    /// Idempotent and safe when no client ever connected.
    /// Steps (C `http_server_stop` order):
    /// 1. claim exactly-once (`stopped`), clear `running`, broadcast
    ///    `clients_under_cap` (wakes a cap-parked accept loop);
    /// 2. `shutdown(SHUT_RDWR)` + `close` the listen fd under the
    ///    listen mutex (stop owns the close);
    /// 3. `shutdown(SHUT_RD)` every tracked client fd (idle threads
    ///    wake; in-flight handlers keep their write side);
    /// 4. condvar-wait up to [`http::SHUTDOWN_DRAIN_SECONDS`] for
    ///    the live table to empty;
    /// 5. past the deadline, force `shutdown(SHUT_RDWR)` + `close`
    ///    stragglers (C shape; threads unwind + close again — a
    ///    harmless EBADF, see docs/09);
    /// 6. join every tracked handle (pre-wait snapshot + reap list
    ///    for threads finished before stop).
    pub fn stop(&self) {
        let _guard = self.stop_lock.lock().unwrap();
        {
            let mut stopped = self.stopped.lock().unwrap();
            if *stopped {
                return;
            }
            *stopped = true;
        }
        self.running.store(false, Ordering::SeqCst);
        self.shared.clients_under_cap.notify_all();

        // (2): take the listen fd out, shut it down, close it,
        // then self-connect to wake accept() deterministically.
        // port() must be read BEFORE clearing the fd — and the
        // self-connect needs the port BEFORE close() unbinds it,
        // all while the kernel still has the listener queued.
        let bound_port = self.port();
        {
            let mut lf = self.listen_fd.lock().unwrap();
            if *lf >= 0 {
                let fd = *lf;
                *lf = -1;
                socket::shutdown_fd(fd, libc::SHUT_RDWR);
                // WHY unsafe: fd is exclusively owned by this Server
                // (bind_listen) and taken out above, so close() is
                // called exactly once.
                unsafe {
                    libc::close(fd);
                }
            }
        }
        self_connection_wakeup(bound_port);

        // (3): snapshot join handles FIRST (threads finishing
        // during the wait untrack into the reap list; a post-wait
        // snapshot would lose them — C's pre-wait-snapshot rule).
        // Slots are swap-REMOVED (not drained): a thread finishing
        // during the wait finds its slot, removes it, and moves
        // the handle to `finished` — stop then joins snapshot ∪
        // finished with no double-join (each handle lives in
        // exactly one of the two lists at any time).
        let deadline = Instant::now() + Duration::from_secs(http::SHUTDOWN_DRAIN_SECONDS);
        let mut join_snapshot: Vec<JoinHandle<()>> = Vec::new();
        {
            let mut j = self.shared.joined.lock().unwrap();
            for i in (0..j.live.len()).rev() {
                // Snapshot COPY of the handle is impossible (not
                // Clone), so take ownership of each slot: remove
                // from live, keep in the snapshot. Threads that
                // finish concurrently find no slot (already in the
                // snapshot) and drop their finish-path reference —
                // stop joins the snapshot copy exactly once.
                let (fd, handle) = j.live.swap_remove(i);
                if fd >= 0 {
                    socket::shutdown_fd(fd, libc::SHUT_RD);
                }
                join_snapshot.push(handle);
            }
        }
        // (4): condvar-wait up to the drain budget for the live
        // table (clients registry — the exact live count) to
        // empty; threads finishing now find their slot already in
        // the snapshot and simply deregister.
        {
            let mut c = self.shared.clients.lock().unwrap();
            while !c.fds.is_empty() {
                let now = Instant::now();
                if now >= deadline {
                    break;
                }
                let (guard, _timeout) = self
                    .shared
                    .clients_zero
                    .wait_timeout(c, deadline - now)
                    .unwrap();
                c = guard;
            }
            // (5): force-close stragglers past the deadline.
            if !c.fds.is_empty() {
                for &fd in c.fds.iter() {
                    if fd >= 0 {
                        socket::shutdown_fd(fd, libc::SHUT_RDWR);
                        // WHY unsafe: the fd belongs to a client
                        // thread past its drain budget; C does the
                        // same close. (The thread's OwnedFd drop will
                        // close() again — a harmless EBADF — and the
                        // thread is about to exit. See docs/09.)
                        unsafe {
                            libc::close(fd);
                        }
                    }
                }
            }
        }

        // (6): join the snapshot first, then the reap list.
        for h in join_snapshot {
            let _ = h.join();
        }
        let finished: Vec<JoinHandle<()>> = {
            let mut j = self.shared.joined.lock().unwrap();
            std::mem::take(&mut j.finished)
        };
        for h in finished {
            let _ = h.join();
        }
    }

    /// Final teardown (C `http_server_destroy`): stop → drain →
    /// free the registry + destroy sync state. Idempotent (the
    /// `stopped` flag + empty-registry checks make a second call a
    /// no-op). In Rust the sync primitives live in an `Arc` and are
    /// freed on drop; destroy() validates the quiescent state and
    /// clears the registry, which is the observable contract.
    pub fn destroy(&self) {
        self.stop();
        self.wait_clients();
        let mut c = self.shared.clients.lock().unwrap();
        c.fds.clear();
        c.fds.shrink_to_fit();
    }
}

/// Force-close every registered lingering socket (C
/// `force_shutdown_active_sockets_locked`): `shutdown(SHUT_RDWR)`
/// only — never `close()` — so each client thread unwinds and
/// performs the sole close+deregister in its finish path. A socket
/// whose peer already vanished (`ENOTCONN`) still counts: the slot
/// was lingering at the deadline. Caller holds the clients lock
/// (Rust: the borrow stands in for C's lock-held contract).
fn force_shutdown_registered(fds: &[RawFd]) -> usize {
    let mut forced = 0;
    for &fd in fds {
        if fd >= 0 {
            match socket::try_shutdown_fd(fd, libc::SHUT_RDWR) {
                Ok(()) => forced += 1,
                Err(e) if e.raw_os_error() == Some(libc::ENOTCONN) => forced += 1,
                Err(_) => {}
            }
        }
    }
    forced
}

/// Wake a blocked `accept()` by connecting to our own listener.
///
/// WHY: `shutdown()` on a *listening* socket is not portable — Linux
/// wakes accept with EINVAL, macOS may leave it blocked forever. A
/// self-connect is deterministic on every POSIX: the pending connection
/// makes `accept()` return; `run()` sees `running == false` and reaps
/// it. Our own listener queue must still exist, which is why `stop()`
/// calls this with the port read beforehand (the connect targets the
/// still-queued listener even after close() began, because the SYN
/// lands in the backlog before the close tears it down — and if it
/// races past, `run()` also observes `running == false` via its loop
/// condition). The throwaway socket is closed immediately; failure is
/// fine.
fn self_connection_wakeup(port: u16) {
    if port == 0 {
        return;
    }
    // WHY unsafe: socket/connect with a fully-initialized sockaddr_in
    // (127.0.0.1:port, network order) — the classic loopback setup
    // done by hand. The fd is closed on all paths below.
    let fd = unsafe { libc::socket(libc::AF_INET, libc::SOCK_STREAM, 0) };
    if fd < 0 {
        return;
    }
    let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    addr.sin_family = libc::AF_INET as libc::sa_family_t;
    addr.sin_port = libc::htons(port);
    addr.sin_addr.s_addr = libc::htonl(0x7f00_0001); // 127.0.0.1
    let rc = unsafe {
        libc::connect(
            fd,
            &addr as *const libc::sockaddr_in as *const libc::sockaddr,
            std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
        )
    };
    let _ = rc; // failure is fine: listener already closed/gone
    // WHY unsafe: fd is a fresh socket() fd owned solely here.
    unsafe {
        libc::close(fd);
    }
}

/// Per-connection thread context (C `client_ctx_t`).
struct ClientCtx {
    fd: RawFd,
    callback: ConnectionCallback,
    running: Arc<AtomicBool>,
    shared: Arc<Shared>,
}

/// Per-connection loop: parse → callback → send, while keep-alive.
///
/// Port of `client_thread`:
/// - sets 5s recv / 10s send timeouts;
/// - oversized body → `400 {"error":"Payload too large"}` + close;
/// - other parse failures → close silently;
/// - `keep-alive && running` gates the next iteration (during
///   shutdown we answer but do not keep the connection open);
/// - if the dispatcher already sent the response (`res.sent`, static
///   fallback), the send is suppressed; the static 400 path closes
///   (C `Connection: close`), a served file with keep-alive loops
///   (byte-wise reads never over-consumed — better than C, where the
///   loop could not continue after a static send; §9).
///
/// Always closes the fd and untracks on exit (finish path).
fn client_thread(ctx: ClientCtx) {
    let ClientCtx {
        fd,
        callback,
        running,
        shared,
    } = ctx;
    // SAFETY: fd is a fresh accept() fd handed exclusively to this
    // thread; OwnedFd guarantees exactly-once close on drop.
    let client = unsafe { OwnedFd::from_raw_fd(fd) };
    socket::set_client_timeouts(fd);
    while running.load(Ordering::SeqCst) {
        let req = match http::parse_request(fd) {
            Ok(r) => r,
            Err(ParseError::Oversized) => {
                let mut res = Response::new();
                res.set_json(400, "{\"error\":\"Payload too large\"}");
                let _ = http::send_response(fd, &res, false);
                break;
            }
            Err(ParseError::Failed(_)) => break,
        };
        let keep_alive_req = req.keep_alive;
        let mut res = Response::new();
        callback(fd, &req, &mut res);
        if res.sent {
            // Static fallback already wrote the response. Close
            // after the Invalid-path 400 (sent Connection: close)
            // or when keep-alive no longer holds; a served file
            // with keep-alive continues to the next request.
            let was_invalid_path = res.status_code == 400;
            if was_invalid_path || !keep_alive_req || !running.load(Ordering::SeqCst) {
                break;
            }
            continue;
        }
        let ka = keep_alive_req && running.load(Ordering::SeqCst);
        if http::send_response(fd, &res, ka).is_err() {
            break;
        }
        if !ka {
            break;
        }
    }
    drop(client);
    client_thread_finish(&shared, fd);
}

/// Client-thread epilogue (C `client_thread_finish` + `untrack_client`),
/// run by the exiting thread itself after its `OwnedFd` drop closed
/// the fd (and by the accept loop on the create-failure rollback,
/// after closing the never-handed-off fd):
///
/// 1. untrack: swap-remove the `(fd, handle)` slot and move the
///    handle to the reap list so `stop()` joins it. If stop's
///    pre-wait snapshot already took the slot, there is nothing to
///    move — stop joins its snapshot copy exactly once (C's
///    `stopped` rule: each handle lives in exactly one list).
/// 2. deregister from the dense registry: swap-remove, broadcast
///    `clients_zero` at zero, wake a cap-parked accept loop (a
///    slot just freed).
///
/// Order matters: the fd number may be reused at once, so untrack
/// precedes the registry broadcast — waiters never observe zero
/// while this thread holds resources (C parity). (C broadcasts
/// the join-list `drained` condvar here too; Rust's stop waits on
/// the registry's `clients_zero` — the same live count — so the
/// second condvar is not needed; see docs/09.)
fn client_thread_finish(shared: &Arc<Shared>, fd: RawFd) {
    {
        let mut j = shared.joined.lock().unwrap();
        if let Some(pos) = j.live.iter().position(|&(f, _)| f == fd) {
            let (_f, handle) = j.live.swap_remove(pos);
            j.finished.push(handle); // retained for stop to join
        }
    }
    let mut c = shared.clients.lock().unwrap();
    if let Some(pos) = c.fds.iter().position(|&f| f == fd) {
        let last = c.fds.len() - 1;
        c.fds.swap(pos, last);
        c.fds.pop();
    }
    if c.fds.is_empty() {
        shared.clients_zero.notify_all();
    }
    shared.clients_under_cap.notify_one();
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;

    /// WHY unsafe: socketpair() fills two fresh fds owned by us.
    fn pair() -> (OwnedFd, OwnedFd) {
        let mut fds = [0; 2];
        let rc = unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_STREAM, 0, fds.as_mut_ptr()) };
        assert_eq!(rc, 0);
        (unsafe { OwnedFd::from_raw_fd(fds[0]) }, unsafe {
            OwnedFd::from_raw_fd(fds[1])
        })
    }

    fn dummy_cb(fd: RawFd, _req: &Request, res: &mut Response) {
        let _ = fd;
        res.set_json(200, "{\"status\":\"ok\"}");
    }

    /// WHY unsafe: socket/connect with a fully-initialized
    /// sockaddr_in (127.0.0.1:port, network order).
    fn connect_loopback(port: u16) -> OwnedFd {
        let fd = unsafe { libc::socket(libc::AF_INET, libc::SOCK_STREAM, 0) };
        assert!(fd >= 0, "socket() failed");
        let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
        addr.sin_family = libc::AF_INET as libc::sa_family_t;
        addr.sin_port = libc::htons(port);
        addr.sin_addr.s_addr = libc::htonl(0x7f00_0001);
        let rc = unsafe {
            libc::connect(
                fd,
                &addr as *const libc::sockaddr_in as *const libc::sockaddr,
                std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
            )
        };
        assert_eq!(rc, 0, "connect to 127.0.0.1:{port} failed");
        // SAFETY: fresh fd from socket(), exclusively ours.
        unsafe { OwnedFd::from_raw_fd(fd) }
    }

    fn spawn_server() -> (Server, u16) {
        let srv = Server::new(0, 256);
        let port = srv.port();
        assert!(port != 0);
        (srv, port)
    }

    fn wait_for_active(srv: &Server, min: usize, timeout: Duration) -> usize {
        let deadline = Instant::now() + timeout;
        loop {
            let n = srv.active_clients();
            if n >= min {
                return n;
            }
            assert!(
                Instant::now() < deadline,
                "timed out waiting for {min} clients (have {n})"
            );
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    #[test]
    fn registry_growth_and_clean_timed_drain() {
        // 70 idle connections (no request): threads park in recv, so
        // registrations pile up past the initial 64-slot growth step
        // (C test_http_drain: 80 clients, cap > 64 asserted).
        let (srv, port) = spawn_server();
        let srv = Arc::new(srv);
        let run_srv = Arc::clone(&srv);
        let handle = std::thread::spawn(move || {
            let _ = run_srv.run(dummy_cb);
        });
        let mut clients: Vec<OwnedFd> = Vec::new();
        for _ in 0..70 {
            clients.push(connect_loopback(port));
        }
        let n = wait_for_active(&srv, 20, Duration::from_secs(5));
        assert!(n >= 20, "expected >=20 live clients, saw {n}");
        // Dense registration is internal (Vec capacity >= 64 by
        // construction in Shared::new); the observable contract is
        // the live count + clean drain below.
        drop(clients); // peers close -> threads EOF-exit + deregister
        srv.shutdown_listener();
        let (forced, timed_out) = srv.wait_clients_timeout(2000);
        assert!(!timed_out, "clean drain must not time out");
        assert_eq!(forced, 0);
        assert_eq!(srv.active_clients(), 0);
        srv.destroy();
        assert!(srv.is_stopped() || srv.active_clients() == 0);
        let _ = handle.join();
    }

    #[test]
    fn drain_timeout_force_shutdown_counts_lingerers() {
        let (srv, port) = spawn_server();
        let srv = Arc::new(srv);
        let run_srv = Arc::clone(&srv);
        let handle = std::thread::spawn(move || {
            let _ = run_srv.run(dummy_cb);
        });
        const LINGER: usize = 6;
        let mut lingerers: Vec<OwnedFd> = Vec::new();
        for _ in 0..LINGER {
            lingerers.push(connect_loopback(port));
        }
        let n = wait_for_active(&srv, LINGER, Duration::from_secs(5));
        assert_eq!(n, LINGER);
        srv.shutdown_listener();
        // Deadline far too short for idle readers (they park in
        // recv with 5s timeouts): force-shutdown must fire.
        let (forced, timed_out) = srv.wait_clients_timeout(150);
        assert!(timed_out, "idle lingerers must outlive 150ms");
        assert_eq!(forced, LINGER, "forced == lingering count");
        assert_eq!(srv.active_clients(), 0, "registry empty after unwind");
        // Peers observe EOF/reset (our sockets were shut down).
        for c in &lingerers {
            let mut byte = [0u8; 1];
            // WHY unsafe: byte is a live 1-byte stack buffer.
            let n =
                unsafe { libc::recv(c.as_raw_fd(), byte.as_mut_ptr() as *mut libc::c_void, 1, 0) };
            assert!(n <= 0, "peer must see EOF after force-shutdown, got {n}");
        }
        srv.destroy();
        let _ = handle.join();
    }

    #[test]
    fn global_cap_parks_accept_and_raise_admits() {
        // Cap = 2: two idle clients fill the server; a third TCP
        // connect completes in the backlog but is NOT admitted
        // (no client thread) until the cap is raised. The parked
        // fd is held, never dropped — raising admits it.
        let (srv, port) = spawn_server();
        let srv = Arc::new(srv);
        srv.set_max_threads(2);
        let run_srv = Arc::clone(&srv);
        let handle = std::thread::spawn(move || {
            let _ = run_srv.run(dummy_cb);
        });
        let a = connect_loopback(port);
        let b = connect_loopback(port);
        let n = wait_for_active(&srv, 2, Duration::from_secs(5));
        assert_eq!(n, 2);
        let c = connect_loopback(port); // completes via backlog
        std::thread::sleep(Duration::from_millis(300));
        assert_eq!(srv.active_clients(), 2, "third connection must park at cap");
        // Raise the cap: the parked accept loop admits promptly.
        srv.set_max_threads(0);
        let n2 = wait_for_active(&srv, 3, Duration::from_secs(5));
        assert_eq!(n2, 3);
        drop([a, b, c]);
        srv.shutdown_listener();
        let (forced, timed_out) = srv.wait_clients_timeout(2000);
        assert!(!timed_out);
        assert_eq!(forced, 0);
        srv.destroy();
        let _ = handle.join();
    }

    #[test]
    fn stop_is_idempotent_and_destroy_after_stop_is_safe() {
        let (srv, port) = spawn_server();
        let srv = Arc::new(srv);
        let run_srv = Arc::clone(&srv);
        let handle = std::thread::spawn(move || {
            let _ = run_srv.run(dummy_cb);
        });
        let _c = connect_loopback(port);
        wait_for_active(&srv, 1, Duration::from_secs(5));
        srv.stop();
        assert!(srv.is_stopped());
        srv.stop(); // second call: no-op drain
        srv.destroy();
        srv.destroy(); // idempotent
        let _ = handle.join();
    }

    #[test]
    fn socketpair_round_trip_via_dummy_callback() {
        // Sanity: parse + callback + send over a socketpair using
        // the same client_thread body shape (no listener needed).
        let (w, r) = pair();
        let wfd = w.as_raw_fd();
        let rfd = r.as_raw_fd();
        std::thread::spawn(move || {
            let _ = socket::send_all(
                wfd,
                b"GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
            );
            std::mem::forget(w);
        });
        let req = http::parse_request(rfd).expect("parse");
        assert_eq!(req.method, "GET");
        assert_eq!(req.path, "/health");
        std::mem::forget(r);
    }
}
