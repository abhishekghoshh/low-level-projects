# 11. Features

[← Back to README](../README.md)

Complete feature inventory of the Go port of `c/huffzip` — a pure-standard-library, zero-dependency, module-for-module port that produces byte-identical `.huf` archives (HUF1 from engines v1/v2, HUF2 from v3) interchangeable with the C and Rust implementations, as documented in [Architecture](./00-architecture.md) and [10 · Known Issues](./10-known-issues.md).

| Feature | What it does | Where (package/entry point) |
|---|---|---|
| Lossless compress/decompress/verify verbs | `compress` writes a self-contained archive, `decompress` restores it with an integrity check, and `verify` re-hashes a restored file against the archive header without decompressing; success and help exit 0, any failure exits 1 | `cmd/huffzip` — `main`; `internal/ops` — `CompressFileWithEngine`, `DecompressFileEx`, `VerifyDecompressedFile` |
| Two-pass streaming compression | Pass 1 counts frequencies, size and SHA-256 in one read; pass 2 rewinds the seekable input and emits the payload; 64 KiB chunks throughout, so memory is O(alphabet), never O(file size) | `internal/ops` (`ioBufferSize`); `internal/digest` — `Analyze`, `AnalyzeV2` |
| Automatic HUF1/HUF2 detection | Decompression without an explicit engine reads the header magic/version and picks the newest registered compatible engine, noting any auto-switch | `internal/ops` — `DecompressFileEx`; `internal/engine` — `BestEngineForFormat` |
| Strict engine selection | An explicit `-e` engine whose format mismatches the archive fails cleanly with guidance and leaves no partial output | `internal/ops` — `DecompressFileEx` (strict mode) |
| Order-independent engine flags | `-e NAME`, `--engine NAME` and `--engine=NAME` are accepted before or after the subcommand, `--` stops flag parsing, and unknown or missing engine names are rejected with the engine listing | `cmd/huffzip` — `main` |
| Self-contained `.huf` archive | A fixed 48-byte prefix (magic, version, padding bits, symbol count, original size, SHA-256) plus format metadata and an MSB-first payload, so decompression needs nothing but the archive itself | `internal/header` — `Header`, `Write`, `Read` |
| HUF1 frequency-table container | Ascending 9-byte (symbol, freq) entries totalling 48 + 9·N bytes (maximum 2352); the decoder rebuilds the identical tree from the stored frequencies | `internal/header` — `FmtHUF1`; engines v1/v2 in `internal/engine` |
| HUF2 canonical-length container | A dense `code_lengths[256]` table making a fixed 304-byte header (48 bytes for empty files), far smaller than HUF1 on full alphabets | `internal/header` — `FmtHUF2`; engine v3 in `internal/engine` |
| Engine v1 (baseline) | Bit-by-bit encoder and pointer-tree decoder over the full code table; the correctness reference the other engines must match byte-for-byte | `internal/engine` — `EngineV1` (`engine_v1.go`) |
| Engine v2 (optimized HUF1) | 4-way histogram analysis, packed codes with a 64-bit accumulator, a 12-bit LUT with flat-tree fallback and a single-symbol bulk path, emitting byte-identical HUF1 to v1 | `internal/engine` — `EngineV2`, `BuildFastCodes`, `FillLUT`, `BuildFlatTree` (`engine_v2.go`, `fast64.go`) |
| Engine v3 (canonical HUF2, default) | Canonical codes derived from (limited) code lengths, 64-bit accumulator encoding and treeless decoding via a 12-bit LUT plus a 13–56-bit canonical range path; the default engine when enabled | `internal/engine` — `EngineV3`, `BuildCanonicalTable`, `FillCanonicalLUT` (`engine_v3.go`) |
| Engine registry and listing | Registration validates name, callbacks, format and duplicates; the default resolves v3, then v2, then the newest remaining engine; `engines`/`--list-engines` lists engines marking the active one | `internal/engine` — `RegisterEngine`, `DefaultEngine`, `BestEngineForFormat`, `PrintEngines` (`registry.go`) |
| Compile-time engine plug-out | Build tags `no_engine_v1`/`no_engine_v2`/`no_engine_v3` (Makefile `ENGINES_VN=0`) compile an engine out entirely via stub files; with none registered the CLI refuses to run | `internal/engine` — `engine_v*_off.go`, `registry.go`; `Makefile` |
| Interactive menu | With no arguments (or `menu`) a loop offers compress, decompress, verify, live engine switching and exit; failed operations do not terminate the loop and EOF exits cleanly | `cmd/huffzip` — `runInteractiveMenu` |
| Deterministic tree construction | A min-heap ordered by `(freq, id)` with unique ids (byte value for leaves, 256+ for internal nodes) gives a total order, so encoder and decoder rebuild byte-identical trees on every platform | `internal/huffman` — `Build` |
| Overflow-safe code table | Codes are stored as bit slices up to 255 bits instead of packed integers, so pathological Fibonacci-frequency trees cannot overflow; absent symbols get zero-length codes | `internal/huffman` — `GenerateCodes`, `Code` |
| HUF2 length limiting | Depths over 56 bits are clamped with exact Kraft equality restored: over-subscription deepens the longest eligible (then lowest-frequency) symbol, under-subscription shortens the highest-frequency symbol that fits | `internal/huffman` — `ExtractDepths`, `LimitCodeLengths` (`depths.go`) |
| Pre-computed padding | `padding_bits` is computed from Σf·ℓ mod 8 with overflow-safe accumulation before the header is written, enabling a single forward pass; encoders cross-check the flushed padding against it | `internal/header` — `PrepareHeader` |
| Dual bitstream implementations | Per-bit MSB-first I/O (v1) and a 64-bit accumulator writer/reader (v2/v3) emit identical payload bytes, as pinned by the v1/v2 byte-identity tests | `internal/bitstream` — `NewWriter`/`NewReader`, `NewWriter64`/`NewReader64` |
| Fast decode tables | 12-bit LUTs (4096 entries), an index-based flat-tree fallback (v2), canonical first-code/count tables (v3) and bulk zero-bit single-symbol codecs avoid per-bit tree walks | `internal/engine` — `FillLUT`, `BuildFlatTree`, `FillCanonicalLUT`, `fast64.go` |
| SHA-256 integrity | The original digest is stored in the header, recomputed from the restored file after decompression and compared in constant time; `Hex` renders lowercase 64-digit digests | `internal/digest` — `FileSHA256`, `Analyze`, `AnalyzeV2`, `Hex`; `internal/ops` |
| Strict header validation | Magic/version match, padding ≤ 7, symbol-count/size consistency, HUF1 ascending-unique nonzero frequencies summing to `original_size`, and HUF2 lengths ≤ 56 with exact Kraft equality; every violation wraps `ErrInvalidArchive` | `internal/header` — `Read` |
| Clean-EOF audit | After decoding, exactly the expected count of zero padding bits must remain in the final byte and no trailing byte may follow, enforced by both bitstream implementations | `internal/bitstream` — `VerifyCleanEOF`, `VerifyCleanEOF64` |
| Failure cleanup | Partial outputs are removed on any compress/decompress failure, and identical input/output paths are rejected before files are opened | `internal/ops` — `removePartial`, `CompressFileWithEngine`, `DecompressFileEx` |
| Empty and single-symbol files | Empty input produces a metadata-only archive (`symbol_count` 0, no payload); a lone symbol gets the 1-bit code `0`, with a bulk fast path in v2/v3 | `internal/header`; `internal/huffman` — `GenerateCodes`; `internal/engine` — `fast64.go` |
| Portable serialization | Header integers are little-endian and 64-bit payload words big-endian via `encoding/binary` helpers, so archives are identical on hosts of any endianness with no struct aliasing | `internal/util` — `PutUint16LE`, `GetUint64LE`, `PutUint64BE`, `GetUint64BE` |
| Pure-stdlib static binary | Zero external dependencies (no `go.sum`) and a `CGO_ENABLED=0` static build using only the standard library (`crypto/sha256`, `crypto/subtle`, `container/heap`, `bufio`); `go.mod` pins Go 1.27.5 | `go.mod`; `Makefile`; `internal/digest` |
| Cross-language byte identity | v1 and v2 emit identical HUF1 bytes and v3 emits HUF2, matching the C reference exactly so Go archives decompress in C and Rust and vice versa; the shell suite can drive a foreign oracle binary via `$HUFFZIP` | `internal/engine`; `tests/test_huffzip.sh` |

## Command-line interface and interactive menu

- Subcommands take exactly two paths (`compress <input> <out.huf>`, `decompress <in.huf> <output>`, `verify <in.huf> <restored>`); `-h`/`--help` prints usage including the default engine and its format and exits 0, while bad usage, unknown engines and failed operations print one `Error: ...` line and exit 1 (`cmd/huffzip/main.go` — `main`, `printUsage`).
- Engine flags (`-e`, `--engine`, `--engine=NAME`) may appear before or after the subcommand, `--` stops flag parsing, and a missing or unknown engine name prints the engine listing to stderr and exits 1 (`cmd/huffzip/main.go`).
- The interactive menu (no arguments or `menu`) offers compress, decompress, verify, switch-engine and exit; option 4 lists engines and switches the active one live, rejecting empty or unknown names without changing state, decompression auto-switches the decoder to the archive format, failed operations keep the loop alive, EOF exits 0, and input lines are truncated at 4096 characters with the remainder discarded (`cmd/huffzip/main.go` — `runInteractiveMenu`, `readLineTrimmed`).
- Operation summaries are printed on success: compression reports engine/format, input and output sizes (header/payload split), the size ratio as a percentage of the original (or an empty-input note), and the original SHA-256; decompression prints expected and restored digests and `Integrity Check : PASSED`; verification prints expected and actual digests and `VERIFICATION SUCCEEDED` (`internal/ops`).

## Engines and containers

- The registry (`internal/engine/registry.go`) validates registrations (non-empty name, all three callbacks present, format HUF1 or HUF2, no duplicate names, capacity `MaxEngines` = 16), resolves the default as v3 then v2 then the newest remaining engine, resolves decoders per format with `BestEngineForFormat`, and lists engines with an `[active]` marker via `PrintEngines`; `main` exits 1 when no engine is registered.
- Plug-out is compile-time: `-tags no_engine_vN` (or Makefile `ENGINES_VN=0`) swaps each `engine_vN.go` for an `engine_vN_off.go` stub that registers nothing, the fallback semantics are identical to C's `-DENABLE_ENGINE_VN=0`, and `make engines-check` builds a v3-only binary to smoke-test the mechanism.
- Engines v1 and v2 both write HUF1 and are byte-identical by construction and by test (`TestEngineByteIdentity`, shell tests 7b/7c), including on deep Fibonacci-frequency trees that force both the >12-bit LUT fallback and the >64-bit slow-code paths; v2 differs only in speed (4-way histogram, packed `FastCode` table, 64-bit accumulator, LUT plus flat tree, single-symbol bulk codec in `fast64.go`).
- Engine v3 writes HUF2 (304-byte header versus HUF1's 48 + 9·N, up to 2352 bytes), reuses v2's 4-way analysis and fast encoder, and decodes treelessly from canonical tables built purely from code lengths, so deep trees never allocate a decoder tree.

## Deterministic coding and format details

- `huffman.Build` inserts leaves in ascending byte order (id = byte value), repeatedly pops the two `(freq, id)` minima (left first, right second) and merges them under a new parent with ids from 256 upward, so heap internals can never influence the result and the decoder's rebuild matches the encoder's tree exactly (`internal/huffman/huffman.go`).
- `GenerateCodes` walks the tree DFS with left = 0 and right = 1 into bit-slice codes of up to 255 bits (an all-zero table for a nil root, zero-length codes for absent symbols, and the single 1-bit code `0` for a lone-symbol root, since a zero-length code would loop forever on decode).
- HUF2 lengths come from `ExtractDepths` and, when they exceed the 56-bit cap, `LimitCodeLengths` restores exact Kraft equality `Σ2^(56−L) = 2^56` with C-identical tie-breaks; these helpers live in `internal/huffman` (not `internal/engine`) to keep the `header → huffman` dependency acyclic with no behavioral difference.
- `PrepareHeader` pre-computes `padding_bits` and the exact payload byte count with overflow-safe mod-8 accumulation so the header is written in one forward pass, and every multi-symbol encoder cross-checks its flushed padding against the header value, erroring on any internal mismatch.
- Format edge cases are handled at the header level: empty input yields `symbol_count` 0, zero padding and no payload (48 bytes total in both containers), and a single-symbol input yields one 1-bit code per byte in HUF1 and a length-1 entry in HUF2.

## Integrity, validation and failure handling

- `header.Read` rejects, always wrapping `ErrInvalidArchive`: bad magic, magic/version mismatch, `padding_bits` above 7, `symbol_count` above 256, symbol-count/`original_size` inconsistency, nonzero padding for an empty file, truncated tables, HUF1 unsorted or duplicate symbols, zero frequencies, frequency-sum overflow or mismatch, HUF2 lengths above 56, active-count mismatches, a single-symbol length other than 1, and incomplete or over-subscribed Kraft sums.
- Both bitstream implementations then audit the stream end: exactly the header's padding count of zero bits must remain and no trailing byte may follow the payload (`VerifyCleanEOF` for the per-bit reader used by v1, `VerifyCleanEOF64` for the 64-bit reader used by v2/v3).
- Integrity is checked independently of decoding: decompression re-hashes the restored file from disk and compares digests in constant time (`crypto/subtle`), and `verify` reads only the archive header and hashes the restored file, so neither path trusts the decode just performed.
- Failures never leave artifacts: `internal/ops` removes partial outputs on every compress/decompress failure path (this port also removes output on SHA-256 mismatch, where C keeps the file — see [10 · Known Issues](./10-known-issues.md)), rejects identical input/output paths up front, and errors cleanly when pass 2 cannot rewind a non-seekable input.
- Overflow guards cover the `Analyze`/`AnalyzeV2` size accumulation (rejecting sizes past the uint64 limit), the header frequency-sum check, and the mod-8 padding math, while errors are returned as values wrapping `ErrInvalidArchive`, `ErrIO` or the underlying `os` error, with no panics on user input.

## Streaming, fast paths and portability

- Processing is streamed in 64 KiB chunks end to end (`ioBufferSize` in `internal/ops`, `internal/bitstream`, `internal/digest` and `internal/engine`), the input is read exactly twice (analyze, then encode), and output bytes are independent of chunk size, so arbitrarily large files (the shell suite exercises a ~20 MB structured log) never need to be held in memory.
- The payload bit order is MSB-first in every path: v1's per-bit writer/reader and the v2/v3 64-bit accumulator produce identical bytes, the v2 decoder falls back from its 12-bit LUT to a contiguous flat tree for codes over 12 bits, and the v3 decoder falls back to a treeless canonical range scan for codes of 13–56 bits.
- Serialization is explicit and host-independent: header fields go through `internal/util` little-endian helpers and the 64-bit accumulator flushes whole words big-endian, with shifts guarded to stay within 0–63 exactly as in C.
- The only deliberate sandbox delta versus C is SHA-256 itself: Go uses `crypto/sha256` from the standard library instead of OpenSSL EVP, so the binary is a pure-stdlib `CGO_ENABLED=0` static build with no `go.sum`, building identically on Linux, macOS and Windows; the injectable `ops.Stdout`/`ops.Stderr` writers (defaults `os.Stdout`/`os.Stderr`) are the test-capture seam replacing C's `printf`.

## Build and tests

- The `Makefile` wraps the Go toolchain with `CGO_ENABLED=0`: `make` builds `build/huffzip`, `make run` demos a round-trip on a sample file, `make test`/`make test-unit` run `go test ./...`, `make test-race` runs `go test -race ./...`, `make test-full` runs the shell suite against the real binary, `make engines-check` smoke-tests engine plug-out, and `make clean` removes build and sample artifacts; `ENGINES_V1`/`ENGINES_V2`/`ENGINES_V3` and `GO_BUILD_TAGS` control engine inclusion.
- Tests sit beside the code — one `*_test.go` per `internal` package (huffman, header, bitstream, digest, util, engine, ops) plus CLI tests in `cmd/huffzip/main_test.go` — covering known-answer vectors, determinism pinning, every header rejection path, clean-EOF/truncation/trailing-data rejection, engine byte-identity and cross-decode, and corrupt-archive handling.
- The shell suite (`tests/test_huffzip.sh`, honouring `$HUFFZIP` for a foreign oracle binary) drives the real binary over empty, single-symbol, text, ~20 MB, full-binary and random inputs, then the engine matrix: v1 ≡ v2 HUF1 identity and cross-decode, deep-code (Fibonacci) identity, v3 HUF2 magic and smaller full-alphabet header, auto-detection of both formats, strict engine-mismatch rejection with no partial output, truncated and trailing-data rejection, and tamper detection by `verify`.

## How a file flows through the pipeline

```mermaid
flowchart TB
    CLI["cmd/huffzip/main<br/>flags, menu, exit codes"] --> OPS["internal/ops<br/>streaming driver + cleanup"]
    OPS --> SEL{"engine or format resolution"}
    SEL -->|"compress via -e or default engine"| ENG["internal/engine<br/>v1 / v2 / v3 registry"]
    ENG --> A1["Pass 1: digest.Analyze or AnalyzeV2<br/>freq[256] + size + SHA-256"]
    A1 --> TREE["huffman.Build<br/>(freq, id) total order"]
    TREE --> PREP["header.PrepareHeader<br/>lengths or limiting + padding pre-compute"]
    PREP --> HDR["header.Write<br/>HUF1 freq table or HUF2 lengths"]
    HDR --> A2["Pass 2: engine EncodeStream<br/>per-bit or 64-bit accumulator"]
    A2 --> ARC[(".huf archive")]
    ARC --> READ["header.Read<br/>strict validation"]
    READ --> DECODE{"auto-detect or strict -e"}
    DECODE -->|"HUF1"| D1["rebuild identical tree"]
    DECODE -->|"HUF2"| D2["treeless canonical decode"]
    D1 --> EOF["clean-EOF audit<br/>exact zero padding, no trailing bytes"]
    D2 --> EOF
    EOF --> REHASH["digest.FileSHA256<br/>constant-time compare"]
    REHASH -->|match| OK["PASSED / VERIFICATION SUCCEEDED"]
    REHASH -->|mismatch| FAIL["FAILED, partial output removed"]
```

## Limits

- High-entropy data gains nothing: purely random input archives slightly larger than the original (header overhead aside) yet still round-trip byte-for-byte with a passing digest check.
- Coding is per-symbol only, with no substring exploitation (that is LZ77's job), and integer-length codes carry at most a 1 bit/symbol penalty over entropy.
- Header overhead is charged on tiny inputs: HUF1 costs 48 + 9·N bytes (up to 2352) and HUF2 a fixed 304 bytes for any non-empty file, 48 bytes when empty.
- The input must be seekable: pass 2 rewinds with `Seek`, so non-seekable inputs fail cleanly with a "must be a seekable file" error.
- Toolchain floors apply: Go 1.27.5 is required (`go.mod`), and `go test -race` only runs on supported GOARCH targets.

Full details, the deliberate deviations from the C version, and workarounds live in [10 · Known Issues](./10-known-issues.md).
