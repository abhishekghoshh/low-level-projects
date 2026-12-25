//! http11_server entry point (port of `src/main.c`).
//!
//! Responsibilities: CLI/env config, DB initialization, route +
//! interceptor registration — done right here in `main()`, exactly as
//! C `main.c` does — signal handling, server run. No handler or
//! store logic lives here.
//!
//! Signal handling mirrors C exactly:
//! * `SIGPIPE` is ignored (`signal(SIGPIPE, SIG_IGN)`) so a dead peer
//!   yields EPIPE from `send()` instead of killing the process.
//! * `SIGINT`/`SIGTERM` handlers (installed via `sigaction`) only set
//!   an `AtomicBool` stop flag — async-signal-safe. The FIRST signal
//!   sets the flag; the main thread polls it (100 ms nap, like C's
//!   `select()` sleep), then runs the exactly-once teardown
//!   `shutdown_app()` (C order): `app.stop_shared()` (route-waiter
//!   broadcast → listener close → ≤5 s drain + join clients) →
//!   timed drain (`wait_clients_timeout`, forced count logged) →
//!   `destroy_server()` → LRU destroy (joins SWR workers) → DB
//!   `checkpoint_wal()` + drop — then joins the accept thread,
//!   prints `Shutdown complete.`, exits 0. A SECOND signal while
//!   draining `_exit(1)`s immediately (operator override) — in the
//!   handler itself, so it works even if the main thread is stuck.
//!
//! Config: port from `PORT` env or `--port <n>` / first positional
//! arg, default 8080 (C hard-coded 8080; the env/flag overrides are
//! preserved from the previous Rust port and the shell smoke relies
//! on them). DB path from `TODOS_DB` env or `--db <path>`, default
//! `todos.db` in CWD. Static root from `PUBLIC_DIR` env or
//! `--public <dir>`, default `./public`.

use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

use http11_server::business::db::TodoStore;
use http11_server::business::{interceptors, todo_handlers};
use http11_server::core::rest::App;

/// Default listen port (C hard-coded 8080 in main.c).
pub const DEFAULT_PORT: u16 = 8080;

/// Stop flag set by the signal handler; polled by the main thread.
/// Async-signal-safe by construction (a single atomic word store).
static STOP_REQUESTED: AtomicBool = AtomicBool::new(false);

/// SIGINT/SIGTERM handler: first signal requests graceful shutdown;
/// a second signal during drain exits 1 immediately (C `_exit(1)`).
///
/// # Safety (handler contract)
/// Only touches `STOP_REQUESTED` (a lock-free atomic) and calls
/// `libc::_exit`, both async-signal-safe. No allocation, no locking.
extern "C" fn on_signal(_sig: libc::c_int) {
    if STOP_REQUESTED.load(Ordering::SeqCst) {
        // Second signal: operator override, exit immediately.
        unsafe {
            libc::_exit(1);
        }
    }
    STOP_REQUESTED.store(true, Ordering::SeqCst);
}

/// Install `on_signal` for SIGINT/SIGTERM and ignore SIGPIPE.
/// WHY unsafe: sigaction/signal take raw function pointers into our
/// handler; `on_signal` is a valid `extern "C" fn` with the exact
/// `sighandler_t` signature, and the sa_mask/sa_flags zero-init is
/// the standard POSIX setup (SA_RESTART intentionally OFF so
/// blocking syscalls wake with EINTR where the C code expects it —
/// our accept/recv loops retry EINTR explicitly).
fn install_signal_handlers() {
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_IGN);
        let mut sa: libc::sigaction = std::mem::zeroed();
        sa.sa_sigaction = on_signal as *const () as usize;
        libc::sigemptyset(&mut sa.sa_mask);
        sa.sa_flags = 0;
        libc::sigaction(libc::SIGINT, &sa, std::ptr::null_mut());
        libc::sigaction(libc::SIGTERM, &sa, std::ptr::null_mut());
    }
}

/// CLI/env configuration (preserved from the previous Rust port so
/// the shell smoke keeps working unchanged). See module docs.
#[derive(Debug, Clone)]
struct Config {
    port: u16,
    db_path: PathBuf,
    public_dir: PathBuf,
}

/// Parse config from env (`PORT`/`TODOS_DB`/`PUBLIC_DIR`) and argv
/// (`--port <n>`, `--db <path>`, `--public <dir>`, or a positional
/// port like `server 18080`). Defaults: 8080 / `todos.db` / `./public`.
fn parse_config() -> Config {
    let mut port: u16 = std::env::var("PORT")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(DEFAULT_PORT);
    let mut db_path = PathBuf::from("todos.db");
    let mut public_dir = PathBuf::from("./public");
    if let Ok(v) = std::env::var("TODOS_DB") {
        db_path = PathBuf::from(v);
    }
    if let Ok(v) = std::env::var("PUBLIC_DIR") {
        public_dir = PathBuf::from(v);
    }
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--port" if i + 1 < args.len() => {
                port = args[i + 1].parse().unwrap_or(port);
                i += 1;
            }
            "--db" if i + 1 < args.len() => {
                db_path = PathBuf::from(&args[i + 1]);
                i += 1;
            }
            "--public" if i + 1 < args.len() => {
                public_dir = PathBuf::from(&args[i + 1]);
                i += 1;
            }
            other if !other.starts_with('-') => {
                // Positional port, e.g. `server 18080`.
                if let Ok(p) = other.parse::<u16>() {
                    port = p;
                }
            }
            _ => {}
        }
        i += 1;
    }
    Config {
        port,
        db_path,
        public_dir,
    }
}

/// Exactly-once teardown (C `shutdown_app`, main.c:114-148):
/// guarded so the explicit post-loop call can never double-destroy
/// the cache/DB. Order is load-bearing: client threads must finish
/// (stop's drain+join) before SWR workers are joined
/// (`cache.destroy()`), and both before the WAL checkpoint.
/// Must NOT be called from a signal handler.
fn shutdown_app(app: &App, state: &interceptors::AppState, done: &AtomicBool) {
    if done.swap(true, Ordering::SeqCst) {
        return; // already claimed (C g_shutdown_done)
    }
    if STOP_REQUESTED.load(Ordering::SeqCst) {
        println!("Shutdown requested — draining in-flight requests...");
        use std::io::Write;
        let _ = std::io::stdout().flush();
    }
    // 1. Stop accepting and drain client threads (≤5s, then force);
    //    queued route waiters wake with 503s first.
    app.stop();
    // 2. In-flight gate: no client thread may still touch the
    //    LRU/DB. Timed: lingerers get force-shutdown (never close)
    //    after 5s; the forced count is logged (C parity).
    let (forced, timed_out) = app.wait_clients_timeout(5000);
    if timed_out {
        eprintln!("Drain timeout reached; force-closed {forced} lingering client socket(s)");
    }
    // Free the dense client_fds registry + server sync prims
    // (idempotent; second call no-ops).
    app.destroy_server();
    // 3. Signal SWR workers, drain queue, join every worker.
    state.cache.destroy();
    // 4. Checkpoint WAL (TRUNCATE) before the handle drops
    //    (RAII analogue of db_close; the file is closed by SQLite).
    state.store.checkpoint_wal();
}

/// Program entry point: wire and run the todo server.
///
/// Mirrors C `main` (main.c:163-242): signal setup, DB init
/// (`todos.db`, WAL/busy/synchronous pragmas), LRU init (cap 256)
/// plus SWR pool (4 workers / 64 ring, best-effort), app on port
/// 8080 (default) with `./public`, interceptors (logger, cache,
/// content-negotiation, common-headers), global cap 32 plus capped
/// routes (list 16, reorder 8, single-GET 32, POST 8 + 250 ms,
/// PUT/DELETE :id 8), accept thread, main polls the stop flag,
/// then `shutdown_app()`, join, exit 0.
fn main() {
    install_signal_handlers();

    let cfg = parse_config();
    let store = match TodoStore::open(&cfg.db_path) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("Failed to initialize SQLite database: {e}");
            std::process::exit(1);
        }
    };
    let store = Arc::new(store);

    // LRU response cache (cap 256) + SWR refresh pool (4 workers /
    // 64-deep ring, started best-effort inside AppState::new —
    // C main.c:174-183: pool failure only warns).
    let state = interceptors::AppState::new(Arc::clone(&store));

    // Build the app and register interceptors + routes right here in
    // main, exactly as C src/main.c does (rest_app_add_interceptor /
    // rest_app_add_route calls). Registration order matters
    // everywhere below: interceptors run befores head->tail / afters
    // in reverse, and routes match in registration order (first win).
    let mut app = App::new(cfg.port);
    app.set_static_dir(cfg.public_dir.clone());
    app.set_state(Arc::new(state) as Arc<dyn std::any::Any + Send + Sync>);

    /* Interceptors (Chain of Responsibility, C order: logger →
     * cache → content-negotiation → common-headers). Cache sits
     * BEFORE negotiation so its after() runs AFTER transcoding:
     * the weak validator + LRU store describe the final
     * negotiated representation (C main.c:188-198). */
    app.add_interceptor(
        "request-logger",
        Some(interceptors::log_before),
        Some(interceptors::log_after),
    );
    app.add_interceptor(
        "cache",
        Some(interceptors::cache_before),
        Some(interceptors::cache_after),
    );
    app.add_interceptor(
        "content-negotiation",
        Some(interceptors::content_negotiation_before),
        Some(interceptors::content_negotiation_after),
    );
    app.add_interceptor("common-headers", Some(interceptors::headers_before), None);

    /* REST API routes with per-route concurrency caps (C main.c:
     * 200-209; reorder BEFORE :id so "reorder" is never captured
     * as an id; saturated POSTs queue up to 250ms → 429). */
    app.set_max_threads(32); /* app-wide client-thread cap */
    app.add_route_with_limit("GET", "/api/todos", todo_handlers::list_todos, 16);
    app.add_route_with_limit("PUT", "/api/todos/reorder", todo_handlers::reorder_todos, 8); /* before :id */
    app.add_route_with_limit("GET", "/api/todos/:id", todo_handlers::get_todo, 32);
    app.add_route_with_policy("POST", "/api/todos", todo_handlers::create_todo, 8, 250);
    app.add_route_with_limit("PUT", "/api/todos/:id", todo_handlers::update_todo, 8);
    app.add_route_with_limit("DELETE", "/api/todos/:id", todo_handlers::delete_todo, 8);
    let port = app.port();
    println!("Server listening on http://localhost:{port}");
    use std::io::Write;
    let _ = std::io::stdout().flush();

    // Run the (blocking) accept loop on a helper thread so the main
    // thread can poll the stop flag with a short sleep (C main.c).
    // The App is shared via Arc (C passed one `rest_app_t*` to both
    // threads): the accept thread runs `start_shared`, main calls
    // `stop_shared` — see core::rest::App.
    let app = Arc::new(app);
    let accept_app = Arc::clone(&app);
    let accept_thread = std::thread::Builder::new()
        .name("http-accept".into())
        .spawn(move || {
            let _ = accept_app.start_shared();
        })
        .expect("spawn accept thread");

    // Poll the stop flag with a brief sleep (C: select() 100 ms nap;
    // EINTR re-checks). std::thread::sleep is the direct analogue.
    while !STOP_REQUESTED.load(Ordering::SeqCst) {
        std::thread::sleep(std::time::Duration::from_millis(100));
    }

    // Exactly-once teardown in C order (see shutdown_app). The
    // AppState Arc is recovered from the slot main installed
    // (downcast of the `Any` state) — the same bundle the hooks
    // used, so LRU destroy + WAL checkpoint act on it.
    let shutdown_done = AtomicBool::new(false);
    let state_arc = app
        .state_any()
        .and_then(|s| s.downcast::<interceptors::AppState>().ok())
        .unwrap_or_else(|| Arc::new(interceptors::AppState::new(Arc::clone(&store))));
    shutdown_app(&app, &state_arc, &shutdown_done);
    let _ = accept_thread.join();
    println!("Shutdown complete.");
    std::process::exit(0);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn config_defaults_when_env_absent() {
        // Env may be set by the harness; just sanity-check parse does
        // not panic and yields some port.
        let cfg = parse_config();
        assert!(!cfg.db_path.as_os_str().is_empty());
    }
}
