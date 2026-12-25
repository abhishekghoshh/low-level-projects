# 3. Function Reference

[← Back to README](../README.md)

Every function is declared in `include/huffzip.h` (except the `static`, file-local helpers) and documented in-source with Doxygen-style `@brief`/`@param`/`@return` comments. Below is the signature, the file it lives in, and what it does internally — a quick map for readers and contributors. Start with the entry points (`main` → `compress_file` / `decompress_file` / `verify_decompressed_file`), then follow each call down one module at a time.

Module map (arrows = "calls"):

```mermaid
flowchart TB
    MAIN["src/main.c<br/>main · menu · usage"] --> COMP["src/compress.c<br/>compress / decompress / verify"]
    COMP --> HDR["src/header.c<br/>write/read_header"]
    COMP --> BIT["src/bitstream.c<br/>BitWriter / BitReader"]
    COMP --> HUF["src/huffman.c<br/>tree + codes"]
    COMP --> SHA["src/sha256.c<br/>EVP helpers"]
    HDR --> UTIL["src/util.c<br/>LE serialization"]
    HUF -. "internal: heap + DFS" .-> HUFUTIL["node_less · heap_push/pop<br/>generate_codes_rec"]
    DEPS["OpenSSL<br/>libcrypto (EVP)"] -.-> SHA
    DEPS -.-> COMP
```

## `src/util.c` — little-endian serialization (portable on any endianness)

| Signature | What it does internally |
| --------- | ----------------------- |
| `void put_u16_le(uint8_t *dst, uint16_t val)` | Writes `val & 0xFF` to `dst[0]`, `(val >> 8) & 0xFF` to `dst[1]`. Shifts/masks only — never aliases the value — so output bytes are identical on LE and BE hosts. |
| `void put_u64_le(uint8_t *dst, uint64_t val)` | Loops 8 times: `dst[i] = (val >> 8*i) & 0xFF` (least-significant byte first). |
| `uint16_t get_u16_le(const uint8_t *src)` | `src[0] \| (src[1] << 8)` — exact inverse of `put_u16_le`. |
| `uint64_t get_u64_le(const uint8_t *src)` | ORs `src[i] << 8*i` for `i = 0..7` into a zeroed accumulator. |

## `src/sha256.c` — OpenSSL EVP SHA-256 helpers

| Signature | What it does internally |
| --------- | ----------------------- |
| `void print_sha256_hex(const uint8_t hash[32])` | Prints each of the 32 digest bytes as `%02x` (64 hex chars, no newline — callers add it). |
| `bool compute_file_sha256(const char *path, uint8_t out[32])` | Opens @p path, streams it in 64 KiB chunks through `EVP_DigestInit_ex`/`Update`/`Final_ex` (`EVP_sha256()`), frees the context+buffer on every path, and verifies `digest_len == 32`. Returns `false` with a stderr message on open/read/OpenSSL failure. |
| `bool analyze_input_file(FILE *fp, uint64_t freq[256], uint64_t *out_size, uint8_t out[32])` | Compression Pass 1 in a single streaming read: zeroes `freq`, then per 64 KiB chunk increments `freq[byte]`, adds to a checked `total` (guards `total + nread` overflow), and feeds the same bytes to the EVP context. Writes `*out_size`/`out` only on full success. |

## `src/huffman.c` — deterministic min-heap, tree, and code table

| Signature | What it does internally |
| --------- | ----------------------- |
| `static bool node_less(const HuffmanNode *a, const HuffmanNode *b)` | Total order: lower `freq` first, ties by unique `id`. This is the sole source of (in)determinism — ids make every comparison strict. |
| `static HuffmanNode *create_node(...)` | `malloc`s one node and fills all fields; returns `NULL` on OOM. |
| `static void heap_push(MinHeap *heap, HuffmanNode *node)` | Appends at `data[size++]`, then sifts up swapping with the parent while `node_less(child, parent)`. |
| `static HuffmanNode *heap_pop(MinHeap *heap)` | Takes `data[0]`, moves the last element to the root, sifts down toward the smaller child. Returns `NULL` if the heap is empty. |
| `static void heap_free_all(MinHeap *heap)` | `free_huffman_tree` on every node still in the heap, then `size = 0`. Error-path cleanup only. |
| `HuffmanNode *build_huffman_tree(const uint64_t freq[256], bool *alloc_failed)` | Pushes a leaf per `freq[s] > 0` (ascending `s`, `id = s`); repeatedly pops the two minima, merges them under a new internal node (`id = next_id++`, starting at 256), pushes it back; returns the last pop as root. All-zero table → `NULL` with `*alloc_failed == false` (empty file); OOM → frees the whole forest, sets `*alloc_failed`, returns `NULL`. Handles the single-symbol case naturally (one leaf = root). |
| `static void generate_codes_rec(node, codes, path, depth)` | DFS: at a leaf, `memcpy`s `path[0..depth)` into `codes[symbol]` and sets its `length`; otherwise recurses left with `path[depth]=0`, right with `=1`. |
| `void generate_codes(const HuffmanNode *root, HuffmanCode codes[256])` | Zeroes the table; `NULL` root → all-zero table. Lone-leaf root → single 1-bit code `0` (prevents a zero-length code that would infinite-loop the decoder). Otherwise delegates to `generate_codes_rec`. Codes are bit arrays up to 255 bits, immune to 64-bit overflow. |
| `void free_huffman_tree(HuffmanNode *root)` | Post-order recursive free (children, then node); `NULL`-safe. |

## `src/bitstream.c` — buffered MSB-first bit I/O

| Signature | What it does internally |
| --------- | ----------------------- |
| `void bitwriter_init(BitWriter *bw, FILE *fp)` | Stores the stream; `buf_pos`/`cur_byte`/`bit_count` = 0. |
| `bool bitwriter_write_bit(BitWriter *bw, uint8_t bit)` | `cur_byte = (cur_byte << 1) \| (bit & 1)`; at 8 bits the byte joins the 64 KiB buffer (flushed with one `fwrite` when full). Returns `false` only on flush-write failure. |
| `bool bitwriter_flush(BitWriter *bw, uint8_t *out_padding_bits)` | If a partial byte is pending, left-shifts it to the MSB side (`<< (8 - bit_count)`, zero on the right) and appends it; flushes remaining buffered bytes; reports the pad count (0..7) via `out_padding_bits` if non-`NULL`. |
| `void bitreader_init(BitReader *br, FILE *fp)` | Stores the stream; `buf_len`/`buf_pos`/`bits_remaining` = 0, `io_error = false`. |
| `bool bitreader_read_bit(BitReader *br, uint8_t *out_bit)` | When the current byte is exhausted, refills the 64 KiB buffer (`fread`); on 0 bytes read returns `false` (setting `io_error` iff `ferror`). Extracts `(cur_byte >> (bits_remaining-1)) & 1` — MSB first. |
| `bool bitreader_verify_clean_eof(BitReader *br, uint8_t expected_padding)` | Strict end-of-stream audit: `bits_remaining` must equal the header's padding, the low pad bits must all be 0, the buffer must hold no unread bytes, and one probe `fread` must hit EOF (no trailing garbage). Any violation → stderr message + `false`. |

## `src/header.c` — `.huf` header I/O (48-byte fixed part + freq table)

| Signature | What it does internally |
| --------- | ----------------------- |
| `bool write_header(FILE *fp, const HuffHeader *hdr)` | Assembles the 48-byte fixed block in a stack array (`magic`, `version`, `padding_bits`, LE `symbol_count`, LE `original_size`, 32-byte digest), `fwrite`s it, then writes one 9-byte entry (`symbol` + LE `freq`) per present symbol in ascending byte order. |
| `bool read_header(FILE *fp, HuffHeader *hdr)` | Zeroes `*hdr`, reads and validates: exact 48 bytes, magic `"HUF1"`, `version == 1`, `padding_bits ≤ 7`, `symbol_count ≤ 256`, count/size consistency (both zero or both non-zero), no padding for empty files; then per entry: strictly ascending symbols (rejects duplicates/out-of-order), non-zero freq, overflow-checked running sum; finally `sum(freq) == original_size`. Any violation → stderr message + `false`. |

## `src/compress.c` — core operations (the public verbs)

| Signature | What it does internally |
| --------- | ----------------------- |
| `bool compress_file(const char *input_path, const char *output_path)` | Rejects identical paths. Pass 1: `analyze_input_file` (freq + size + SHA-256). Builds the tree, generates codes, and **pre-computes `padding_bits`** overflow-safely (`(freq%8)·(len%8)` accumulated mod 8, plus a payload-byte estimate for the summary) so the header can be written sequentially. Rewinds the input (`fseek` — hence the seekable-file requirement), writes the header, then Pass 2 streams the input through `BitWriter`. Cross-checks the flush pad against the pre-computed value. On any failure: closes, frees everything, and `remove()`s the partial archive. |
| `bool decompress_file(const char *compressed_path, const char *output_path)` | `read_header` → rebuild the identical tree → decode: lone-leaf root consumes one `0` bit per byte; otherwise walks bits (0=left, 1=right) leaf-to-leaf, buffering output in 64 KiB chunks. Then `bitreader_verify_clean_eof`, close, and an **independent** re-hash of the restored file from disk compared with the header digest via constant-time `CRYPTO_memcmp`. Any decode/IO error removes the partial output and returns `false`; a hash mismatch also returns `false` (output kept for inspection, result reported as FAILED). |
| `bool verify_decompressed_file(const char *compressed_path, const char *restored_path)` | Reads only the archive header, hashes the restored file with `compute_file_sha256`, and compares digests with `CRYPTO_memcmp`. No decompression. |

## `src/main.c` — CLI dispatch and interactive menu (file-local except `main`)

| Signature | What it does internally |
| --------- | ----------------------- |
| `static bool read_line_trimmed(char *buf, size_t size)` | `fgets` one line; strips trailing `\n` and optional `\r`; if the line overflowed the buffer, consumes/discards the remainder so the next prompt starts clean. `false` only on EOF/error before any input. |
| `static int run_interactive_menu(void)` | Menu loop (options 1–4): prompts for paths with `read_line_trimmed`, dispatches to `compress_file`/`decompress_file`/`verify_decompressed_file`, continues on empty/invalid input, exits on option 4 or EOF. Operation failures never exit the loop. |
| `static void print_usage(const char *prog)` | Prints the four usage forms (menu / compress / decompress / verify) to stderr. |
| `int main(int argc, char *argv[])` | No args or `menu` → interactive menu; `compress|decompress|verify <a> <b>` (exactly 4 args) → the matching operation, mapping `bool` to `EXIT_SUCCESS`/`EXIT_FAILURE`; anything else → usage + `EXIT_FAILURE`. |

## Library & imported-function glossary

Every function this codebase *calls* (vs. defines) is listed below by the header it comes from. "Used in" names the module(s) that call it; signatures are abbreviated — see the system/OpenSSL header for the full declaration. Project-internal `static` helpers are at the end.

### `<stdio.h>` — buffered file & console I/O

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `fopen(path, mode)` | Opens a file (`"rb"`/`"wb"` — binary mode matters: text mode would corrupt payloads on Windows). NULL on failure; `errno` explains why. | compress, sha256 (`compute_file_sha256`) |
| `fclose(fp)` | Flushes and releases a stream; failure is checked at finalize points (output integrity). | compress, sha256 |
| `fread(buf, 1, n, fp)` | Reads up to `n` bytes; short reads signal EOF/error (checked via `ferror`). Streaming passes read in 64 KiB chunks this way. | sha256, compress, bitstream |
| `fwrite(buf, 1, n, fp)` | Writes `n` bytes; return value compared to `n` to catch short writes (disk full, etc.). | compress, header, bitstream |
| `fseek(fp, 0, SEEK_SET)` | Rewinds the input for Pass 2. Fails on non-seekable streams (pipes) — compression requires a seekable input by design. | compress |
| `printf` / `fprintf(stderr, …)` | Formatted output (summaries on stdout, `Error: …` diagnostics on stderr). | everywhere |
| `fflush(stdout)` | Pushes buffered console output before interactive prompts. | main (menu) |
| `remove(path)` | Deletes a partial output file after any failed compression/decompression, so failures never leave corrupt artifacts behind. | compress |
| `ferror(fp)` | Distinguishes I/O error from clean EOF after a short `fread`. | sha256, compress, bitstream |

### `<stdlib.h>` — allocation & process exit

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `malloc(n)` | Heap allocation (buffers, Huffman nodes, code tables, digests context). NULL-checked on every path; failure degrades to a clean error + cleanup. | everywhere |
| `free(p)` | Releases heap memory; NULL-safe. Every allocation has a matching free, including error-path `goto cleanup` routes. | everywhere |
| `exit(code)` | Terminates the process flushing stdio (used only via `return` from `main` in practice — `EXIT_SUCCESS`/`EXIT_FAILURE`). | main (indirectly) |

### `<string.h>` — memory & string primitives

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `memset(p, c, n)` | Fills `n` bytes with `c` — zeroes frequency tables, headers, and code tables before use. | sha256, compress, huffman, header |
| `memcpy(dst, src, n)` | Byte copy (code paths during DFS, header fields, digest staging). Sizes are caller-checked. | huffman, header |
| `memcmp(a, b, n)` | Byte compare returning 0 iff equal — prefix-freeness tests and magic validation. | header, tests |
| `strlen(s)` | Length of a NUL-terminated string (menu input handling). | main |
| `strcmp(a, b)` | Lexicographic compare; 0 iff equal (submenu/CLI verb matching). | main |

### `<errno.h>` — error reporting

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `errno` / `strerror(errno)` | Thread-local error code → human-readable message in every `Error: …` diagnostic. | compress, sha256, header, bitstream |

### `<inttypes.h>` — portable integer printing

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `PRIu64` (macro) | Format specifier for `uint64_t` in `printf` (sizes, frequencies) — portable across LP64/LLP64. | compress, header |

### OpenSSL EVP (`<openssl/evp.h>`, `<openssl/crypto.h>`) — SHA-256 & constant-time compare

| Function | What it does | Used in |
| -------- | ------------ | ------- |
| `EVP_MD_CTX_new()` / `EVP_MD_CTX_free(ctx)` | Allocates/releases a digest context. Paired on every path, including OOM early exits. | sha256 |
| `EVP_sha256()` | Selects the SHA-256 algorithm descriptor for `EVP_DigestInit_ex`. | sha256 |
| `EVP_DigestInit_ex(ctx, EVP_sha256(), NULL)` | Initializes hashing; returns 1 on success (checked). | sha256 |
| `EVP_DigestUpdate(ctx, buf, n)` | Feeds `n` bytes (one 64 KiB chunk) into the running digest. | sha256 |
| `EVP_DigestFinal_ex(ctx, out, &len)` | Finalizes into the 32-byte `out` digest; `len` verified == `SHA256_LEN`. | sha256 |
| `CRYPTO_memcmp(a, b, n)` | Constant-time compare (no early exit) for digest verification — timing side-channel safe. | compress (decompress/verify paths) |

### Project-internal helpers worth knowing (all `static`)

| Helper | What it does | Why it exists |
| ------ | ------------ | ------------- |
| `node_less` (huffman.c) | `(freq, id)` total order for the min-heap. | The single source of determinism: unique ids make every comparison strict, so encoder/decoder trees always match. |
| `heap_push` / `heap_pop` / `heap_free_all` (huffman.c) | Min-heap sift-up/sift-down and forest cleanup. | Tree construction without leaks on OOM paths. |
| `generate_codes_rec` (huffman.c) | DFS recording left=0/right=1 paths into code table. | Code generation isolated from file I/O. |
| `read_line_trimmed` (main.c) | One trimmed stdin line (LF/CRLF stripped, overlong tail discarded). | Interactive menu input without buffer-overflow or leftover-newline bugs. |
| `put_u16_le` / `get_u64_le` … (util.c) | Explicit little-endian (de)serialization via shifts. | Portable `.huf` layout on any host endianness; no struct aliasing. |

## Data structures (`include/huffzip.h`)

| Type | Role |
| ---- | ---- |
| `HuffmanNode` | Tree node: `freq`, unique tie-break `id`, `symbol`, `is_leaf`, `left`/`right`. |
| `MinHeap` | Fixed `data[256]` array + `size` — at most one entry per distinct symbol, so no dynamic growth is needed. |
| `HuffmanCode` | `bits[256]` (0/1 per entry) + `length` — up to 255-bit codes without integer overflow. |
| `HuffHeader` | In-memory mirror of the on-disk header + `freq[256]`. |
| `BitWriter` / `BitReader` | 64 KiB buffers + partial-byte state (`bit_count`, `bits_remaining`, `io_error`). |
| Constants | `HUFF_MAGIC_LEN`/`HUFF_VERSION` (format `HUF1` v1), `SHA256_LEN` (32), `MAX_SYMBOLS` (256), `IO_BUFFER_SIZE` (64 KiB), `MAX_PATH_LEN` (4096), `FIXED_HDR_SIZE` (48). |

## Cross-cutting conventions

- **Errors:** every public function returns `bool` (or `NULL`/status) and prints one `Error: ...` line to stderr; nothing aborts. Callers always clean up (`goto cleanup` in `compress.c`, RAII-style). Partial output files are removed on failure.
- **Memory:** heap-allocated buffers/trees are freed on every path — validate with the unit tests under AddressSanitizer (see [Contributing](./09-contributing.md)).
- **Determinism is a feature:** ascending insertion + `(freq, id)` ordering guarantee byte-identical archives across platforms/compilers — any change to ordering is a format-breaking change (see the versioning note under Contributing).

[← Back to README](../README.md)
