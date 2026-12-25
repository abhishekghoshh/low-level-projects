# 3. Function Reference

[← Back to README](../README.md)

Every exported identifier carries a doc comment (what it does and, where non-obvious, why) in the standard Go convention: the comment begins with the identifier's name. Unexported helpers are documented the same way. Below is the signature, the package/file it lives in, and what it does internally — a quick map for readers and contributors. Start with the entry points (`main` → `ops.CompressFile` / `ops.DecompressFile` / `ops.VerifyDecompressedFile`), then follow each call down one package at a time.

Module map (arrows = "calls"):

```mermaid
flowchart TB
    MAIN["cmd/huffzip/main.go<br/>main · menu · usage"] --> OPS["internal/ops<br/>Compress / Decompress / Verify"]
    OPS --> ENG["internal/engine<br/>v1/v2/v3 registry + codecs"]
    ENG --> B64["bitstream64<br/>Writer64 / Reader64"]
    OPS --> HDR["internal/header<br/>Write / Read"]
    OPS --> BIT["internal/bitstream<br/>Writer / Reader"]
    OPS --> HUF["internal/huffman<br/>Build + GenerateCodes"]
    OPS --> DIG["internal/digest<br/>Analyze / FileSHA256"]
    HDR --> UTIL["internal/util<br/>LE serialization"]
    HUF -. "internal: heap + DFS" .-> HUFUTIL["nodeLess · nodeHeap<br/>generateCodesRec"]
    COMP["Go stdlib<br/>crypto/sha256 · crypto/subtle"] -.-> DIG
    COMP -.-> OPS
```

## `internal/util/util.go` — little-endian serialization (portable on any endianness)

| Signature | What it does internally |
| --------- | ----------------------- |
| `func PutUint16LE(dst []byte, val uint16)` | `binary.LittleEndian.PutUint16` — delegates to `encoding/binary`; shifts/masks only, never aliases the value, so output bytes are identical on LE and BE hosts. |
| `func PutUint64LE(dst []byte, val uint64)` | `binary.LittleEndian.PutUint64` — least-significant byte first. |
| `func GetUint16LE(src []byte) uint16` | `binary.LittleEndian.Uint16` — exact inverse of `PutUint16LE`. |
| `func GetUint64LE(src []byte) uint64` | `binary.LittleEndian.Uint64` — inverse of `PutUint64LE`. |
| `func PutUint64BE(dst []byte, val uint64)` | `binary.BigEndian.PutUint64` — the v2/v3 64-bit accumulator word order (mirrors C `put_u64_be`). |
| `func GetUint64BE(src []byte) uint64` | `binary.BigEndian.Uint64` — inverse of `PutUint64BE`. |

## `internal/digest/digest.go` — SHA-256 helpers (stdlib `crypto/sha256`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `func Hex(sum [sha256.Size]byte) string` | `hex.EncodeToString` — 64 lowercase hex digits, no newline (callers add it), matching the C `print_sha256_hex` output. |
| `func FileSHA256(path string) ([sha256.Size]byte, error)` | Opens @p path, streams it in 64 KiB chunks through `sha256.New()` + `io.Copy`, copies the 32-byte digest out (mirroring the C `digest_len == 32` check), and returns an error wrapping the I/O failure on any open/read error. |
| `func Analyze(r io.Reader, freq *[256]uint64) (size uint64, sum [sha256.Size]byte, err error)` | Compression Pass 1 in a single streaming read: zeroes `freq`, then per 64 KiB chunk increments `freq[byte]`, adds to a checked `size` accumulator (guards `size + n` overflow), and feeds the same bytes to the hash. `size`/`sum` are meaningful only on success. |
| `func AnalyzeV2(r io.Reader, freq *[256]uint64) (size uint64, sum [sha256.Size]byte, err error)` | Pass 1 with 4-way interleaved histograms (internal/engine v2/v3): four independent counter tables summed at the end break store-to-load dependency stalls on repeated bytes; chunk tails fold into table 0. Identical results to `Analyze` (mirrors C `analyze_input_file_v2`). |

## `internal/huffman/huffman.go` — deterministic min-heap, tree, and code table

| Signature | What it does internally |
| --------- | ----------------------- |
| `func nodeLess(a, b *Node) bool` (unexported) | Total order: lower `freq` first, ties by unique `id`. This is the sole source of (in)determinism — ids make every comparison strict. |
| `type nodeHeap []*Node` (unexported) | `heap.Interface` implementation (`Len`/`Less`/`Swap`/`Push`/`Pop`) over `container/heap`; `Pop` nils the vacated slot to avoid pinning memory. |
| `func Build(freq *[MaxSymbols]uint64) *Node` | Pushes a leaf per `freq[s] > 0` (ascending `s`, `id = s`); repeatedly pops the two minima, merges them under a new internal node (`id = next_id++`, starting at 256, left = first pop), pushes it back; returns the last pop as root. All-zero table → `nil` (empty file). Handles the single-symbol case naturally (one leaf = root). No error return: allocation in Go does not fail recoverably (GC-managed). |
| `func GenerateCodes(root *Node) [MaxSymbols]Code` | Zeroes the table; `nil` root → all-zero table. Lone-leaf root → single 1-bit code `0` (prevents a zero-length code that would infinite-loop the decoder). Otherwise delegates to `generateCodesRec`. Codes are bit arrays up to 255 bits, immune to 64-bit overflow. |
| `func generateCodesRec(node *Node, codes *[MaxSymbols]Code, path *[MaxSymbols]byte, depth uint16)` (unexported) | DFS: at a leaf, copies `path[0..depth)` into `codes[symbol]` and sets its `length`; otherwise recurses left with `path[depth]=0`, right with `=1`. |
| `func ExtractDepths(root *Node, lengths *[MaxSymbols]uint16, depth uint16, maxDepth *uint16)` | DFS recording per-symbol tree depths (HUF2 length source) and the running maximum; left/right order irrelevant to depths. Mirrors C `extract_depths` (in `depths.go`; housed here so `header.PrepareHeader` stays acyclic). |
| `func LimitCodeLengths(lengths *[MaxSymbols]uint16, freq *[MaxSymbols]uint64, maxBits uint)` | Clamps lengths to `maxBits` (56) preserving exact Kraft equality `Σ2^(maxBits−L)==2^maxBits`: over-deep lengths clamp first, then over-subscription deepens the longest/lowest-frequency eligible symbol (ties → lowest symbol) and under-subscription shortens the highest-frequency symbol with length > 1 whose gain fits the deficit. Single-symbol tables untouched. Byte-identical tie-breaks to C `limit_code_lengths`. |

## `internal/bitstream/bitstream.go` — buffered MSB-first bit I/O

| Signature | What it does internally |
| --------- | ----------------------- |
| `func NewWriter(w io.Writer) *Writer` | Wraps `w` in a 64 KiB `bufio.Writer`; partial-byte/buffer state zeroed. |
| `func (w *Writer) WriteBit(bit byte) error` | `curByte = (curByte << 1) \| (bit & 1)`; at 8 bits the byte enters the `bufio.Writer`. Returns the first (sticky) write error once one occurs. |
| `func (w *Writer) WriteCode(bits []byte) error` | Convenience loop over `WriteBit` for a whole Huffman code — the encoder's inner loop. |
| `func (w *Writer) Flush() (paddingBits uint8, err error)` | If a partial byte is pending, left-shifts it to the MSB side (`<< (8 - bit_count)`, zero on the right) and appends it; flushes `bufio`; reports the pad count (0..7) so callers can cross-check the header's pre-computed value. |
| `func NewReader(r io.Reader) *Reader` | Wraps `r` in a 64 KiB `bufio.Reader`; current-byte state zeroed. |
| `func (r *Reader) ReadBit() (byte, error)` | When the current byte is exhausted, pulls the next byte from the buffer; extracts `(curByte >> (bitsRemaining-1)) & 1` — MSB first. Returns `io.EOF` at a clean end of stream and an error wrapping `ErrIO` on I/O failure (mirroring the C `io_error` distinction). |
| `func (r *Reader) VerifyCleanEOF(expectedPadding uint8) error` | Strict end-of-stream audit: `bitsRemaining` must equal the header's padding, the low pad bits must all be 0, and `bufio.Peek(1)` must hit EOF (no trailing garbage — `bufio` lookahead replaces the C manual buffer-position checks). Any violation → error. |
| `func NewWriter64(w io.Writer) *Writer64` | 64-bit accumulator writer (v2/v3): MSB-aligned `accum` + 64 KiB buffer; whole words flush big-endian. |
| `func (w *Writer64) WriteBits(bits uint64, length uint32) error` | Pushes 1..64 LSB-aligned bits into the accumulator (all shifts 0..63, as in C); flushes full words. Used by the >64-bit mixed fallback path. |
| `func (w *Writer64) Flush() (paddingBits uint8, err error)` | Emits whole bytes + one zero-padded final byte; reports the 0..7 pad count for the header cross-check. |
| `func NewReader64(r io.Reader) *Reader64` | 64-bit accumulator reader: bulk 8-byte fast-path refill + byte tail path; `BitsAvail` honestly reports only real payload bits. |
| `func (r *Reader64) Refill()` | Tops the accumulator toward 64 bits (no-op at EOF or when >56 bits buffered — the guarantee behind the 56-bit HUF2 cap). |
| `func (r *Reader64) Peek() uint64` / `BitsAvail() uint32` / `Consume(uint32)` / `IsEOF()` / `HasIOError()` | Accumulator accessors mirroring C's inline peek/consume + state flags. |
| `func (r *Reader64) VerifyCleanEOF64(expectedPadding uint8) error` | 64-bit clean-EOF audit: remaining bits == padding, padding bits zero, no buffered/trailing bytes. |

## `internal/header/header.go` — `.huf` header I/O (48-byte fixed part + HUF1/HUF2 meta)

Both formats share the fixed prefix; `Header` carries `FormatVersion` (1=HUF1, 2=HUF2), `Freq` (HUF1 on disk / Pass-1 counts in RAM) and `CodeLengths` (HUF2 dense table, 0=absent).

| Signature | What it does internally |
| --------- | ----------------------- |
| `func Write(w io.Writer, hdr *Header) error` | Assembles the 48-byte fixed block (magic per format, `version`, `padding_bits`, LE `symbol_count`, LE `original_size`, 32-byte digest via `util.Put*LE`), writes it, then the format meta: HUF1 — one 9-byte entry per present symbol ascending; HUF2 — the dense `code_lengths[256]` (non-empty files only). |
| `func Read(r *bufio.Reader) (*Header, error)` | Zero-value `Header`; `io.ReadFull` of 48 bytes, magic dispatch (`HUF1`/`HUF2`), version cross-checked against the magic, `padding_bits ≤ 7`, `symbol_count ≤ 256`, count/size consistency, no padding for empty files. HUF1 then requires strictly ascending unique symbols, non-zero freqs, overflow-checked sum, `sum(freq) == original_size`. HUF2 requires lengths ≤ 56, nonzero count == `symbol_count`, single-symbol length == 1, and exact Kraft `Σ2^(56−L) == 2^56`. Failures wrap `ErrInvalidArchive`. |
| `func ByteSize(hdr *Header) uint64` | On-disk header size: HUF1 `48 + 9·N` (≤2352), HUF2 304 (48 when empty) — mirrors C `huff_header_byte_size`. |
| `func PrepareHeader(hdr *Header, root *huffman.Node)` (returns payload bytes) | Fills on-disk meta + pre-computed padding: HUF1 lengths from `GenerateCodes`; HUF2 lengths from `ExtractDepths` (lone leaf → 1; over-deep clamped by `LimitCodeLengths` to 56) copied into `CodeLengths`. Overflow-safe mod-8 padding math shared. Mirrors C `huff_prepare_header`. |
| `func FormatName(fmt byte) string` | `"HUF1"`/`"HUF2"`/`"UNKNOWN"` display name (mirrors `huff_format_name`). |

## `internal/engine/` — pluggable codecs v1/v2/v3 + registry (mirrors `engine.c`/`engine_v*.c`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `type Engine struct` | One codec: `Name`, `Description`, `FormatVersion` (HUF1/HUF2), and `Analyze`/`EncodeStream`/`DecodeStream` callbacks (mirrors C `HuffEngine`). |
| `func RegisterEngine(e *Engine) bool` | Rejects nil/incomplete/bad-format/duplicate/full (max 16); registration order preserved. |
| `func RegisterBuiltinEngines()` | Lazy + idempotent builtin registration (v1→v2→v3), called by every lookup; build-tag stubs register nothing when plugged out. |
| `func FindEngine(name string) *Engine` | Exact-name lookup (nil for unknown/empty). |
| `func BestEngineForFormat(fmt byte) *Engine` | Newest registered engine speaking the format (auto-decode selection). |
| `func DefaultEngine() *Engine` | v3 if registered, else v2, else newest remaining (mirrors C fallback). |
| `func EngineCount() int` / `func EngineAt(i int) *Engine` | Registry size / indexed access (nil out of range). |
| `func PrintEngines(w io.Writer, active *Engine)` | `Available engines:` listing with `[active]` marker (stdout for `--list-engines`, stderr for usage). |
| `var EngineV1` / `EngineV2` / `EngineV3` | The builtin instances (gated by `!no_engine_vN` build tags in `engine_vN.go`; stubs in `engine_vN_off.go`). |
| `func BuildFastCodes(root) ([256]FastCode, uint16)` | Packed LSB-aligned codes 1..64 bits (0 = slow-only marker for >64), max length; nil → zeros (v2 prepare/encode). |
| `func BuildFlatTree(root) [511]FlatNode` | Contiguous index-based tree (index 0 = root) for the LUT fallback walk. |
| `func FillLUT(root) [4096]LutEntry` | 12-bit LUT: leaves ≤12 bits replicate over suffixes; deeper slots keep `Len=0`. Lone-leaf top-bit rule mirrors C. |
| `func BuildCanonicalTable(lengths) (CanonicalTable, *[256]FastCode)` | Canonical tables + packed encoder codes: order (length↑, symbol↑), code 0↑ with shifts (v3 encode). |
| `func BuildCanonicalTableOnly(lengths) CanonicalTable` | Decode-side tables only (`FirstCode`/`BlCount`/`FirstSym`/`SortedSyms`/`MaxLen`). |
| `func FillCanonicalLUT(canon) [4096]LutEntry` | Canonical 12-bit LUT; >12-bit codes keep `Len=0` (range slow path). |
| `func v1EncodeStream`/`v1DecodeStream` | Baseline: per-bit `bitstream.Writer` + pointer-tree walk via the per-bit `Reader`. |
| `func v2EncodeStream`/`v2DecodeStream` | Optimized HUF1: packed codes + 64-bit accumulator (bulk single-symbol, ≤64 hot loop, >64 mixed fallback); LUT + flat-walk decode. Byte-identical to v1. |
| `func v3EncodeStream`/`v3DecodeStream` | Canonical HUF2: packed canonical codes; treeless decode (LUT ≤12 bits, `first_code` range compare 13..56). |
| `func encodeSingleSymbolFast` / `decodeSingleSymbolFast` (unexported, `fast64.go`) | Bulk zero-bit single-symbol codec shared by v2/v3. |
| `func encodeWithFastCodes` (unexported) | Register-local 64-bit accumulator encode with padding cross-check. |

## `internal/ops/ops.go` — core operations (the public verbs, format-aware driver)

| Signature | What it does internally |
| --------- | ----------------------- |
| `func CompressFile(inputPath, outputPath string) error` | Back-compat wrapper: compresses with `engine.DefaultEngine()` (v3 → HUF2 by default). |
| `func CompressFileWithEngine(e *engine.Engine, inputPath, outputPath string) error` | Shared driver: rejects identical paths; Pass 1 via `e.Analyze`; builds the tree; `header.PrepareHeader` (meta + pre-computed padding + payload estimate); opens the output, writes the header, then `e.EncodeStream` over the rewound input. Any failure removes the partial archive. Prints the C-mirroring summary (incl. `Engine / Format`) to `ops.Stdout`. |
| `func DecompressFile(compressedPath, outputPath string) error` | Back-compat wrapper: auto-select (`DecompressFileEx(nil, false, …)`). |
| `func DecompressFileWithEngine(e *engine.Engine, …) error` | Strict explicit-engine decode (`DecompressFileEx(e, true, …)`). |
| `func DecompressFileEx(requested *engine.Engine, strictMatch bool, compressedPath, outputPath string) error` | `header.Read` (magic-detected format) → resolve engine: matching requested wins; strict mismatch prints guidance + engine list to `ops.Stderr` and fails with **no output created**; otherwise newest compatible engine (with an auto-select note when `requested` differs). HUF1 rebuilds its tree; HUF2 is treeless. Then `eng.DecodeStream` (clean-EOF inside), close, independent re-hash + constant-time compare. Hash mismatch also removes the output (see [10-known-issues](./10-known-issues.md) deviation 1). |
| `func VerifyDecompressedFile(compressedPath, restoredPath string) error` | Reads only the archive header (HUF1 or HUF2), hashes the restored file with `digest.FileSHA256`, compares in constant time. No decompression. |
| `var Stdout io.Writer` / `var Stderr io.Writer` | Summary / guidance destinations (default `os.Stdout`/`os.Stderr`); the menu repoints them for testability. |

## `cmd/huffzip/main.go` — CLI dispatch and interactive menu (file-local except `main`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `func readLineTrimmed(r *bufio.Reader) (string, bool)` | Reads fragments with `ReadSlice('\n')` up to the 4096-byte cap (storing only the first cap bytes but continuing to consume to end-of-line, so the next prompt starts clean and memory stays bounded); strips trailing `\n` and optional `\r`. `false` only on EOF/error before any input. A final unterminated line counts as a line. |
| `func runInteractiveMenu(stdin io.Reader, stdout, stderr io.Writer, eng *engine.Engine) int` | Menu loop (options 1–5): shows the active engine/format; option 1 compresses via the active engine, 2 auto-detects/auto-switches the decoder, 3 verifies either format, 4 lists engines and switches live (unknown/empty rejected), 5/EOF exits. Continues on empty/invalid input; operation failures never exit the loop. Repoints `ops.Stdout`/`ops.Stderr` at the menu's writers for the duration. |
| `func printUsage(prog string, defEng *engine.Engine)` | Prints the five usage forms (menu / compress / decompress / verify / engines) plus the `Default compress engine: vN [HUFN]` line and the engine list to stderr. |
| `func main()` | Order-independent `-e`/`--engine`/`--engine=NAME`/`--list-engines`/`-h` parsing (before or after the subcommand, `--` ends flags); `engines`/`--list-engines` → listing on stdout; no positionals or `menu` → interactive menu with the selected engine; `compress|decompress|verify` (exactly 3 positionals) → the operation (explicit `-e` decompress is strict, omitted `-e` auto-detects), error→`Error: …` + exit 1, success/help→exit 0; anything else → usage + exit 1. No registered engines → clean error + exit 1. |

## Library & imported-function glossary

Every function this codebase *calls* (vs. defines) is listed below by the package it comes from. "Used in" names the module(s) that call it; signatures are abbreviated — see `go doc` for the full declaration. Project-internal helpers are at the end.

### `bufio` — buffered stream I/O (64 KiB everywhere)

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `bufio.NewReaderSize(r, 65536)` / `bufio.NewWriterSize(w, 65536)` | Buffered reader/writer with a 64 KiB buffer — the streaming chunk size shared with the C version. Output bytes are independent of chunk size. | ops, bitstream, digest, header (reader) |
| `(*Reader).ReadSlice(delim)` | Reads until `delim`, returning `ErrBufferFull` for over-long fragments — the basis of `readLineTrimmed`'s bounded, remainder-discarding line reader. | main |
| `(*Reader).ReadByte()` | Next buffered byte; `io.EOF` at clean end — the basis of `bitstream.Reader.ReadBit`. | bitstream |
| `(*Reader).Peek(1)` | Non-consuming lookahead; EOF iff no trailing byte remains — replaces the C manual buffer-position checks in `VerifyCleanEOF`. | bitstream |
| `(*Writer).WriteByte(b)` | Buffers one byte (flushing at 64 KiB). | bitstream |
| `(*Writer).Flush()` | Pushes buffered bytes downstream; errors checked at every finalize point. | bitstream, header callers (ops) |

### `crypto/sha256`, `crypto/subtle`, `encoding/hex` — digests

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `sha256.New()` | Creates a streaming SHA-256 `hash.Hash` (replaces OpenSSL EVP). | digest |
| `hash.Hash.Write(p)` / `hash.Hash.Sum(nil)` | Feeds one 64 KiB chunk / finalizes into the 32-byte digest. | digest |
| `subtle.ConstantTimeCompare(a, b)` | Constant-time compare (no early exit) for digest verification — timing side-channel safe (the analogue of `CRYPTO_memcmp`). | ops (decompress/verify) |
| `hex.EncodeToString(b)` | Lowercase hex encoding used by `digest.Hex`. | digest |
| `io.Copy(dst, src)` | Streams a whole file into the hash in buffer-sized chunks for `FileSHA256`. | digest |

### `encoding/binary` — little-endian serialization

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `binary.LittleEndian.PutUint16/PutUint64(dst, v)` | Serializes with explicit shifts (least-significant byte first) — byte-identical on any host endianness; no struct aliasing. | util |
| `binary.LittleEndian.Uint16/Uint64(src)` | Inverse reads. | util |

### `container/heap` — deterministic min-heap

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `heap.Init/Push/Pop(h, x)` | Maintains the heap invariant via the package's `Less` (`nodeLess`: `(freq, id)` total order). Because the order is total, pop results do not depend on the heap's internal array layout — determinism survives any heap implementation detail. | huffman |

### `os`, `io`, `fmt`, `errors`, `strings` — files, errors, console

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `os.Open(path)` / `os.Create(path)` | Open (read) / create-or-truncate (write) files. Errors wrapped with `%w` and the path. | ops, digest |
| `(*os.File).Close()` | Flushes and releases; checked at finalize points (output integrity). | ops, digest |
| `os.Remove(path)` | Deletes a partial output file after any failed compression/decompression, so failures never leave corrupt artifacts behind. | ops (`removePartial`) |
| `io.ReadFull(r, buf)` | Reads exactly `len(buf)` bytes or errors (`UnexpectedEOF` on short reads) — used for the fixed header and each freq entry; short reads at EOF are classified as archive-validation failures. | header |
| `io.EOF` / `io.ErrUnexpectedEOF` | Clean-end sentinels distinguishing validation failures from I/O failures. | bitstream, header, ops |
| `fmt.Errorf("…: %w", err)` | Error wrapping with context (`Error: …` lines get the underlying cause appended). | everywhere |
| `errors.Is(err, sentinel)` | Matches wrapped sentinels (`header.ErrInvalidArchive`, `bitstream.ErrIO`, `io.EOF`). | ops, header, bitstream, tests |
| `fmt.Fprint/Fprintf/Fprintln(w, …)` | Formatted output (summaries on stdout, `Error: …` diagnostics on stderr). | ops, main |
| `strings.TrimSuffix`, `strings.Builder` | CRLF stripping and bounded line assembly in the menu reader. | main |
| `os.Exit(code)` | Process exit code (0 success, 1 any failure) from `main`. | main |

### Project-internal helpers worth knowing (all unexported)

| Helper | What it does | Why it exists |
| ------ | ------------ | ------------- |
| `nodeLess` (huffman) | `(freq, id)` total order for the min-heap. | The single source of determinism: unique ids make every comparison strict, so encoder/decoder trees always match. |
| `nodeHeap` (huffman) | `container/heap` adapter over `[]*Node`. | Tree construction using the stdlib heap while keeping the (freq, id) order in one place. |
| `generateCodesRec` (huffman) | DFS recording left=0/right=1 paths into the code table. | Code generation isolated from file I/O. |
| `encodeSingleSymbolFast` / `encodeWithFastCodes` (engine) | Single-symbol bulk codec and register-local 64-bit encode workers. | The v2/v3 hot paths, factored so each engine callback stays short. |
| `removePartial` (ops) | Best-effort `os.Remove` of a failed operation's output. | The "no corrupt artifacts" guarantee in one place. |
| `readLineTrimmed` (main) | One trimmed stdin line (LF/CRLF stripped, overlong tail discarded, memory bounded). | Interactive menu input without leftover-newline or unbounded-read bugs. |
| `PutUint16LE` / `GetUint64LE` … (util) | Thin wrappers over `encoding/binary` little-endian (de)serialization. | Portable `.huf` layout on any host endianness; the C names kept for cross-referencing. |

## Data structures

| Type | Package | Role |
| ---- | ------- | ---- |
| `huffman.Node` | huffman | Tree node: `Freq`, unique tie-break `ID`, `Symbol`, `IsLeaf`, `Left`/`Right`. |
| `nodeHeap` | huffman | `[]*Node` implementing `heap.Interface` — at most one entry per distinct symbol at a time, so no unbounded growth is needed. |
| `huffman.Code` | huffman | `Bits[256]` (0/1 per entry) + `Length` — up to 255-bit codes without integer overflow. |
| `header.Header` | header | In-memory mirror of the on-disk header + `Freq[256]` (HUF1) / `CodeLengths[256]` (HUF2). |
| `engine.Engine` | engine | Registry entry: name/description/format + analyze/encode/decode callbacks. |
| `engine.FastCode` / `LutEntry` / `FlatNode` | engine | v2 packed code (LSB bits + len), 2-byte LUT slot, flat-tree node. |
| `engine.CanonicalTable` | engine | v3 treeless tables: `FirstCode`/`BlCount`/`FirstSym` per length + `SortedSyms` + `MaxLen`. |
| `bitstream.Writer64` / `Reader64` | bitstream | 64-bit MSB accumulators with bulk refill (`Refill`) and clean-EOF64 audit. |
| `bitstream.Writer` / `bitstream.Reader` | bitstream | 64 KiB `bufio` buffers + partial-byte state (`bitCount`, `bitsRemaining`, sticky error / EOF flags). |
| `ops.Stdout` | ops | Summary writer (default `os.Stdout`); menu repoints it for testability. |
| Constants | header | `MagicV1`/`MagicV2`, `FmtHUF1` (1) / `FmtHUF2` (2), `MaxCodeBits` (56), `FixedSize` (48), `HUF2HeaderSize` (304). |
| Constants | huffman | `MaxSymbols` (256). `ioBufferSize` (64 KiB) is mirrored per streaming package (bitstream, digest, ops) rather than shared, keeping packages decoupled. |

## Cross-cutting conventions

- **Errors:** every public function returns an `error` (or a value + error) wrapping the underlying cause with `%w`; `main` prints one `Error: ...` line to stderr and exits 1. Nothing panics on bad input — malformed archives return errors from `header.Read` / `bitstream.VerifyCleanEOF`. Partial output files are removed on failure.
- **Memory:** no manual allocation to audit — the GC owns the tree and buffers; streaming keeps resident memory O(64 KiB) regardless of file size (see [07 · Diagnostics](./08-memory-and-performance-diagnostics.md) for the race detector / pprof equivalents of the C sanitizer workflow).
- **Determinism is a feature:** ascending insertion + `(freq, id)` ordering guarantee byte-identical archives across platforms and architectures — any change to ordering is a format-breaking change (see the versioning note under Contributing, and the C-oracle byte-compare in [06 · Test Cases](./07-test-cases-and-verification.md)).

[← Back to README](../README.md)
