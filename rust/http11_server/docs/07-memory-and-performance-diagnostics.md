# 7. Memory & Performance Diagnostics

[← Back to README](../README.md)

Rust has no manual memory management to audit (no malloc/free pairs); the interesting diagnostics here are (a) the `unsafe`/fd discipline — every raw fd has exactly one owner and is closed by RAII — and (b) toolchain checks + profiling. **Never** profile or valgrind a sanitizer/debug build — use the release binary for perf/valgrind work (the C rule applies unchanged).

## Correctness gates (run in CI order)

```bash
cargo fmt --all -- --check
cargo clippy --all-targets -- -D warnings
cargo test                      # 73 tests (see §6)
make test-drain                 # registry/cap unit harness
make test-queue                 # route queue wire harness (200/429/503)
cargo test --release            # same suite, optimised
cargo build --release           # target/release/server (bundled SQLite)
grep -rnE 'axum|tokio|hyper|tower|TcpListener|TcpStream|std::net' src/ tests/ Cargo.toml
#   ^ must print nothing (from-scratch gate)
```

`unsafe` is confined to: `core::socket` (all syscall wrappers + `OwnedFd`), `core::server` (close-on-stop + self-connect), `core::plain::local_utc_offset_seconds` (`localtime_r`), the logger's `attrs[0]` Box pointer round-trip (business::interceptors), and `main::on_signal` (`_exit`). **`RUSTFLAGS="-D unsafe_code"` fails the build by design** — the FFI surface is the point of the exercise; review each `unsafe` block's WHY comment instead of banning it. `core::lru_cache` (the SWR pool) is zero-`unsafe` by construction.

**TSan note:** the C tree's `make tsan` has no stable equivalent — `-Z sanitizer=thread` is nightly-only, so there is deliberately no `tsan` Makefile target (nightly `RUSTFLAGS` would break the stable build). `cargo test` is the ASan-style harness here (overflow checks + mutex poisoning + the drain/queue/LRU concurrency assertions). On a nightly toolchain, `-Z sanitizer=thread cargo test` is the TSan analogue; do not commit it to the Makefile.

## Profiling

```bash
# macOS (sample) or Linux (perf):
cargo build --release
sample <pid> 5 -file /tmp/server.sample.txt   # macOS: 5s sample
perf record -g ./target/release/server &      # Linux
perf report
```

For load sanity, drive the release binary with curl in a loop and watch the per-request logger (`[ip] METHOD path -> status (N us)`): typical local µs figures are in the tens-to-hundreds range for JSON CRUD (SQLite on an SSD, in-process). Concurrency is one thread per connection (C parity): read throughput is bounded by the single store mutex (serialized SQLite connection), which is fine for a todo UI but is the first thing to revisit (connection pool / WAL + readers) if load demands it. See §9.

## Valgrind (Linux)

```bash
cargo build --release
valgrind --leak-check=full ./target/release/server &
curl localhost:8080/api/todos
kill -TERM %1   # graceful drain, then valgrind reports at exit
```

Expect only libc/SQLite-internal suppressible noise; the binary is statically linked for SQLite (`bundled`), so `--suppressions` for libsqlite3 may be needed on some distros. Release only — never a debug build.

## Memory notes

- Bodies are capped (4 MiB request cap; responses bounded by stored data + static file sizes read whole into memory, C parity).
- The parser allocates per request (`Vec` headers/body) — bounded by the table caps (64 headers, 32 query pairs, line cap 8192) and the body cap. A long-lived idle keep-alive connection holds one thread + its buffers; the 5 s recv timeout reaps idlers.
- Chunked list responses are buffered whole, then sent in 1024-byte frames — peak extra memory ≈ one response body (C did the same with its fixed buffer; slightly larger here, still capped by data).
- `OwnedFd` drops close on every path (parse errors, send failures, thread spawn failure, panics in handlers unwind through owners) — the fd-leak class of bugs is a type error, not a runtime surprise. The one deliberate exception: force-close in `stop()` past the drain deadline closes a straggler's fd number while its thread may still drop its `OwnedFd` later (harmless EBADF; §9).

## Benchmarks

There is no bench harness committed (the C suite likewise relies on the smoke + manual curl loops). `tests/raw_wire.rs` doubles as a sanity load check; for numbers, loop:

```bash
time for i in $(seq 1 500); do curl -s localhost:8080/api/todos >/dev/null; done
```
