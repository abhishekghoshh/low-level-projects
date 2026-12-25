# 1. Compressed Binary File Format (`.huf`)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor with SHA-256 verification (Go standard library only — `crypto/sha256`). The Go implementation is **byte-identical** to the C version: archives produced by either binary decompress correctly in the other, and for the same input the archive bytes are exactly equal (verified by the cross-compat oracle in [06 · Test Cases](./07-test-cases-and-verification.md)).

### Why the directory structure looks like this

The layout follows the standard Go project layout (`cmd/` + `internal/`), mirroring the C layout's one-module-per-concern split:

```text
huffzip/
├── Makefile            # the ONLY build description (go build/test wrappers)
├── go.mod              # module huffzip (stdlib only, no dependencies)
├── README.md           # TOC only — links here, holds no prose
├── docs/               # ALL human documentation, one topic per file
│   ├── 01-…md          # file format (this file)
│   ├── 02-…md          # algorithm walkthrough
│   ├── 03-…md          # function reference + imported-functions glossary
│   ├── 04-…md          # build / platforms / releases
│   ├── 05-…md          # example commands
│   ├── 06-…md          # tests: ladder, unit, shell
│   ├── 07-…md          # diagnostics (race detector / pprof / perf)
│   ├── 08-…md          # contributing
│   └── 09-…md          # known issues
├── cmd/
│   └── huffzip/
│       ├── main.go     # wiring only: menu/CLI dispatch (no compression logic)
│       └── main_test.go
├── internal/           # private packages — one responsibility each
│   ├── ops/            # the three verbs: compress / decompress / verify
│   ├── header/         # .huf header serialization + strict validation
│   ├── bitstream/      # MSB-first buffered bit I/O
│   ├── huffman/        # deterministic min-heap, tree, code generation
│   ├── digest/         # SHA-256 helpers (files + streaming analysis)
│   ├── engine/         # pluggable codecs v1/v2/v3 + registry
│   └── util/           # little/big-endian serialization (encoding/binary)
├── tests/              # end-to-end shell verification suite
└── build/              # compiled binary (gitignored; never hand-edited)
```

Decisions behind it:

- **`cmd/huffzip/main.go` is wiring only:** argv/menu parsing and dispatch live there and nowhere else; all behavior is in the `internal/` packages, so unit tests exercise the library directly (mirrors the C version's `main.c` + `LIB_OBJS` split).
- **Package boundaries replace the header file:** the C version's single `include/huffzip.h` contract becomes each package's exported API (types + doc-commented functions). Unexported helpers (`nodeLess`, `generateCodesRec`, `encodeWithFastCodes`, …) are the Go equivalent of C's `static` functions — visible to the package's own tests, invisible to importers. The format constants live in `internal/header` next to the code that serializes them, so they cannot drift from the writer.
- **`internal/` keeps it private:** Go's `internal` rule makes the implementation non-importable outside this module — the same "library, not a public API" stance the C version took with its tests.
- **`internal/` split by concern, not by size:** header vs bitstream vs tree vs digest vs endian helpers each change for different reasons (and break differently), so each gets tested in isolation (`header_test.go`, `bitstream_test.go`, …).
- **`build/` is disposable:** `make clean` removes the binary and all test scratch; only `build/huffzip` is ever produced (Go builds are single-artifact, so no per-variant object trees are needed).

### Why the "header" is split this way

In C, `huffzip.h` was deliberately monolithic: format constants, wire structs, and all prototypes in lock-step so encoder and decoder could not drift. In Go the same guarantee comes from having **one** `internal/header` package own the constants (`Magic`, `Version`, `FixedSize`), the `Header` struct, `header.Write`, and `header.Read`: every byte of the format is produced and consumed by that one package. Callers (`ops`) never assemble header bytes by hand.

> New here? Start with [Theory](./01-theory.md) (what Huffman coding is and why we need it), then the [Contents](../README.md). Build (`make`), usage examples, the full test suite, and how to contribute are in [4. Compilation & Execution Instructions](./05-compilation-and-execution.md), [5. Example Commands](./06-example-commands.md), [6. Test Cases & Verification Script](./07-test-cases-and-verification.md), and [7. Contributing](./09-contributing.md) below; platform quirks are under [Known Issues](./10-known-issues.md).

Every compressed archive is self-contained, architecture-independent (all multi-byte integers are serialized in explicit little-endian), and embeds both the frequency table needed to rebuild the exact Huffman tree and the original file's SHA-256 digest.

Both container formats share the fixed 48-byte prefix below; only the codec-meta region and the version/magic differ (HUF1 vs HUF2). The table shows the HUF1 variant; the HUF2 differences follow it.

| Offset (Bytes)   | Size (Bytes)       | Field         | Type / Encoding                        | Description                                                                 |
| ---------------- | ------------------ | ------------- | -------------------------------------- | --------------------------------------------------------------------------- |
| 0                | 4                  | `magic`       | ASCII `"HUF1"` / `"HUF2"`              | Format identifier (`0x48 0x55 0x46 0x31` / `0x48 0x55 0x46 0x32`)            |
| 4                | 1                  | `version`     | `uint8_t`                              | Format version (1 = HUF1, 2 = HUF2; must match the magic)                   |
| 5                | 1                  | `padding_bits` | `uint8_t`                             | Unused trailing zero bits in the final payload byte (0–7)                   |
| 6                | 2                  | `symbol_count` | `uint16_t` (LE)                       | Number of distinct byte values present (0–256)                              |
| 8                | 8                  | `original_size` | `uint64_t` (LE)                      | Exact uncompressed byte count of the original file                          |
| 16               | 32                 | `sha256`      | `uint8_t[32]`                          | Raw 256-bit SHA-256 digest of the original input file                       |
| 48               | HUF1: `9 * symbol_count` · HUF2: 256 (0 if empty) | `codec_meta` | HUF1: repeated structs · HUF2: byte table | HUF1: sorted ascending by symbol: `uint8_t symbol` + `uint64_t freq` (LE). HUF2: dense `code_lengths[256]` (0 = absent, 1..56) |
| header           | Variable           | `payload`     | Bitstream (MSB-first)                  | Concatenated Huffman bit codes; final byte zero-padded on the right         |

Visual layout of one archive:

```mermaid
flowchart LR
    subgraph H["Fixed header — 48 bytes (shared)"]
        direction LR
        M["magic<br/>HUF1/HUF2 · 4 B"] --> V["version<br/>1 B"] --> P["padding_bits<br/>1 B"] --> C["symbol_count<br/>LE u16 · 2 B"] --> S["original_size<br/>LE u64 · 8 B"] --> D["sha256 digest<br/>32 B"]
    end
    H --> F1["HUF1 meta<br/>9 B × symbol_count<br/>symbol + LE freq, ascending"]
    H --> F2["HUF2 meta<br/>code_lengths[256] · 304 B total<br/>(omitted when empty: 48 B)"]
    F1 --> PL["payload<br/>MSB-first Huffman bits<br/>final byte zero-padded"]
    F2 --> PL
```

## Key Format Design Choices

- **Strict Header Validation:** On read, the decompressor verifies magic, version (cross-checked against the magic), `padding_bits` (0–7), `symbol_count` (0–256), and — for HUF1 — strictly ascending non-duplicate symbols, non-zero frequencies, and overflow-safe frequency summation (`sum(freq) == original_size`). For HUF2 it verifies every length ≤ 56, that the nonzero-length count equals `symbol_count`, that a single-symbol table has length exactly 1, and **exact integer Kraft equality** `\(\sum 2^{56-L} == 2^{56}\)` (over-subscribed and incomplete tables are rejected before any payload is decoded). Both formats also require zero-valued padding bits and exact EOF alignment with zero trailing garbage bytes.
- **HUF1 vs HUF2 trade-off:** HUF1 stores frequencies, letting the decoder rebuild the (freq, id)-ordered tree; its header scales with the alphabet (48 + 9·N, up to 2352 B). HUF2 stores canonical code *lengths* instead — a fixed 304 B (48 B empty) that wins outright on full-alphabet inputs (2352 B → 304 B) and loses slightly on tiny alphabets. Canonical codes (length asc, symbol asc) are derived from the lengths alone, so HUF2 decode needs no tree at all (12-bit LUT + range slow path). Lengths over 56 bits are clamped by `LimitCodeLengths`, which restores exact Kraft equality (deepen longest/lowest-frequency while over-subscribed; shorten highest-frequency while under-subscribed) so generated HUF2 bytes match the C reference exactly.
- **Empty & Single-Symbol Files:** A 0-byte file stores `symbol_count = 0`, `original_size = 0`, the SHA-256 of an empty input, and 0 payload bytes (HUF2 omits the length table entirely). A file with only 1 distinct byte value (e.g., `"AAAA"`) assigns that symbol the 1-bit code `0`, preventing zero-length-code infinite loops during decoding.
- **Deterministic Tree Reconstruction:** Because both encoder and decoder insert symbols in ascending byte order (0–255) and break frequency ties using a monotonically increasing unique node id, both sides construct the exact same tree on every platform and architecture.

[← Back to README](../README.md)
