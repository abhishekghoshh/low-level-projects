# 7. Contributing — How to Get Started

[← Back to README](../README.md)

New to the codebase? Work through this in order — each step takes minutes and by the end you've seen every module.

## 0. Set up (5 minutes)

```sh
# install the platform prerequisites from §4, then:
make clean && make        # build/huffzip appears, zero warnings expected
make test-unit            # 118 checks green
make test && make test-full
```

If `make` fails with `openssl/crypto.h file not found`, you're on macOS without the Homebrew paths — see [Known Issues](./10-known-issues.md).

## 1. Read in this order

1. **Theory (§1–2)** — the `.huf` format and the two-pass algorithm. This is the contract everything else must preserve.
2. **`include/huffzip.h`** — all shared types/constants and every public prototype with its doc comment. Skim the structs; you'll see them in every file.
3. **`src/main.c`** — `main()` dispatch, then the menu. Smallest file; shows how the three verbs are invoked.
4. **`src/compress.c`** — `compress_file` (Pass 1 → tree → padding pre-compute → header → Pass 2), `decompress_file`, `verify_…`. The main story; everything else is a helper for one of these.
5. **`src/util.c` → `src/sha256.c` → `src/huffman.c` → `src/bitstream.c` → `src/header.c`** — the leaf modules, roughly bottom-up. Each is small and independently testable.
6. **Tests** — `tests/test_huffman.c` (start here: shows exactly what "deterministic" means with `a=5,b=2,c=1,d=1`), then `test_header.c` for the validation rules, then `test_integration.c` for end-to-end use.

[`src/huffman.c`](../src/huffman.c) and [`src/header.c`](../src/header.c) are the best first contributions' targets — self-contained, heavily unit-tested.

## 2. Make a change safely

1. **Keep the build warning-free.** `-std=c23 -O2 -Wall -Wextra -Wpedantic` is the bar; any new warning is a regression. Match the existing style: 4-space indent, `snake_case` functions, `PascalCase` types, `UPPER_SNAKE` constants, `static` for file-local helpers.
2. **Document every function.** Each function carries a Doxygen block (`@brief`/`@param`/`@return`); new functions need one in both the `.c` file and `include/huffzip.h` (for public ones). Non-obvious *why*s get an inline comment; restating the *what* does not.
3. **Add/extend a unit test** in `tests/test_<module>.c` — every module already has one. New edge case? New check (the files count checks and exit non-zero on failure). Integration-affecting change? Also extend `tests/test_integration.c` or `tests/test_huffzip.sh`.
4. **Run the full ladder:** `make test-unit && make test && make test-full`. Also run `make test-unit` under ASan/UBSan (§6) for anything touching allocation, the heap, or the bitstream.
5. **Guard determinism.** Archive bytes must not change unless you intend a format change. Quick oracle: compress a known file with the old binary (`git stash` / previous build) and the new one — `cmp` must be silent. If bytes *do* change, you changed tree ordering, header layout, or bit order: bump `HUFF_VERSION`, note it in the PR, and expect old archives to become unreadable by design.

## 3. Where things live (one module per concern)

| File | Owns | Don't put here |
| ---- | ---- | -------------- |
| `src/main.c` | argv/menu parsing only | any compression logic |
| `src/compress.c` | the three public verbs, cleanup discipline | serialization details |
| `src/header.c` | on-disk header bytes + validation | tree building |
| `src/bitstream.c` | MSB-first packing/unpacking, EOF audit | Huffman semantics |
| `src/huffman.c` | heap, tree, code table | I/O |
| `src/sha256.c` | OpenSSL EVP plumbing | file-format knowledge |
| `src/util.c` | endianness conversion | everything else |
| `include/huffzip.h` | shared types, constants, prototypes | implementations |

Good first tasks: a new validation case in `read_header` + test; a `fmemopen`-based edge test for `analyze_input_file` on boundary chunks (empty, exactly 64 KiB, 64 KiB ± 1); performance work in `bitwriter_write_bit` (batch by code word instead of bit-by-bit — must stay byte-identical). Avoid: changing `node_less` ordering or the header layout without a version bump.

## 4. Submitting

Keep diffs focused (one concern per change), mention which test levels you ran, and call out any archive-byte changes explicitly. CI-shaped checklist: `make` clean → `make test-unit` green → `make test` green → `make test-full` green → (if internals changed) oracle `cmp` silent or version bump noted.

[← Back to README](../README.md)
