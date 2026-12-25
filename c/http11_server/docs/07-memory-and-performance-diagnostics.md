# Memory & Performance Diagnostics

[← Back to README](../README.md)

### Memory & performance diagnostics (per `AGENTS.md` §9.4)

Never run Valgrind/perf on a sanitizer binary. Build three variants:

```bash
# sanitizer build (ASan+UBSan; ~2x) — safety/UB/leaks/fuzzing
make san   # -> build/server_san (core objects under build/san/)
ASAN_OPTIONS="halt_on_error=1:exitcode=42" UBSAN_OPTIONS="halt_on_error=1:exitcode=43" \
  ./build/server_san &   # clean rejections still exit 1; 42/43 = real bug

# clean builds for Valgrind (Linux) / leaks (macOS), and for profiling
make vg perf-bin   # -> build/server_vg, build/server_perf
gcc -std=c23 -O2 -g -fno-omit-frame-pointer -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Isrc/core \
  src/*.c -o server_perf -lsqlite3 -lpthread
valgrind --tool=memcheck --leak-check=full --track-fds=yes ./server_vg   # Linux
leaks --atExit -- ./server_vg                                            # macOS
perf stat ./server_perf   # Linux; macOS: sample/Instruments instead
```

Pass criteria: sanitizer run never exits 42/43; Valgrind reports 0 lost / 0 errors (ignore small `still reachable` blocks inside libsqlite3/libcrypto — confirm frames are in system libs, not ours).

## Level 4 — Diagnostics (three binaries, never mixed)

> **Golden rule: never run Valgrind or `perf` on a sanitizer binary** (ASan replaces the allocator ~2×; Valgrind collides with its shadow memory). Three separate builds, each in its own object dir:

| Binary | Build | Purpose | Overhead | Pass criteria |
| ------ | ----- | ------- | -------- | ------------- |
| `server_san` | `make san` | ASan+UBSan: memory safety, UB, leaks (Linux LSan), fuzzing | ~2× | Never exit `42` (ASan/LSan), `43` (UBSan), or signal |
| `server_vg` | `make vg` | Clean `-O1 -g` (no sanitizers): Valgrind memcheck / `leaks`, FD audit | ~20–50× | 0 lost / 0 errors / only FDs 0,1,2 |
| `server_perf` | `make perf-bin` | `-O2 -g`: perf counters/FlameGraphs (Linux), `sample`/Instruments (macOS) | ~1× | Real cost split (parse vs SQLite vs send) |

### 4a. ASan/UBSan stress harness (`make stress-san`)

`tests/stress_san.sh` (honors `$SERVER_SAN`): malformed-request corpus (bad lines, oversized bodies, bad chunk sizes, broken JSON), happy-path CRUD + negotiation under ASan, deterministic mutation fuzzing of requests/bodies. Exit discipline: `1` = clean rejection (pass), `42`/`43`/signal = fail. LeakSanitizer via `detect_leaks=1` is Linux-only — the script gates it by OS; on macOS use `leaks --atExit -- ./build/server_vg`.

### 4b. Valgrind memcheck + FD audit (Linux)

```bash
valgrind --tool=memcheck --leak-check=full --show-leak-kinds=all \
  --track-origins=yes --track-fds=yes --error-exitcode=1 \
  ./build/server_vg &
# drive a few requests, then Ctrl-C; expect 0 lost / 0 errors.
# Ignore small "still reachable" blocks inside libsqlite3/libcrypto —
# confirm frames are in system libs, not src/core/*.
```

### 4c. perf / sampling

```bash
perf stat ./build/server_perf &  # Linux: add -e cycles,instructions,branch-misses,...
# macOS: sample <pid> / Instruments Time Profiler on server_perf
```

Watch hotspots: byte-wise `read_line`, SQLite calls, `send_all` loops.

---

[← Back to README](../README.md)
