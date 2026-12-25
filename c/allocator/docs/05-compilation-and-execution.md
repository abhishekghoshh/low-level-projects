# Compilation & execution

[← Back to README](../README.md)

`make` alone builds everything (no external deps beyond POSIX + pthread). Layout mirrors the other C projects: objects/binaries in `build/` (gitignored), diagnostic variants in per-variant trees.

---

## 1. Targets

| Target | Produces | Notes |
|--------|----------|-------|
| `make` (all) | `build/allocator` | `-O2 -Wall -Wextra -Wpedantic`, zero warnings |
| `make test` | — | runs all demos; checks binary exists |
| `make test-unit` | 7 test binaries | `test_arena test_heap test_hardened test_canaries test_quarantine test_aba_generations test_slab_guard`, linked vs LIB_OBJS (no `main.o`) |
| `make test-full` | — | `tests/test_allocator.sh` vs the real binary |
| `make san` | `build/allocator_san` | ASan+UBSan (`-O1 -g -fno-sanitize-recover=all`) |
| `make vg` | `build/allocator_vg` | clean (`-O1 -g`, NO sanitizers) for Valgrind/`leaks` |
| `make perf-bin` | `build/allocator_perf` | `-O2 -g` for perf |
| `make tsan` | `build/test_{hardened,quarantine}_tsan` | ThreadSanitizer race/deadlock audit |
| `make stress-san` | — | `tests/stress_san.sh` (exit 42/43 discipline) |
| `make clean` | — | removes `build/` |

Never run Valgrind/perf on the `_san` binary, nor build `_vg`/`_perf` with `-fsanitize` — separate object trees (`build/san|vg|perf|tsan`) keep flags from cross-contaminating; see [08 · Diagnostics](./08-memory-and-performance-diagnostics.md).

## 2. Platform notes

- **Linux (glibc)**: `gcc`/`clang`, `make`. Only feature define needed is `-D_POSIX_C_SOURCE=200809L` (Makefile sets it; harmless to keep `-D_DARWIN_C_SOURCE` too — it's inert off Darwin).
- **Linux (Alpine/musl)**: same; `pthread` lives in libc but `-pthread` is accepted by gcc/clang drivers on musl.
- **macOS**: Apple clang hides `MAP_ANON` behind `__DARWIN_C_SOURCE`; the Makefile adds `-D_DARWIN_C_SOURCE` alongside `-D_POSIX_C_SOURCE=200809L`, and `alloc_internal.h` maps `MAP_ANONYMOUS → MAP_ANON` under `__APPLE__`. `alignof(max_align_t)` is 8 here vs 16 on Linux/glibc — both work; tests avoid ABI-specific assumptions.
- **Windows/MSYS2-MinGW64**: POSIX `mmap`/`pthread_once` are not available natively; build under MSYS2 with a POSIX layer or port the slab backend to `VirtualAlloc` (out of scope — this project is POSIX-first like the other C references).

## 3. Feature-test macros (Makefile `FEAT`)

```make
FEAT ?= -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE
CFLAGS ?= -std=c23 -O2 -Wall -Wextra -Wpedantic $(FEAT) -pthread \
          -Iinclude -Isrc -Isrc/core -Isrc/business
```

Override `CC`/`CFLAGS` per environment (e.g. clang, sanitizer recipes) — the `?=` assignments are deliberate.

## 4. Build flavors

| Flavor | Command | Effect |
|--------|---------|--------|
| Debug guards (default) | `make` | canaries + poison on (`ALLOC_DEBUG=1`) |
| Release | `make CFLAGS="… -DALLOC_DEBUG=0 …"` | no canaries/poison; structural guards stay; 32 B smaller block overhead |
| Sanitizers | `make san` / `make tsan` | ASan+UBSan / TSan binaries (see §1) |

Full release rebuild one-liner:

```sh
make clean && make CFLAGS="-std=c23 -O2 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -DALLOC_DEBUG=0 -pthread -Iinclude -Isrc -Isrc/core -Isrc/business"
```

## 5. Running

```sh
./build/allocator            # all three demos
./build/allocator arena      # bump-arena demo
./build/allocator heap       # mem_* demo + stats
./build/allocator threads    # per-thread churn + cross-thread hand-off
./build/allocator --help
```

Exit codes: `0` success; `1` usage error (unknown/extra args). Guard trips during demos print `[… GUARD]` diagnostics to stderr but do not change exit status — counter visibility is via `mem_heap_stats_current_thread()` in-process (demo prints it).

## 6. Linking the allocator into your program

The library objects are everything except `main.o`:

```sh
cc -std=c23 -O2 -pthread -Iinclude -c src/core/*.c src/business/demo.c  # or copy build/core/*.o build/business/*.o
cc your_program.c build/core/*.o build/business/demo.o -pthread -o app
```

Include `allocator.h`; call `mem_malloc`/`mem_free` (macros capture file/line). Threads need no setup/teardown declarations — heaps are created lazily and destroyed by the pthread_key destructor. Embedders doing explicit shutdown may call `mem_heap_destroy_current_thread()` per thread.
