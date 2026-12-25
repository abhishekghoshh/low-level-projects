# 2. Algorithm Walkthrough

[← Back to README](../README.md)

> New to Huffman coding itself? Read [Theory](./01-theory.md) first (what it is, why we need it, entropy/prefix-code foundations, and pseudocode). This page is the implementation walkthrough.

```mermaid
flowchart TB
    subgraph C["Compression — ops.CompressFile"]
        direction TB
        C1["Pass 1 · digest.Analyze<br/>stream 64 KiB chunks:<br/>freq[256] + size + SHA-256"] --> C2["huffman.Build<br/>min-heap by (freq, id)"]
        C2 --> C3["huffman.GenerateCodes<br/>DFS: left=0, right=1"]
        C3 --> C4["pre-compute padding_bits<br/>(overflow-safe mod 8)"]
        C4 --> C5["header.Write<br/>48 B + freq table"]
        C5 --> C6["reopen input · Pass 2<br/>bitstream.Writer MSB-first"]
        C6 --> C7["flush + pad cross-check<br/>.huf archive"]
    end
    subgraph D["Decompression — ops.DecompressFile"]
        direction TB
        D1["header.Read<br/>strict validation"] --> D2["rebuild identical tree<br/>from freq table"]
        D2 --> D3["bitstream.Reader decode<br/>walk 0=left / 1=right to leaf"]
        D3 --> D4["VerifyCleanEOF<br/>pad bits + no trailing bytes"]
        D4 --> D5["re-hash restored file<br/>ConstantTimeCompare vs header"]
        D5 --> D6{"hash match?"}
        D6 -- "yes" --> D7["PASSED"]
        D6 -- "no" --> D8["FAILED · exit 1"]
    end
    C7 -. "same .huf format" .-> D1
```

## Compression (Two-Pass Streaming, engine-delegated)

The driver (`ops.CompressFileWithEngine`) owns the container pipeline; the selected engine (`internal/engine`) supplies Pass 1 (analyze) and Pass 2 (encode) callbacks. All engines build the same deterministic tree, so HUF1 output (v1/v2) is byte-identical and HUF2 lengths derive from that tree's depths.

1. **Pass 1 — Frequency Analysis & SHA-256:** Streams the input file in 64 KiB chunks (engine `Analyze`: `digest.Analyze`, or the 4-way `digest.AnalyzeV2` for v2/v3), simultaneously counting occurrences of all 256 possible byte values (`freq[256]`), tracking `original_size`, and feeding bytes into the standard library's SHA-256 (`crypto/sha256`).
2. **Deterministic Huffman Tree:** Inserts every byte with `freq[b] > 0` into a `container/heap` min-heap ordered by `(freq, id)` (`huffman.Build`). Repeatedly extracts the two lowest-frequency nodes, merges them under a new internal parent node, and pushes the parent back until one root remains.
3. **Header Preparation:** `header.PrepareHeader` measures lengths — HUF1 from `GenerateCodes` (DFS left=0/right=1, up to 255-bit codes, immune to 64-bit overflow), HUF2 from tree depths (`ExtractDepths`), clamped to 56 bits by `LimitCodeLengths` with exact Kraft equality — then pre-computes `padding_bits` mod 8 so the header is written sequentially.
4. **Pass 2 — Engine Encoding:** The input is rewound (`Seek`, as in C's `fseek`) and streamed through the engine's encoder: v1 writes bit-by-bit via `bitstream.Writer`; v2 packs codes into `FastCode`s and emits through the 64-bit accumulator (single-symbol bulk path; >64-bit mixed fallback); v3 emits canonical packed codes derived from the HUF2 lengths. All three produce MSB-first payload bytes (identical bit order).

## Decompression & Integrity Verification

1. **Header Validation & Engine Resolution:** `header.Read` validates the archive (HUF1 freq table or HUF2 lengths + exact Kraft). The driver then resolves the decoder: an explicitly requested engine must speak the detected format (strict mode — clean failure with guidance, no output created); otherwise the newest registered compatible engine decodes (auto mode; the interactive menu always uses it).
2. **Buffered Bitstream Decoding:** HUF1 rebuilds the exact tree from `freq_table` and decodes through the engine (v1: per-bit pointer walk; v2: 12-bit LUT + flat-array fallback). HUF2 is treeless (v3): ≤12-bit codes decode from the canonical LUT, 13..56-bit codes compare the accumulator window against `first_code`/`bl_count` ranges. Output streams in 64 KiB chunks until `original_size` bytes emit.
3. **Strict Stream-End Check:** Verifies that the exact expected number of `padding_bits` remain in the final byte, all padding bits are 0, and no trailing unread bytes exist (`VerifyCleanEOF` / `VerifyCleanEOF64`).
4. **Independent SHA-256 Check:** Flushes and closes the restored file, reads it back from disk in 64 KiB chunks to compute its SHA-256 hash (`digest.FileSHA256`), and compares it against the stored header digest using constant-time `crypto/subtle.ConstantTimeCompare`. On mismatch the restored file is also removed (see [Known Issues](./10-known-issues.md)): a failed decompression never leaves its output behind.

How the deterministic tree is built (example `a=5, b=2, c=1, d=1`; ids are the byte values, internal ids start at 256):

```mermaid
flowchart TB
    subgraph Heap["Min-heap by (freq, id) — repeated pop-two / merge / push"]
        direction LR
        H1["c(1,99) · d(1,100)<br/>pop two minima"] --> H2["merge → X(2,256)"]
        H2 --> H3["heap: b(2,98) · X(2,256)<br/>pop two minima"]
        H3 --> H4["merge → Y(4,257)"]
        H4 --> H5["heap: Y(4,257) · a(5,97)<br/>pop two minima"]
        H5 --> H6["merge → root(9,258)"]
    end
    subgraph Tree["Resulting tree — codes: a=1, b=00, c=010, d=011"]
        direction TB
        R["root · 9<br/>(id 258)"]
        R -- "0" --> Y["Y · 4<br/>(id 257)"]
        R -- "1" --> A["a · 5"]
        Y -- "0" --> B["b · 2"]
        Y -- "1" --> X["X · 2<br/>(id 256)"]
        X -- "0" --> Cc["c · 1"]
        X -- "1" --> Dd["d · 1"]
    end
    H6 --> R
```

Tie-breaking by unique `id` is what makes the encoder's and decoder's trees byte-identical on every platform — see the unit test in `internal/huffman/huffman_test.go` (`TestDeterministicCodesABCD`) pinning exactly these codes.

[← Back to README](../README.md)
