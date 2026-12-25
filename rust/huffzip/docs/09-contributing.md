# 7. Contributing — How to Get Started

[← Back to README](../README.md)

New to the codebase? Work through this in order — each step takes minutes and by the end you've seen every module.

## 0. Set up (5 minutes)

```sh
# install the platform prerequisites from §4, then:
cargo build --release     # target/release/huffzip appears, zero warnings expected
cargo test                # 56 tests green
make clippy && make fmt   # lint/format bar (or check with --check / -D warnings)
```

If the first build stalls on the crates.io index, check network access (or vendor dependencies with `cargo vendor` — see §4).

## 1. Read in this order

1. **Theory (§1–2)** — the `.huf` format and the two-pass algorithm. This is the contract everything else must preserve.
2. **`src/lib.rs`** — crate docs, format constants, and module wiring. Skim the constants; you'll see them in every file.
3. **`src/main.rs`** — `main()` dispatch, then the menu. Smallest file; shows how the three verbs are invoked.
4. **`src/compress.rs`** — `compress_file` (Pass 1 → tree → padding pre-compute → header → Pass 2), `decompress_file`, `verify_…`. The main story; everything else is a helper for one of these.
5. **`src/util.rs` → `src/sha256.rs` → `src/huffman.rs` → `src/bitstream.rs` → `src/header.rs`** — the leaf modules, roughly bottom-up. Each is small and independently unit-tested (`#[cfg(test)]` at the bottom of the file).
6. **Tests** — `src/huffman.rs` unit tests (start here: shows exactly what "deterministic" means with `a=5,b=2,c=1,d=1`), then `tests/integration.rs` for end-to-end use, then `tests/oracle.rs` for the byte-identity guarantee.

[`src/huffman.rs`](../src/huffman.rs) and [`src/header.rs`](../src/header.rs) are the best first contributions' targets — self-contained, heavily unit-tested.

## 2. Make a change safely

1. **Keep the build warning-free.** `cargo clippy --all-targets -- -D warnings` and `cargo fmt --check` are the bar; any new warning is a regression. Match the existing style: `rustfmt` formatting, `snake_case` functions, `PascalCase` types, `UPPER_SNAKE` constants, private helpers kept module-local (not `pub`).
2. **Document every function.** Each function carries a `///` doc comment (what + why); new public functions need one in the module file (which `lib.rs` wires up). Non-obvious *why*s get an inline comment; restating the *what* does not.
3. **Add/extend a test** — unit tests live at the bottom of each `src/` module; verb/CLI behaviour goes in `tests/integration.rs` / `tests/cli.rs`; format-byte changes go in `tests/oracle.rs` (with a version bump — see below). New edge case? New `#[test]`.
4. **Run the full ladder:** `cargo test && cargo clippy --all-targets -- -D warnings && cargo fmt --check && cargo test --release` (§6). Also run the cross-implementation oracle (§6) for anything touching the heap, the header, or the bitstream.
5. **Guard determinism.** Archive bytes must not change unless you intend a format change. Quick oracle: compress a known file with the old binary (`git stash` / previous build) and the new one — `cmp` must be silent. The pinned fixture in `tests/oracle.rs` catches drift mechanically. If bytes *do* change, you changed tree ordering, header layout, or bit order: bump `HUFF_VERSION` (in `src/lib.rs`), note it in the PR, and expect old archives to become unreadable by design.

## 3. Where things live (one module per concern)

| File | Owns | Don't put here |
| ---- | ---- | -------------- |
| `src/main.rs` | argv/menu parsing only | any compression logic |
| `src/lib.rs` | crate docs, constants, module wiring | implementations |
| `src/compress.rs` | the three public verbs, cleanup policy | serialization details |
| `src/header.rs` | on-disk header bytes + validation (HUF1 + HUF2/Kraft) | tree building |
| `src/engine.rs` | `HuffEngine` registry + listings | hot-path codecs |
| `src/engine_v1.rs` | v1 baseline HUF1 codec | registry/policy |
| `src/engine_v2.rs` | v2 optimized HUF1 + shared fast helpers | registry/policy |
| `src/engine_v3.rs` | v3 canonical HUF2 + length limiting | registry/policy |
| `src/bitstream.rs` | MSB-first packing/unpacking, EOF audit | Huffman semantics |
| `src/huffman.rs` | heap, tree, code table | I/O |
| `src/sha256.rs` | `sha2` plumbing | file-format knowledge |
| `src/util.rs` | endianness conversion | everything else |
| `src/error.rs` | `HuffError` type | policy (what to print/remove) |

Good first tasks: a new validation case in `read_header` + test; a chunk-boundary test for `analyze_input` (empty, exactly 64 KiB, 64 KiB ± 1 — the `_chunked` seams exist for this); a new engine behind the `HuffEngine` registry (feature-gated like v1/v2/v3, byte-compared against C). Avoid: changing the `HeapEntry` ordering or the header layout without a version bump.

## 4. Submitting

Keep diffs focused (one concern per change), mention which test levels you ran, and call out any archive-byte changes explicitly. CI-shaped checklist: `cargo build` clean → `cargo test` green → `cargo fmt --check` + `cargo clippy --all-targets -- -D warnings` clean → (if internals changed) oracle `cmp` silent or version bump noted.

[← Back to README](../README.md)
