# 1. Compressed Binary File Format (`.huf`)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor with SHA-256 verification (OpenSSL EVP API).

> **Reusing this project as a template?** [`PROMPT.md`](../PROMPT.md) is the bootstrap prompt distilled from huffzip (replace the `<PLACEHOLDER>`s for a new C project), [`docs/07-test-cases-and-verification.md`](./07-test-cases-and-verification.md) is the canonical test guide, and [`../../AGENTS.md`](../../../AGENTS.md) holds the standing rules for all C projects in this workspace. Test levels are summarized in §6 below.

### Why the directory structure looks like this

The layout mirrors the workspace standard (`../../../AGENTS.md` §9.1). Each directory answers a different question — *where does this code change, and who depends on it?*

```text
huffzip/
├── Makefile            # the ONLY build description (OpenSSL auto-detection)
├── README.md           # TOC only — links here, holds no prose
├── docs/               # ALL human documentation, one topic per file
│   ├── 01-…md          # file format (this file)
│   ├── 02-…md          # algorithm walkthrough
│   ├── 03-…md          # function reference + imported-functions glossary
│   ├── 04-…md          # build / platforms / releases
│   ├── 05-…md          # example commands
│   ├── 06-…md          # tests: ladder, unit, shell
│   ├── 07-…md          # diagnostics (sanitizer / Valgrind / perf)
│   ├── 08-…md          # contributing
│   └── 09-…md          # known issues
├── include/
│   └── huffzip.h       # the SINGLE public contract (types, constants, prototypes)
├── src/
│   ├── main.c          # wiring only: menu/CLI dispatch (no compression logic)
│   ├── compress.c      # the three verbs: compress / decompress / verify
│   ├── header.c        # .huf header serialization + strict validation
│   ├── bitstream.c     # MSB-first buffered bit I/O
│   ├── huffman.c       # deterministic min-heap, tree, code generation
│   ├── sha256.c        # OpenSSL EVP helpers (the only crypto-aware file)
│   └── util.c          # little-endian serialization (layout helpers)
├── tests/              # one unit binary per module + shell suite + stress harness
└── build/              # generated objects/binaries (gitignored; never hand-edited)
```

Decisions behind it:

- **One `main.c`, wiring only:** argv/menu parsing and dispatch live there and nowhere else; all behavior is in the library modules, so unit tests link every object *except* `main.c` (`LIB_OBJS`).
- **`include/huffzip.h` is the whole public surface:** constants, structs, and every prototype in one header because the format is a single contract shared by encoder and decoder — splitting it would let the two sides drift. Modules reach each other only through it (plus `static` helpers, which never appear in the header).
- **`src/` split by concern, not by size:** header vs bitstream vs tree vs crypto vs format helpers each change for different reasons (and break differently), so each gets tested in isolation (`test_header`, `test_bitstream`, …).
- **`build/` is disposable:** diagnostic variants get their own object trees (`build/san|vg|perf/`) so sanitizer flags can never contaminate profiling builds; `make clean` removes everything generated.

### Why the header is split this way

`huffzip.h` is deliberately monolithic: format constants (`HUFF_MAGIC`, `FIXED_HDR_SIZE`), the wire structs (`HuffHeader`, `HuffmanCode`), and all prototypes must stay in lock-step or the encoder/decoder pair silently diverges. Grouping declarations by module with banner comments (`/* sha256.c: … */`) keeps navigation without giving up the single-contract guarantee.

> New here? Start with [Theory](./01-theory.md) (what Huffman coding is and why we need it), then the [Contents](../README.md). Build (`make`), usage examples, the full test suite, and how to contribute are in [4. Compilation & Execution Instructions](./05-compilation-and-execution.md), [5. Example Commands](./06-example-commands.md), [6. Test Cases & Verification Script](./07-test-cases-and-verification.md), and [7. Contributing](./09-contributing.md) below; the macOS OpenSSL failure and its fixes are under [Known Issues](./10-known-issues.md).

Every compressed archive is self-contained, architecture-independent (all multi-byte integers are serialized in explicit little-endian), and embeds the metadata needed to decode plus the original file's SHA-256 digest. Two container formats share the identical 48-byte fixed prefix; only the codec_meta after it differs:

| Offset (Bytes)   | Size (Bytes)       | Field         | Type / Encoding                        | Description                                                                 |
| ---------------- | ------------------ | ------------- | -------------------------------------- | --------------------------------------------------------------------------- |
| 0                | 4                  | `magic`       | ASCII `"HUF1"` / `"HUF2"`              | Format identifier                                                           |
| 4                | 1                  | `version`     | `uint8_t`                              | Container version (1 = HUF1, 2 = HUF2; engines: v1/v2→HUF1, v3→HUF2)        |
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
