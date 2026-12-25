# Compilation & Execution Instructions

[← Back to README](../README.md)

The Makefile is the primary build (workspace standard); CMake is a secondary path producing the identical library and test binary. There is no server binary — this is a library: the artifacts are `build/libraft.a` and `build/test_raft`.

## 1. Makefile (primary)

```sh
cd c/raft
make            # build/libraft.a + build/test_raft (zero warnings)
make test       # run the full suite (unit checks + deterministic sims)
make test-unit  # same binary (unit+sims are one suite)
make test-full  # same binary (integration = multi-node simulations)
make clean      # rm -rf build/
```

Diagnostic variants (per-variant object dirs; never mix — see docs/08):

```sh
make san        # build/test_raft_san   (ASan+UBSan)
make vg         # build/test_raft_vg    (clean, Valgrind/leaks)
make perf-bin   # build/test_raft_perf  (release + symbols)
make stress-san # ASan/UBSan harness over the sim suite
```

Flags: `-std=c23 -O2 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes -Wnull-dereference` (diagnostics swap `-O2` for their variant sets). Zero warnings is a hard gate — a new warning is a regression, not noise to suppress. Compiler: `cc` by default (`CC=`, `CFLAGS=` overridable; gcc or clang).

## 2. CMake (secondary)

```sh
cmake -B build-cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-cmake
ctest --test-dir build-cmake --output-on-failure
```

`CMakeLists.txt` sets C23 (`CMAKE_C_STANDARD 23`, extensions OFF), builds the static `raft` library from the same three sources, and applies the same strict warning set to GCC/Clang targets. CTest registers five entries sharing one `test_raft` binary: `raft_protocol_tests` (full suite, no fuzz env overrides beyond defaults), `raft_smoke` (16-seed seeded sweep, strict overflow budget — the PR gate, `ctest -L smoke`), `raft_nightly_fuzz` (1024 seeds × 400 steps, advisory overflow, 1800s timeout — `ctest -L nightly`), `raft_replay_seed` (single-seed replay, configure-time override via `-DRAFT_REPLAY_SEED=… -DRAFT_REPLAY_STEPS=…`), and a `raft_fuzz_prepare_artifacts` fixture that creates `raft_fuzz_artifacts/` before any suite writes its JSON summary there. Optional `RAFT_ENABLE_SANITIZERS=ON` scopes ASan/UBSan flags to the test target only; `ASAN_OPTIONS`/`LSAN_OPTIONS`/`UBSAN_OPTIONS` (incl. the `tests/lsan_raft_fuzz.supp` suppression for the deliberate abort path) are wired through the test ENVIRONMENT. Use whichever driver your environment prefers — outputs are equivalent.

## 3. Platform notes

| Platform | Compiler | Notes |
|---|---|---|
| Linux (Ubuntu/Debian, Fedora) | gcc/clang | `make` out of the box; LeakSanitizer active under `make stress-san` |
| Linux (Alpine/musl) | gcc/clang | Same Makefile; ASan available via `build-base` — if sanitizers are unavailable, run `make test` and say so |
| macOS (Apple clang / Homebrew) | clang (via `cc`) | No extra deps (libc only); LeakSanitizer is Linux-only — use `leaks --atExit -- build/test_raft_vg` for leak audits (docs/08) |
| Windows (MSYS2-MinGW64) | gcc | Makefile path works under MSYS2 bash; CMake + a C23-capable compiler likewise. Static library — no DLL packaging concerns |

No external libraries are required anywhere: the engine depends only on the C standard library. A caller embedding the engine links `libraft.a` (Makefile) or the CMake `raft` target and supplies a `raft_env_t`.

## 4. Embedding in a caller build

Compile the three sources (or link the library) with `-Iinclude`, provide the `raft_env_t` hooks (docs/06 gives a worked wiring), create nodes with `raft_node_create()`, and drive `raft_tick()` from your event loop. Threading contract: serialize calls per node (docs/00 section 6). Minimum viable env for an in-memory, single-process cluster is exactly what `tests/test_raft.c`'s simulator implements — copy that pattern.

## 5. Release packaging

The release artifact is the source tree plus a built `libraft.a`/`test_raft` pair. Before tagging: `make clean && make && make test && make test-full && make stress-san` must all pass warning-free (docs/07 ladder); optionally cross-check the CMake path. Versioning: `CMakeLists.txt` carries `VERSION 0.1.0` — bump it (and this doc) for API or behavior changes; wire-level changes to hooks/RPC structs are breaking for callers and warrant a minor/major bump accordingly. Checksums, if publishing tarballs, are over the source tree (`git archive`) — the library itself has no on-disk format to fingerprint.
