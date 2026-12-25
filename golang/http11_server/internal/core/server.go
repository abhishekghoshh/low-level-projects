package core

import (
	"sync"
	"sync/atomic"
	"time"

	"golang.org/x/sys/unix"
)

// This file is the listening server: the Go translation of C
// http_server_init / http_server_run / http_server_stop /
// http_server_destroy / client_thread plus the dynamic client_fds
// registry, global thread cap, and timed drain (src/core/http.c,
// include/http.h).
//
// Concurrency model (mirrors C, Go-idiomatic): one goroutine per
// connection; live client fds are tracked in a DENSE slice under
// clientsMu (grows 64→128→…; swap-remove on finish — the Go twin of
// C's client_fds array, keeping the exact dense-removal semantics
// the C drain harness pins). activeClients always equals the dense
// entry count. Admission is capped by maxActiveThreads (0 =
// unbounded): the accept loop parks on a broadcast channel while at
// cap, holding the just-accepted fd open (never dropped — C parks
// on clients_under_cap with the backlog absorbing the queue).
//
// Shutdown (C http_server_stop + wait_clients_timeout + destroy):
// Stop claims teardown exactly once, clears running, broadcasts the
// cap waiters, shutdown+closes the listener (sole closer) and
// self-connects to wake accept() on macOS/BSD, shutdown(SHUT_RD)s
// every tracked client (idle readers wake; in-flight handlers keep
// their send side), waits up to the drain budget (5s, or the test
// override) for the dense count to hit 0, then force-shutdowns
// stragglers (SHUT_RDWR, never close — each goroutine performs the
// sole close+deregister in its finish path, C's client_thread_finish)
// and joins. WaitClients/WaitClientsTimeout are the unbounded/timed
// in-flight gates shutdown_app uses after Stop; Destroy frees the
// registry and joins everything (idempotent). Deadlines use Go's
// monotonic clock (time.Now), the counterpart of C's
// CLOCK_MONOTONIC cond binding off-Apple.

// ShutdownDrainSeconds bounds graceful client draining during shutdown
// (C HTTP_SHUTDOWN_DRAIN_SECONDS).
const ShutdownDrainSeconds = 5

// initialRegistryCap is the first dense-registry allocation (C
// register_client_locked grows 0→64, then doubles).
const initialRegistryCap = 64

// HandlerFn is the per-request callback (C http_connection_cb: the
// client fd is passed for static/streaming sends; user_data is
// replaced by Go closures capturing domain state).
type HandlerFn func(fd int, req *Request, res *Response)

// Server is a listening-socket HTTP server (C http_server_t).
type Server struct {
	port     int
	bound    atomic.Int32 // actual bound port (getsockname after bind; race-free Port())
	backlog  int
	listenFd int // -1 after Stop; only touched under mu after Run captures it
	running  atomic.Bool
	onReq    HandlerFn

	mu               sync.Mutex // guards listenFd, stopping, drainOverrideSec, stopped
	stopping         bool
	stopped          bool // Stop() claimed teardown (exactly-once, C `stopped`)
	drainOverrideSec int  // tests: shrink the 5s drain (C drain_deadline_sec)

	// Dense live-socket registry + global cap (C client_fds /
	// active_clients / max_active_threads under clients_lock).
	clientsMu       sync.Mutex
	clientFds       []int // dense [0, activeClients); cap grows 64->x2
	activeClients   int   // == len(live entries); == dense count
	maxActive       int   // global thread cap (0 = unbounded)
	capCh           chan struct{}
	clientsZeroCh   chan struct{}
	destroyed       bool
	underCapWakeups int // test-visible: park/proceed decisions (white-box)

	wg sync.WaitGroup // connection goroutines (joined by Stop)
}

// NewServer creates the listening socket (socket/setsockopt/bind/listen
// — C http_server_init). backlog<=0 defaults to 64 (C). Port 0 binds an
// ephemeral port; read it back with Port()/ListenAddr(). handler may be
// nil (empty 200 responses, as C's NULL-callback default).
func NewServer(port, backlog int, handler HandlerFn) (*Server, error) {
	if backlog <= 0 {
		backlog = 64
	}
	s := &Server{
		port:          port,
		backlog:       backlog,
		listenFd:      -1,
		onReq:         handler,
		capCh:         make(chan struct{}),
		clientsZeroCh: make(chan struct{}),
	}
	fd, err := Socket()
	if err != nil {
		return nil, err
	}
	if err := SetReuseAddr(fd); err != nil {
		_ = unix.Close(fd)
		return nil, err
	}
	addr := Inet4(AnyIPv4, port)
	if err := Bind(fd, addr); err != nil {
		_ = unix.Close(fd)
		return nil, err
	}
	if err := Listen(fd, backlog); err != nil {
		_ = unix.Close(fd)
		return nil, err
	}
	s.listenFd = fd
	// Record the real bound port NOW (getsockname): for ephemeral
	// binds (port 0) this is the only race-free way to learn it later,
	// including from Stop's accept-wakeup after the fd is closed.
	s.bound.Store(int32(PortOf(fd)))
	return s, nil
}

// Port returns the actual bound port recorded at bind time via
// getsockname (so port-0 ephemeral binds are learnable, including
// after Stop closed the listener). Falls back to live getsockname,
// then to the configured port.
func (s *Server) Port() int {
	if p := int(s.bound.Load()); p != 0 {
		return p
	}
	s.mu.Lock()
	lfd := s.listenFd
	s.mu.Unlock()
	if lfd >= 0 {
		if p := PortOf(lfd); p != 0 {
			return p
		}
	}
	return s.port
}

// ListenAddr returns "127.0.0.1:<port>" for tests/clients that want to
// connect to a port-0-bound server. The server binds INADDR_ANY like
// C; loopback is how tests reach it (format manually — no net package).
func (s *Server) ListenAddr() string {
	return "127.0.0.1:" + itoa(s.Port())
}

// itoa formats an int without strconv ceremony at call sites.
func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	neg := n < 0
	if neg {
		n = -n
	}
	var buf [20]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	if neg {
		i--
		buf[i] = '-'
	}
	return string(buf[i:])
}

// SetDrainOverrideSec shrinks the graceful-drain budget (tests only;
// C's drain_deadline_sec). 0 = default ShutdownDrainSeconds.
func (s *Server) SetDrainOverrideSec(sec int) {
	s.mu.Lock()
	s.drainOverrideSec = sec
	s.mu.Unlock()
}

// SetMaxThreads sets the application-wide active-thread cap
// (0 = unbounded — C http_server_set_max_threads). Thread-safe and
// callable before/while serving: raising the cap (or clearing it to
// 0) broadcasts so a parked accept loop admits queued connections
// immediately; lowering it only affects future admits (live
// goroutines are never killed).
func (s *Server) SetMaxThreads(maxThreads int) {
	s.clientsMu.Lock()
	s.maxActive = maxThreads
	s.broadcastCapLocked()
	s.clientsMu.Unlock()
}

// MaxThreads returns the current global cap (0 = unbounded).
func (s *Server) MaxThreads() int {
	s.clientsMu.Lock()
	defer s.clientsMu.Unlock()
	return s.maxActive
}

// broadcastCapLocked wakes a cap-parked accept loop (caller holds
// clientsMu; C pthread_cond_broadcast(&clients_under_cap)).
func (s *Server) broadcastCapLocked() {
	close(s.capCh)
	s.capCh = make(chan struct{})
}

// broadcastZeroLocked wakes WaitClients waiters (caller holds clientsMu).
func (s *Server) broadcastZeroLocked() {
	close(s.clientsZeroCh)
	s.clientsZeroCh = make(chan struct{})
}

// registerLocked appends fd to the dense registry, growing it
// 64→128→… when full (caller holds clientsMu; C
// register_client_locked). Returns false only after Destroy.
func (s *Server) registerLocked(fd int) bool {
	if s.destroyed {
		return false
	}
	if s.activeClients == cap(s.clientFds) {
		newCap := initialRegistryCap
		if cap(s.clientFds) > 0 {
			newCap = cap(s.clientFds) * 2
		}
		grown := make([]int, s.activeClients, newCap)
		copy(grown, s.clientFds[:s.activeClients])
		s.clientFds = grown
	}
	s.clientFds = s.clientFds[:s.activeClients+1]
	s.clientFds[s.activeClients] = fd
	s.activeClients++
	return true
}

// findSlotLocked locates fd's dense index (caller holds clientsMu;
// C find_client_slot_locked).
func (s *Server) findSlotLocked(fd int) int {
	for i := 0; i < s.activeClients; i++ {
		if s.clientFds[i] == fd {
			return i
		}
	}
	return -1
}

// deregisterLocked swap-removes fd's slot (last entry overwrites) and
// drops the counter, broadcasting at zero and waking a cap-parked
// accept loop (caller holds clientsMu; C client_thread_finish's
// registry half).
func (s *Server) deregisterLocked(fd int) {
	idx := s.findSlotLocked(fd)
	if idx < 0 {
		return
	}
	s.clientFds[idx] = s.clientFds[s.activeClients-1]
	s.clientFds[s.activeClients-1] = 0
	s.activeClients--
	s.clientFds = s.clientFds[:s.activeClients]
	if s.activeClients == 0 {
		s.broadcastZeroLocked()
	}
	s.broadcastCapLocked()
}

// ActiveClients returns the live-connection count (tests/diagnostics;
// == dense registry size by construction).
func (s *Server) ActiveClients() int {
	s.clientsMu.Lock()
	defer s.clientsMu.Unlock()
	return s.activeClients
}

// clientFdsCapLocked returns the registry capacity (caller holds
// clientsMu; tests assert the 64→128 growth).
func (s *Server) clientFdsCapLocked() int { return cap(s.clientFds) }

// Run is the accept loop (C http_server_run): one goroutine per
// connection, admitted under the global cap. Blocks until Stop clears
// running (returns nil on clean stop, error on fatal accept failure —
// C returns -1 there).
//
// Admission (C): when maxActiveThreads > 0 and activeClients is at
// the cap, the loop parks (the just-accepted fd stays open — never
// dropped; the listening backlog absorbs the queue) until a slot
// frees, the cap is raised, or Stop fires. Counting happens under
// clientsMu BEFORE the goroutine is spawned (re-checking running),
// so a concurrent wait can never observe zero while a connection is
// about to start.
//
// Accept-wakeup: Stop shuts down + closes the listen fd and ALSO
// self-connects (wakeAccept). On Linux shutdown() on a listening
// socket wakes accept() with EINVAL; on macOS/BSD accept() may stay
// blocked across shutdown, and the self-connection guarantees a
// pending connection for accept() to return, after which the loop
// observes running==false and exits. The extra accepted fd is closed
// immediately without spawning a client goroutine.
func (s *Server) Run() error {
	s.running.Store(true)
	// Capture the listen fd into a local: Stop may concurrently set
	// s.listenFd = -1 and close it; the local copy is what accept()
	// blocks on (closing wakes it; the field itself is never raced).
	s.mu.Lock()
	lfd := s.listenFd
	s.mu.Unlock()
	for s.running.Load() {
		cfd, _, err := Accept(lfd)
		if err != nil {
			if !s.running.Load() {
				return nil // clean stop (listener shut down)
			}
			return err
		}
		if !s.running.Load() {
			// Self-connection wakeup (or a real client racing Stop):
			// close without handling. Never falls through to the cap
			// park below: !running parking would block forever (nobody
			// frees a slot or raises the cap during teardown) — a
			// client that raced the shutdown flag while the loop was
			// AT CAP takes this same path and exits cleanly.
			_ = unix.Close(cfd)
			continue
		}
		// Global-cap admission + dense registration under
		// clientsMu (C: park on clients_under_cap while at cap,
		// fd held open; count BEFORE spawn, re-check running).
		s.clientsMu.Lock()
		for s.running.Load() && s.maxActive > 0 && s.activeClients >= s.maxActive {
			s.underCapWakeups++
			ch := s.capCh
			s.clientsMu.Unlock()
			<-ch // slot freed / cap raised / Stop broadcast
			s.clientsMu.Lock()
			// Wakeup arrived: re-check shutdown validity BEFORE the
			// loop condition (which also checks running, but the
			// fallthrough below needs the SAME atomic decision —
			// a Stop that cleared running between this check and
			// registerLocked must not admit: Stop's SHUT_RD pass
			// snapshots the registry before this fd lands, and the
			// wg.Wait in Stop would then wait on a goroutine nobody
			// woke (idle in recv). Treat !running here as a clean
			// accept-loop exit, exactly like the pre-park gate.
			if !s.running.Load() {
				s.clientsMu.Unlock()
				_ = unix.Close(cfd) // never registered: loop owns it
				return nil
			}
		}
		if !s.running.Load() || !s.registerLocked(cfd) {
			stopping := !s.running.Load()
			s.clientsMu.Unlock()
			// Never registered: this loop owns the fd (the finisher
			// would double-close), so close it here.
			_ = unix.Close(cfd)
			if stopping {
				break
			}
			continue
		}
		s.clientsMu.Unlock()
		s.wg.Add(1)
		go s.serveConn(cfd)
	}
	return nil
}

// finishClient is the connection-goroutine epilogue (C
// client_thread_finish): close the fd (sole close site for
// registered clients), then dense-deregister under clientsMu with
// the zero broadcast + cap wakeup. The fd number may be reused at
// once after close, exactly as in C's ordering rationale.
func (s *Server) finishClient(fd int) {
	_ = unix.Close(fd)
	s.clientsMu.Lock()
	s.deregisterLocked(fd)
	s.clientsMu.Unlock()
}

// serveConn is the per-connection loop (C client_thread): parse ->
// handler -> send while keep-alive holds, then close via
// finishClient. Oversized bodies get 400 Payload too large + close;
// any other parse error closes silently. During shutdown it answers
// one last request but advertises Connection: close (C:
// ka = req.keep_alive && srv->running).
func (s *Server) serveConn(fd int) {
	defer s.wg.Done()
	defer s.finishClient(fd)
	SetClientTimeouts(fd)

	for s.running.Load() {
		req, err := ParseRequest(fd)
		if err != nil {
			if isOversized(err) {
				// C parity note: C flushed the 400 then closed; on
				// some stacks (macOS) close() with unread client
				// bytes in our receive buffer turns into RST and
				// can discard the queued 400 before the client
				// reads it. Draining is intentionally NOT done
				// (a client that pipelined >4MiB would hold us);
				// Linux typically delivers the 400 anyway. Tests
				// tolerate a headers-only read (see wire tests).
				res := NewResponse()
				res.SetJSON(400, `{"error":"Payload too large"}`)
				_ = SendResponse(fd, res, false)
			}
			return
		}

		res := NewResponse()
		if s.onReq != nil {
			s.onReq(fd, req, res)
		}
		ka := req.KeepAlive && s.running.Load()
		if !res.Sent {
			_ = SendResponse(fd, res, ka)
		}
		if !ka {
			return
		}
	}
}

// isOversized reports whether err is (or wraps) the oversized-body
// sentinel — the C -2 branch.
func isOversized(err error) bool {
	for err != nil {
		if err == ErrOversized {
			return true
		}
		u, ok := err.(interface{ Unwrap() error })
		if !ok {
			return false
		}
		err = u.Unwrap()
	}
	return false
}

// forceShutdownLocked shutdown()s every registered socket SHUT_RDWR
// — never close(): each connection goroutine unwinds and performs
// the sole close+deregister in finishClient (caller holds clientsMu;
// C force_shutdown_active_sockets_locked). Returns the force-closed
// count; a socket already shut down by its peer (ENOTCONN) still
// counts — the slot was lingering at the deadline.
func (s *Server) forceShutdownLocked() int {
	forced := 0
	for i := 0; i < s.activeClients; i++ {
		fd := s.clientFds[i]
		if fd < 0 {
			continue
		}
		if err := unix.Shutdown(fd, unix.SHUT_RDWR); err == nil || err == unix.ENOTCONN {
			forced++
		}
	}
	return forced
}

// WaitClients blocks until every in-flight connection goroutine has
// finished (C http_server_wait_clients): the no-timeout drain gate
// shutdown_app asserts after Stop, before LRU/DB teardown. No-op
// after Destroy.
func (s *Server) WaitClients() {
	s.clientsMu.Lock()
	for s.activeClients > 0 && !s.destroyed {
		ch := s.clientsZeroCh
		s.clientsMu.Unlock()
		<-ch
		s.clientsMu.Lock()
	}
	s.clientsMu.Unlock()
}

// WaitClientsTimeout is the timed drain (C
// http_server_wait_clients_timeout): wait up to timeoutMs (monotonic
// clock) for activeClients to hit 0; on expiry shutdown(SHUT_RDWR)
// every registered socket — never close() — then wait unbounded for
// the survivors to unwind. Returns the force-closed count and
// whether the deadline expired, even with zero registered slots
// (C sets timed_out iff the deadline expired with clients live).
func (s *Server) WaitClientsTimeout(timeoutMs int) (forced int, timedOut bool) {
	if timeoutMs < 0 {
		timeoutMs = 0
	}
	deadline := time.Now().Add(time.Duration(timeoutMs) * time.Millisecond)
	s.clientsMu.Lock()
	timedOut = false
	for s.activeClients > 0 && !s.destroyed {
		remaining := time.Until(deadline)
		if remaining <= 0 {
			timedOut = true
			break
		}
		ch := s.clientsZeroCh
		s.clientsMu.Unlock()
		timer := time.NewTimer(remaining)
		select {
		case <-ch:
			timer.Stop()
		case <-timer.C:
			s.clientsMu.Lock()
			timedOut = true
			goto expired
		}
		s.clientsMu.Lock()
	}
expired:
	if timedOut && s.activeClients > 0 && !s.destroyed {
		forced = s.forceShutdownLocked()
		// Unbounded second phase: every registered socket was shut
		// down above; wait for goroutines to unwind + deregister.
		for s.activeClients > 0 && !s.destroyed {
			ch := s.clientsZeroCh
			s.clientsMu.Unlock()
			<-ch
			s.clientsMu.Lock()
		}
	}
	s.clientsMu.Unlock()
	return forced, timedOut
}

// snapshotClients copies the dense registry under clientsMu (Stop's
// idle-wake pass; the slice order is nondeterministic by design —
// wakeups don't care).
func (s *Server) snapshotClients() []int {
	s.clientsMu.Lock()
	defer s.clientsMu.Unlock()
	out := make([]int, s.activeClients)
	copy(out, s.clientFds[:s.activeClients])
	return out
}

// Stop gracefully stops the server (C http_server_stop):
//
//  1. Exactly-once claim; clear running and broadcast the cap
//     waiters (a parked accept loop observes !running).
//  2. Shutdown+close the listen fd (Stop remains the sole closer)
//     and self-connect to wake a blocked accept() on every platform
//     (see Run/wakeAccept).
//  3. Shutdown(SHUT_RD) every tracked client fd: idle keep-alive
//     goroutines blocked in recv wake with EOF and exit; in-flight
//     handlers keep their write side for the response in progress.
//  4. Wait up to the drain budget (5s, or the test override) for all
//     connection goroutines to finish (WaitGroup + timeout goroutine).
//  5. Past the deadline: force shutdown(SHUT_RDWR) stragglers —
//     never close(): each goroutine unwinds and performs the sole
//     close+deregister in finishClient — then join.
//
// Idempotent and safe when no client ever connected. Must NOT be
// called from a signal handler; main() calls it from normal code
// after observing signal.NotifyContext (stdlib os/signal is allowed —
// only HTTP/TCP helpers are banned). Does not free the registry or
// sync primitives (WaitClientsTimeout may still be called afterwards;
// Destroy does that — C http_server_stop likewise keeps clients_lock).
func (s *Server) Stop() {
	if s == nil {
		return
	}
	s.mu.Lock()
	if s.stopped {
		s.mu.Unlock()
		return
	}
	s.stopped = true
	s.stopping = true
	lfd := s.listenFd
	s.listenFd = -1
	budget := ShutdownDrainSeconds
	if s.drainOverrideSec > 0 {
		budget = s.drainOverrideSec
	}
	s.mu.Unlock()

	s.running.Store(false)
	// Wake a cap-parked accept loop so it observes !running (C).
	// The loop re-checks running under clientsMu before registering
	// its held fd, so a parked wakeup can never register after this
	// point — only a connection accepted BEFORE running cleared and
	// already past the gate can be in the registry, and the SHUT_RD
	// pass below plus the wg join handle those.
	s.clientsMu.Lock()
	s.broadcastCapLocked()
	s.clientsMu.Unlock()

	if lfd >= 0 {
		_ = unix.Shutdown(lfd, unix.SHUT_RDWR)
		_ = unix.Close(lfd)
		s.wakeAccept()
	}

	for _, fd := range s.snapshotClients() {
		_ = unix.Shutdown(fd, unix.SHUT_RD)
	}

	done := make(chan struct{})
	go func() {
		s.wg.Wait()
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(time.Duration(budget) * time.Second):
		// Past the deadline: force-shutdown whatever remains
		// (never close — goroutines own the close).
		s.clientsMu.Lock()
		s.forceShutdownLocked()
		s.clientsMu.Unlock()
		<-done // goroutines unwind once their sockets die
	}
}

// Destroy is the final teardown (C http_server_destroy): Stop, then
// the unbounded in-flight gate, then free the dense registry and
// poison further registration. Idempotent via the destroyed flag, so
// a re-entry after Stop+WaitClientsTimeout no-ops. Call after
// WaitClientsTimeout; never from a signal handler.
func (s *Server) Destroy() {
	if s == nil {
		return
	}
	s.Stop()
	s.WaitClients()
	s.clientsMu.Lock()
	s.destroyed = true
	s.clientFds = nil
	s.activeClients = 0
	s.broadcastZeroLocked()
	s.broadcastCapLocked()
	s.clientsMu.Unlock()
}

// ShutdownListener wakes the accept loop without closing the listener
// (C http_server_shutdown_listener): clears running and
// shutdown()s the listen fd under mu (Stop remains the sole closer,
// so the fd value cannot be reused underneath). Go's signal path
// doesn't need the raw handler wakeup (main polls via
// signal.NotifyContext and calls Stop), but the drain harness and
// parity tests use it to stop accepting before a timed drain —
// exactly C's test usage.
func (s *Server) ShutdownListener() {
	if s == nil {
		return
	}
	s.running.Store(false)
	s.mu.Lock()
	lfd := s.listenFd
	s.mu.Unlock()
	if lfd >= 0 {
		_ = unix.Shutdown(lfd, unix.SHUT_RDWR)
	}
	// Wake a cap-parked accept loop so it observes !running. The
	// parked loop may be blocked in Accept on a just-accepted fd
	// already consumed; if it is still before accept() (idle), the
	// shutdown above + the self-connect below wake it (see
	// wakeAccept). Broadcast AFTER the shutdown so a loop that just
	// accepted observes !running on its re-check either way.
	s.clientsMu.Lock()
	s.broadcastCapLocked()
	s.clientsMu.Unlock()
	// Belt-and-suspenders accept wakeup on macOS/BSD (see wakeAccept):
	// shutdown alone may not wake a blocked accept() there.
	s.wakeAccept()
}

// wakeAccept self-connects to the listening port so a blocked accept()
// returns even on platforms (macOS/BSD) where shutdown() of a listening
// socket does not wake accept(). The socket is closed immediately; the
// pending connection is accepted-and-discarded by Run's running check
// (or left in the backlog harmlessly if Run already exited — the kernel
// resets it when we close our end first).
//
// Why this is safe: connecting to our own listener needs no external
// peer; the SYN completes via the backlog even before accept() runs.
// Best-effort: any error here is ignored (Linux closes already wake
// accept via EINVAL; the self-connect is belt-and-suspenders).
func (s *Server) wakeAccept() {
	port := s.Port() // cached bound port — valid even after lfd close
	if port == 0 {
		return
	}
	fd, err := Socket()
	if err != nil {
		return
	}
	defer func() { _ = unix.Close(fd) }()
	// Connect to 127.0.0.1:<bound port>: the listener is INADDR_ANY so
	// loopback reaches it. Best-effort: errors ignored (if the listener
	// is already fully closed, connect fails harmlessly and Linux-style
	// shutdown wakeup has already applied).
	_ = unix.Connect(fd, Inet4(LoopbackIPv4, port))
}
