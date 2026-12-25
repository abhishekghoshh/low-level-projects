# 1. Compressed Binary File Format (`.huf`)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor with SHA-256 verification (pure-Rust `sha2` crate). Two container formats share the identical 48-byte fixed prefix; engines v1/v2 write HUF1, engine v3 writes HUF2.

### Why the directory structure looks like this

The crate is a Cargo binary + library (`src/lib.rs` exposes every module; `src/main.rs` is a thin CLI shell over it), mirroring the C project's "library objects = everything except `main.c`" split so tests can drive the library directly:

```text
huffzip/
├── Cargo.toml          # package manifest (sole dependency: sha2)
├── Cargo.lock          # pinned dependency versions (commit it)
├── Makefile            # cargo wrappers (build/test/clippy/fmt/clean)
├── README.md           # TOC only — links here, holds no prose
├── docs/               # ALL human documentation, one topic per file
│   ├── 00-…md          # theory: entropy, Kraft, prefix codes
│   ├── 01-…md          # file format (this file)
│   ├── 02-…md          # algorithm walkthrough
│   ├── 03-…md          # function reference + std/sha2 glossary
│   ├── 04-…md          # build / platforms / releases
│   ├── 05-…md          # example commands
│   ├── 06-…md          # tests: ladder, counts, conventions
│   ├── 07-…md          # diagnostics (profilers, leak checks, budgets)
│   ├── 08-…md          # contributing
│   └── 09-…md          # known issues
├── src/
│   ├── main.rs         # wiring only: menu/CLI dispatch, exit codes
│   ├── lib.rs          # crate docs + format constants + module wiring
│   ├── compress.rs     # format-aware driver: compress/decompress/verify (+ *_with_engine/_ex)
│   ├── engine.rs       # HuffEngine registry (find/default/best-for-format/print)
│   ├── engine_v1.rs    # v1 baseline HUF1 (bit-by-bit, tree walk)
│   ├── engine_v2.rs    # v2 optimized HUF1 (packed codes, 64-bit accum, 12-bit LUT/flat)
│   ├── engine_v3.rs    # v3 canonical HUF2 (length limiting, treeless decode)
│   ├── header.rs       # HUF1+HUF2 header serialization + strict validation (+ Kraft)
│   ├── bitstream.rs    # MSB-first bit I/O + 64-bit accumulator I/O (v2/v3)
│   ├── huffman.rs      # deterministic BinaryHeap tree + code generation + depths
│   ├── sha256.rs       # sha2 hashing helpers (the only crypto-aware file)
│   ├── util.rs         # little-endian (+ v2 BE-word) serialization helpers
│   └── error.rs        # HuffError: Io / Message / HashMismatch
├── tests/
│   ├── integration.rs  # library round-trips + corruption rejection
│   ├── oracle.rs       # precomputed-C-fixture byte-identity check
│   └── cli.rs          # binary exit codes + menu behaviour
└── target/             # cargo build output (gitignored; never hand-edited)
```

Decisions behind it:

- **One `main.rs`, wiring only:** argv/menu parsing and exit-code mapping live there and nowhere else; all behaviour is in the library modules, so integration tests import the library crate directly (the Rust analogue of linking every C object except `main.o`).
- **`src/lib.rs` is the single public surface:** format constants (`HUFF_MAGIC`, `FIXED_HDR_SIZE`, …) and every public item are wired from one place because the format is a single contract shared by encoder and decoder — splitting it would let the two sides drift.
- **`src/` split by concern, not by size:** header vs bitstream vs tree vs crypto vs format helpers each change for different reasons (and break differently), so each carries its own unit tests.
- **`target/` is disposable:** `cargo clean` (or `make clean`) removes everything generated; diagnostic builds use distinct profiles instead of contaminating the release binary (see [07](./08-memory-and-performance-diagnostics.md)).

### Why the header is split this way

Format constants, the `HuffHeader` struct, and the header reader/writer must stay in lock-step or the encoder/decoder pair silently diverges. Keeping them together in `src/header.rs` (constants in `src/lib.rs` next to the format docs) preserves the single-contract guarantee while each module stays independently testable.

> New here? Start with [Theory](./01-theory.md) (what Huffman coding is and why we need it), then the [Contents](../README.md). Build (`cargo build`), usage examples, the full test suite, and how to contribute are in [4. Compilation & Execution Instructions](./05-compilation-and-execution.md), [5. Example Commands](./06-example-commands.md), [6. Test Cases & Verification Script](./07-test-cases-and-verification.md), and [7. Contributing](./09-contributing.md) below; platform quirks are under [Known Issues](./10-known-issues.md).

Every compressed archive is self-contained, architecture-independent (all multi-byte integers are serialized in explicit little-endian), and embeds the metadata needed to decode plus the original file's SHA-256 digest. Two container formats share the identical 48-byte fixed prefix; only the codec_meta after it differs:

| Offset (Bytes)   | Size (Bytes)       | Field         | Type / Encoding                        | Description                                                                 |
| ---------------- | ------------------ | ------------- | -------------------------------------- | --------------------------------------------------------------------------- |
| 0                | 4                  | `magic`       | ASCII `"HUF1"` / `"HUF2"`              | Format identifier (engines: v1/v2→HUF1, v3→HUF2)                           |
| 4                | 1                  | `version`     | `uint8_t`                              | Container version (1 = HUF1, 2 = HUF2)                                      |
| 5                | 1                  | `padding_bits` | `uint8_t`                             | Unused trailing zero bits in the final payload byte (0–7)                   |
| 6                | 2                  | `symbol_count` | `uint16_t` (LE)                       | Number of distinct byte values present (0–256)                              |
| 8                | 8                  | `original_size` | `uint64_t` (LE)                      | Exact uncompressed byte count of the original file                          |
| 16               | 32                 | `sha256`      | `uint8_t[32]`                          | Raw 256-bit SHA-256 digest of the original input file                       |
| 48 (HUF1)        | `9 * symbol_count` | `freq_table`  | Repeated structs                       | Sorted ascending: `uint8_t symbol` + `uint64_t freq` (LE) — rebuild tree    |
| 48 (HUF2)        | 256 (0 if empty)   | `code_lengths`  | `uint8_t[256]`                         | Canonical lengths (0 = absent, 1–56); treeless decode                       |
| after meta       | Variable           | `payload`     | Bitstream (MSB-first)                  | Concatenated Huffman/canonical bit codes; final byte zero-padded            |

Trade-off: on full-alphabet files HUF2 shrinks overhead 2,352 B → 304 B (−87%); on tiny files (<28 symbols) HUF1's sparse table is smaller. Payload sizes are identical. Decompression/verify auto-detect the format from magic+version (explicit `-e` mismatches fail cleanly).

Visual layout of one archive:

```mermaid
flowchart LR
    subgraph H["Fixed header — 48 bytes"]
        direction LR
        M["magic<br/>HUF1 · 4 B"] --> V["version<br/>1 B"] --> P["padding_bits<br/>1 B"] --> C["symbol_count<br/>LE u16 · 2 B"] --> S["original_size<br/>LE u64 · 8 B"] --> D["sha256 digest<br/>32 B"]
    end
    H --> F["freq_table<br/>9 B × symbol_count<br/>symbol + LE freq, ascending"]
    F --> PL["payload<br/>MSB-first Huffman bits<br/>final byte zero-padded"]
```

## Key Format Design Choices

- **Strict Header Validation:** On read, the decompressor verifies magic, version, `padding_bits` (0–7), `symbol_count` (0–256), strictly ascending non-duplicate symbols, non-zero frequencies, overflow-safe frequency summation (`sum(freq) == original_size`), zero-valued padding bits, and exact EOF alignment with zero trailing garbage bytes. HUF2 additionally requires lengths ≤56, active-count == `symbol_count`, single-symbol length 1, and exact integer Kraft equality (`Σ2^(56−L) == 2^56`; incomplete/over-subscribed tables rejected before decoding).
- **Empty & Single-Symbol Files:** A 0-byte file stores `symbol_count = 0`, `original_size = 0`, the SHA-256 of an empty input, and 0 payload bytes. A file with only 1 distinct byte value (e.g., `"AAAA"`) assigns that symbol the 1-bit code `0`, preventing zero-length-code infinite loops during decoding.
- **Deterministic Tree Reconstruction:** Because both encoder and decoder insert symbols in ascending byte order (0–255) and break frequency ties using a monotonically increasing unique node id, both sides construct the exact same tree on every platform and compiler.

[← Back to README](../README.md)
