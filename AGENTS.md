# AGENTS.md — Workspace structure & standing rules

> Canonical map of this repo (`low-level-projects`): three languages × two projects that exist in all three. The C trees are the **reference implementations**; Go and Rust are module-for-module ports that must preserve wire/file-format parity. Project-local deep dives live in each project's `docs/` (see §6). Per-language build/test rules are in §5, and the full C standing-rules detail (structure, code standards, Makefile auto-detection, test ladder, verification checklist, docs topic order) is §9.

## 1. Workspace layout

```text
low-level-projects/
├── AGENTS.md                 # this file (structure + all standing rules, incl. C §9)
├── README.md                 # (currently empty)
├── c/                        # REFERENCE implementations (C23)
│   ├── http11_server/        # HTTP/1.1 todo server — sockets/pthreads, rest framework, SQLite
│   ├── huffzip/              # Huffman compressor CLI — .huf format, SHA-256 (OpenSSL EVP)
│   └── allocator/            # Custom memory allocator — arena + thread-local free-list heap (mmap slabs)
├── golang/                   # Go ports (module-for-module)
│   ├── http11_server/        #   raw x/sys/unix syscalls, NO net/http / net
│   └── huffzip/              #   pure stdlib, no go.sum (zero deps)
└── rust/                     # Rust ports (library = everything except main wiring)
    ├── http11_server/        #   raw libc syscalls + std::thread, NO std::net / async / frameworks
    └── huffzip/              #   sha2 crate only; zero unsafe
```

Each project is self-contained (own `Makefile`, `README.md` = TOC only, `docs/`, `.gitignore`, `PROMPT.md` where applicable). Rust projects are independent Cargo packages (no workspace); Go projects are independent modules.

## 2. The two projects ( × 3 languages)

### 2.1 `http11_server` — HTTP/1.1 REST todo server

From-scratch server: hand-written TCP listener, byte-wise request parser (Content-Length **and** chunked decode/encode), registration- order router with `:param` capture, Chain-of-Responsibility interceptors (logger → content-negotiation → common-headers), SQLite todo store (bound params only), static fallback from `public/`, graceful drain ≤5s. Same 6 routes in the same order in every language: `GET /api/todos`, **`PUT /api/todos/reorder` before `:id`**, `GET /api/todos/:id`, `POST /api/todos`, `PUT /api/todos/:id`, `DELETE /api/todos/:id`. Limits are protocol constants traced to the C headers in all ports: 64 headers, 32 query pairs, 4 MiB body (→ `400 Payload too large`), 5s recv / 10s send timeouts, ≤1024 B chunk frames, ≤16 path params, 128 routes, 32 interceptors.

### 2.2 `huffzip` — Huffman compressor CLI

Lossless Huffman (1952) compressor with SHA-256 verification. Self-contained `.huf` v1 format (48 B fixed header + 9 B×symbol ascending freq table + MSB-first payload), explicit little-endian, two-pass streaming (64 KiB chunks; memory O(alphabet)), deterministic `(freq, id)` total-order tree (encoder/decoder build identical trees on every platform), pre-computed padding, strict header validation + clean-EOF audit + independent re-hash. Archives are **interchangeable across C/Go/Rust**; any byte-changing format edit bumps the version constant.

## 3. Per-language structure

### 3.1 C (`c/<project>/`) — reference, warning-free C23

```text
<project>/
├── Makefile                  # ONLY build description (`make` alone must work)
├── README.md                 # TOC ONLY → docs/
├── PROMPT.md                 # reusable template, instantiated per project
├── .gitignore                # /build/, scratch outputs
├── include/                  # PUBLIC core contracts (http.h/rest.h; huffzip.h single header)
├── src/
│   ├── main.c                # wiring ONLY: signals, init, registration, dispatch
│   ├── core/                 # http11: http.c rest.c json.c · generic framework
│   └── business/             # http11: db.c todo_handlers.c interceptors.c (domain)
│   (huffzip: flat src/*.c — bitstream compress header huffman sha256 util)
├── public/                   # http11: static frontend (index.html app.js styles.css)
├── tests/                    # test_<module>.c (one binary each) + test_<project>.sh + stress_san.sh
├── docs/                     # 00-architecture.md + numbered topics (see §6)
└── build/                    # gitignored; per-variant trees build/san|vg|perf/
```

- **Standards:** `-std=c23 -O2 -Wall -Wextra -Wpedantic`, zero warnings (a new warning is a regression). Doxygen `@brief/@param/@return` on **every** function (`.c` + public headers), explaining *why*. `snake_case` functions, `_t` types (http11) / PascalCase (huffzip), `UPPER_SNAKE` constants, 4-space indent. One `Error: …` line to stderr, `false`/`EXIT_FAILURE`, cleanup on every path (`goto cleanup`, `remove()` partial outputs), never `abort()` on input errors. Streaming fixed-chunk I/O; overflow-guarded accumulation; explicit LE serialization (shift/mask, never struct aliasing).
- **http11_server specifics:** `socket/bind/listen/accept` + one joinable tracked pthread per connection; `LIB_OBJS` = everything except `main.o` for tests. Deps: `libsqlite3` + pthread (Makefile variables, **no** auto-detection here — overridable `?=` flags; see docs/09).
- **huffzip specifics:** OpenSSL `libcrypto` (EVP) with Makefile auto-detection (`pkg-config` → Homebrew/distro prefixes → bare `-lcrypto`); `main.c` also has an interactive menu mode.

### 3.2 Go (`golang/<project>/`) — idiomatic layout, C-mirrored modules

```text
golang/<project>/
├── Makefile                  # wraps go build/test/vet (CGO_ENABLED=0 where applicable)
├── README.md                 # TOC ONLY → docs/
├── go.mod (+ go.sum)         # http11: x/sys + modernc.org/sqlite · huffzip: ZERO deps (no go.sum)
├── cmd/<bin>/main.go         # wiring ONLY: flags/env, DB open, registration, signals, run/stop
├── internal/<pkg>/           # one package per C module (see mapping table §4)
│   └── *_test.go             # white-box + raw-wire tests beside the code
├── public/                   # http11 only (copied frontend)
├── tests/test_<project>.sh   # shell E2E vs real binary (curl)
└── docs/                     # 00-architecture.md + numbered topics (http11 adds 10-syscalls doc)
```

- **http11_server:** `internal/core` (types/socket/parse/response/ static/server/router — the raw-syscall framework), `internal/ server` (interceptor links only), `internal/todos` (handlers), `internal/store` (SQLite, untouched API, single connection). **Hard ban (grep-enforced, incl. tests):** no `net/http`, `NewServeMux`, `httptest`, `net.Listen/Dial`, or `net` sockets — TCP/HTTP via `golang.org/x/sys/unix` only (`internal/core/ socket.go` is the sole kernel boundary). `unix.Read`≡`recv(…,0)` / `unix.Write`≡`send(…,0)`. Registration happens **in `main.go`**.
- **huffzip:** pure stdlib (`crypto/sha256`, `crypto/subtle`, `container/heap`, `encoding/binary`) — the sandbox delta vs C's hand-rolled/OpenSSL crypto. `ops.Stdout` is the test-capture seam replacing C `printf`.

### 3.3 Rust (`rust/<project>/`) — library/binary split

```text
rust/<project>/
├── Cargo.toml (+ Cargo.lock) # http11: rusqlite(bundled) serde serde_json libc · huffzip: sha2 only
├── Makefile                  # thin Cargo wrappers (build/test/clippy -D warnings/fmt)
├── README.md                 # TOC ONLY → docs/
├── src/
│   ├── lib.rs                # EVERYTHING except wiring (C LIB_OBJS parity)
│   ├── main.rs               # wiring ONLY: config/signals/DB/registration/run
│   ├── core/                 # http11: socket http rest server plain (+ mod.rs)
│   ├── business/             # http11: db todo_handlers interceptors (+ mod.rs)
│   └── (huffzip: flat modules — bitstream compress error header huffman sha256 util)
├── public/                   # http11 only
├── tests/                    # http11: raw_wire.rs + shell smoke · huffzip: integration/cli/oracle.rs
└── docs/                     # 00-architecture.md + numbered topics
```

- **http11_server:** deps exactly `rusqlite{features=["bundled"]}`, `serde{derive}`, `serde_json`, `libc`; `[profile.release] lto="thin"`. **Hard ban (grep-enforced):** no axum/tokio/hyper/ tower, no `std::net` (`TcpListener`/`TcpStream`) — networking via `libc` in `core/socket.rs` only, `std::thread` per connection, `OwnedFd` RAII. `unsafe` confined to syscall sites, every block WHY-commented. Registration in `main.rs` `main()`.
- **huffzip:** single dep `sha2 = "0.10"` (mirrors C's OpenSSL role), `lto=true`, **zero `unsafe`** in the whole crate, one hand-rolled `HuffError` enum + `Result` (no thiserror), explicit LE via `to_le_bytes` (no transmute). Note: `docs/00-architecture.md` stale-claims "in-crate SHA-256 / zero deps" — `Cargo.toml` + `src/sha256.rs` are authoritative until docs are fixed.

## 4. Cross-language correspondence (the port contract)

| Concern | C (reference) | Go | Rust |
|---|---|---|---|
| Wire/syscall layer | `src/core/http.c` socket calls | `internal/core/socket.go` (`x/sys/unix`) | `src/core/socket.rs` (`libc`, `OwnedFd`) |
| Parse/framing | `http_parse_request`, `http_send_*` | `internal/core/parse.go`, `response.go` | `src/core/http.rs` |
| Router/interceptors | `src/core/rest.c` + `business/interceptors.c` | `internal/core/router.go` + `internal/server/interceptors.go` (links only) | `src/core/rest.rs` + `src/business/interceptors.rs` |
| Handlers | `src/business/todo_handlers.c` | `internal/todos/handlers.go` | `src/business/todo_handlers.rs` |
| Store | `src/business/db.c` (libsqlite3) | `internal/store` (modernc pure-Go) | `src/business/db.rs` (rusqlite bundled) |
| Entry/wiring | `src/main.c` | `cmd/server/main.go` | `src/main.rs` |
| huffzip pipeline | `src/compress.c` | `internal/ops` | `src/compress.rs` |
| huffzip tree/header/bits/digest/util | `huffman/header/bitstream/sha256/util.c` | `internal/{huffman,header,bitstream,digest,util}` | `src/{huffman,header,bitstream,sha256,util}.rs` (+ `error.rs`) |

Rules that make ports stay ports: same routes/status codes/error strings (http11), same `.huf` bytes (huffzip), same registration order, same limits, deliberate deviations documented in code + `docs/09-known-issues.md` (Go: over-long-line drain, macOS self-connect accept wakeup, LIKE escaping; Rust: `Response.sent` flag, static keep-alive continuation). When in doubt, mirror C.

## 5. Build & test commands (per project, from its root)

| | C | Go | Rust |
|---|---|---|---|
| Build | `make` → `build/<bin>` | `make` → `build/<bin>` (`CGO_ENABLED=0`) | `make` → `target/release/<bin>` |
| Unit | `make test-unit` (one binary/module) | `go test ./...` | `cargo test` (lib+bin unit) |
| Quick | `make test` (smoke/round-trip; http11 = binary-exists check) | `make test` / `go test ./...` | `cargo test` |
| Integration | `make test-full` (shell suite vs real binary) | `make test-full` (`tests/test_*.sh`, `$PORT`/`$HUFFZIP` overrides) | `make test-full` (http11 shell smoke; huffzip `tests/{integration,cli,oracle}.rs`) |
| Diagnostics | `make san vg perf-bin` + `make stress-san` (ASan/UBSan vs Valgrind vs perf — **never mixed**) | `go test -race ./...`, `go vet ./...`, `gofmt -l .` empty; benchmarks/`pprof` per §7 docs | `cargo clippy -- -D warnings`, `cargo fmt --check` |
| Clean | `make clean` | `make clean` | `make clean` (`cargo clean`) |

All green before declaring done; fix failures, don't suppress warnings. Known-answer vectors machine-verified (`shasum`/ `hashlib`), never hand-copied hex. Negative paths (corrupt/ tampered/oversized/traversal) are first-class tests (C 1/42/43 exit discipline; Go/Rust equivalents in each §6 doc).

## 6. Docs standard (every project, every language)

- **`README.md` = TOC only** (title + `## Contents` linking into `docs/`). Substance lives in `docs/`, one numbered topic per file in reading order — `00-architecture.md` first, then `01-…`, `02-…`, … with `features`/`known-issues` last (huffzip's `01-theory` … `10-known-issues`; http11 Go adds `10-syscalls-and-design-decisions.md`), each starting with one H1 + `[← Back to README](../README.md)`.
- **`docs/00-architecture.md`** in every project: comprehensive brief — module map, data/control flow, concurrency/shutdown (servers) or format invariants (huffzip), error taxonomy, design decisions. Linked first in each README TOC.
- Diagrams are Mermaid ` ```mermaid ` blocks (format layout, flows, module/call maps, test ladder). Verify links resolve after edits.
- **No fixed column width, anywhere.** Write Markdown as simple flowing paragraphs — one unwrapped line per paragraph and per list item, the way humans write Markdown. Never hard-wrap prose to ~72 (or any) column width; tables, code fences, and headings stay verbatim. This applies to every `**/docs/**.md`, every project `README.md`, and this file. Fix legacy wrapped files with `scripts/reflow_md.py` (Markdown-aware: joins paragraphs/list continuations, preserves fences/tables/Mermaid/headings; `--check` reports drift).
- `PROMPT.md` (C projects) is the reusable bootstrap template; `AGENT.md`'s former C standing rules now live in §9 below.

## 7. Standing rules (all languages)

1. **Mirror the C reference.** `core` = generic/reusable framework, `business`/`internal/<domain>` = domain policy, entry point = wiring + registration ONLY. API routes/interceptors are registered **inside `main.c`/`main.go`/`main.rs`**, never in helper constructors.
2. **Split by responsibility, never a monolith.** One module/package per concern; tests link everything except the entry point (`LIB_OBJS` parity), so modules stay testable in isolation.
3. **No third-party packages for the core mechanism; use the language's official package for support needs, otherwise build from scratch.** Judge every dependency by one question: *is this the thing the project exists to teach/build?* - **If yes → build it from scratch** (direct OS/syscall calls mirroring the reference) — e.g. an HTTP-server project hand-rolls its TCP listener, parser, and router: no stdlib/framework/third-party HTTP, listeners, muxes, or async runtimes (grep-enforced per project); a SQLite project must implement its own storage engine and may **not** use the official SQLite package/library. - **If no → prefer the official package** (stdlib / official driver — e.g. Go `database/sql` + the official SQLite driver, Rust std/official crates, the C system libraries the reference already uses) over any third-party package. E.g. an HTTP server may use the official SQLite package; a Redis project whose purpose is the Redis engine/protocol may use the official Go `net`/`net/http` (Rust `std::net`, C sockets) for connections instead of rebuilding HTTP. - **If no official option exists** and a third-party package would implement the core mechanism → write the needed slice from scratch rather than importing it.

DB/JSON/crypto helpers follow this same test (allowed when they are not the learning target; SHA-256 varies by port accordingly).
4. **Document everything.** Doc comment on every function/struct/ header (why, ownership, C parity, platform quirks); docs cover signatures+internals, contributor onboarding, test commands, build/release per platform (Windows/macOS/Linux incl. Ubuntu/Alpine), theory before pseudocode, and a syscall/library inventory (Go http11: `docs/10-…`).
5. **Tests are part of done.** Unit + integration (+ raw-wire/ oracle/CLI where the project has them), all green, counts reported honestly. Stress/corruption coverage for parsers and formats.
6. **Determinism is a feature** (huffzip; http11 wire parity): byte-compare old vs new output before merging internal changes; format/algorithm changes bump version constants loudly.
7. **Errors are values with cleaned paths.** One clear error surface, partial outputs removed, resources freed/closed on every path (C `goto cleanup`, Go defers/atomics, Rust RAII/`?`). No panics/ `abort()` on user input.
8. **Follow the language idiomatically.** Go: `go test`-beside-code, sentinels + `%w`, goroutine-per-connection. Rust: `lib.rs`/`main.rs` split, error enums, `unsafe` only at FFI boundaries with WHY comments. C: warning-free C23, signals set flags only.
9. **Markdown flows; never hard-wrap.** No rigid column width in any prose row — paragraphs and list items are single unwrapped lines (see §6). Tables, code fences, and headings stay verbatim.
10. **Latest stable language version, always.** New projects use the newest stable standard/toolchain (C23 ISO/IEC 9899:2024, current Go release, current Rust with the newest stable edition), and existing projects are kept updated to it — change version pins everywhere (Makefiles, `go.mod`, `Cargo.toml`, docs, this file) rather than letting projects drift onto old standards.

## 8. (reserved — see §6 for the docs standard)

## 9. C standing rules (full detail, moved from the former `AGENT.md`)

> Applies to every project under `c/` (and by analogy `c++/`, `golang/`, `rust/` where the language allows). The reference implementation is `c/huffzip` — when in doubt, mirror it. The full reusable prompt is `c/huffzip/PROMPT.md`; the canonical test guide lives in `c/huffzip/docs/06-test-cases-and-verification.md` (+ `07-…diagnostics.md`) (each project keeps its own docs/06 copy, updated with its counts).

### 9.1 Structure (always)

```
<project>/
├── Makefile            # build + test + diagnostics; auto-detects deps
├── README.md           # TOC ONLY: title + linked list of docs/*.md
├── docs/               # ALL documentation lives here (see §9.6)
│   ├── 01-<topic>.md   # one numbered topic file per subject
│   └── ...             # numbered in reading order; back-link to ../README.md
├── docs/06-<tests>.md  # test guide for THIS project (ladder, counts, conventions)
├── PROMPT.md           # (optional) the prompt used to bootstrap the project
├── .gitignore          # /build/ + scratch outputs
├── include/<project>.h # shared types, constants, public prototypes
├── src/*.c             # one module per concern; main.c = CLI/menu ONLY
├── tests/test_*.c      # one unit-test binary per module
├── tests/test_<project>.sh   # end-to-end suite driving the real binary
├── tests/stress_san.sh       # ASan/UBSan stress+corruption harness
└── build/              # objects + binaries (gitignored)
```

- **Split by responsibility, never a monolith.** Each `src/*.c` owns one concern; `main.c` only parses args/menu and dispatches.
- Public API lives in `include/<project>.h`; file-local helpers are `static`. Library objects = everything except `main.c` (unit tests link against these, so modules must be testable without `main`).

### 9.2 Code standards

- **C23, warning-free:** `gcc/clang -std=c23 -O2 -Wall -Wextra -Wpedantic`. A new warning is a regression — fix it, don't suppress it.
- **Document EVERY function** with Doxygen-style `@brief/@param/@return`, in the `.c` file and (public ones) the header too. Explain *why*; never restate the *what*.
- Naming: `snake_case` functions/vars, `PascalCase` types, `UPPER_SNAKE` constants, 4-space indent. Match surrounding style.
- **Errors:** one clear `Error: ...` line to stderr, return `false`/`EXIT_FAILURE`, clean up on *every* path (`fclose`/`free`, `remove()` partial outputs). Never `abort()` on user/input errors. Prefer `goto cleanup` in multi-resource functions.
- **Streaming I/O:** process files in fixed chunks (e.g. 64 KiB); never load a whole file unless the design truly requires it. Guard every size accumulation against overflow (`> UINT64_MAX - n`).
- **Portability:** explicit little-endian serialization for any on-disk format (shift/mask, never struct aliasing); fixed-width types (`uint64_t`, `PRIu64`); handle empty/singleton edge cases explicitly (no zero-length codes, no divide-by-zero, no NULL-root derefs).
- **Determinism is a feature:** if output bytes must match across platforms/compilers, define total-order tie-breaking (e.g. unique monotonic ids) and byte-compare old vs new output (`cmp` silent) before merging internal changes. Any byte-changing edit to a file format bumps its version constant — loudly, in the PR/README.

### 9.3 Build system (Makefile)

- Targets: `all` (default), `clean`, `test`, `test-unit`, `test-full`, `san`, `vg`, `perf-bin`, `stress-san`.
- Objects/binaries go to `build/` (gitignored); per-variant object dirs (`build/san/`, `build/vg/`, `build/perf/`) so flags never cross-contaminate.
- **Auto-detect external deps:** `pkg-config` first, then distro/Homebrew prefixes (`$(brew --prefix <lib>)`, `/opt/homebrew/opt/...`, `/usr/local/opt/...`), then bare `-l<lib>`. `make` alone must work on Linux (glibc **and** Alpine/musl), macOS, and Windows/MSYS2-MinGW64.
- macOS trap: Apple `gcc` is clang, doesn't search Homebrew, SDK has no OpenSSL headers → `.../crypto.h file not found`, then `ld: library 'crypto' not found`. The Makefile detection (above) is the fix; document it under README Known Issues.

### 9.4 Testing (the ladder — all green before "done")

Full details: `docs/06-test-cases-and-verification.md` (+ `07-…diagnostics.md`) in each project. Non-negotiables:

1. **Unit** (`make test-unit`): one binary per module, `check()`-counted, non-zero exit on failure. Known-answer vectors must be machine-verified (`shasum`, `hashlib`) — never hand-copied hex. Prefer cross-checks (two paths agree) over constants. Cover every rejection path, not just happy paths.
2. **Quick** (`make test`): one end-to-end round-trip.
3. **Integration** (`make test-full`): real binary on real files — empty · minimal · repetitive · large (multi-MB) · binary · random · corrupt (mid-payload flip!) · tampered-output. Ends `ALL TESTS PASSED!`. Scratch under `build/`; names must not collide with test binaries (use `_data` suffixes).
4. **Diagnostics** (`make stress-san` + Valgrind/perf as needed): three binaries, never mixed — `<proj>_san` (`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all`, ~2×, memory/UB/leaks/fuzz), `<proj>_vg` (`-O1 -g`, **no sanitizers**, Valgrind/`leaks` audit, ~20–50×), `<proj>_perf` (`-O2 -g`, perf/FlameGraphs, ~1×). **Never run Valgrind/perf on the sanitizer binary.** Harnesses use distinct exit codes: `1`=clean rejection (pass), `42`=ASan/LSan, `43`=UBSan, signal=crash (fail). LeakSanitizer is Linux-only — gate `detect_leaks` by OS; on macOS use `leaks --atExit` on the vg binary and Instruments/`sample` for perf.

### 9.5 Verification before declaring done

Run, in order, and report counts/results honestly:

```sh
make clean && make            # zero warnings
make test-unit                # all suites "0 failed"
make test                     # round-trip OK
make test-full                # ALL TESTS PASSED!
make stress-san               # ALL ASAN/UBSAN STRESS TESTS PASSED!
make san vg perf-bin          # diagnostic binaries build clean
```

If any step fails, fix it — do not declare done with failing tests. If sanitizers/tooling are unavailable on the host (e.g. no `valgrind`), say so explicitly and run what you can (ASan harness at minimum).

### 9.6 Documentation standard (every project)

**`README.md` contains ONLY a title + `## Contents` list linking to the numbered files in `docs/`** (see §9.1). No prose, tables, or code blocks in the root README. All documentation lives in `<project>/docs/NN-<topic>.md`, one topic per file, numbered in reading order. Each docs file starts with a single `#` H1 and a `[← Back to README](../README.md)` link, and preserves its content verbatim when moved (headings promote one level under the H1; fix relative links/anchors for the new location; verify every link resolves).

Topic order (adapt names/numbers to the domain, keep this sequence by analogy): format/protocol spec + layout diagram → algorithm walkthrough
+ flowchart(s) + worked micro-example → Function Reference (signature + internal behavior for **every** function, grouped by file; data structures; conventions) → Compilation & Execution (make targets; Ubuntu/Debian, Fedora, Alpine/musl, macOS/Homebrew, Windows/MSYS2 incl. DLL-vs-static; flag recipes; release packaging + checksums + versioning rule) → Example Commands/API → Test Cases (how to run each level, expected output, failure reading) → Memory/Performance Diagnostics (§9.4 above) → Contributing (setup, ordered reading path, safe-change rules, module map, good first tasks) → Known Issues (platform quirks + fixes). Diagnostics gets its **own** docs file (it is long), not a subsection of Tests. Diagrams are Mermaid ` ```mermaid ` blocks (GitHub/GitLab render natively) — at minimum: format layout, main flow(s), module/call map, test ladder. Verify anchors resolve and diagrams parse (e.g. render with `@mermaid-js/mermaid-cli` via Chrome).

### 9.7 Preferences

- Code split across files by function/responsibility, with comments explaining what each file and function does.
- Standard directory structure (§9.1); unit **and** integration tests.
- README covers: function signatures + internals, contributor onboarding, how to run unit/integration tests, and build/release on Windows, macOS, Linux (Ubuntu/Alpine/etc.), with diagrams alongside text.
