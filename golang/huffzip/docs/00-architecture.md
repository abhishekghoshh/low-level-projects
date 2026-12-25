# Architecture (comprehensive)

[← Back to README](../README.md)

Lossless Huffman file compressor/decompressor CLI in **Go** — a faithful port of `c/huffzip` with full feature parity: the same pluggable engines (v1 baseline / v2 optimized HUF1 / v3 canonical HUF2), the same container formats, byte-identical archives, and the same CLI/menu behavior (Go-produced archives decompress in C and vice versa). Theory: [00 · Theory](./01-theory.md); wire format: [01 · File Format](./02-file-format.md); mechanics: [02 · Algorithm Walkthrough](./03-algorithm-walkthrough.md).

---

## 1. Why Huffman, in one paragraph

Fixed 8-bit coding wastes bits on rare byte values; Huffman coding assigns short codes to frequent symbols and long codes to rare ones, achieving minimum expected length \(L\) for a prefix code (\(H \le L < H+1\), \(H\) = entropy). Lossless, and the entropy core of DEFLATE/JPEG/PNG/MP3. Huffzip codes bytes directly: random data gains nothing but still round-trips (header aside). See [00 · Theory](./01-theory.md) for entropy, Kraft feasibility, and the worked example (`a=5,b=2,c=1,d=1` → codes `1, 00, 010, 011`).

## 2. System overview

`cmd/huffzip/main.go` is CLI-only (flags, dispatch, exit codes). All behavior lives in `internal/` packages — one per concern, mirroring the C modules — each independently unit-testable without the binary. The pipeline is two streaming passes with a deterministic canonical tree between them; the archive carries its own frequency table + SHA-256, so decompression needs nothing but the `.huf` file.

```mermaid
flowchart TB
    subgraph CLI["cmd/huffzip/main.go — wiring only"]
        M["flags · dispatch<br/>compress / decompress / verify"]
    end
    subgraph PKG["internal/ — one package per concern"]
        OPS["ops<br/>format-aware container driver"]
        ENG["engine<br/>v1/v2/v3 registry + codecs"]
        HUFF["huffman<br/>heap · tree · codes · depths"]
        HDR["header<br/>HUF1+HUF2 + validation"]
        BITS["bitstream<br/>per-bit + 64-bit accum I/O"]
        DIG["digest<br/>SHA-256 (stdlib)"]
        UTIL["util<br/>LE + BE serialization"]
    end
    M --> OPS
    OPS --> ENG
    OPS --> HUFF
    OPS --> HDR
    ENG --> BITS
    ENG --> DIG
    HDR --> UTIL
```

## 3. Module map

| Package | Owns | Key entry points |
|---------|------|------------------|
| CLI | `cmd/huffzip/main.go` | flags/menu, mode dispatch, exit codes; no compression logic (`main_test.go` covers CLI behavior) |
| Pipeline | `internal/ops` (`ioBufferSize=64 KiB`) | `CompressFile`/`CompressFileWithEngine`, `DecompressFile`/`DecompressFileEx`/`DecompressFileWithEngine`, `VerifyDecompressedFile` — the format-aware driver verbs; engine resolution by detected format, streaming orchestration, partial-output cleanup on failure |
| Engines | `internal/engine` | `Engine` (name/description/format + analyze/encode/decode callbacks) for v1/v2/v3; `RegisterEngine`/`FindEngine`/`BestEngineForFormat`/`DefaultEngine`/`PrintEngines` registry; `BuildFastCodes`/`BuildFlatTree`/`FillLUT` (v2 tables) and `BuildCanonicalTable`/`FillCanonicalLUT` (v3 tables); build-tag plug-out (`no_engine_vN`) |
| Tree/codes | `internal/huffman` | `Build(freq *[256]uint64) *Node` — deterministic min-heap by `(freq, id)`; `GenerateCodes(root) [256]Code` — DFS left=0/right=1, codes as bit slices (≤255 bits, no int overflow); `ExtractDepths`/`LimitCodeLengths` — HUF2 length extraction + Kraft-exact 56-bit limiting; `MaxSymbols=256` |
| Header | `internal/header` | `Header` struct (`FmtHUF1`/`FmtHUF2`, `Freq` + `CodeLengths`), `Write(w, hdr)`, `Read(*bufio.Reader)` dispatching on magic with strict validation (HUF1: magic/version/padding/symbol count/ascending-unique/nonzero freqs/`Σfreq==original_size`; HUF2: length ≤56, active count, single-symbol=1, exact Kraft `Σ2^(56−L)==2^56`); `ByteSize`, `PrepareHeader` (HUF1 codes / HUF2 limited depths + pre-computed padding); `ErrInvalidArchive` |
| Bit I/O | `internal/bitstream` | `NewWriter`/`NewReader` — per-bit MSB-first buffered (64 KiB), clean-EOF audit; `NewWriter64`/`NewReader64` — 64-bit MSB accumulator with bulk refill + clean-EOF64 audit (v2/v3 fast paths); `ErrIO` |
| Digest | `internal/digest` | `FileSHA256(path)`, `Analyze(r, &freq)` (single-table histogram) and `AnalyzeV2(r, &freq)` (4-way histograms, v2/v3), `Hex(sum)` — stdlib `crypto/sha256` |
| Endian | `internal/util` | `PutUint16LE/PutUint64LE/GetUint16LE/GetUint64LE` + `PutUint64BE/GetUint64BE` (v2/v3 word flushing) — explicit byte shifts, committed format |

This mirrors C module-for-module (`ops`≈`compress.c`, `engine`≈`engine.c`+`engine_v1/v2/v3.c`, `huffman`≈`huffman.c`, `header`≈`header.c`, `bitstream`≈`bitstream.c`, `digest`≈`sha256.c`, `util`≈`util.c`) with two idiomatic deltas: SHA-256 comes from the stdlib instead of OpenSSL EVP, and ownership/GC replace manual free discipline (no `free_huffman_tree` equivalent needed). The C compile-time `-DENABLE_ENGINE_VN=0` switches become Go build tags (`no_engine_v1`/`no_engine_v2`/`no_engine_v3`, wired through the Makefile's `ENGINES_VN` switches); the default falls back to the newest remaining registered engine exactly as in C.

## 4. The `.huf` format (identical to C)

Both formats share the fixed 48-byte prefix; only `codec_meta` differs:

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 4 B | `magic` | ASCII `"HUF1"` (v1/v2) or `"HUF2"` (v3) |
| 4 | 1 B | `version` | 1 for HUF1, 2 for HUF2 (must match magic) |
| 5 | 1 B | `padding_bits` | unused trailing bits in final payload byte (0–7) |
| 6 | 2 B | `symbol_count` | distinct byte values (0–256), LE |
| 8 | 8 B | `original_size` | exact uncompressed size, LE |
| 16 | 32 B | `sha256` | digest of the original input |
| 48 | HUF1: 9 B × N · HUF2: 256 B | `codec_meta` | HUF1: symbol+freq entries ascending (48+9N ≤ 2352 B). HUF2: dense `code_lengths[256]` (304 B; 48 B for empty files) |
| header | var | `payload` | MSB-first Huffman bits; final byte zero-padded |

Edge cases are format-level: empty input → `symbol_count=0`, zero payload; single-symbol input → 1-bit code `0` (zero-length codes would loop forever). Padding is **pre-computed** from \(\sum f_s \cdot \ell_s \bmod 8\) so the header is written in one forward pass. Full layout + validation rules: [01 · File Format](./02-file-format.md).

## 5. Pipelines

### Compress (two-pass streaming)

```mermaid
flowchart TB
    A["Pass 1 · digest.Analyze<br/>freq[256] + size + SHA-256 in one pass"]
      --> B["huffman.Build<br/>min-heap by (freq, id) — total order"]
      --> C["GenerateCodes<br/>DFS left=0 right=1"]
      --> D["pre-compute padding_bits<br/>Σf·ℓ mod 8"]
      --> E["header.Write<br/>48 B + freq table"]
      --> F["seek/re-read · Pass 2<br/>bitstream.Writer MSB-first"]
      --> G["flush + pad cross-check"]
```

### Decompress + verify

```mermaid
flowchart TB
    A["header.Read<br/>strict validation"] --> B["huffman.Build<br/>identical rebuild from freq table"]
    B --> C["bitstream.Reader<br/>walk 0=left / 1=right to leaf"]
    C --> D["clean-EOF audit<br/>exact pad · no trailing bytes"]
    D --> E["re-hash restored file<br/>compare vs header digest"]
    E --> F{"match?"}
    F -->|yes| G["PASSED"]
    F -->|no| H["FAILED · error"]
```

### Determinism (the load-bearing invariant)

Ties are broken by a unique monotonic `id` (leaves: byte value; internal nodes: 256, 257, …), so heap order is **total** and the tree is a pure function of the frequency table — encoder and decoder build byte-identical trees on every platform. This is what makes cross-language archives (Go↔C↔Rust) interoperable; tests pin the worked example's exact codes and byte-compare known-answer vectors (machine-verified via `shasum`/`hashlib`, never hand-copied). Any byte-changing format edit bumps the version constant.

## 6. Error handling & integrity

- **Corruption is detected, never silently mis-decoded:** header validation, clean-EOF/padding audit, independent SHA-256 re-hash.
- **Errors are values:** Go `error` returns (`ErrInvalidArchive`, `ErrIO`, wrapped `os` errors); partial outputs are removed (`os.Remove`) on failure paths; no panics on user/input errors. `main` maps failures to the same nonzero-exit contract as C's `Error:` line.
- **Overflow safety:** sizes/frequencies accumulated with guards; codes are bit slices (≤255 bits), so Fibonacci frequency distributions can't overflow.

## 7. Build & test architecture

- **Makefile** wraps `go build/test/vet` (`CGO_ENABLED=0`, static binary, no cgo). `gofmt -l .` must be empty; `go vet ./...` clean. Pure Go ⇒ same build on Linux/macOS/Windows.
- **Test ladder (§6):** one `*_test.go` per package beside the code (`huffman_test`, `header_test`, `bitstream_test`, `digest_test`, `util_test`, `ops_test`) → CLI tests (`cmd/huffzip/main_test.go`) → integration suite driving the real binary (empty · minimal · repetitive · large · binary · random · corrupt-mid-payload · tampered-output). Cross-checks (two paths agree) preferred over constants; rejection paths covered, not just happy paths.
- **Diagnostics (§7 docs):** benchmarks + `pprof` on clean builds; race detector for concurrency (`go test -race ./...`) — never profile a `-race` build.

## 8. Key design decisions

- **Format parity with C** — same header layout, canonical codes, tie-breaking, and padding rule: archives are interchangeable across all three implementations in this workspace.
- **Streaming, bounded memory** — 64 KiB buffers end-to-end (`ioBufferSize` in bitstream/digest/ops); memory O(alphabet), never O(file size). Input is read twice (count, then emit).
- **Decoder re-derives the tree** from the stored frequencies — smaller archives; determinism is load-bearing (§5).
- **Explicit little-endian encoding** — committed format, made portable by construction in `internal/util` (byte shifts on slices, no host-layout assumptions).
- **Stdlib SHA-256** (`crypto/sha256` via `internal/digest`) — the one place Go uses a library C hand-wrote; integrity semantics identical, dependency cost zero.
- **One package per concern, CLI-only `main`** — every `internal` package testable without the binary; `main.go` only wires.
- **Accepted limits (same as C):** high-entropy data gains nothing; per-symbol independence (no substring exploitation — LZ77's job); header overhead on tiny inputs; ≤1 bit/symbol integer-length penalty vs entropy.

[← Back to README](../README.md)
