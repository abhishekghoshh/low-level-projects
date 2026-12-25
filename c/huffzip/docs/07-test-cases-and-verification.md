# 6. Test Cases & Verification Script

[← Back to README](../README.md)

There are three test levels. Run them in order — unit first (fast, pinpoints the faulty module), then the quick round-trip, then the full suite (slow, exercises real files end-to-end). All three must pass before submitting a change (see [Contributing](./09-contributing.md)).

```mermaid
flowchart LR
    U["C unit tests<br/>make test-unit<br/>118 checks · per-module"] --> Q["Quick round-trip<br/>make test"]
    Q --> I["Integration suite<br/>make test-full<br/>8 cases · real binary + files"]
    I --> S["Diagnostics (as needed)<br/>make stress-san · Valgrind · perf<br/>§6 Memory & Performance Diagnostics"]
    S --> R{"all green?"}
    R -- "yes" --> OK["safe to submit"]
    R -- "no" --> FIX["fix · smallest failing<br/>module first"]
    FIX --> U
```

## How to Run the Tests

**C unit tests** (per-module, 118 checks, no external fixtures — builds and runs every `tests/test_*.c` against the library objects):

```sh
make test-unit
# --- build/test_util ---
# test_util: 24 checks, 0 failed
# --- build/test_huffman ---
# test_huffman: 16 checks, 0 failed
# --- build/test_bitstream ---
# test_bitstream: 16 checks, 0 failed
# --- build/test_header ---
# test_header: 25 checks, 0 failed
# --- build/test_integration ---
# test_integration: 37 checks, 0 failed
# ALL UNIT TESTS PASSED!
```

Run a single suite directly (rebuilding first if you edited sources):

```sh
make build/test_huffman   # build just one
./build/test_huffman      # exits 0 on pass, 1 with FAIL: lines otherwise
```

The `Error: ...` lines one suite prints to stderr during negative tests (bad magic, corrupt payload, …) are **expected** — the check that matters is the `N checks, 0 failed` summary and the exit code. With sanitizers (also catches leaks/UB in tests): `make test-unit CFLAGS="-std=c23 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Wpedantic -Iinclude"`.

**Quick round-trip** (one tiny compress→decompress→verify cycle):

```sh
make test        # "round-trip OK" on success
```

**Integration / verification suite** (8 cases driving the real `build/huffzip` binary on real files — empty, single-symbol, text, ~20 MB, arbitrary binary, random, corrupt archive, tampered file):

```sh
make test-full                       # needs: make first, python3, dd
# …or run the script directly from anywhere:
./tests/test_huffzip.sh              # finds build/huffzip itself; honors $HUFFZIP
HUFFZIP=/path/to/other/huffzip ./tests/test_huffzip.sh   # test a different binary
```

It prints `=== Test N: ... ===` per case, `cmp`-verifies every round-trip, expects decompression of a mid-payload-corrupted archive to be **rejected** (exit 1, no partial output left), and finishes with `ALL TESTS PASSED!`. Artifacts land in `build/test_huff/` (gitignored); delete with `make clean`. On Windows use the MSYS2 MINGW64 shell (`pacman -S python dd` equivalents come with the base MSYS2 install).

## C Unit Tests (`make test-unit`, 118 checks)

Five test binaries under `tests/`, each linked against the library objects (everything except `main.c`) and exiting non-zero on any failure:

| Binary | Checks | Covers |
| ------ | ------ | ------ |
| `test_util` | 24 | LE put/get round-trips + extremes; SHA-256 vectors (empty, `abc`); `analyze_input_file` freq/size/digest |
| `test_huffman` | 16 | Empty/single-symbol edges; deterministic codes (`a=1,b=00,c=010,d=011`); rebuild determinism; 256-symbol prefix-freeness |
| `test_bitstream` | 16 | Writer padding (0/5/7 bits), MSB-first assembly; reader round-trip; clean-EOF accept vs. wrong-pad/non-zero-pad/trailing-byte reject |
| `test_header` | 25 | Round-trip + empty header; rejection of bad magic/version/padding, truncation, unsorted/duplicate symbols, zero freq, sum mismatch, count/size inconsistency, `count > 256` |
| `test_integration` | 37 | Real-file round-trips (text/empty/single/binary); same-path guards; corrupt-archive rejection (no partial output); tampered-file `verify` failure |

## Shell Verification Suite (`make test-full`)

The full suite lives in [`tests/test_huffzip.sh`](../tests/test_huffzip.sh) and validates every edge case — empty files, single-symbol files, text, large multi-MB files, arbitrary binaries, and corruption handling:

```sh
make test-full            # or directly: ./tests/test_huffzip.sh
```

It expects the binary at `build/huffzip` (run `make` first). Cases:

1. Empty file (0 bytes)
2. Single unique symbol (1000 copies of `'A'`)
3. Small text file (high redundancy) + `verify`
4. Large multi-MB file (~20 MB structured text — verifies streaming I/O)
5. Arbitrary binary file (the `huffzip` executable itself)
6. High-entropy random binary (incompressible — ensures no corruption)
7. Tampered/corrupted archive detection (mid-payload bit flip → rejected)
8. Tampered restored file caught by `verify` (SHA-256 mismatch → rejected)

> **Note on Test 6 (random data):** Purely random bytes have maximum entropy (~8 bits/byte), so Huffman cannot shrink them — the archive will be slightly larger than the original due to the metadata header, and will still restore byte-for-byte with a passing SHA-256 check.

## Test ladder (run in this order)

| Level | Command | What it proves | Time |
| ----- | ------- | -------------- | ---- |
| 1. Unit | `make test-unit` | Each module correct in isolation (118 checks) | seconds |
| 2. Quick | `make test` | One compress→decompress→verify round-trip | seconds |
| 3. Integration | `make test-full` | Real binary on real files, 8 cases | seconds–1 min |
| 4. Diagnostics | `make stress-san` (+ Valgrind/perf as needed) | Memory safety, UB, leaks, corruption resistance, hotspots | minutes |

All four must pass before submitting. A failure at level *N* usually means the bug is in that module — fix the smallest failing unit first.

## Level 1 — conventions worth copying

**Conventions for new unit tests:**

- Pure `check(cond, "name")` helper; no external test framework.
- Known-answer vectors must be machine-verified (`shasum -a 256`, `python3 -c "import hashlib; ..."`) before embedding — never hand-copy hex from memory. Prefer cross-checks (two code paths agree) when a constant could drift.
- Use `fmemopen` (`#define _POSIX_C_SOURCE 200809L`) for in-memory streams; scratch files only under `build/`.
- Scratch dirs must never share a name with a test binary (`build/test_integration_data/`, not `build/test_integration/`).

## Level 2 — Quick round-trip (`make test`)

One tiny cycle: write `sample.txt` → compress → decompress → verify → `cmp`. Prints `round-trip OK`. Catches build/link breakage fast.

## Level 3 — Integration suite (`make test-full`)

Cases are itemized in the Shell Verification Suite below.

Ends with `ALL TESTS PASSED!`. **Corrupt mid-payload**, never the tail — tail flips can land in padding bits and silently "heal".

## Adding tests for a new project (checklist)

- [ ] One `tests/test_<module>.c` per `src/` module (linked vs lib objects)
- [ ] Known-answer vectors machine-verified; cross-checks preferred
- [ ] Every rejection/error path has a negative test (exit `1`, clean msg)
- [ ] Integration cases: empty · minimal · repetitive · large · binary · random · corrupt (mid-payload) · tampered-output
- [ ] `stress_san.sh` adapted: corpus + malformed inputs + fuzz flips, 1/42/43 discipline, OS-gated leak detection
- [ ] Makefile targets: `test` / `test-unit` / `test-full` / `san` / `vg` / `perf-bin` / `stress-san`
- [ ] Record check counts here and in §6 of the docs; keep them honest

---

[← Back to README](../README.md)
