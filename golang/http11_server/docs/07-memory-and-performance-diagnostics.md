# 7. Memory & Performance Diagnostics

[← Back to README](../README.md)

Go has no manual memory management to audit (the GC owns lifetimes), so the C project's sanitizer/Valgrind trio maps to three Go-native tools. **Golden rule: never profile a `-race` build** (the race detector instruments every memory access — timings/memory are meaningless), and never run `go test -race` results as performance numbers.

```bash
# 1. Data-race detector (correctness under concurrency) — NEVER for profiling
go test -race ./...

# 2. CPU / memory profiling via benchmarks (clean build)
go test -run=NONE -bench=. -benchmem ./...        # add Benchmarks as needed
go test -cpuprofile=cpu.out -run=TestCRUDLifecycleWire ./internal/server/
go tool pprof -top cpu.out

# 3. Live heap inspection (one-off debug build) — see below
```

## Level 4 — Diagnostics (three tools, never mixed)

| Tool | Build | Purpose | Overhead | Pass criteria |
| ---- | ----- | ------- | -------- | ------------- |
| Race detector | `go test -race ./...` (or `go build -race`) | Data races on shared state (tracking set, store handle) | ~5–20× | Zero `WARNING: DATA RACE` reports |
| Benchmarks + `pprof` | Clean `go build`/`go test -bench` | Hotspots: byte-wise parse, negotiation, JSON decode, SQLite queries, transcoding | ~1× | Real cost split (parse vs SQL vs encode) — `allocs/op`, `ns/op` |
| `GODEBUG` runtime checks | Clean build + env | GC pauses, scheduler traces | low | No pathological GC; smooth `pprof` heap |

### 4a. Race detector

```sh
go test -race ./...
# expect: ok for every package, no DATA RACE warnings
```

Shared mutable state is small and now explicit: the tracked-fd set (mutex-guarded), the `WaitGroup`, the bound-port `atomic.Int32`, and `*sql.DB` (serialized + internally synchronized). Per-connection state is goroutine-local. Watch `Server.Port()`/`Stop()` — the bound port is recorded atomically at bind time precisely so the accept-wakeup never races the listener close.

### 4b. Benchmarks + pprof

There's no standing benchmark corpus yet; when adding one, the byte-wise parser is the first thing to measure (one `recv` syscall per byte — C parity, deliberately simple):

```go
func BenchmarkParseRequest(b *testing.B) {
    // socketpair + goroutine writer, then ParseRequest in a loop;
    // copy the pattern from internal/core/parse_test.go.
}
```

```bash
go test -run=NONE -bench=. -benchmem ./...
go test -cpuprofile=cpu.out -memprofile=mem.out -run=TestWireChunkedListFraming ./internal/core/
go tool pprof -top -nodecount=20 cpu.out
go tool pprof -top -nodecount=20 mem.out
```

Watch hotspots: `ReadLine` syscalls (dominant by design), `escapeLike` + LIKE scans on large tables, JSON `RawMessage` map churn in `decodeBody`, the plain-text response buffer, chunked encode, and `modernc.org/sqlite` query execution.

### 4c. Live profiling (debug builds only)

There is no stdlib profiling endpoint in this build (by design — no stdlib HTTP anywhere). For a running-server profile, temporarily instrument a debug build (never ship it): sample goroutine stacks with `SIGQUIT`, or add a `runtime/pprof` hook behind a build tag writing to a file on signal, then `go tool pprof` offline.

### Known perf shape (honest summary)

- **Parser:** O(bytes) syscalls for headers/lines (byte-wise `recv`); body reads are exact-sized `recv` loops. This is the C algorithm verbatim — its cost is the teaching point (§2).
- **Chunked list:** body split into 1024-byte frames (C parity) — many small `send`s for large lists.
- **Store:** single SQLite connection (C parity) — correct, not fast.
