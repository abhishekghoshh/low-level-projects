# Contributing — How to Get Started

[← Back to README](../README.md)

## 1. Setup

You need a C23-capable compiler (`cc` — gcc or clang) and `make`; CMake only if you prefer that driver. No other dependencies (docs/05 platform table). Clone, `cd c/raft`, `make` — library and test binary land in `build/` (gitignored).

## 2. Ordered reading path

1. **docs/00-architecture.md** — the map: protocol inventory, module ownership, the `raft_env_t` contract, threading model. Read this first, always.
2. **docs/01-theory.md** — why the safety rules exist (log matching, election restriction, section 5.4.2 commit) before you touch `raft_core.c`.
3. **docs/02-data-structures.md** — invariants; violations here are bugs by definition.
4. **docs/03-protocol-walkthrough.md** — the four flows, sequenced.
5. **docs/04-function-reference.md** — look up exact contracts while editing.
6. **`tests/test_raft.c`** — the runnable specification: unit checks, then the sim harness. New protocol behavior lands with a sim scenario, not just a unit test.
7. **docs/10-known-issues.md** — current limitations before "fixing" something that's a documented stance.

## 3. Module map (where changes belong)

| Concern | File(s) | Notes |
|---|---|---|
| Public contract (types, hooks, API) | `include/raft/raft.h` | Mirrored by Doxygen contracts; changing a struct is a breaking change — bump version (docs/05 section 5) |
| Protocol state machine | `src/raft_core.c` | Elections, replication, snapshots, membership driving; persist-before-ack everywhere |
| Log storage/compaction | `src/raft_log.c` | Absolute indices; boundary moves only |
| Quorum arithmetic | `src/raft_membership.c` | Joint-aware majorities and commit candidates |
| Shared private types | `src/raft_internal.h` | The only place `struct raft_node` is defined |
| Build | `Makefile` (primary), `CMakeLists.txt` (secondary) | Keep both building the same sources; warning sets identical |
| Tests | `tests/test_raft.c`, `tests/stress_san.sh` | One binary; sims are the integration suite |

Structure rule (workspace section 9.1): split by responsibility, never a monolith; `main`-style wiring stays in callers — this project has no binary entry point by design.

## 4. Safe-change rules

- **Warning-free or it didn't happen**: `-Wall -Wextra -Wpedantic -Werror` plus the strict extras in the Makefile. Fix warnings; never suppress with pragmas.
- **Document every function** (Doxygen `@brief/@param/@return`, *why* not *what*) in headers and `.c` files, matching surrounding style (4-space indent, `snake_case`, `UPPER_SNAKE` constants).
- **Persist-before-ack is untouchable**: any new state mutation must persist (via hooks) before replies, commits or applications that depend on it. Reviewers: check this first.
- **Determinism preserved**: new behavior must be drivable by `raft_tick()` + handler calls alone — no internal clocks, randomness, I/O or threads. If a feature needs entropy (election jitter), it enters as configuration and the randomness stays caller-side (docs/10).
- **Tests are part of done**: unit + sim coverage for new behavior, negative paths included; all green before declaring done (docs/07 ladder). Counts reported honestly; unavailable tooling stated explicitly.
- **No third-party code for the core mechanism** (workspace rule): the protocol is hand-built C23 over libc only. Caller-side transport/storage examples stay in docs/tests, not in the library.

## 5. Verification ladder (before any PR)

```sh
make clean && make      # zero warnings
make test-unit          # unit + sim scenarios pass
make test-full          # integration pass (same suite)
make stress-san         # ASan/UBSan clean
make san vg perf-bin    # diagnostic variants build clean
```

## 6. Good first tasks

- Add a sim scenario injecting loss via the harness's `drop_all_appends`/`drop_all_votes` switches (e.g. leader crash mid-replication via `alive = false`, then restart through the WAL mirror + `raft_recover_state()`).
- Multi-chunk InstallSnapshot delivery test (receiver reassembly is implemented for arbitrary chunkings; the suite currently sends whole-buffer).
- A throughput micro-harness over the sim transport so `test_raft_perf` measures something (docs/08 section 3).
- Election-jitter helper for callers (config-side randomization utility) with a livelock-avoidance sim using identical base timeouts.
