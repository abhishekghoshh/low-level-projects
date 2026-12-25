# PROMPT.md — reusable bootstrap template (allocator)

> The prompt used to bootstrap this project, kept as a reusable
> template per workspace convention (mirror `c/huffzip/PROMPT.md`
> usage). Instantiate the bracketed parts per new project.

---

Create a custom memory allocator in C implementing `malloc`/`free`
semantics plus arena allocation, following the standard structure of
the other C projects in this workspace (`c/huffzip`, `c/http11_server`):

## Structure (mirrors the C references)

- `src/main.c` — wiring ONLY (signals/argv/init-dispatch); no logic.
- `src/core/` — generic, reusable engine (this project's core here).
- `src/business/` — domain/demo policy over the core via the public header.
- `include/<project>.h` — public contract; every function Doxygen-documented.
- `tests/` — one unit binary per module (`check()`-counted) + shell
  integration suite + sanitizer stress harness.
- `docs/` — numbered topics `00-architecture` … `10-known-issues`,
  Mermaid diagrams, README = TOC only.
- `Makefile` — auto-detects deps, `make` alone works; `lib` objects =
  everything except `main.o`; targets `test-unit/test/test-full/
  san/vg/perf-bin/stress-san` (+ `tsan` where concurrency matters).
  Diagnostic variants in separate object trees — never mix sanitizers
  into Valgrind/perf builds.

## Requirements

- C23, `-std=c23 -O2 -Wall -Wextra -Wpedantic`, zero warnings.
- Streaming/slab I/O, overflow-guarded arithmetic, explicit alignment.
- Errors are values: one `Error:`/guard line to stderr, cleaned paths,
  partial outputs removed, never `abort()` on input errors.
- Determinism where bytes matter; version bumps loud.
- Negative-path tests first-class (corrupt/tampered/oversized/stray).

## This project (filled in)

Arena (bump) allocator + thread-local free-list heap (`mem_*`) on
`mmap` slabs: splitting/coalescing, front/rear canaries + poison
(debug), cross-thread free quarantine, generation ABA guards,
slab-membership registry, pin-based heap acquisition,
pthread_key destructor teardown. See `docs/00-architecture.md`.
