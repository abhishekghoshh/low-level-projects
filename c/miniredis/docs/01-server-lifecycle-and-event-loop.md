# 1. Server Lifecycle & Event Loop

[← Back to README](../README.md)

`main.c` is wiring only (AGENTS.md §3): parse config, init subsystems in order, create the listener, register handlers and timers, run the `ae` loop, shut down gracefully. Everything testable lives in library modules.

## 1.1 Startup sequence

```mermaid
flowchart TD
    A["config_defaults + config_parse_cli<br/>(defaults < file < CLI)"] --> B["SIGPIPE ignore"]
    B --> C["mem_init / lru_clock_init<br/>stats_init / db_init"]
    C --> D["mkdir dir (best effort)"]
    D --> E["rdb_load (if file exists)"]
    E --> F["aof_open + aof_load replay<br/>(if appendonly)"]
    F --> G["bio_init (worker thread)"]
    G --> H["ae_create"]
    H --> I["listener: SO_REUSEADDR,<br/>backlog 511, non-blocking"]
    I --> J["accept handler + 100ms cron timer"]
    J --> K["signals (flag only)"]
    K --> L["daemonize fork (optional)"]
    L --> M["banner: Ready to accept connections"]
    M --> N["ae_poll loop"]
```

Failure at E/F/G/H/I aborts with one `Error: ...` line and `EXIT_FAILURE` — no half-started server.

## 1.2 The `ae` abstraction

Two backends, one API (`src/net/ae.h`): `ae_epoll.c` (Linux) and `ae_kqueue.c` (macOS/BSD), selected by `UNAME_S` in the Makefile. Shared semantics (preserved from the blueprint):

- `ae_create_file_event(el, fd, mask, proc, data)` — register READABLE and/or WRITABLE interest. The per-fd slot keeps separate read/write procs; `ae_delete_file_event` clears bits (and removes from the kernel set when the mask empties).
- `ae_create_timer_event(el, ms, proc, data)` → id. A timer proc returning `>0` reschedules from *now* after that many ms (drift is tolerated/documented); `<=0` disables.
- `ae_poll(el, tvp)` — one wait cycle: timeout = min(caller `tvp`, next timer); dispatch ready file events; process due timers. Returns the ready count. `ae_stop()` sets a flag the poll observes.

epoll backend: level-triggered (`EPOLL_CTL_ADD/MOD` with fallback), `EPOLLERR|EPOLLHUP` always armed. kqueue backend: `EVFILT_READ` / `EVFILT_WRITE` with `EV_ADD`/`EV_DELETE`; poll timeout passed as a `struct timespec` (macOS `kevent` signature). Both keep an fd-indexed array grown on demand.

## 1.3 Client handling

```mermaid
sequenceDiagram
    participant C as client
    participant R as read handler
    participant P as RESP parser / HTTP router
    participant D as dispatcher
    participant W as write handler
    C->>R: recv loop until EAGAIN (64KiB chunks)
    R->>R: append to c->inbuf (sds)
    R->>P: sniff first bytes (undecided → wait)
    alt RESP
        P->>D: execute_command per complete command
        D-->>R: reply appended to c->outbuf
    else HTTP
        P-->>R: one request → response, http_done=1
    end
    R->>C: try flush; toggle WRITE on/off
    Note over W,C: WRITE fires while outbuf non-empty
```

Per-client state (`client_t`, main.c): `inbuf`/`outbuf` (`sds`, zmalloc-accounted — client memory is honestly counted), `out_sent` flush offset into the growing output buffer, `resp3` flag (set by `HELLO 3`), protocol (`undecided` until the first bytes disambiguate; ambiguous verb prefixes wait for more bytes), `last_access_ms`.

- **Read**: drain with `recv` until `EAGAIN` (respect `EINTR`); `n==0` closes. Then process.
- **Write**: `queue_reply` tries an immediate non-blocking flush (low latency for the common small-reply case), then toggles WRITE interest only while bytes remain. `client_write_handler` flushes and closes HTTP clients once drained (`Connection: close`).
- **Errors**: a full output buffer or a protocol error closes the client after a best-effort flush of the error reply.

## 1.4 Timers & periodic work

One 100 ms timer (`server_cron`, returns 100): active expiry cycle (doc 04) + `aof_maybe_fsync()` (everysec policy) + stats keyspace refresh. No other periodic work is needed at this scale.

## 1.5 Signals & shutdown

Handlers for SIGINT/SIGTERM write only `g_signal_received` / `g_signal_count` (`volatile sig_atomic_t`); a second signal `_exit(1)`s. SIGPIPE is ignored so writes to closed clients return `EPIPE`. Shutdown path: loop exits → listener unregistered/closed → snapshot when `save` points are configured, the keyspace is dirty, and `config_should_snapshot()` is true → `bio_shutdown()` (drain + join) → `aof_close()` → `ae_delete` → `db_shutdown` → `EXIT_SUCCESS`.
