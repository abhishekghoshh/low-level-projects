# Reusable C Project Prompt — instantiated for http11_server

> How to use: copy this into a new C project (or paste as your first
> prompt to an AI coding agent). Replace every `<PLACEHOLDER>`; keep the
> structure/build/test/diagnostics/README standards. The worked example
> is http11_server itself (template source: `../huffzip/PROMPT.md`).

---

## 1. The prompt (copy-paste)

```text
Build <PROJECT_NAME>: a <C23/Rust/Go/...> <one-line description> in pure
<language> (standard: <C23>). It must <core behavior>, be deterministic
where bytes matter, and stream (never buffer whole payloads unless the
design truly needs it).

DELIVERABLES — do all of these, in this order:
1. Code split by responsibility into separate files (no monolith).
   Standard layout (mirrors ../huffzip):
     <project>/
     ├── Makefile            # build, tests, diagnostics; auto-detect deps
     ├── README.md           # full docs (see §7 below)
     ├── docs/06-test-cases-and-verification.md  # test guide for THIS project
     ├── PROMPT.md           # this file, filled in
     ├── .gitignore          # /build/, scratch outputs, runtime DBs
     ├── include/<public>.h  # public headers (wire/framework APIs)
     ├── src/main.c          # entry/wiring ONLY (no logic)
     ├── src/core/           # core modules, one concern per file
     │   └── <module>.{c,h}  #   public-in-core headers live beside sources
     ├── public/             # static assets (web projects; omit otherwise)
     ├── tests/test_*.c      # one unit-test binary per core module
     ├── tests/test_<project>.sh  # end-to-end suite vs the real binary
     └── tests/stress_san.sh      # ASan/UBSan stress+corruption harness
   Worked example (http11_server): src/core/{http,rest,json,db} +
   include/{http,rest}.h; public/{index.html,app.js,styles.css};
   build/server (+ server_san/vg/perf variants).

2. Every function documented with Doxygen-style @brief/@param/@return
   comments (in the header for public APIs, in the .c for statics).
   Inline comments explain WHY, never restate WHAT.

3. Strict, warning-free build:
   gcc/clang -std=c23 -O2 -Wall -Wextra -Wpedantic (-D_POSIX_C_SOURCE…)
   where the platform needs feature-test macros. Zero warnings is the
   bar; a new warning is a regression.

4. Portable formats/protocols (if the project has one): explicit
   little-endian serialization for stored bytes (never alias structs);
   strict validation on read (range/overflow/sortedness/exact-EOF);
   documented limits as compile-time constants. Bump the version for
   ANY byte-changing edit.

5. Tests at three levels, all green before declaring done:
   - Unit: one binary per core module (tests/test_<module>.c), linked
     against library objects (everything except main.c), counting checks,
     exiting non-zero on failure. Known-answer vectors, edge cases
     (empty/minimal/boundary), every rejection path.
   - Quick `make test` smoke.
   - Integration (tests/test_<project>.sh): drive the REAL binary —
     happy paths, large inputs, arbitrary/binary data, corruption and
     tampered-output rejection — ending "ALL TESTS PASSED!".
   Plus tests/stress_san.sh with distinct exit codes so clean
   rejections (1) never look like sanitizer aborts (42=ASan, 43=UBSan).

6. Three diagnostic binaries (separate object dirs, never mixed):
   - <proj>_san : -O1 -g -fno-omit-frame-pointer
     -fsanitize=address,undefined -fno-sanitize-recover=all (~2×)
   - <proj>_vg  : -O1 -g -fno-omit-frame-pointer, NO sanitizers
     (Valgrind memcheck + FD audit; `leaks` on macOS; ~20–50×)
   - <proj>_perf: -O2 -g -fno-omit-frame-pointer (perf/sample; ~1×)
   NEVER run Valgrind/perf on the sanitizer binary.

7. README.md with ALL of: Contents TOC; Theory (format/protocol spec +
   layout diagram, algorithm walkthrough + flowcharts, worked
   micro-example); Function Reference (signature + internals for EVERY
   function, grouped by file; data structures; conventions);
   Compilation & Execution (prereqs, Makefile targets, per-platform
   build+release: Linux Ubuntu/Debian & Fedora, Alpine/musl,
   macOS/Homebrew, Windows/MSYS2 incl. DLL-vs-static; flag recipes);
   Example Commands/API; Test Cases (how to run each level, expected
   output, failure reading, diagnostics); Contributing (setup, ordered
   reading path, safe-change rules, module map, good first tasks);
   Known Issues. Diagrams: Mermaid blocks (format layout, main flows,
   module map, test ladder) — must render.

8. `make` alone must work on Linux (glibc + musl), macOS, and
   Windows/MSYS2. Auto-detect deps (pkg-config → prefixes → bare -l).

CONSTRAINTS:
- Mirror existing style/naming; when in doubt follow the worked example.
- No new dependencies without justification; prefer stdlib + system libs
  (e.g. libsqlite3, pthreads, POSIX sockets).
- Errors: ONE clear "Error: ..." line to stderr, false/EXIT_FAILURE,
  free/close everything, remove partial outputs. Never abort on input.
- Verify before done: make, make test-unit, make test, make test-full,
  make stress-san — all green, zero warnings. Report counts honestly
  (scaffold targets that only check existence must say so).
- Unintended output-byte/API changes = STOP and explain (format break).

START: confirm layout+deps in 5 bullets → scaffold Makefile/.gitignore/
modules → implement leaf modules first, building after each → unit
tests as you go → integration + stress harness, full ladder → README
with diagrams → report files, counts, per-platform commands, issues.
```

## 2. The http11_server instantiation

| Aspect | http11_server value |
| ------ | ------------------- |
| Project | From-scratch HTTP/1.1 REST todo server, C23 + POSIX sockets/pthreads + SQLite3 |
| Modules | `core/http` (wire: parse both framings, send CL/chunked, static, threaded server) · `core/rest` (routing, interceptors, `Accept` negotiation) · `core/json` (recursive-descent AST) · `business/db` (SQLite CRUD) · `business/todo_handlers` + `business/interceptors` · `main` (wiring only) |
| Protocol | HTTP/1.1 keep-alive; request bodies via `Content-Length` or `Transfer-Encoding: chunked`; responses via `Content-Length` or chunked (`http_send_chunk` streaming); limits: headers 64, query 32, body 4 MiB, routes 128 |
| API | `/api/todos` CRUD (JSON; `Accept: text/plain` negotiated, else `406`), static from `public/` |
| Tests | Implemented: 123 unit checks (`test_http` 27 · `test_rest` 21 · `test_json` 26 · `test_db` 32 · `test_integration` 17) + shell suite + `stress_san.sh`; all green incl. ASan (which caught a 1-byte 406-body over-read) |
| Diagnostics | `make san/vg/perf-bin/stress-san`; exits 1/42/43 |

## 3. Adaptation checklist

- [ ] Replace placeholders (name, description, standard, core behavior)
- [ ] Rename modules/verbs (`src/core/` one-concern files + `main.c` wiring only)
- [ ] Define wire/storage format + versioning rule (or "no format")
- [ ] Dependencies + Makefile auto-detection (pkg-config → prefix → `-l`)
- [ ] Integration edge cases (empty/minimal/large/binary/random/corrupt analogues)
- [ ] Diagnostic binaries + 1/42/43 discipline; OS-gated leak detection
- [ ] README sections in order; ≥3 Mermaid diagrams (layout, flow, module map, ladder)
- [ ] Run the ladder; record real counts in docs/06 + `TESTE.md` counts line

## 4. Gotchas (bake into every new project)

1. **macOS dep search paths:** Apple clang doesn't search Homebrew; SDKs
   may lack headers (sqlite3/OpenSSL) → "file not found" / "library not
   found". Fix via Makefile detection or `$(brew --prefix …)` flags;
   document under Known Issues.
2. **LeakSanitizer is Linux-only:** `detect_leaks=1` aborts ASan on
   macOS. Gate by OS; use `leaks --atExit` on the clean binary there.
3. **Never mix diagnostics:** separate object dirs per variant;
   Valgrind/perf on an ASan binary = meaningless output.
4. **Exit-code collisions:** give sanitizers 42/43 or clean rejections
   look like crashes.
5. **Determinism oracles:** byte-compare old vs new output (`cmp`
   silent); drift = format break → bump version, loudly.
6. **Scratch-dir collisions:** never name a scratch dir like a test
   binary (`build/test_db_data/`, not `build/test_db/`).
7. **Machine-verify vectors** (`hashlib`/`shasum`) before embedding;
   prefer cross-checks (two paths agree) over copied constants.
8. **Corrupt mid-payload** for negative tests — tail flips hit padding
   and silently heal.
9. **Keep-alive test clients must read by framing** (`Content-Length`
   or chunk terminator), not by close — `nc`/half-close reads hang or
   return empty on correct servers.
10. **Scaffold honesty:** a `test` target that only checks the binary
    exists must say so (see `Makefile` here) — never claim coverage
    you don't have.
