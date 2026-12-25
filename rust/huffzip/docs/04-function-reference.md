# 3. Function Reference

[← Back to README](../README.md)

Every public function is declared in `src/lib.rs`'s module tree (each module file is its own declaration site; `lib.rs` only wires the modules and hosts the format constants) and documented in-source with `///` doc comments (what it does + why). Below is the signature, the file it lives in, and what it does internally — a quick map for readers and contributors. Start with the entry points (`main` → `compress_file` / `decompress_file` / `verify_decompressed_file`), then follow each call down one module at a time.

Module map (arrows = "calls"):

```mermaid
flowchart TB
    MAIN["src/main.rs<br/>main · menu · usage"] --> COMP["src/compress.rs<br/>compress / decompress / verify"]
    COMP --> HDR["src/header.rs<br/>write/read_header"]
    COMP --> BIT["src/bitstream.rs<br/>BitWriter / BitReader"]
    COMP --> HUF["src/huffman.rs<br/>tree + codes"]
    COMP --> SHA["src/sha256.rs<br/>sha2 helpers"]
    HDR --> UTIL["src/util.rs<br/>LE serialization"]
    HUF -. "internal: HeapEntry Ord + DFS" .-> HUFUTIL["HeapEntry::cmp<br/>generate_codes_rec"]
    DEPS["sha2 crate<br/>(pure-Rust SHA-256)"] -.-> SHA
    DEPS -.-> COMP
```

## `src/util.rs` — little-endian serialization (portable on any endianness)

| Signature | What it does internally |
| --------- | ----------------------- |
| `pub fn put_u16_le(dst: &mut [u8], val: u16)` | Writes `val & 0xFF` to `dst[0]`, `(val >> 8) & 0xFF` to `dst[1]`. Shifts/masks only — never aliases the value — so output bytes are identical on LE and BE hosts. |
| `pub fn put_u64_le(dst: &mut [u8], val: u64)` | Loops 8 times: `dst[i] = (val >> 8*i) & 0xFF` (least-significant byte first). |
| `pub fn get_u16_le(src: &[u8]) -> u16` | `src[0] | (src[1] << 8)` — exact inverse of `put_u16_le`. |
| `pub fn get_u64_le(src: &[u8]) -> u64` | ORs `src[i] << 8*i` for `i = 0..7` into a zeroed accumulator. |

## `src/sha256.rs` — `sha2`-crate SHA-256 helpers

| Signature | What it does internally |
| --------- | ----------------------- |
| `pub fn sha256_hex(hash: &[u8; 32]) -> String` | Formats each of the 32 digest bytes as `%02x` (64 hex chars, no newline — callers add it). Returns a `String` instead of printing, so library code has no hidden stdout writes. |
| `pub fn digests_equal(a: &[u8; 32], b: &[u8; 32]) -> bool` | Constant-time compare: XORs all 32 byte pairs into an accumulator and checks it is zero — no early exit, matching OpenSSL's `CRYPTO_memcmp` semantics without an extra dependency. |
| `pub fn compute_file_sha256(path: &Path) -> Result<[u8; 32]>` | Opens `path`, streams it in 64 KiB chunks through `Sha256::update`, finalizes, and copies the digest out. Open/read failures return `Err` with the C-mirroring message. |
| `pub fn hash_reader<R: Read>(reader: &mut R) -> Result<[u8; 32]>` | Hashes everything readable from `reader` in [`IO_BUFFER_SIZE`] chunks. |
| `pub fn hash_reader_chunked<R: Read>(reader: &mut R, chunk_size: usize)` | Same, with an explicit chunk size (proves chunk-independence in tests). |
| `pub fn analyze_input<R: Read>(reader: &mut R) -> Result<([u64; 256], u64, [u8; 32])>` | Compression Pass 1 in a single streaming read: zeroes `freq`, then per 64 KiB chunk increments `freq[byte]`, adds to a checked `total` (guards `total + n` overflow), and feeds the same bytes to the hasher. Returns `(freq, total, digest)` only on full success. |
| `pub fn analyze_input_chunked(...)` | `analyze_input` with an explicit chunk-size seam (see `hash_reader_chunked`). |
| `pub fn analyze_input_v2(reader)` / `analyze_input_v2_chunked(...)` | v2/v3 Pass 1: four interleaved histograms summed at the end (identical results; breaks store-to-load stalls on repeated bytes). |

## `src/huffman.rs` — deterministic heap, tree, and code table

| Signature | What it does internally |
| --------- | ----------------------- |
| `impl Ord for HeapEntry` (private) | Reversed `(freq, id)` comparison so `BinaryHeap` (a max-heap) pops the *minimum* first. Ids are unique, so the order is total: `BinaryHeap` tie behaviour can never introduce nondeterminism. |
| `HuffmanNode::leaf(symbol, freq)` | Builds a leaf; its `id` is the byte value itself. |
| `HuffmanNode::internal(left, right, id)` | Builds an internal node; `freq = left.freq + right.freq`; left is the first pop (0-branch), right the second (1-branch). |
| `pub fn build_huffman_tree(freq: &[u64; 256]) -> Option<Box<HuffmanNode>>` | Pushes a leaf per `freq[s] > 0` (ascending `s`, `id = s`); repeatedly pops the two minima, merges them under a new internal node (`id = next_id++`, starting at 256), pushes it back; returns the last pop as root. All-zero table → `None` (empty file). Handles the single-symbol case naturally (one leaf = root). Dropping the `Box` root frees the whole tree (RAII — the analogue of C's `free_huffman_tree`). |
| `fn generate_codes_rec(node, codes, path)` (private) | DFS: at a leaf, clones `path` into `codes[symbol]`; otherwise recurses left with `0` appended, right with `1` appended. |
| `pub fn generate_codes(root: Option<&HuffmanNode>) -> [HuffmanCode; 256]` | `None` root → all-empty table. Lone-leaf root → single 1-bit code `0` (prevents a zero-length code that would infinite-loop the decoder). Otherwise DFS via `generate_codes_rec`. Codes are bit vectors up to 255 bits, immune to 64-bit overflow. |
| `HuffmanCode::len()` / `is_empty()` | Codeword length in bits (0 for an absent symbol) / emptiness check. |
| `pub fn extract_depths(root, lengths, depth, max_depth)` | DFS recording tree depths as HUF2 candidate lengths (lone-leaf → depth 0; caller overrides to 1). |

## `src/bitstream.rs` — buffered MSB-first bit I/O

| Signature | What it does internally |
| --------- | ----------------------- |
| `BitWriter::new(writer)` | Stores the sink; empty buffer, no partial byte. |
| `BitWriter::write_bit(&mut self, bit: u8) -> Result<()>` | `cur_byte = (cur_byte << 1) | (bit & 1)`; at 8 bits the byte joins the 64 KiB buffer (written to the sink with one `write_all` when full). `Err` only on flush-write failure. |
| `BitWriter::write_code(&mut self, bits: &[u8]) -> Result<()>` | Loops `write_bit` over a codeword; the encoder calls this per input byte. |
| `BitWriter::flush(&mut self) -> Result<u8>` | If a partial byte is pending, left-shifts it to the MSB side (`<< (8 - bit_count)`, zero on the right) and appends it; writes remaining buffered bytes; returns the pad count (0..7). |
| `BitWriter::into_inner(self) -> W` | Recovers the sink after flushing (e.g. to finalize the file). |
| `BitReader::new(reader)` | Stores the source; empty buffer, `io_error = false`, `eof = false`. |
| `BitReader::read_bit(&mut self) -> Result<Option<u8>>` | When the current byte is exhausted, refills the 64 KiB buffer (`read`); on 0 bytes read returns `Ok(None)` (clean EOF). Extracts `(cur_byte >> (bits_remaining-1)) & 1` — MSB first. Genuine read failures return `Err` and set the internal `io_error` flag (checked via `io_error()`). |
| `BitReader::verify_clean_eof(self, expected_padding: u8) -> Result<R>` | Strict end-of-stream audit: `bits_remaining` must equal the header's padding, the low pad bits must all be 0, the buffer must hold no unread bytes, and one probe `read` must hit EOF (no trailing garbage). Consumes the reader and returns the underlying source on success. Any violation → `Err` with a C-mirroring message. |
| `BitReader::io_error(&self) -> bool` | Whether a read error (vs. clean EOF) has been recorded. |
| `BitWriter64::write_bits(bits, len)` / `flush()` / `seed(accum, bit_count)` | 64-bit MSB-aligned accumulator writer (BE words); `seed` hands register-local state to the final flush (C parity). | |
| `BitReader64::{new, refill, peek, consume, bits_avail, verify_clean_eof}` | Bulk-refill 64-bit reader; `peek` exposes the MSB window for LUT/canonical decode; exact padding audit. | |

## `src/engine.rs` + `engine_v1/v2/v3.rs` — pluggable engines

| Signature | What it does internally |
| --------- | ----------------------- |
| `pub struct HuffEngine` / `AnalyzeFn` / `EncodeFn` / `DecodeFn` | Registry entry + callback types (C `HuffEngine` parity): name, description, container format, analyze/encode/decode. |
| `pub fn builtin_engines() -> Vec<&'static HuffEngine>` | Compile-time registry (features `v1`/`v2`/`v3` plug engines in/out); validated + de-duplicated + capped like C's register path. |
| `pub fn find_engine(name)` / `default_engine()` / `best_engine_for_format(fmt)` / `engine_count()` / `engine_at(i)` | Lookups mirroring C (`huff_find_engine` etc.); default falls back to the newest remaining engine. |
| `pub fn format_name(fmt)` / `print_engines(active)` | `"HUF1"`/`"HUF2"`/`"UNKNOWN"`; C-exact listing text (name, format tag, `[active]`, description). |
| `ENGINE_V1` (`engine_v1.rs`) | Baseline HUF1: `analyze_input`, per-bit encode, pointer tree-walk decode. |
| `build_fast_codes(root)` / `FastCode` (`engine_v2.rs`) | Packed LSB-aligned codes (len 0 = >64-bit slow marker); returns max length. |
| `build_flat_tree(root)` / `FlatNode` / `fill_lut(root)` / `LutEntry` | Contiguous flat tree + 12-bit LUT (len 0 = fallback). |
| `encode_single_symbol_fast` / `encode_with_fast_codes` / `decode_single_symbol_fast` | Shared v2/v3 bulk + register-local accumulator helpers (C `fast_internal.h`). |
| `ENGINE_V2` (`engine_v2.rs`, feature `v2`) | Optimized HUF1 (byte-identical to v1): 4-way analyze, packed encode w/ >64-bit fallback, LUT+flat decode. |
| `limit_code_lengths(lengths, freq, max_bits)` (`engine_v3.rs`) | Clamp to 56 restoring exact Kraft equality (deepen longest/lowest-freq; shorten highest-freq) — C tie-breaks verbatim. |
| `build_canonical_table(code_lengths, Option<&mut [FastCode]>)` / `CanonicalTable` | Canonical (len,symbol) tables: `first_code`/`bl_count`/`first_sym`/`sorted_syms` + optional packed codes. |
| `fill_canonical_lut(canon)` | 12-bit LUT from canonical tables (len 0 = treeless slow path). |
| `ENGINE_V3` (`engine_v3.rs`, feature `v3`) | Canonical HUF2: 4-way analyze, packed canonical encode, LUT + 13..56-bit range decode (no tree). |

## `src/header.rs` — `.huf` header I/O (48-byte fixed part + freq table)

| Signature | What it does internally |
| --------- | ----------------------- |
| `pub fn write_header<W: Write>(writer: &mut W, hdr: &HuffHeader) -> Result<()>` | Assembles the 48-byte fixed block in a stack array (`magic`, `version`, `padding_bits`, LE `symbol_count`, LE `original_size`, 32-byte digest), writes it, then writes one 9-byte entry (`symbol` + LE `freq`) per present symbol in ascending byte order. |
| `pub fn read_header<R: Read>(reader: &mut R) -> Result<HuffHeader>` | Reads the 48-byte prefix, dispatching on magic (`"HUF1"`/`"HUF2"`), cross-checking the version byte, then per-format meta: HUF1 strictly ascending symbols / non-zero freqs / overflow-checked `sum(freq) == original_size`; HUF2 lengths ≤56, active-count == `symbol_count`, single-symbol length 1, exact Kraft `Σ2^(56−L) == 2^56`. Shared checks: `padding_bits ≤ 7`, `symbol_count ≤ 256`, count/size consistency, no padding for empty files. Short reads loop (`read_exact_or`) exactly like C's checked `fread`. |
| `pub fn huff_header_byte_size(hdr) -> u64` | On-disk header size: HUF1 `48 + 9N`, HUF2 `304` (48 empty). |
| `pub fn huff_prepare_header(hdr, root) -> Result<u64>` | Fills codec_meta (HUF1 code lengths; HUF2 depths capped at 56 with Kraft restored) + overflow-safe padding/payload math; returns payload bytes. |
| `fn read_exact_or<R: Read>(...)` (private) | Fills `buf` completely or errors with the caller's short-read message; retries on `Interrupted`. |

## `src/compress.rs` — core operations (the public verbs)

| Signature | What it does internally |
| --------- | ----------------------- |
| `pub fn compress_file(input_path: &Path, output_path: &Path) -> Result<()>` | Default-engine wrapper (`compress_file` in C): newest registered engine (v3 when enabled). |
| `pub fn compress_file_with_engine(engine, input, output)` | Rejects identical paths (input untouched). Pass 1 via `engine.analyze`; builds the tree; `huff_prepare_header` pre-computes padding + codec_meta; seeks to 0 (seekable-file requirement); writes the header; Pass 2 via `engine.encode_stream`. On any failure: one `Error: ...` line + partial archive removed. Summary includes `Engine / Format` (C-exact). |
| `pub fn decompress_file(compressed_path: &Path, output_path: &Path) -> Result<()>` | Auto wrapper (`decompress_file` in C): detects HUF1/HUF2 from the header magic, picks the newest compatible engine. |
| `pub fn decompress_file_with_engine(engine, ...)` / `decompress_file_ex(requested, strict_match, ...)` | Format-aware resolution: matching requested engine used as-is; strict mismatch fails cleanly with guidance + listing and **no** partial output; non-strict auto-selects the newest compatible engine (with a `Note:` line). HUF1 rebuilds its tree; HUF2 is treeless. Clean-EOF inside the engine, then independent re-hash (constant-time). Decode/IO errors remove partial output; hash mismatch returns `Err(HuffError::HashMismatch)` with output **kept** (as in C). |
| `pub fn verify_decompressed_file(compressed_path: &Path, restored_path: &Path) -> Result<()>` | Reads only the archive header, hashes the restored file with `compute_file_sha256`, and compares digests in constant time. No decompression. A mismatch returns `Err(HuffError::HashMismatch)` after printing the FAILED line (as in C). |
| `fn print_error(msg)` (private) | Prints the single `Error: ...` line to stderr (the C convention, centralized at the verb boundary). |
| `fn compress_inner` / `decompress_inner` / `verify_inner` (private) | Verb bodies without the print/remove policy, so the policy lives in exactly one place per verb. |

## `src/error.rs` — the shared error type

| Item | Role |
| ---- | ---- |
| `enum HuffError` | `Io(io::Error)` for underlying I/O failures; `Message(String)` for the strict-validation diagnostics (C's `Error: ...` strings, returned instead of printed); `HashMismatch` for a failed SHA-256 comparison. Implements `Display`, `std::error::Error`, and `From<io::Error>` so `?` works throughout. |
| `type Result<T>` | `std::result::Result<T, HuffError>` alias used by every fallible function. |
| `huff_err!(...)` macro (crate-private) | Builds `HuffError::Message(format!(...))` at the C `fprintf(stderr, ...)` sites. |

## `src/main.rs` — CLI dispatch and interactive menu (file-local except `main`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `fn read_line_trimmed(stdin: &mut impl BufRead) -> Option<String>` | `read_line` one line; strips trailing `\n` and optional `\r`; caps accepted length at `MAX_PATH_LEN`. `None` only on EOF/error before any input. |
| `fn run_interactive_menu(engine) -> ExitCode` | Menu loop (options 1–5): option 4 lists engines and switches live (unknown/empty rejected); compress writes the current engine's format; decompress auto-detects/auto-switches; verify handles both formats; exits on option 5 or EOF. Failures never exit the loop. |
| `fn print_usage(prog, def_eng)` | C-exact usage forms + `Default compress engine:` line + engine listing, to stderr. |
| `fn main() -> ExitCode` | Order-independent `-e`/`--engine`/`--engine=NAME` (before/after subcommand), `--list-engines`, `-h`/`--help`, `--` terminator; `engines`/`menu`; `compress|decompress|verify` dispatch (explicit `-e` = strict, absent = auto); exit 0/1. No registered engine → clean failure. |

## Library & imported-function glossary

Every function this codebase *calls* (vs. defines) is listed below by the crate it comes from. "Used in" names the module(s) that call it; signatures are abbreviated — see the `std` / `sha2` docs for the full declaration. Project-internal private helpers are at the end.

### `std::fs` + `std::io` — buffered file & console I/O

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `File::open(path)` | Opens a file for reading (binary by default on every platform — no text-mode translation, unlike C's `"rb"` discipline). | compress, sha256 |
| `File::create(path)` | Creates/truncates a file for writing; failure is the "Cannot open output file" diagnostic. | compress |
| `Read::read(buf)` | Reads up to `buf.len()` bytes; `Ok(0)` signals EOF. Header reads loop (`read_exact_or`) until the buffer is full or EOF, exactly like C's checked `fread`. | sha256, compress, bitstream, header |
| `Write::write_all(buf)` | Writes all bytes, retrying short writes; used for header, buffers, and decoded output. Short-write failure surfaces as `Err`. | compress, header, bitstream |
| `Seek::seek(SeekFrom::Start(0))` | Rewinds the input for Pass 2. Fails on non-seekable streams (pipes) — compression requires a seekable input by design. | compress |
| `BufReader::with_capacity(cap, inner)` / `BufWriter::with_capacity(cap, inner)` | 64 KiB buffered wrappers so small reads/writes (header entries, bit flushes) coalesce into few syscalls. | compress |
| `println!` / `eprint!`/`eprintln!` | Formatted output (summaries on stdout, `Error: …` diagnostics on stderr). | everywhere |
| `std::fs::remove_file(path)` | Deletes a partial output file after any failed compression/decompression, so failures never leave corrupt artifacts behind — guarded so the same-path rejection never deletes the input. | compress |
| `std::env::args()` | The process argument vector (`argv[0]` names the program in usage). | main |

### `std::collections::BinaryHeap` — deterministic min-order

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `BinaryHeap::push` / `pop` | Max-heap by `Ord`; `HeapEntry`'s reversed `(freq, id)` ordering makes `pop` yield the minimum, and unique ids make the order total (no ties). | huffman |

### `sha2` crate (v0.10) — SHA-256

| Item | What it does | Used in |
| ---- | ------------ | ------- |
| `Sha256::new()` | Creates a hasher state. | sha256 |
| `Digest::update(data)` | Feeds one 64 KiB chunk into the running digest. | sha256 |
| `Digest::finalize()` | Returns the 32-byte `GenericArray` digest; copied into `[u8; 32]` at the module boundary. | sha256 |

No other external crates are used. `sha2`'s transitive dependencies (`digest`, `crypto-common`, `generic-array`, `typenum`, `block-buffer`, `cfg-if`, `cpufeatures`, `libc`, `version_check`) come along for the ride and are pinned in `Cargo.lock`; no `subtle` crate is needed because the constant-time compare is a five-line accumulator loop.

### Project-internal helpers worth knowing (all private)

| Helper | What it does | Why it exists |
| ------ | ------------ | ------------- |
| `HeapEntry::cmp` (huffman.rs) | Reversed `(freq, id)` total order for the heap. | The single source of determinism: unique ids make every comparison strict, so encoder/decoder trees always match. |
| `generate_codes_rec` (huffman.rs) | DFS recording left=0/right=1 paths into the code table. | Code generation isolated from file I/O. |
| `read_exact_or` (header.rs) | Fills a buffer completely or errors; retries `Interrupted`. | `Read::read` may return short counts; header parsing must not misread. |
| `print_error` (compress.rs) | One `Error: ...` line to stderr. | The C diagnostic convention, centralized so verbs print exactly once. |
| `read_line_trimmed` (main.rs) | One trimmed stdin line (LF/CRLF stripped, length capped). | Interactive menu input without leftover-newline bugs. |
| `put_u16_le` / `get_u64_le` … (util.rs) | Explicit little-endian (de)serialization via shifts. | Portable `.huf` layout on any host endianness; no struct aliasing. |

## Data structures (`src/lib.rs` + module types)

| Type | Role |
| ---- | ---- |
| `HuffmanNode` | Tree node: `freq`, unique tie-break `id`, `symbol`, `is_leaf`, `left`/`right` (`Option<Box<…>>`). |
| `HeapEntry` | Private `BinaryHeap` wrapper giving `Box<HuffmanNode>` its reversed `(freq, id)` order. |
| `HuffmanCode` | `bits: Vec<u8>` (0/1 per entry) — up to 255-bit codes without integer overflow. |
| `HuffHeader` | In-memory mirror of the on-disk header + `freq[256]` + `code_lengths[256]` + `format_version`. |
| `BitWriter<W>` / `BitReader<R>` | 64 KiB buffers + partial-byte state (`bit_count`, `bits_remaining`, `io_error`). |
| `BitWriter64<W>` / `BitReader64<R>` | 64-bit MSB-aligned accumulator state (v2/v3fast I/O). |
| `HuffEngine` | Registry entry: name/description/format + analyze/encode/decode fn pointers. |
| `FastCode` / `FlatNode` / `LutEntry` / `CanonicalTable` | v2 packed codes + flat tree + 12-bit LUT; v3 canonical range tables. |
| `HuffError` | `Io` / `Message` / `HashMismatch` — see `src/error.rs`. |
| Constants | `HUFF_MAGIC`/`HUFF_MAGIC_V1` (`"HUF1"`), `HUFF_MAGIC_V2` (`"HUF2"`), `HUFF_VERSION` (1, legacy HUF1 alias), `HUFF_FMT_HUF1` (1), `HUFF_FMT_HUF2` (2), `HUF2_MAX_CODE_BITS` (56), `SHA256_LEN` (32), `MAX_SYMBOLS` (256), `MAX_TREE_NODES` (511), `IO_BUFFER_SIZE` (64 KiB), `MAX_CODE_LEN` (255), `MAX_PATH_LEN` (4096), `MAX_ENGINES` (16), `FIXED_HDR_SIZE` (48). |

## Cross-cutting conventions

- **Errors:** every public function returns `Result<T>`; the three verbs print one `Error: ...` line to stderr before returning `Err`, and nothing panics on user/input errors. Partial output files are removed on failure (except the kept-for-inspection hash-mismatch case, as in C).
- **Memory:** ownership is RAII — dropping the tree root or a writer closes/frees everything; there are no manual `free`/`fclose` paths to leak. Validate with the test suite (release profile included).
- **Determinism is a feature:** ascending insertion + `(freq, id)` ordering guarantee byte-identical archives across platforms/compilers — any change to ordering is a format-breaking change (see the versioning note under Contributing). The precomputed-fixture oracle in `tests/oracle.rs` guards this mechanically.

[← Back to README](../README.md)
