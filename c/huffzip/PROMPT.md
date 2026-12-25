# Reusable C Project Prompt — distilled from huffzip

> How to use: copy this whole file into a new C project (or paste it as your
> first prompt to an AI coding agent). Replace every `<PLACEHOLDER>` with
> your project's specifics; keep everything else — the structure, build,
> testing, diagnostics, and README standards are the reusable template.
> The worked example below is huffzip itself, so you can see each rule
> applied before you adapt it.

---

## 1. The prompt (copy-paste)

```text
Build <PROJECT_NAME>: a <C23/Rust/Go/...> <one-line description> in pure
<language> (standard: <C23>). It must <core behavior>, be deterministic
across platforms/compilers, and stream (never load whole files into
memory unless the design truly needs it).

DELIVERABLES — do all of these, in this order:
1. Code split by responsibility into separate files (no monolith).
   Standard layout:
     <project>/
     ├── Makefile            # build, tests, diagnostics; auto-detect deps
     ├── README.md           # full docs (see §7 below)
     ├── .gitignore          # /build/, scratch outputs
     ├── include/<project>.h # shared types, constants, public prototypes
     ├── src/*.c             # one module per concern + main.c (CLI only)
     ├── tests/test_*.c      # one unit-test binary per module
     ├── tests/test_<project>.sh  # end-to-end verification suite
     └── tests/stress_san.sh      # sanitizer stress+corruption harness
   Worked example (huffzip): src/{main,compress,header,bitstream,
   huffman,sha256,util}.c + include/huffzip.h; tests/test_{util,huffman,
   bitstream,header,integration}.c + test_huffzip.sh + stress_san.sh.

2. Every function documented with Doxygen-style @brief/@param/@return
   comments, in BOTH the .c file and (for public functions) the header.
   File-local helpers are `static` and still documented. Inline comments
   explain WHY, never restate WHAT.

3. Strict, warning-free build: gcc/clang -std=c23 -O2 -Wall -Wextra
   -Wpedantic. Zero warnings is the bar; any new warning is a regression.

4. Deterministic, portable output format (if the project has a file
   format): explicit little-endian serialization (never alias structs),
   a versioned magic header, strict validation on read (range checks,
   overflow-safe sums, sorted/no-duplicate entries, exact-EOF checks),
   and tie-breaking rules that make encoder==decoder on every platform.
   Bump the format version for ANY byte-changing edit.

5. Tests at three levels, all green before you declare done:
   - Unit tests: one binary per module (tests/test_<module>.c), linked
     against the library objects (everything except main.c), counting
     checks and exiting non-zero on any failure. Cover known-answer
     vectors, edge cases (empty, single-element, boundary sizes), and
     every rejection path.
   - Quick round-trip via `make test`.
   - Integration suite (tests/test_<project>.sh): drive the REAL binary
     on real files — empty, minimal, repetitive, large (multi-MB),
     arbitrary binary, random/incompressible, plus corruption and
     tampered-output rejection. Must end with "ALL TESTS PASSED!".
   Plus the sanitizer harness (tests/stress_san.sh) with distinct exit
   codes so clean rejections (1) are never confused with sanitizer
   aborts (42=ASan/LSan, 43=UBSan).

6. Three diagnostic binaries (separate object dirs, never mixed):
   - <project>_san : -O1 -g -fno-omit-frame-pointer
     -fsanitize=address,undefined -fno-sanitize-recover=all
     (memory safety, UB, leaks, fuzzing; ~2x)
   - <project>_vg  : -O1 -g -fno-omit-frame-pointer, NO sanitizers
     (Valgrind memcheck + FD audit, or `leaks` on macOS; ~20-50x)
   - <project>_perf: -O2 -g -fno-omit-frame-pointer
     (perf counters/FlameGraphs on Linux; sample/Instruments on macOS; ~1x)
   NEVER run Valgrind/perf on the sanitizer binary.

7. README.md with ALL of:
   - Contents (anchor-linked TOC)
   - Theory: format spec table + byte-layout diagram; algorithm
     walkthrough with flowchart(s); a worked micro-example for the core
     algorithm (concrete input -> concrete output)
   - Function Reference: signature + "what it does internally" for EVERY
     function, grouped by file; data-structure table; conventions
     (error handling, memory ownership, determinism)
   - Compilation & Execution: prerequisites; Makefile targets; per-
     platform build+release (Linux Ubuntu/Debian & Fedora, Alpine/musl,
     macOS/Homebrew, Windows/MSYS2-MinGW64 incl. DLL-vs-static notes);
     build-flag recipes (debug, ASan/UBSan, static, stripped release)
   - Example Commands (CLI + interactive/menu modes if any)
   - Test Cases: how to run unit/integration/diagnostics, expected
     output, what each suite covers, how to read failures
   - Contributing: setup checklist, ordered reading path, safe-change
     rules (warning-free, doc comments, determinism oracle: byte-compare
     old vs new output), module ownership map, good first tasks
   - Known Issues (platform quirks + fixes; e.g. macOS Apple clang not
     searching Homebrew -> use the Makefile / pkg-config / brew --prefix)
   Diagrams: Mermaid ```mermaid blocks (render on GitHub/GitLab) —
   format layout, main flows, module/call map, test ladder.

8. Cross-platform build via the Makefile alone must work on Linux
   (glibc + musl), macOS, and Windows/MSYS2. Auto-detect external deps
   (pkg-config first, then distro/Homebrew prefixes, then bare -l<lib>).

CONSTRAINTS:
- Follow the existing code style/naming in the repo; when in doubt,
  mirror the worked example.
- No new dependencies without justification; prefer the standard
  library + well-established system libs (e.g. OpenSSL EVP for crypto).
- Errors: print ONE clear "Error: ..." line to stderr, return false /
  EXIT_FAILURE, clean up everything (fclose/free/remove partial
  output). Never abort on user/input errors.
- Verify before declaring done: make, make test-unit, make test,
  make test-full, make stress-san — all green, zero warnings.
- If you change output bytes unintentionally, STOP and explain; that is
  a format break requiring a version bump.

START:
1. Confirm the layout + dependency plan in 5 bullets.
2. Scaffold Makefile + .gitignore + empty modules.
3. Implement module by module (leaf modules first), building after each.
4. Add unit tests per module as you go.
5. Add integration suite + stress harness; run the full ladder.
6. Write the README (Theory -> Function Reference -> Build/Release ->
   Tests -> Contributing -> Known Issues) with diagrams.
7. Report: files created, test counts, build commands per platform,
   and any Known Issues found.
```

## 2. The huffzip instantiation (what "done" looked like)

Use this as the reference answer for the placeholder-filled prompt:

| Aspect | huffzip value |
| ------ | ------------- |
| Project | `huffzip` — lossless Huffman compressor/decompressor with SHA-256 verification, C23, OpenSSL EVP |
| Modules | `main` (CLI/menu) · `compress` (3 verbs) · `header` (`.huf` I/O) · `bitstream` (MSB-first I/O) · `huffman` (heap/tree/codes) · `sha256` (EVP) · `util` (LE) — 28 functions, every one Doxygen-documented |
| Format | `HUF1` v1: 48 B fixed header (magic, version, padding, LE u16 count, LE u64 size, 32 B SHA-256) + 9 B×N ascending freq table + MSB-first payload; strict validation; deterministic `(freq,id)` tree |
| Tests | 118 unit checks (24 util · 16 huffman · 16 bitstream · 25 header · 37 integration) + 8-case shell suite + ASan stress harness (13 malformed headers, 300 fuzz flips) |
| Diagnostics | `make san` / `make vg` / `make perf-bin` / `make stress-san`; exit codes 1=clean, 42=ASan, 43=UBSan |
| README | 1,070 lines: TOC, Theory (3 Mermaid diagrams), Function Reference, per-platform build/release (Ubuntu/Debian, Fedora, Alpine/musl, macOS/Homebrew, Windows/MSYS2), Examples, Tests+Diagnostics, Contributing, Known Issues |

## 3. Adaptation checklist for a new project

- [ ] Replace `<PROJECT_NAME>`, description, language/standard, core behavior
- [ ] Rename modules/verbs to fit the domain (keep one-file-per-concern)
- [ ] Define the output format (or "no file format — in-memory only") + versioning rule
- [ ] Pick dependencies (justify each; prefer stdlib + system libs) and their
      Makefile auto-detection (pkg-config → prefix → bare `-l`)
- [ ] List the edge cases the integration suite must cover (empty/minimal/
      repetitive/large/binary/random/corrupt/tampered analogues)
- [ ] Name the three diagnostic binaries (`san`/`vg`/`perf-bin`) and the
      Makefile targets; keep the 1/42/43 exit-code discipline
- [ ] Write the README sections in order; add ≥3 Mermaid diagrams
      (layout, main flow, module map — plus test ladder)
- [ ] Run the full ladder and record test counts in the README

## 4. Gotchas learned the hard way (bake these into every new project)

1. **macOS OpenSSL:** Apple `gcc` is clang and does NOT search Homebrew;
   the SDK ships no OpenSSL headers → `openssl/crypto.h file not found`,
   then `ld: library 'crypto' not found`. Fix via Makefile auto-detection
   (`pkg-config` → `$(brew --prefix openssl)` → bare `-lcrypto`). Always
   document this under Known Issues.
2. **LeakSanitizer is Linux-only:** `detect_leaks=1` makes ASan abort on
   macOS. Gate it by OS in scripts; use `leaks --atExit` (macOS) /
   Valgrind (Linux) for leak audits, on the *clean* binary.
3. **Never mix diagnostics:** sanitizer objects and Valgrind/perf objects
   must live in separate build dirs; Valgrind on an ASan binary (or perf
   on one) produces meaningless output.
4. **Exit-code collisions:** test harnesses must give sanitizers distinct
   exit codes (42/43) or clean rejections look like crashes.
5. **Determinism oracles:** byte-compare old vs new binary output on a
   corpus (`cmp` silent) before merging any internal change; any drift
   is a format break → bump the version, loudly.
6. **Scratch-dir collisions:** never name a scratch directory the same
   as a test binary (`build/test_integration/` vs `build/test_integration`)
   — use a distinct suffix (`_data`).
7. **Known-answer vectors must be machine-checked** (`shasum`/`python3
   hashlib`) before embedding — a single transposed hex digit fails a
   week later. Prefer cross-checks (two independent code paths must
   agree) over hand-copied constants where possible.
8. **Mid-payload corruption only:** flipping tail bytes can hit padding
   bits and "heal" the file; corrupt mid-payload for negative tests.
