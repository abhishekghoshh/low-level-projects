# Architecture (comprehensive)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor CLI in **C23** — the reference implementation the Go and Rust ports in this workspace mirror byte-for-byte. Theory (entropy, prefix codes, Kraft, optimality): [00 · Theory](./01-theory.md); wire format: [01 · Compressed Binary File Format](./02-file-format.md); mechanics: [02 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).

---

## 1. Why Huffman, in one paragraph

A file is a stream of byte symbols. Fixed 8-bit coding wastes bits on rare symbols; Huffman coding (1952) assigns short codes to frequent symbols and long codes to rare ones, achieving the minimum expected code length \(L\) for any prefix code, where entropy \(H = -\sum p_i \log_2 p_i \le L < H+1\) is the floor. It is lossless, and it is the entropy-coding core inside DEFLATE/gzip, JPEG, PNG, and MP3. Huffzip implements it directly on bytes: frequent byte → few bits, rare byte → many bits, random data → no gain (but still round-trips correctly, header aside).

## 2. System overview

Single binary, two streaming passes over the input. `main.c` is CLI-only; all behavior lives in library modules linked into unit tests (everything except `main.c`). The public contract is one header, `include/huffzip.h` — format constants, wire structs (`HuffHeader`, `HuffmanCode`), and every prototype in lock-step, because encoder and decoder must never drift apart.

```mermaid
flowchart TB
    subgraph CLI["src/main.c — wiring only"]
        M["argv parse · dispatch<br/>compress / decompress / verify"]
    end
    subgraph CORE["Library modules (src/)"]
        COMP["compress.c<br/>two-pass pipeline driver"]
        HUFF["huffman.c<br/>heap · tree · codes"]
        HDR["header.c<br/>.huf format + validation"]
        BITS["bitstream.c<br/>MSB-first bit I/O"]
        SHA["sha256.c<br/>EVP digest helpers"]
        UTIL["util.c<br/>LE serialization"]
    end
    M --> COMP
    COMP --> HUFF
    COMP --> HDR
    COMP --> BITS
    COMP --> SHA
    HDR --> UTIL
```

## 3. Module map

| Module | Owns | Key entry points |
|--------|------|------------------|
| CLI | `src/main.c` | argv/menu parsing, mode dispatch, exit codes; **no** compression logic |
| Pipeline | `src/compress.c` | format-aware driver: `compress_file_with_engine`, `decompress_file_ex` (auto/strict), `verify_decompressed_file`; two-pass orchestration, padding pre-computation, partial-output cleanup |
| Engines | `src/engine.c`, `engine_v1.c`, `engine_v2.c`, `engine_v3.c` | pluggable `HuffEngine` registry (v1/v2→HUF1 byte-identical, v3→HUF2 canonical); 64-bit accumulator, packed codes, 12-bit LUT + flat/treeless fallback; `-DENABLE_ENGINE_VN=0` plug-out |
| Tree/codes | `src/huffman.c` | deterministic min-heap ordered by `(freq, id)`, tree build, code generation (DFS left=0/right=1, codes ≤255 bits as bit arrays) |
| Header | `src/header.c` | `.huf` serialization + **strict validation** on read (magic, version, padding 0–7, symbol count 0–256, ascending unique symbols, nonzero freqs, overflow-safe `Σfreq == original_size`, zero padding bits, exact EOF) |
| Bit I/O | `src/bitstream.c` | MSB-first buffered `BitWriter`/`BitReader` (64 KiB), final-byte zero padding, `bitreader_verify_clean_eof` |
| Digest | `src/sha256.c` | OpenSSL EVP SHA-256 helpers: `compute_file_sha256`, `analyze_input_file` (freq + size + hash in one streaming pass), `print_sha256_hex` |
| Endian | `src/util.c` | `put_u16_le`/`put_u64_le`/`get_u16_le`/`get_u64_le` — explicit shift/mask, never struct aliasing |
| Contract | `include/huffzip.h` | `HUFF_MAGIC`, `FIXED_HDR_SIZE`, `HuffHeader`, `HuffmanCode`, `HuffmanNode`, all prototypes (grouped by module with banners) |

## 4. The `.huf` format (what the archive carries)

Self-contained and architecture-independent: all multi-byte integers are explicit little-endian, and the archive embeds everything needed to rebuild the *identical* tree plus an integrity digest.

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 4 B | `magic` | ASCII `"HUF1"` |
| 4 | 1 B | `version` | currently 1 |
| 5 | 1 B | `padding_bits` | unused trailing bits in final payload byte (0–7) |
| 6 | 2 B | `symbol_count` | distinct byte values (0–256), LE |
| 8 | 8 B | `original_size` | exact uncompressed size, LE |
| 16 | 32 B | `sha256` | digest of the original input |
| 48 | 9 B × N | `freq_table` | symbol (1 B) + freq (LE u64), ascending symbol order |
| 48+9N | var | `payload` | MSB-first concatenated Huffman codes; final byte zero-padded |

**Edge cases are format-level, not code-level:** empty input → `symbol_count=0`, 0 payload bytes; single-symbol input (e.g. `"AAAA"`) → that symbol gets the 1-bit code `0` (a zero-length code would loop forever on decode). Padding is **pre-computed** from \(\sum f_s \cdot \ell_s \bmod 8\) so the header — padding included — is written in one forward pass with no backward seek.

## 5. Pipelines

### Compress (two-pass streaming)

```mermaid
flowchart TB
    A["Pass 1 · analyze_input_file<br/>64 KiB chunks: freq[256] + size + SHA-256"]
      --> B["build_huffman_tree<br/>min-heap by (freq, id)"]
      --> C["generate_codes<br/>DFS left=0 right=1 (≤255-bit codes)"]
      --> D["pre-compute padding_bits<br/>overflow-safe Σf·ℓ mod 8"]
      --> E["write_header<br/>48 B + freq table"]
      --> F["rewind · Pass 2<br/>BitWriter MSB-first, 64 KiB buffered"]
      --> G["flush + pad cross-check<br/>.huf archive"]
```

### Decompress + verify

```mermaid
flowchart TB
    A["read_header<br/>strict validation"] --> B["rebuild identical tree<br/>from freq table"]
    B --> C["BitReader decode<br/>walk 0=left / 1=right to leaf"]
    C --> D["verify_clean_eof<br/>exact pad bits · no trailing bytes"]
    D --> E["re-hash restored file<br/>CRYPTO_memcmp vs header digest"]
    E --> F{"hash match?"}
    F -->|yes| G["PASSED"]
    F -->|no| H["FAILED · exit 1"]
```

### Why the tree is deterministic (the load-bearing invariant)

Equal frequencies are common. Ordering a heap purely by frequency lets insertion history/array layout decide merges — encoder and decoder could then build *different* trees from the same table and garble the stream. Huffzip breaks every tie with a monotonically increasing unique `id` (leaves: byte value; internal nodes: 256, 257, …), making the order **total**: the tree is a pure function of the frequency table, identical on every platform/compiler. Pinned verbatim by `tests/test_huffman.c` (`a=5,b=2,c=1,d=1` → `a=1, b=00, c=010, d=011`, \(L=15/9\approx1.67\) vs \(H\approx1.66\) bits/symbol).

## 6. Error handling & integrity

- **Corruption is detected, never silently mis-decoded:** header field validation, exact padding/EOF audit (no trailing garbage), and an independent SHA-256 re-hash of the restored file compared in constant time (`CRYPTO_memcmp`).
- **Errors:** one clear `Error: …` line to stderr, nonzero exit, partial outputs removed (`remove()`), cleanup on every path (`goto cleanup` in multi-resource functions). No `abort()` on user/input errors.
- **Overflow safety:** frequency summation and size accumulation are guarded (`> UINT64_MAX - n` style); codes are bit arrays (≤255 bits), so pathological Fibonacci frequency distributions cannot overflow a 64-bit code integer — the classic Huffman trap.

## 7. Build & test architecture

- **Makefile is the only build description**, with OpenSSL auto-detection (`pkg-config` → distro/Homebrew prefixes → bare `-lssl -lcrypto`); `make` alone works on Linux (glibc **and** Alpine/musl), macOS, and MSYS2/MinGW64. (macOS trap: Apple `gcc` is clang and won't find Homebrew OpenSSL without the detection — documented in §9.) C23, `-O2 -Wall -Wextra -Wpedantic`, **warning-free** — a new warning is a regression, never suppressed.
- **Test ladder (§6):** unit binary per module (`test_huffman`, `test_header`, `test_bitstream`, `test_util` — `LIB_OBJS` = everything except `main.c`) → quick round-trip → integration suite on the real binary (empty · minimal · repetitive · large · binary · random · corrupt-mid-payload · tampered-output; ends `ALL TESTS PASSED!`) → diagnostics in three never-mixed binaries: `huffzip_san` (ASan/UBSan), `huffzip_vg` (Valgrind/`leaks`), `huffzip_perf` (perf/FlameGraphs). Known-answer vectors are machine-verified (`shasum`/`hashlib`), never hand-copied.
- **Determinism is tested, not assumed:** old-vs-new output is byte-compared (`cmp` silent) before internal changes merge; any byte-changing format edit bumps the version constant loudly.

## 8. Key design decisions

- **Streaming in fixed 64 KiB chunks** — the input is read twice, never loaded whole; memory is O(alphabet), not O(input).
- **Decoder re-derives the tree** instead of storing it — smaller archives, and exactly why determinism (§5) is load-bearing.
- **Pre-computed padding** — header written in one forward pass; encoder cross-checks the flushed padding against the prediction.
- **Explicit little-endian serialization** (shift/mask in `util.c`) — portable format by construction, zero struct aliasing.
- **Single public header** (`huffzip.h`) — one contract for encoder/decoder; `static` helpers never leak into it.
- **One module per concern, CLI-only `main.c`** — header/tree/ bitstream/crypto change for different reasons and break differently, so each is tested in isolation.
- **Known limits (accepted, documented):** high-entropy data gains nothing (output ≈ input + header); per-symbol independence can't exploit repeated substrings (that's LZ77's job — real codecs pair the two); header overhead (48 B + 9 B/symbol) can dwarf tiny inputs; whole-bit lengths leave up to ~1 bit/symbol vs entropy (arithmetic coding's territory, deliberately out of scope).

[← Back to README](../README.md)
