# 10. Unix Syscalls & Design Decisions

[← Back to README](../README.md)

This document is the complete, code-grounded inventory of **how this server talks to the operating system** and **why it is shaped the way it is**. Nothing here is aspirational: every syscall listed is one the code actually makes, and §10.9 records the decisions that were *considered and rejected* alongside the ones taken. It is the companion to §1 (architecture/lifecycle) and §2 (algorithm walkthrough): §1 shows the layering, §2 walks one request, this file explains the kernel boundary itself.

> **How to verify any claim in this file:** grep the tree. `grep -rn 'unix\.' --include='*.go' .` returns every syscall call site (77 hits today, concentrated in `internal/core/socket.go` and `internal/core/server.go`; the rest are test helpers). If you add a syscall, add a row here.

## 10.1 The kernel boundary: what `golang.org/x/sys/unix` is (and is not)

All OS interaction in production code goes through **one package**, `golang.org/x/sys/unix` (direct dependency, `go.mod` requires `golang.org/x/sys v0.49.0`). That package is a *generated binding* to the BSD sockets / POSIX syscall surface of Unix-family kernels: each Go function is a thin wrapper around the corresponding kernel entry point, and its C-equivalent signature is spelled out below. The project deliberately never touches:

- **`net` / `net/http`** — no `Listen`, `Dial`, `http.Server`, `ServeMux`, `httptest`, or `net.Conn` anywhere (production or tests). Proving this is a one-command grep — see §6.
- **`os` sockets / `syscall` raw package** — the `syscall` package's socket functions are deprecated and platform-incomplete; `x/sys/ unix` is the maintained replacement. (`syscall` *is* imported in `cmd/server/main.go`, but only for the two signal constants `SIGINT`/`SIGTERM` — no socket work.)
- **cgo or libc** — no C compiler is involved at build time (`CGO_ENABLED=0`). The syscalls are issued by the Go runtime's assembly stubs directly into the kernel. The SQLite driver is pure Go (`modernc.org/sqlite`), so the *entire binary* is static and portable across Unix targets without a libc.

**Consequences of this choice, accepted up front:**

1. **Unix-only.** The syscall surface (`AF_INET`, `SOCK_STREAM`, `sockaddr_in`, `timeval` …) exists on Linux, macOS, and the BSDs with identical semantics. Windows/Winsock is out of scope — the C original this ports is POSIX for the same reason. Deploying to Windows would mean writing a second, Winsock-backed `socket.go` behind a build tag (§9, §10.9-D13).
2. **Manual fd ownership.** The kernel hands back a bare `int` (`fd`). There is no `*os.File` RAII safety net — the code owns every `close` explicitly (§10.6).
3. **Manual everything else the `net` package would do:** byte-order/host-order conversion, dotted-quad formatting, port formatting, timeout encoding — each is a few lines of hand-written code in `socket.go` (§10.4). This is the point of the exercise.

## 10.2 Complete syscall inventory

Every kernel entry point the production server (and, separately, the test clients) can invoke. "Where" gives the wrapping function; the C column names the call in `c/http11_server/src/core/http.c` this translates, so the two implementations can be diffed call-by-call.

### Server-side (production)

| # | Kernel syscall | Go entry (`x/sys/unix`) | Wrapper / call site | C equivalent | Purpose |
|---|----------------|-------------------------|---------------------|--------------|---------|
| 1 | `socket(2)` | `unix.Socket(AF_INET, SOCK_STREAM, 0)` | `Socket()` — `socket.go:52` | `socket(AF_INET, SOCK_STREAM, 0)` in `http_server_init` | Create the TCP listener fd (and, via `wakeAccept`, a one-shot client fd) |
| 2 | `setsockopt(2)` SO_REUSEADDR | `unix.SetsockoptInt(fd, SOL_SOCKET, SO_REUSEADDR, 1)` | `SetReuseAddr()` — `socket.go:63` | `setsockopt(..., SO_REUSEADDR, &opt)` | Allow instant rebind after restart despite TIME_WAIT (else `EADDRINUSE`) |
| 3 | `bind(2)` | `unix.Bind(fd, *SockaddrInet4)` | `Bind()` — `socket.go:69`; address built by `Inet4(AnyIPv4, port)` | `bind()` with `sockaddr_in{INADDR_ANY, htons(port)}` | Bind `0.0.0.0:<port>` (all interfaces). Port `0` → kernel picks an ephemeral port (tests) |
| 4 | `listen(2)` | `unix.Listen(fd, backlog)` | `Listen()` — `socket.go:74` | `listen(fd, backlog)` | Mark passive; backlog 128 for the app (C `rest_app_init`), 64 default when `<=0` |
| 5 | `getsockname(2)` | `unix.Getsockname(fd)` | `PortOf()` — `socket.go:262` | *(C has no analog — it never binds port 0)* | Read back the kernel-assigned port after an ephemeral bind; cached atomically in `Server.bound` |
| 6 | `accept(2)` | `unix.Accept(fd)` | `Accept()` — `socket.go:84` (EINTR loop) | `accept(listen_fd, NULL, NULL)` in `http_server_run` | Dequeue one pending connection; returns the new client fd |
| 7 | `setsockopt(2)` SO_RCVTIMEO | `unix.SetsockoptTimeval(fd, SOL_SOCKET, SO_RCVTIMEO, {5,0})` | `SetClientTimeouts()` — `socket.go:230` | `setsockopt(SO_RCVTIMEO)` 5s in `set_client_timeouts` | Idle keep-alive reads time out after 5s → goroutine exits (reaps dead-idle conns) |
| 8 | `setsockopt(2)` SO_SNDTIMEO | `unix.SetsockoptTimeval(fd, SOL_SOCKET, SO_SNDTIMEO, {10,0})` | `SetClientTimeouts()` — `socket.go:232` | `setsockopt(SO_SNDTIMEO)` 10s | A stuck/slow peer cannot pin a goroutine past the shutdown budget |
| 9 | `getpeername(2)` | `unix.Getpeername(fd)` | `PeerIP()` — `socket.go:248` | `getpeername` + `inet_ntop` in `http_parse_request` | Fill `Request.ClientIP` for the access log (`[ip] METHOD …`) |
| 10 | `read(2)` ≡ `recv(fd, buf, 0)` | `unix.Read(fd, buf)` | `recvFd()` — `socket.go:36`; looped by `ReadLine`/`RecvExact` | `recv(fd, &c, 1, 0)` in `read_line`; `recv` loop in `recv_exact` | All request input: byte-wise line reads + exact body reads (§10.5) |
| 11 | `write(2)` ≡ `send(fd, data, 0)` | `unix.Write(fd, data)` | `sendFd()` — `socket.go:45`; looped by `SendAll` | `send()` loop in `send_all` | All response output: headers, bodies, chunk frames |
| 12 | `shutdown(2)` SHUT_RDWR (listener) | `unix.Shutdown(lfd, SHUT_RDWR)` | `Server.Stop()` — `server.go:294` | `shutdown(lfd, SHUT_RDWR)` in `http_server_stop` step 1 | Begin stop: refuse further accepts on Linux (§10.7) |
| 13 | `shutdown(2)` SHUT_RD (clients) | `unix.Shutdown(fd, SHUT_RD)` | `Server.Stop()` — `server.go:300` | `shutdown(fd, SHUT_RD)` per tracked client | Wake idle goroutines blocked in `recv` (returns EOF); in-flight writers keep their send side |
| 14 | `shutdown(2)` SHUT_RDWR (stragglers) | `unix.Shutdown(fd, SHUT_RDWR)` | `Server.Stop()` — `server.go:314` | force-close loop after the drain deadline | Past the 5s budget: kill whatever is left, then join |
| 15 | `connect(2)` (self-wakeup) | `unix.Connect(fd, Inet4(LoopbackIPv4, port))` | `Server.wakeAccept()` — `server.go:346` | *(no C analog — C has the same macOS hang; see §10.7)* | Self-connection that guarantees a blocked `accept()` returns on macOS/BSD |
| 16 | `close(2)` | `unix.Close(fd)` | `untrack()` — `server.go:196`; error paths in `NewServer`; listener in `Stop` | `close(fd)` / `close(client_fd)` | Release fds: client end-of-life, listener end-of-life, constructor cleanup |

**Deliberately not used** (each considered, each rejected — details in §10.9): `poll`/`select`/`epoll`/`kqueue` (blocking accept + threads are simpler and sufficient), `fcntl`/`O_NONBLOCK` (same reason), `MSG_PEEK`/`MSG_WAITALL` (byte-wise `recv(1)` makes them unnecessary), `sendfile` (static files are small; C reads them with `open`/`read` too), `SO_LINGER` (defaults match C and behave acceptably in tests), `TCP_NODELAY` (Nagle interacts fine with our send pattern; adds a knob nothing needs), IPv6/`AF_INET6` (C is IPv4-only; parity for parity's sake — see D13).

What about **`accept` returning the peer address**? `unix.Accept` also returns a `*SockaddrInet4`, which the wrapper explicitly discards (`inet, _ := sa.(*unix.SockaddrInet4)`) — the peer IP is fetched later by `getpeername` inside `ParseRequest`, exactly where C does it. One source of truth, one call site.

### Test-side only (never in the shipped binary)

Tests are held to the same no-`net` rule, so the test clients are hand-written over the same syscalls — which doubles as living documentation of the client side of the protocol:

| Syscall | Where | Purpose |
|---------|-------|---------|
| `socketpair(2)` (`unix.Socketpair(AF_UNIX, SOCK_STREAM, 0)`) | `parse_test.go:18`, `testhelpers_test.go:15` | Parser unit tests: feed raw request bytes to `ParseRequest` without TCP, kernel buffers included |
| `socket` + `connect` + `setsockopt` timeouts (`rawClient`, `wire_test.go:27-58`) | `internal/core/wire_test.go`, `internal/server/server_wire_test.go` | Real-TCP clients that send literal HTTP bytes and assert literal response bytes |
| `connect` probing | `wire_test.go:395` | Assert "server refuses new connections after Stop" without a stdlib dialer |
| `read`/`write` loops | `wire_test.go:65-161` | Byte-wise header/body capture helpers (`readUntil`, `readExact`, deadline-bounded reads) |

Note the parser tests use `AF_UNIX` socketpairs, which is why `PeerIP` must tolerate a non-IPv4 peer: `getpeername` on a socketpair returns an `AF_UNIX` address, the type assertion fails, and `ClientIP` is `""` — the documented "unknown" value (§10.3.9).

### Runtime syscalls you do *not* see in the code

For completeness — the Go runtime itself issues syscalls you will observe under `strace`/`dtruss` that this project never calls directly: `epoll`/`kqueue` (the runtime's netpoll, used by timers and `os/signal` delivery), `futex` (mutex/WaitGroup/channel synchronization), `mmap`/`brk` (heap growth), `clone` (thread creation), `rt_sigaction` (`os/signal`). These are runtime machinery, not server logic — the *server's* syscall surface is exactly the table above.

## 10.3 Call-by-call: semantics, errors, and project decisions

### 10.3.1 `socket(AF_INET, SOCK_STREAM, 0)` — `Socket()`

- **What:** "give me a TCP socket". `AF_INET` = IPv4 only (C parity); `SOCK_STREAM` = reliable, ordered byte stream; protocol `0` = TCP.
- **Returns:** a non-negative fd, or an error (`EMFILE` under fd exhaustion is the realistic one). On error `Socket()` returns `(-1, err)` and `NewServer` aborts construction.
- **Decision:** one function, used for both the listener and the `wakeAccept` self-connection. No `SOCK_CLOEXEC`/`SOCK_NONBLOCK` flags are passed — `x/sys/unix`'s `Socket` wrapper sets close-on-exec itself, and blocking mode is what the whole design assumes (§10.9-D2).

### 10.3.2 `setsockopt(SO_REUSEADDR)` — `SetReuseAddr()`

- **What:** the classic "let me rebind a port that's still in TIME_WAIT" bit. Without it, restarting the server quickly after a crash/exit fails with `EADDRINUSE` for ~60s.
- **Decision:** set unconditionally, before `bind`, value `1`, errors fatal at construction (a server that can't set REUSEADDR almost certainly can't bind either — fail fast, close the fd). Inherited verbatim from C.

### 10.3.3 `bind(0.0.0.0:port)` — `Bind()` + `Inet4()` + `AnyIPv4`

- **What:** attach the fd to a local address. `AnyIPv4 = [4]byte{0,0,0,0}` is `INADDR_ANY`: listen on *every* interface, as C does. Clients reach it via loopback in tests (`ListenAddr()` formats `"127.0.0.1:<port>"` by hand — no `net.JoinHostPort`, deliberately).
- **Byte order:** `x/sys/unix.SockaddrInet4` stores `Port` in host order and does the `htons`-equivalent conversion for you — the C code's explicit `htons((uint16_t)port)` is encapsulated by the binding. (If you read raw `sockaddr_in` bytes with `strace` you will see network order; that's the binding, not code we write.)
- **Port 0:** binds an *ephemeral* port chosen by the kernel. This is the test superpower: every wire test binds `127.0.0.1:0`, learns the port via `getsockname` (§10.3.5), and never collides with a running server or a parallel test. C never needed this (it always binds 8080); Go keeps the capability because tests need isolation.
- **Errors:** `EADDRINUSE` propagates up (`NewServer` closes the fd and returns the error; `main` `log.Fatalf`s). No retry — correct behavior for a teaching server; a production supervisor would retry above us.

### 10.3.4 `listen(backlog)` — `Listen()`

- **What:** flip the fd into passive mode and size the pending- connection queue. Until this call, the kernel RSTs SYNs; after it, SYNs queue for `accept`.
- **Backlog values:** app = **128** (`rest_app_init` parity — wired in `core.NewApp`); default when `backlog <= 0` = **64** (C `http_server_init` parity). The kernel silently caps this at its own `net.core.somaxconn`; values above it are harmless.
- **Decision:** backlog is a constructor parameter, not a constant, so tests can pass small values if they ever need to — they currently don't.

### 10.3.5 `getsockname` — `PortOf()` and the `bound` cache

- **What:** "what address is this fd actually bound to?" — the only way to learn an ephemeral port.
- **Decision (the race-aware one):** `NewServer` calls `PortOf` *immediately after `bind`*, before `Run` starts, and stores the result in an `atomic.Int32` (`Server.bound`). Why immediate + atomic: `Stop`'s `wakeAccept` needs the port *after* the listener fd is closed (you cannot `getsockname` a closed fd), and `Run` races `Stop` (the accept-wakeup race the Go subagent found and fixed — the listener fd is captured into a local under mutex in `Run`, and `Port()` reads the atomic). `Port()` falls back: atomic → live `getsockname` → configured port. All error paths return `0`, which callers treat as "unknown" (e.g. `wakeAccept` skips the self-connect).

### 10.3.6 `accept` — `Accept()` and the loop in `Run()`

- **What:** block until a connection is pending, return its fd (+ peer address, discarded — see §10.2 note).
- **EINTR policy:** `Accept()` retries forever on `EINTR` (a signal arriving mid-block is not a server error). Every *other* error is returned fatal — matching C, which breaks its loop on any non-EINTR failure. `EMFILE` (fd exhaustion) therefore kills the server rather than spinning; acceptable and honest.
- **Post-accept gate:** after `accept` returns, `Run` re-checks `running`. If `Stop` raced us (the self-connect waking us, or a real client connecting during shutdown), the fd is closed unhandled and the loop exits — no goroutine is spawned for a connection we are shutting down with.
- **Tracking:** before spawning, `Run` registers the fd in the mutex-guarded `clients` set and does `wg.Add(1)`. The goroutine owns the fd from then on; `untrack` (deferred in `serveConn`) deletes + closes. `Stop`'s `SHUT_RD` sweep iterates a snapshot taken under the same mutex (§10.7).

### 10.3.7 `setsockopt(SO_RCVTIMEO/SO_SNDTIMEO)` — `SetClientTimeouts()`

Per-connection, applied in `serveConn` before the first parse:

| Option | Value | Effect | C twin |
|--------|-------|--------|--------|
| `SO_RCVTIMEO` | 5s | `read` returns `EAGAIN` if no byte arrives in 5s → treated as parse error → goroutine exits and closes | identical |
| `SO_SNDTIMEO` | 10s | `write` returns `EAGAIN` after 10s stuck → `SendAll` errors → connection closes | identical |

- **Timeout granularity:** `unix.Timeval{Sec, Usec}` — whole seconds here, matching C's `timeval` literals. (`timeoutVal(d)` converts a `time.Duration` for tests that want finer deadlines on their *client* sockets.)
- **Error policy:** *deliberately ignored* (`_ = …`), as in C. Rationale: timeouts are hardening, not correctness — if one `setsockopt` fails, the server still serves; there is nothing useful to log or retry. Documented in the function comment so nobody "fixes" it blindly.
- **Why these numbers:** 5s reaps idle keep-alive goroutines (a browser holding an idle conn costs one goroutine — bounded, self-cleaning); 10s send bound prevents a dead-but-not-reset peer from pinning a goroutine past the 5s drain budget at shutdown.

### 10.3.8 `getpeername` — `PeerIP()`

- **What:** the remote end's address for an established fd.
- **Decision:** called once per request, at the top of `ParseRequest`, failure → `""` ("unknown") rather than an error. The value feeds only the access log (`[ip] METHOD path -> status`); it must never be able to fail a request. Non-IPv4 peers (the `AF_UNIX` socketpairs in parser tests) also yield `""` — see the type-assertion note in §10.2.
- **Formatting:** `ip4String` renders `a.b.c.d` with `fmt.Sprintf` — C used `inet_ntop(AF_INET, …)` and produced byte-identical strings. No `net.IP.String()` (no `net` package, by rule).

### 10.3.9 `read`/`write` as `recv`/`send` — `recvFd()` / `sendFd()`

The single most subtle binding choice in the project:

- C calls `recv(fd, buf, len, 0)` and `send(fd, buf, len, 0)` — flag `0` on a `SOCK_STREAM` socket.
- `golang.org/x/sys/unix` exports `Recv`/`Send` only on some platforms/build tags. On a stream socket, `read(2)` is *specified* to be identical to `recv(..., 0)` and `write(2)` to `send(..., 0)` (POSIX: the flags-carrying calls exist for `MSG_PEEK`, `MSG_OOB`, `MSG_WAITALL`, `MSG_NOSIGNAL`, none of which we use).
- **Decision:** use `unix.Read`/`unix.Write` everywhere, wrapped in the two one-line helpers `recvFd`/`sendFd` so the C-shaped names survive in comments and the swap back to real `recv`/`send` is a two-line change if a future feature needs flags.
- **SIGPIPE consequence (want, not bug):** we lose C's `MSG_NOSIGNAL` — but we don't need it. Go's runtime raises `SIGPIPE` *only* for writes to fds 1/2 (stdout/stderr); writes to socket fds return `EPIPE` as a plain error, which `SendAll` propagates and `serveConn` treats as connection death. C needed `signal(SIGPIPE, SIG_IGN)` in `main.c`; Go needs nothing (§9).
- **Partial I/O is the norm:** both calls may move fewer bytes than asked. The loops above them (§10.5) exist precisely for this.

### 10.3.10 `shutdown` — the three flavors `Stop()` uses

`shutdown(fd, how)` is *not* `close`: it tears down one or both directions of an established connection while the fd stays open for cleanup. The server uses all three modes:

| Call | When | Effect |
|------|------|--------|
| `Shutdown(lfd, SHUT_RDWR)` | Stop step 1, listener | Listener stops accepting new SYNs (Linux: also wakes blocked `accept` with `EINVAL`); paired with `Close` and the self-connect (§10.7) |
| `Shutdown(fd, SHUT_RD)` | Stop step 2, every tracked client | Idle goroutines blocked in `read` return EOF(0) and exit; a goroutine mid-response keeps its send side and can finish writing the in-progress reply ("answer, then close" — the `ka = req.KeepAlive && running` rule in `serveConn`) |
| `Shutdown(fd, SHUT_RDWR)` | Stop step 4, after the 5s deadline | Last resort: both directions die, blocked reads *and* writes fail, stragglers unwind, `Stop` joins them |

Errors from `shutdown` are ignored (`_ = …`) throughout: by the time we call it, the fd may already be dead — `EINVAL`/`ENOTCONN` carry no actionable information.

### 10.3.11 `close` — ownership discipline

Fds are bare ints; the discipline is documented here because the compiler cannot check it:

- **Listener fd:** created in `NewServer`, closed in `Stop` (idempotency: `Stop` sets `s.listenFd = -1` under the mutex and only closes if it was `>= 0`). Constructor error paths close the half-built fd immediately (`_ = unix.Close(fd)` ×3 in `NewServer`).
- **Client fds:** ownership transfers to `serveConn` at spawn; `defer untrack(fd)` is the single close site (delete from tracking set *then* close — order matters: a `Stop` snapshot taken after the delete must not `shutdown` a recycled fd number; the race window is closed by holding the mutex across delete-before-close ordering… more precisely, `untrack` deletes under lock, then closes unlocked, and the fd number cannot be reused by `accept` until `close` runs, by which time it is untracked).
- **Self-connect fd:** `wakeAccept` defers its close; the *accepted* end in `Run` is closed immediately by the `!running` gate.
- **Double-close safety:** `Close` errors are ignored everywhere (a double-close returns `EBADF`, harmless — but the design above makes double-close impossible in the first place; the ignores are belt-and-suspenders, and say so in comments).

## 10.4 Hand-rolled replacements for what `net` would have done

| `net`-package behavior | This project's replacement | Where |
|------------------------|----------------------------|-------|
| `net.Listen`/`Dial` | §10.2 syscalls 1–6 + test `rawClient` | `socket.go`, `server.go` |
| `net.JoinHostPort` / `Addr.String()` | `ListenAddr()` = `"127.0.0.1:" + itoa(port)` | `server.go:108` |
| `strconv.Itoa` at call sites | `itoa()` — hand division loop (avoids a `strconv` import purely for display formatting; noted as ceremony-avoidance, not a perf claim) | `server.go:113` |
| `net.ParseIP` | `ParseIPv4()` — deliberately strict: exactly 4 decimal octets 0–255 (rejects the exotic forms `inet_pton` accepts, e.g. `0x7f.1`; only literals this server uses ever pass through it) | `socket.go:288` |
| `net.IP.String()` / `inet_ntop` | `ip4String()` — `fmt.Sprintf("%d.%d.%d.%d", …)` | `socket.go:274` |
| `net.Conn.SetDeadline` | `SetsockoptTimeval(SO_RCVTIMEO/SO_SNDTIMEO)` (§10.3.7) | `socket.go:229` |
| `bufio.Reader` (buffered reads) | **Forbidden by design** — byte-wise `recv(1)` (§10.5) | `socket.go:123` |

## 10.5 I/O loop design: `ReadLine`, `RecvExact`, `SendAll`

Three loops, all EINTR-retrying, all in `socket.go`. They are the exact translations of C's `read_line`, `recv_exact`, `send_all` — including the one deliberate deviation (D5).

**`ReadLine(fd)` — one line, one byte at a time.** `recv(fd, &c, 1, 0)` until `'\n'` (included in the returned bytes), EOF, or error. EINTR is retried inline; `EAGAIN` (timeout) surfaces as an error for the caller to treat as connection death. Returns `(line, nil)` with `len(line)==0` *only* on clean EOF before any byte — callers distinguish "peer closed" from "partial line" from "error" exactly as C distinguished `n==0` / `n>0` / `n<0`.

*Why byte-at-a-time (the pipelining invariant):* keep-alive connections carry back-to-back requests. Any buffered reader that `recv`s greedily swallows the head of the *next* request into a buffer the next parse cannot see — those bytes are lost and the connection desyncs. `recv(1)` stops exactly at each `'\n'`, leaving pipelined bytes in the kernel buffer for the next `ParseRequest`. The parser therefore has *zero* internal buffer state. Cost: one syscall per byte (§2/§7 are honest about this; the production fix — one persistent per-connection buffer with explicit pushback — is a listed good-first-task in §8, and must preserve this invariant).

*Deviation D5 (over-long lines):* C stopped at its fixed buffer cap (4096 request/header, 512 chunk-size) *without consuming the rest of the line*, desyncing the stream on pathological input. Go keeps consuming to the real `'\n'` (8192-byte store cap, remainder drained unstored). Identical for every well-formed request; saner for malformed ones. Chunk-size lines in particular must reach their `'\n'` or C's parser would desync onto a payload fragment.

**`RecvExact(fd, buf)` — exactly `len(buf)` bytes.** Loops `recv` until full, EOF, or error; returns bytes copied (`< len` only on EOF) so callers can distinguish short reads, as C did. Used for `Content-Length` bodies and per-chunk payloads — the two places where "exactly N bytes" is the framing contract.

**`SendAll(fd, data)` — every byte, or an error.** Loops `write` until all bytes are queued; EINTR retried; a 0-byte write (should-not-happen on a stream socket) is an error rather than a busy-spin. Callers treat any error as "connection is dead, tear down" — there is no retry above this layer, matching C.

**EINTR, centralized:** `accept`/`read`/`write` are the three blocking calls signals can interrupt. Each wrapper contains the retry loop inline (`for { n, err = recvFd(...); if isEINTR(err) { continue }; break }`) so the interesting logic stays readable, per the comment on `isEINTR`. `EAGAIN`/`EWOULDBLOCK` are *not* retried — with `SO_RCVTIMEO` set they mean "timeout", a real outcome.

## 10.6 Concurrency & lifecycle design

C uses one `pthread` per connection; Go uses one **goroutine** per connection. The mapping is deliberate and total:

| C (pthreads) | Go | Why this translation |
|--------------|----|----------------------|
| `pthread_create(client_thread)` | `go serveConn(fd)` | Goroutines are ~2KB stacks vs ~8MB thread stacks; thousands of idle keep-alives are affordable |
| `track_client` arrays (`threads[]`, `active_fds[]`, doubling realloc) | mutex-guarded `map[int]struct{}` + `sync.WaitGroup` | A map is the natural fd set; no manual capacity management; `WaitGroup` replaces the condvar-drained counter |
| `pthread_cond_t drained` + timedwait ≤5s | `wg.Wait()` in a watcher goroutine + `select` on `time.After(budget)` | Same semantics, idiomatic shape |
| `pthread_join` each thread | `<-done` after force-close (goroutines *will* unwind once their fds die) | No join needed when the WaitGroup is the completion signal |
| `volatile bool running` | `atomic.Bool running` | Data-race-free under `-race` (verified — the race detector caught a real listener-fd race during the port, fixed by capturing `lfd` under mutex in `Run`) |

**Per-connection state** is goroutine-local (`req`, `res` are stack values per loop iteration); the only shared mutable state is the tracking set, `bound`, `running`, and the store's single `*sql.DB` connection (`MaxOpenConns(1)`, C single-handle parity — §9).

**Shutdown sequence (`Stop`, §10.3.10 + §10.3.6):**

```mermaid
sequenceDiagram
    participant M as main (signal)
    participant S as Server.Stop
    participant OS as Kernel
    participant G as serveConn goroutines
    M->>S: Stop()
    S->>S: running=false; snapshot client fds; listenFd=-1
    S->>OS: shutdown(listener, SHUT_RDWR) + close(listener)
    S->>OS: connect(127.0.0.1:port) ← wakeAccept self-connect
    OS-->>S: accept() returns → Run sees !running → exits
    loop each tracked client
        S->>OS: shutdown(fd, SHUT_RD)
    end
    OS-->>G: idle recv → EOF (exit) · in-flight handler finishes → sends reply → close
    S->>S: wait ≤5s (WaitGroup, or drainOverrideSec in tests)
    alt deadline exceeded
        S->>OS: shutdown(fd, SHUT_RDWR) stragglers
        OS-->>G: blocked I/O fails → goroutines unwind
    end
    S-->>M: Stop returns (all goroutines joined via WaitGroup)
    M->>M: store.Close(); exit 0   (2nd signal → os.Exit(1) at any point)
```

**Signal handling (`main.go`)** — the one place stdlib OS plumbing is used: `signal.NotifyContext(SIGINT, SIGTERM)` owns the *first* signal (graceful path); a raw `signal.Notify` channel counts to the *second* and `os.Exit(1)`s — the C `g_stop_requested` override. `os/signal` is allowed because it is not an HTTP/TCP helper; the ban is on `net/http`, `net`, and mux/listener conveniences (§8).

## 10.7 The macOS accept-wakeup problem and the self-connect solution

The one place the Go port *improves* on a literal C translation:

- **Problem:** on Linux, `shutdown(fd, SHUT_RDWR)` on a *listening* socket wakes a thread blocked in `accept()` with `EINVAL`. On macOS/BSD it does **not** reliably do so — `accept()` stays blocked after `shutdown`+`close` of the listener, and `Stop` would hang forever waiting for `Run` to return. (The C server shares this latent flaw on macOS; the Go wire tests caught it immediately.)
- **Solution (`wakeAccept`):** after shutting down and closing the listener, `Stop` opens a throwaway client socket and `connect`s to `127.0.0.1:<bound port>` — our own listener is `INADDR_ANY`, so loopback reaches it. The SYN completes via the kernel backlog even before `accept` runs; `accept` returns the pending connection; `Run`'s post-accept `!running` check closes it unhandled and exits. Linux also receives the self-connect — harmless there (belt-and-suspenders), essential on macOS.
- **Safety:** connecting to ourselves needs no external peer; if the listener is already fully closed the `connect` fails harmlessly and errors are ignored. The bound port comes from the atomic cache (§10.3.5), valid *after* the listener fd is closed — this is precisely why that cache exists.
- **Alternatives rejected:** non-blocking `accept` + `poll()` loop (works, but replaces one clean blocking call with a polling loop everywhere — more code, more wakeups, same result); a signal pipe (accurate but pulls `pipe`/`read` plumbing into the accept loop for a cross-platform quirk the self-connect solves in 15 lines).

## 10.8 Protocol & parser decisions (C parity, stated once)

The wire behavior is specified in §2/§5; the *decisions* behind the non-obvious parts, collected here:

- **D1 — No stdlib HTTP/TCP anywhere, tests included.** The ban covers `net/http`, `http.NewServeMux`, `httptest`, `net.Listen`/ `Dial`, and conn types. Enforcement: the §6 grep, run in review. `encoding/json`, `modernc.org/sqlite`, `os/signal`, `log` are allowed (none of them implement HTTP or TCP).
- **D2 — Blocking fds + thread/goroutine-per-connection.** No `O_NONBLOCK`, no event loop. Correctness-by-simplicity for a teaching server; the C model (`pthread` per client) maps 1:1.
- **D3 — Byte-wise line reads.** The pipelining invariant (§10.5). Non-negotiable without a per-connection pushback buffer.
- **D4 — C limits are protocol constants, not tuning knobs.** 64 headers, 32 query pairs, 16-byte method, 1024-byte path, 4 MiB body, 5s/10s timeouts, 128 routes, 32 interceptors, 16 path params, 1024-byte chunked-response frames. Each is a named constant traced to its C `#define`; changing one breaks wire-test expectations (§6) by design.
- **D5 — Over-long lines drain to `'\n'`** (§10.5). Deviation from C's fixed-buffer desync, documented and tested.
- **D6 — Chunked wins over Content-Length; caps reject pre-handler.** `Transfer-Encoding: chunked` (token match, case-insensitive) beats `Content-Length`; either body over 4 MiB → `ErrOversized` → `400 {"error":"Payload too large"}` + close, *before* dispatch (C's `-2` path). The close-with-unread-payload RST caveat is §9's, faithfully inherited.
- **D7 — Headers beyond the cap are consumed but dropped** (C storage cap, still reading lines). Lines without `:` skipped. Header lookup: case-insensitive, first match wins. Query lookup: case-sensitive. Both exactly as C.
- **D8 — URL decoding never fails.** `%XX`→byte, `+`→space (path *and* query — C decodes both with `+`→space, technically a form-encoding rule applied to paths too; parity wins), invalid `%` copied literally. Applied to the path before routing, so `%2e%2e` traversal is caught by the `..` substring check (§9).
- **D9 — Registration-order routing, `:param` segments.** First method+pattern wins; segment counts must match; empty segments collapse (`strtok_r("/")` semantics — `GET /api/todos/` matches the list route, as in C; §9). Reorder must precede `:id` in registration (wired in `internal/server`).
- **D10 — Interceptors: befores head→tail, `false` short-circuits, afters reverse over *executed* links.** The 406 path depends on afters-of-executed still running (logger logs 406s).
- **D11 — Static `..` substring check is the *only* traversal guard**, deliberately. No second router-level guard (the old stdlib port needed one only because `ServeMux` cleaned paths before handlers ran; here the decoded path reaches us intact). `/`→`/index.html`; missing/dir → 404 fallthrough; anything else → file bytes with guessed MIME. `res.Sent` = C's `status_code=0` sentinel (skip the server's own send).
- **D12 — Graceful shutdown is bounded and two-tiered.** First signal: `SHUT_RD` wake + ≤5s drain + `SHUT_RDWR` force-close + exit 0. Second signal: `os.Exit(1)` immediately. `Stop` is idempotent and safe with zero clients ever connected.
- **D13 — IPv4-only, Unix-only.** `AF_INET` everywhere; the `x/sys/unix` package has no Windows target. IPv6 (`AF_INET6`, `SockaddrInet6`, dual-stack `IPV6_V6ONLY=0`) and a Winsock backend are the two documented extension points — both change syscall surface and are out of scope for this port.
- **D14 — Store untouched.** `internal/store` ported earlier keeps its `context.Context` API; handlers pass `context.Background()` (C handlers had no cancellation plumbing either). Single SQLite connection (`MaxOpenConns(1)`) is C parity, a known throughput ceiling (§9), and explicitly *not* part of this port's scope.

## 10.9 Rejected alternatives (with reasons)

| Alternative | Why rejected |
|-------------|--------------|
| `net/http` / `ServeMux` (the prior Go port) | The entire point of the exercise: it hides `socket`/`accept`/parse/framing behind stdlib calls. Removed; grep-enforced. |
| `net.Listen` + raw conn reads | Same objection, one layer down: still hides fd lifecycle, timeouts, and wakeup semantics we need visible. |
| `unix.Recv`/`unix.Send` literally | Not portable across `x/sys/unix` build tags (§10.3.9); `Read`/`Write` with flags=0 are specified identical on streams. |
| Buffered reader (`bufio`) for lines | Violates the pipelining invariant (D3) unless paired with a persistent per-connection buffer + pushback — a bigger change than the problem requires here. |
| Non-blocking accept + `poll`/`epoll` | Solves the macOS wakeup (§10.7) at the cost of an event loop everywhere; self-connect solves it in 15 lines and keeps the C blocking model. |
| `MSG_WAITALL` for body reads | Would change partial-read semantics `RecvExact` callers (and their tests) depend on; the loop is three lines. |
| Draining oversized uploads before the 400 | Lets a slow uploader pin the goroutine; C doesn't drain; the RST-truncation caveat is documented (§9) instead. |
| Framework-style middleware types (`func(next Handler) Handler`) | Obscures the C Chain-of-Responsibility semantics (executed-links afters, short-circuit) that D10 needs visible. `Before`/`After` pairs are the honest translation. |
| IPv6 / dual-stack | Changes the syscall surface (`AF_INET6`, `SockaddrInet6`) away from the C original for no requirement in this project (D13). |

## 10.10 Reading the code in syscall order

For a newcomer tracing the kernel boundary, read in this order: `internal/core/socket.go` (every primitive, one screen each) → `internal/core/server.go` `NewServer`/`Run`/`Stop` (the lifecycle that composes them) → `internal/core/parse.go` (the `read` side) → `internal/core/response.go` (the `write` side) → `§10.2` again with `grep -rn 'unix\.'` open beside it. §8's reading order complements this with the domain layers.

[← Back to README](../README.md)
