# 2. Algorithm Walkthrough

[← Back to README](../README.md)

> New to Huffman coding itself? Read [Theory](./01-theory.md) first (what it is, why we need it, entropy/prefix-code foundations, and pseudocode). This page is the implementation walkthrough.

```mermaid
flowchart TB
    subgraph C["Compression — compress_file"]
        direction TB
        C1["Pass 1 · analyze_input_file<br/>stream 64 KiB chunks:<br/>freq[256] + size + SHA-256"] --> C2["build_huffman_tree<br/>BinaryHeap by (freq, id) (reversed `Ord`)"]
        C2 --> C3["generate_codes<br/>DFS: left=0, right=1"]
        C3 --> C4["pre-compute padding_bits<br/>(overflow-safe mod 8)"]
        C4 --> C5["write_header<br/>48 B + freq table"]
        C5 --> C6["rewind input · Pass 2<br/>BitWriter MSB-first"]
        C6 --> C7["flush + pad cross-check<br/>.huf archive"]
    end
    subgraph D["Decompression — decompress_file"]
        direction TB
        D1["read_header<br/>strict validation"] --> D2["rebuild identical tree<br/>from freq table"]
        D2 --> D3["BitReader decode<br/>walk 0=left / 1=right to leaf"]
        D3 --> D4["verify_clean_eof<br/>pad bits + no trailing bytes"]
        D4 --> D5["re-hash restored file<br/>constant-time compare vs header"]
        D5 --> D6{"hash match?"}
        D6 -- "yes" --> D7["PASSED"]
        D6 -- "no" --> D8["FAILED · exit 1"]
    end
    C7 -. "same .huf format" .-> D1
```

## Compression (Two-Pass Streaming)

1. **Pass 1 — Frequency Analysis & SHA-256:** Streams the input file in 64 KiB chunks, simultaneously counting occurrences of all 256 possible byte values (`freq[256]`), tracking `original_size`, and feeding bytes into the `sha2` crate's `Sha256` hasher.
2. **Deterministic Huffman Tree:** Inserts every byte with `freq[b] > 0` into a binary heap ordered by `(freq, id)`. Repeatedly extracts the two lowest-frequency nodes, merges them under a new internal parent node, and pushes the parent back until one root remains.
3. **Code Table Generation:** Performs a depth-first traversal (left = 0, right = 1) storing up to 255-bit codes per symbol (avoiding 64-bit integer overflow on pathological Fibonacci frequency distributions).
4. **Padding Pre-Computation & Header Write:** Computes `total_bits mod 8` directly from `freq[s]` and `code[s].length` so the complete header — including `padding_bits` — is written sequentially without needing to seek backward on the output stream.
5. **Pass 2 — Buffered Bitstream Encoding:** Seeks the input file back to offset 0 (`Seek`), reads 64 KiB chunks, writes each byte's Huffman code bits MSB-first into a 64 KiB `BitWriter`, and flushes the final zero-padded byte.

## Decompression & Integrity Verification

1. **Header Validation & Tree Rebuild:** Reads and validates all metadata fields and reconstructs the exact Huffman tree from `freq_table`.
2. **Buffered Bitstream Decoding:** Reads compressed bytes in 64 KiB chunks via `BitReader`. For each bit (0 = left, 1 = right), steps down the tree until reaching a leaf, writes the decoded byte to a 64 KiB output buffer, and resets to the root until `original_size` bytes are emitted.
3. **Strict Stream-End Check:** Verifies that the exact expected number of `padding_bits` remain in the final byte, all padding bits are 0, and no trailing unread bytes exist.
4. **Independent SHA-256 Check:** Flushes and closes the restored file, reads it back from disk in 64 KiB chunks to compute its SHA-256 hash via the `sha2` crate, and compares it against the stored header digest using a constant-time digest compare.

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

Tie-breaking by unique `id` is what makes the encoder's and decoder's trees byte-identical on every platform — see the unit tests in `src/huffman.rs` pinning exactly these codes.

## Engines v2/v3 (same bytes, faster paths)

The driver (`src/compress.rs`) is format-aware and delegates the hot paths to a pluggable [`HuffEngine`](../src/engine.rs) (feature-gated):

- **v1 (HUF1)** — the walkthrough above, unchanged: per-bit writes, pointer tree-walk reads.
- **v2 (HUF1, byte-identical)** — 4-way histogram Pass 1; packed `FastCode`s (≤64 bits, LSB-aligned) into a 64-bit MSB-aligned accumulator emitting BE words (register-local hot loop; >64-bit codes fall back to the full per-bit table; single-symbol streams are bulk zeros). Decode peeks a 12-bit LUT (4096×2 B) and falls back to a contiguous flat tree only for >12-bit codes. Every shift is bounded 0..63 (zero UB by construction, as in C).
- **v3 (HUF2, default)** — tree depths become canonical code lengths (capped at 56 bits with exact Kraft equality restored by `limit_code_lengths`); codes are assigned canonically (length asc, symbol asc) and encoded with v2's packed path. Decode is treeless: the 12-bit LUT covers short codes, longer (13..56-bit) codes range- compare against `first_code`/`bl_count`/`first_sym` tables. HUF2's header validation rejects any non-Kraft-exact length table before a single payload bit is read (see [01 · File Format](./02-file-format.md)).

[← Back to README](../README.md)
