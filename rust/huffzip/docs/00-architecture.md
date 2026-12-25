# Architecture (comprehensive)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor CLI in **Rust** — a faithful port of `c/huffzip` (same `.huf` formats HUF1/HUF2, byte-identical output per engine; cross-language archives verified by oracle tests). Three pluggable engines (v1/v2 → HUF1, v3 → HUF2) mirror C's `HuffEngine` registry and are Cargo-feature gated. Theory: [00 · Theory](./01-theory.md); wire format: [01 · File Format](./02-file-format.md); mechanics: [02 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).

---

## 1. Why Huffman, in one paragraph

Fixed 8-bit coding wastes bits on rare byte values; Huffman coding assigns short codes to frequent symbols and long codes to rare ones, achieving minimum expected length \(L\) for a prefix code (\(H \le L < H+1\), \(H\) = entropy). Lossless, and the entropy core of DEFLATE/JPEG/PNG/MP3. Huffzip codes bytes directly: random data gains nothing but still round-trips (header aside). See [00 · Theory](./01-theory.md) for entropy, Kraft feasibility, and the worked example (`a=5,b=2,c=1,d=1` → codes `1, 00, 010, 011`).

## 2. System overview

Library/binary split: `src/lib.rs` exposes every module except the `main.rs` wiring (C `LIB_OBJS` parity), so tests exercise the real API without spawning the binary — and integration tests also drive the binary end-to-end. The pipeline is two streaming passes with a deterministic canonical tree between them; the archive carries its own frequency table + SHA-256.

```mermaid
flowchart TB
    subgraph BIN["src/main.rs — CLI only"]
        M["args · dispatch<br/>compress / decompress / verify"]
    end
    subgraph LIB["src/lib.rs — library surface"]
        COMP["compress.rs<br/>two-pass pipeline"]
        HUFF["huffman.rs<br/>heap · tree · codes"]
        HDR["header.rs<br/>.huf format + validation"]
        BITS["bitstream.rs<br/>MSB-first bit I/O"]
        SHA["sha256.rs<br/>sha2-crate digest"]
        ENG["engine.rs · engine_v1/v2/v3.rs<br/>registry + codecs"]
        ERR["error.rs<br/>Error enum"]
        UTIL["util.rs<br/>shared helpers"]
    end
    M --> COMP
    M --> ENG
    COMP --> ENG
    COMP --> HUFF
    COMP --> HDR
    COMP --> BITS
    COMP --> SHA
    COMP --> ERR
    HDR --> UTIL
```

## 3. Module map

| Module | Owns | Key entry points |
|--------|------|------------------|
| CLI | `src/main.rs` | arg parsing, mode dispatch, exit codes; no compression logic |
| Surface | `src/lib.rs` | module re-exports + format constants (`HUFF_MAGIC`/`HUFF_MAGIC_V1`=`HUF1`, `HUFF_MAGIC_V2`=`HUF2`, `HUFF_FMT_HUF1=1`, `HUFF_FMT_HUF2=2`, `HUF2_MAX_CODE_BITS=56`, `FIXED_HDR_SIZE=48`, `MAX_SYMBOLS=256`, `MAX_TREE_NODES=511`, `MAX_CODE_LEN=255`, `IO_BUFFER_SIZE=64 KiB`, `SHA256_LEN=32`, `MAX_PATH_LEN=4096`, `MAX_ENGINES=16`) |
| Pipeline | `src/compress.rs` | streaming two-pass compress / decode orchestration; partial-output removal on failure |
| Tree/codes | `src/huffman.rs` | frequency table, deterministic min-heap by `(freq, id)`, canonical tree, code generation (DFS left=0/right=1, codes ≤255 bits) |
| Header | `src/header.rs` | HUF1 + HUF2 read/write (`write_header`, `read_header`, `huff_header_byte_size`, `huff_prepare_header`) with strict validation (magic/version cross-check, padding 0–7, symbol count, HUF1 ascending-unique/nonzero/`Σfreq==original_size`, HUF2 ≤56/active-count/single-len-1/exact Kraft) |
| Bit I/O | `src/bitstream.rs` | MSB-first buffered writer/reader over `Read`/`Write` (64 KiB) + 64-bit accumulator writer/reader (`BitWriter64`/`BitReader64`, BE words) for v2/v3; final-byte zero padding, clean-EOF audit |
| Engines | `src/engine.rs`, `engine_v1.rs`, `engine_v2.rs`, `engine_v3.rs` | pluggable `HuffEngine` registry (`builtin_engines`, `find_engine`, `default_engine`, `best_engine_for_format`, `print_engines`); v1 baseline HUF1, v2 optimized HUF1 (packed codes, 64-bit accumulator, 12-bit LUT + flat fallback), v3 canonical HUF2 (treeless decode); Cargo features `v1`/`v2`/`v3` plug engines in/out |
| Digest | `src/sha256.rs` | SHA-256 via the single `sha2` dependency (mirrors C's OpenSSL role); `analyze_input` + 4-way `analyze_input_v2` |
| Errors | `src/error.rs` | single hand-rolled `Error` enum + `Result` alias threaded everywhere (no thiserror) |
| Endian/helpers | `src/util.rs` | explicit `to_le_bytes`/`from_le_bytes` serialization (no transmute/struct aliasing), shared helpers |

Module-for-module with C (`compress`≈`compress.c`, `huffman`≈`huffman.c`, `header`≈`header.c`, `bitstream`≈ `bitstream.c`, `sha256`≈`sha256.c`, `util`≈`util.c`, `engine`≈`engine.c`, `engine_v1/v2/v3`≈`engine_v1/v2/v3.c`) plus two Rust-idiomatic additions: `error.rs` (one error type for the whole crate) and the `lib.rs`/`main.rs` split (the `LIB_OBJS` contract, with the compiler enforcing what C enforced by Makefile discipline).

## 4. The `.huf` format (identical to C)

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 4 B | `magic` | ASCII `"HUF1"` (`HUFF_MAGIC_V1`) or `"HUF2"` (`HUFF_MAGIC_V2`) |
| 4 | 1 B | `version` | 1 = HUF1, 2 = HUF2 (`HUFF_FMT_HUF1`/`HUFF_FMT_HUF2`) |
| 5 | 1 B | `padding_bits` | unused trailing bits in final payload byte (0–7) |
| 6 | 2 B | `symbol_count` | distinct byte values (0–256), LE |
| 8 | 8 B | `original_size` | exact uncompressed size, LE |
| 16 | 32 B | `sha256` | digest of the original input (`SHA256_LEN`) |
| 48 (HUF1) | 9 B × N | `freq_table` | symbol (1 B) + freq (LE u64), ascending (48+9N ≤ 2352 B) |
| 48 (HUF2) | 256 B (0 if empty) | `code_lengths` | dense lengths 0/1..56 (304 B header; 48 B empty) |
| after meta | var | `payload` | MSB-first Huffman/canonical bits; final byte zero-padded |

`FIXED_HDR_SIZE=48` precedes the format's codec_meta. HUF2 trades a fixed 256 B table for dropping per-symbol frequencies: on full-alphabet files the header shrinks 2,352 B → 304 B (−87%); on tiny files (<28 symbols) HUF1's sparse table is smaller. Edge cases are format-level: empty input → `symbol_count=0`, zero payload; single-symbol input → 1-bit code `0`. Padding is **pre-computed** from \(\sum f_s \cdot \ell_s \bmod 8\) so the header is written in one forward pass. Full layout + validation: [01 · File Format](./02-file-format.md).

## 5. Pipelines

### Compress (two-pass streaming)

```mermaid
flowchart TB
    A["Pass 1 · analyze<br/>64 KiB chunks: freq[256] + size + SHA-256"]
      --> B["huffman tree build<br/>min-heap by (freq, id) — total order"]
      --> C["code generation<br/>DFS left=0 right=1 (≤255-bit codes)"]
      --> D["pre-compute padding_bits<br/>Σf·ℓ mod 8"]
      --> E["header write<br/>48 B + freq table"]
      --> F["seek/re-read · Pass 2<br/>bitstream MSB-first emit"]
      --> G["flush + pad cross-check"]
```

### Decompress + verify

```mermaid
flowchart TB
    A["header read<br/>strict validation"] --> B["rebuild identical tree<br/>from freq table"]
    B --> C["bitstream decode<br/>walk 0=left / 1=right to leaf"]
    C --> D["clean-EOF audit<br/>exact pad · no trailing bytes"]
    D --> E["re-hash restored file<br/>compare vs header digest"]
    E --> F{"match?"}
    F -->|yes| G["PASSED"]
    F -->|no| H["FAILED · Err"]
```

### Determinism (the load-bearing invariant)

Ties are broken by a unique monotonic `id` (leaves: byte value; internal nodes: 256, 257, …), making heap order **total** — the tree is a pure function of the frequency table, byte-identical on every platform. This is what lets Rust-produced archives verify against C/Go known-answer vectors (`tests/oracle.rs`) and vice versa. Any byte-changing format edit bumps `HUFF_VERSION`.

## 6. Error handling & integrity

- **Errors are values:** one `Error` enum (`src/error.rs`) returned through `Result` everywhere; `?` propagation; partial outputs removed on failure paths. Corrupt input is a clean rejection — never a panic, never silent garbage.
- **Corruption detection (three layers):** strict header validation, clean-EOF/padding audit, independent SHA-256 re-hash of the restored file.
- **Overflow safety:** size/frequency accumulation checked; codes are bit vectors (≤255 bits), so Fibonacci distributions can't overflow.
- **No `unsafe` in the pipeline:** ownership/borrowing replace C's manual free discipline (no `free_huffman_tree` analogue); the only FFI-free pure-Rust surface keeps the crate auditable and portable.

## 7. Build & test architecture

- **Cargo** (`Cargo.toml`): a single dependency, `sha2 = "0.10"` (pure-Rust SHA-256, mirroring C's OpenSSL role); engine features `v1`/`v2`/`v3` (`default` = all) add no dependencies. `Makefile` wraps `cargo build/test/clippy/fmt` targets and wires `FEATURES=` for plug-out builds (`make plugout-check`). `cargo build` must be warning-free; `cargo clippy -- -D warnings` and `cargo fmt --check` are gates (§6 docs).
- **Test ladder:** unit tests in-module (`#[cfg(test)]`) per module → `tests/integration.rs` (round-trips: empty · minimal · repetitive · large · binary · random · corrupt · tampered) → `tests/cli.rs` (real binary, exit codes) → `tests/oracle.rs` (cross-language known-answer vectors byte-compared against the C reference format). Known-answer vectors are machine-verified, never hand-copied hex.
- **Diagnostics (§7 docs):** clean-build benchmarks/`cargo bench` where applicable; never profile a debug-assertions build and call it representative.

## 8. Key design decisions

- **Format parity with C** — same header layout, canonical codes, tie-breaking, padding rule; oracle tests pin interoperability.
- **Streaming, bounded memory** — `IO_BUFFER_SIZE=64 KiB` throughout; memory O(alphabet), never O(file size). Input read twice (count, then emit) via seekable file handles.
- **Decoder re-derives the tree** from stored frequencies — smaller archives; determinism (§5) is load-bearing.
- **Explicit little-endian encoding** — `to_le_bytes`/`from_le_bytes` (and `put_u64_be`/`get_u64_be` for v2/v3 bitstream words) everywhere; no transmute, no struct aliasing; portable by construction.
- **Single `sha2` dependency** — mirrors C's OpenSSL role (SHA-256 is a support need here, not the learning target); zero `unsafe` elsewhere in the crate.
- **Treeless HUF2 decode** — canonical `first_code`/`bl_count`/ `first_sym` tables + a 12-bit LUT; no tree is built to decode HUF2.
- **Library/binary split enforced by the compiler** — `lib.rs` vs `main.rs` is the `LIB_OBJS` contract; `main.rs` only wires.
- **Accepted limits (same as C):** high-entropy data gains nothing; per-symbol independence; header overhead on tiny inputs; ≤1 bit/symbol integer-length penalty vs entropy.

[← Back to README](../README.md)
