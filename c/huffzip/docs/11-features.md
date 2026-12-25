# Features

[← Back to README](../README.md)

huffzip is a lossless Huffman compressor CLI in C23 with SHA-256 verification (OpenSSL EVP), pluggable engines v1/v2/v3, and two self-contained `.huf` container formats (HUF1 and HUF2); for the design rationale read [Architecture](./00-architecture.md), for the on-disk layout read [File Format](./02-file-format.md), and for every function read the [Function Reference](./04-function-reference.md).

## Feature table

| Feature | What it does | Where (file/entry point) |
| --- | --- | --- |
| Lossless compression | Compresses one file into a self-contained `.huf` archive that restores the input byte-for-byte | `compress_file_with_engine()` in `src/compress.c`, `compress` dispatch in `src/main.c` |
| Decompression with format auto-detection | Detects HUF1/HUF2 from the header magic, selects a compatible engine (auto) or rejects a mismatched explicit engine (strict CLI), and removes partial output on failure | `decompress_file_ex()` and `decompress_file_with_engine()` in `src/compress.c`, `read_header()` in `src/header.c` |
| Standalone verification | Re-hashes an already-restored file against the archive header digest without decoding the payload | `verify_decompressed_file()` in `src/compress.c`, `verify` dispatch in `src/main.c` |
| SHA-256 integrity | Pass 1 streams the input digest into the 48-byte header, and decompression/verification recompute it and compare in constant time | `analyze_input_file()` and `compute_file_sha256()` in `src/sha256.c`, `CRYPTO_memcmp` checks in `src/compress.c` |
| Two-pass 64 KiB streaming | Reads the input once for frequencies, size, and hash, rewinds it, then streams the encoded payload in fixed 64 KiB chunks instead of loading the file whole | `IO_BUFFER_SIZE` in `include/huffzip.h`, `compress_file_with_engine()` in `src/compress.c` |
| Deterministic Huffman tree (HUF1) | Builds the identical tree on every platform by ordering heap nodes on `(freq, id)` with unique monotonic ids, and stores codes as bit arrays of up to 255 bits | `build_huffman_tree()` and `generate_codes()` in `src/huffman.c` |
| Pluggable engine registry | Registers, finds, lists, and defaults engines, rejects NULL/incomplete/duplicate/over-capacity registrations, lazily registers builtins idempotently, and compiles engines out with `-DENABLE_ENGINE_VN=0` | `huff_register_engine()`, `huff_find_engine()`, `huff_default_engine()`, and `huff_print_engines()` in `src/engine.c`, engine switches in `include/huffzip.h` |
| Engine v1 (baseline, HUF1) | The original bit-by-bit codec with a pointer-walking tree decoder, kept as the correctness reference | `ENGINE_V1` in `src/engine_v1.c` |
| Engine v2 (optimized, HUF1) | Emits byte-identical HUF1 archives faster via a 4-way interleaved histogram, packed codes, a 64-bit accumulator bitstream, and a 12-bit lookup table with flat-array fallback | `ENGINE_V2`, `build_fast_codes()`, and `fill_lut()` in `src/engine_v2.c`, `analyze_input_file_v2()` in `src/sha256.c` |
| Engine v3 (canonical, HUF2) | Caps code lengths at 56 bits with exact Kraft equality, assigns canonical codes, and decodes treelessly from code lengths via a 12-bit lookup table plus canonical range checks | `ENGINE_V3`, `build_canonical_table()`, and `limit_code_lengths()` in `src/engine_v3.c` |
| HUF1 container | Shares the 48-byte fixed prefix, then stores ascending `(symbol, freq)` entries at 9 bytes each (`48 + 9N` total) so the decoder rebuilds the identical tree | `write_header()` and `read_header()` in `src/header.c` |
| HUF2 container | Shares the same 48-byte fixed prefix, then stores a dense `code_lengths[256]` table (304 bytes total, or 48 bytes for an empty file) so decoding needs no tree | `huff_prepare_header()`, `write_header()`, and `read_header()` in `src/header.c` |
| Strict header validation | Validates magic/version agreement, padding range, symbol count, count/size consistency, and each format's table rules (HUF1 ascending nonzero frequencies summing to `original_size`; HUF2 lengths at most 56, matching active count, and exact Kraft equality) | `read_header()`, `read_huf1_meta()`, and `read_huf2_meta()` in `src/header.c` |
| Pre-computed padding and clean-EOF audit | Predicts padding and exact payload size before writing the header in one forward pass, cross-checks the flushed padding, and on decode requires exactly the recorded zero padding bits with no trailing bytes | `huff_prepare_header()` in `src/header.c`, `bitreader_verify_clean_eof()` in `src/bitstream.c`, `bitreader64_verify_clean_eof()` in `src/engine_v2.c` |
| Portable serialization | Writes multi-byte integers with explicit shift/mask little-endian helpers (plus big-endian u64 for v2/v3 bitstream words), never by aliasing structs | `put_u16_le()`, `put_u64_le()`, `put_u64_be()` and getters in `src/util.c`, declared in `include/huffzip.h` |
| CLI engine selection and listing | Accepts `-e`, `--engine`, and `--engine=NAME` before or after the subcommand, supports `engines`/`--list-engines`, `-h`/`--help`, and `--` to end flag parsing | `main()` and `print_usage()` in `src/main.c`, `huff_print_engines()` in `src/engine.c` |
| Interactive menu | When run with no arguments (or `menu`), offers compress, decompress, verify, live engine switching, and exit, exiting cleanly on EOF | `run_interactive_menu()` in `src/main.c` |
| Failure cleanup and error discipline | Rejects identical input/output paths, removes partial outputs on any failure, prints one `Error: …` line to stderr, and returns a nonzero exit without aborting on input errors | `compress_file_with_engine()` and `decompress_file_ex()` in `src/compress.c`, dispatch in `src/main.c` |
| Empty and single-symbol handling | Compresses empty input as a metadata-only archive and gives a lone symbol the 1-bit code `0`, with bulk zero-bit fast paths in v2/v3 | `generate_codes()` in `src/huffman.c`, `src/header.c`, `encode_single_symbol_fast()` in `src/engine_v2.c` and `src/fast_internal.h` |
| Portable build and test targets | The Makefile auto-detects OpenSSL (`pkg-config`, then Homebrew prefixes, then bare `-lcrypto`) and provides unit, shell integration, sanitizer-stress, and separate `san`/`vg`/`perf-bin` diagnostic builds | `Makefile`, `tests/test_huffzip.sh`, `tests/stress_san.sh` |

## Compression, decompression, and verification verbs

- **Compress** runs the shared container driver in `src/compress.c`: the selected engine analyzes the input, the header (including pre-computed padding) is written first, and the engine's encode callback streams the payload; on success it reports the engine, format, sizes, size ratio, and the original SHA-256.
- **Decompress** validates the header, resolves the decoder against the detected format, streams the payload back out, audits the clean EOF inside the engine, then independently re-hashes the restored file and compares it with the header digest in constant time, removing the output if decoding or the hash check fails.
- **Verify** reads only the archive header and hashes the restored file, so it can check a decompression result (or any file claiming to match an archive) without decoding anything.
- Exact command forms (including engine flags and the menu) are catalogued in [Example Commands](./06-example-commands.md).

## Engines and container formats

- Engines are values of the `HuffEngine` type in `include/huffzip.h` (name, description, container format, and `analyze`/`encode_stream`/`decode_stream` callbacks) held in a registry capped at `MAX_ENGINES` (16) entries in `src/engine.c`, so a future engine plugs in by adding callbacks and one registration line without touching callers.
- The default engine is the newest registered one (v3, then v2, then the first registered fallback), and each builtin can be compiled out individually with `-DENABLE_ENGINE_V1=0`, `-DENABLE_ENGINE_V2=0`, or `-DENABLE_ENGINE_V3=0`; `main.c` fails cleanly if no engine remains registered.
- Engines v1 and v2 both speak HUF1 and emit byte-identical archives that cross-decompress (exercised in `tests/test_huffzip.sh`), while v3 speaks HUF2; decompression without an explicit `-e` auto-selects the newest engine for the detected format, an explicit mismatched `-e` on the CLI fails with guidance, and the interactive menu auto-switches instead.
- HUF1 stores the frequency table and rebuilds the deterministic `(freq, id)` tree to decode (including codes longer than 64 bits, which v2 falls back to full bit-array codes for), whereas HUF2 stores only code lengths, builds canonical tables from them, and never allocates a tree on decode; see [File Format](./02-file-format.md) for byte layouts.

## Integrity, determinism, and corruption detection

- Determinism is load-bearing for HUF1: equal frequencies are broken by unique monotonic node ids (leaves use the byte value, internal nodes continue from 256), which makes the heap order total and the tree a pure function of the frequency table, identical across platforms and compilers.
- Header validation is strict in both formats before any payload is trusted: magic and version byte must agree, `padding_bits` must be 0–7, `symbol_count` must be at most 256 and consistent with `original_size`, an empty archive must have zero padding, HUF1 entries must be strictly ascending with nonzero overflow-checked frequencies summing exactly to `original_size`, and HUF2 lengths must be at most 56 with an active count matching `symbol_count` and exact Kraft equality (sum of `2^(56 − len)` equals `2^56`) for two or more symbols.
- Payload integrity is audited at stream end (exactly the header's padding count of zero bits remain and no trailing bytes follow) and by the end-to-end SHA-256 comparison, so mid-payload corruption, truncation, trailing garbage, dirty padding bits, and tampered restored files are all clean rejections rather than silent mis-decodes; the unit, integration, and sanitizer-stress suites in `tests/` cover these paths (see [Test Cases & Verification](./07-test-cases-and-verification.md)).

## Streaming and fast paths

- Compression is two-pass streaming over a seekable input file with fixed 64 KiB buffers and alphabet-sized tables, so memory stays independent of input size; the analyze pass collects frequencies, total size, and the SHA-256 digest in a single read.
- Engine v2 accelerates the HUF1 hot paths with a 4-way interleaved histogram pass, L1-resident packed codes pushed through a register-local 64-bit MSB-aligned accumulator, a 4096-entry 12-bit lookup table for shallow codes, a contiguous flat-node fallback for longer codes, bulk refills in its 64-bit reader, and bulk zero-bit handling for single-symbol streams.
- Engine v3 reuses the v2-style 4-way analysis and 64-bit accumulator helpers (shared via `src/fast_internal.h` and `engine_v2.c` when either fast engine is enabled) but encodes canonical codes of at most 56 bits and decodes longer codes treelessly by comparing the peeked bits against per-length `first_code` ranges.

## Limits and non-goals

- High-entropy data gains nothing: random bytes already sit at 8 bits per symbol, so the archive is the payload plus header and still round-trips correctly; these accepted design limits are listed in §8 of [Architecture](./00-architecture.md).
- Coding is per-symbol only, so repeated substrings are not exploited (that is LZ77's job in real codecs such as DEFLATE/gzip), and whole-bit code lengths leave up to roughly one bit per symbol versus entropy, which arithmetic coding would address and huffzip deliberately leaves out of scope (see §8 of [Architecture](./00-architecture.md)).
- Header overhead is fixed and unavoidable: HUF1 costs 48 bytes plus 9 bytes per distinct symbol and HUF2 costs 304 bytes for any non-empty file (48 bytes when empty), which can dwarf tiny inputs.
- Compression requires a seekable input file because Pass 2 rewinds the stream, so pipes and other non-seekable inputs fail cleanly; each invocation also handles exactly one input file and one output file.
- The SHA-256 digest stored in the header is an unkeyed integrity check for corruption detection, not encryption or access control, and any engine speaking the archive's format can decompress it.
- HUF2 code lengths are capped at `HUF2_MAX_CODE_BITS` (56) bits with Kraft equality restored by length limiting, and at least one engine must remain enabled at compile time or there is no default engine to run.
- Platform and build quirks, starting with the macOS OpenSSL header/library search failure and its four fixes, are collected in [Known Issues](./10-known-issues.md).

## Compress / decompress / verify flow

```mermaid
flowchart TB
    CLI["main.c: CLI or menu, optional -e engine"] --> DESK{"Operation"}
    subgraph COMPRESS["Compress"]
        direction TB
        C1["Pass 1: analyze in 64 KiB chunks<br/>freq[256] + original_size + SHA-256"] --> C2["Build deterministic tree<br/>prepare header, padding, payload size"]
        C2 --> C3["Write 48 B header + codec_meta"]
        C3 --> C4["Pass 2: engine encode_stream<br/>v1/v2 HUF1 tree codes or v3 canonical codes"]
        C4 --> C5["Flush, cross-check padding<br/>archive .huf"]
    end
    subgraph DECOMPRESS["Decompress"]
        direction TB
        D1["read_header: strict validation<br/>detect HUF1 or HUF2 by magic"] --> D2["Resolve engine: auto newest compatible<br/>or strict explicit, else clean failure"]
        D2 --> D3["Decode stream<br/>HUF1 rebuilds tree, HUF2 is treeless"]
        D3 --> D4["Clean-EOF audit:<br/>exact zero padding, no trailing bytes"]
        D4 --> D5["Re-hash restored file<br/>CRYPTO_memcmp vs header digest"]
        D5 --> D6{"Hash matches?"}
        D6 -->|yes| D7["Keep output, PASSED"]
        D6 -->|no| D8["Remove output, FAILED"]
    end
    subgraph VERIFY["Verify (no decoding)"]
        direction TB
        V1["read_header: strict validation"] --> V2["compute_file_sha256 on restored file"]
        V2 --> V3{"CRYPTO_memcmp match?"}
        V3 -->|yes| V4["VERIFICATION SUCCEEDED"]
        V3 -->|no| V5["VERIFICATION FAILED"]
    end
    DESK -->|compress| COMPRESS
    DESK -->|decompress| DECOMPRESS
    DESK -->|verify| VERIFY
```

[← Back to README](../README.md)
