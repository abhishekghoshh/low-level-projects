#ifndef HUFFZIP_H
#define HUFFZIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Compile-time engine switches: plug an engine out with -DENABLE_ENGINE_VN=0.
 * At least one engine must remain enabled; the default then falls back to
 * the first registered engine. See src/engine.c / src/engine_v1.c / src/engine_v2.c. */
#ifndef ENABLE_ENGINE_V1
#define ENABLE_ENGINE_V1 1
#endif
#ifndef ENABLE_ENGINE_V2
#define ENABLE_ENGINE_V2 1
#endif
#ifndef ENABLE_ENGINE_V3
#define ENABLE_ENGINE_V3 1
#endif

#define HUFF_MAGIC_LEN   4U
#define HUFF_VERSION     1U /* Legacy alias: HUF1 on-disk version (see HUFF_FMT_HUF1). */
#define HUFF_FMT_HUF1    1U /* Container format: frequency-table header (48 + 9*N bytes) */
#define HUFF_FMT_HUF2    2U /* Container format: canonical code-length header (48 + 256, or 48 empty) */
#define HUF2_MAX_CODE_BITS 56U /* Cap: BitReader64 refill guarantees >=57 bits pre-EOF */
#define SHA256_LEN       32U
#define MAX_SYMBOLS      256U
#define MAX_TREE_NODES   (2U * MAX_SYMBOLS - 1U) /* 511 nodes max */
#define IO_BUFFER_SIZE   65536U /* 64 KiB streaming I/O buffer (multiple of 8) */
#define MAX_PATH_LEN     4096U
#define FIXED_HDR_SIZE   48U    /* 4 magic + 1 ver + 1 pad + 2 count + 8 size + 32 sha */
#define MAX_ENGINES      16U    /* Registry capacity (v3+ plug in without touching callers) */

extern const uint8_t HUFF_MAGIC[HUFF_MAGIC_LEN];      /* Legacy HUF1 magic ("HUF1") */
extern const uint8_t HUFF_MAGIC_V1[HUFF_MAGIC_LEN];   /* HUF1 magic */
extern const uint8_t HUFF_MAGIC_V2[HUFF_MAGIC_LEN];   /* HUF2 magic */

typedef struct HuffmanNode {
    uint64_t freq;
    uint32_t id; /* Strict total-order tie-breaker: 0..255 leaves, 256+ internal */
    uint8_t symbol;
    bool is_leaf;
    struct HuffmanNode *left;
    struct HuffmanNode *right;
} HuffmanNode;

typedef struct {
    HuffmanNode *data[MAX_SYMBOLS];
    size_t size;
} MinHeap;

/* Stores codes up to 255 bits safely (immune to 64-bit integer overflow) */
typedef struct {
    uint8_t bits[MAX_SYMBOLS]; /* Each entry holds 0 or 1 */
    uint16_t length;
} HuffmanCode;

/**
 * @brief Unified container header for HUF1 and HUF2.
 *
 * Fixed 48-byte prefix is identical across formats (magic, version,
 * padding, count, size, SHA-256); only the variable codec_meta after
 * it differs: HUF1 stores sorted (symbol,freq) pairs, HUF2 stores a
 * dense code_lengths[256] array (omitted for empty files).
 * `version` mirrors `format_version` for legacy callers/tests.
 */
typedef struct {
    uint8_t version;          /**< Legacy alias of format_version */
    uint8_t format_version;   /**< HUFF_FMT_HUF1 or HUFF_FMT_HUF2 */
    uint8_t padding_bits;
    uint16_t symbol_count;
    uint64_t original_size;
    uint8_t sha256[SHA256_LEN];
    uint64_t freq[MAX_SYMBOLS];        /**< HUF1 on disk; Pass-1 counts in RAM */
    uint8_t code_lengths[MAX_SYMBOLS]; /**< HUF2 on disk (0=absent, 1..56) */
} HuffHeader;

/**
 * @brief Pluggable codec engine (hot paths + its container format).
 *
 * The shared driver (compress.c) owns the container pipeline —
 * header preparation/write/validation, tree build (HUF1 only),
 * padding pre-computation, SHA-256 verification, and partial-output
 * cleanup. An engine supplies the three streaming callbacks plus
 * the container format it writes (HUFF_FMT_HUF1 or HUFF_FMT_HUF2).
 * HUF1 engines (v1/v2) emit byte-identical archives; v3 writes HUF2.
 * On decode, `root` is valid for HUF1 and NULL for HUF2 (canonical
 * tables derive from hdr->code_lengths instead).
 */
typedef struct HuffEngine {
    const char *name;        /**< Short CLI/menu identifier, e.g. "v1", "v2", "v3" */
    const char *description; /**< Shown by --list-engines and the menu */
    uint8_t format_version;  /**< Container spoken: HUFF_FMT_HUF1/HUF2 */
    bool (*analyze)(FILE *in_fp, uint64_t freq[MAX_SYMBOLS],
                    uint64_t *out_size, uint8_t out_hash[SHA256_LEN]);
    bool (*encode_stream)(FILE *in_fp, FILE *out_fp, const HuffmanNode *root,
                          const HuffHeader *hdr, const char *in_path,
                          const char *out_path);
    bool (*decode_stream)(FILE *in_fp, FILE *out_fp, const HuffmanNode *root,
                          const HuffHeader *hdr, const char *in_path,
                          const char *out_path);
} HuffEngine;

/* engine.c: registry + builtin accessors (registration is idempotent). */

/**
 * @brief Register @p engine (rejects NULL/incomplete/duplicate/full).
 * @param engine Engine to register (owned by caller; must outlive calls).
 * @return true if registered.
 */
bool huff_register_engine(const HuffEngine *engine);

/**
 * @brief Find a registered engine by exact name.
 * @param name Engine name (e.g. "v2"), or NULL.
 * @return The engine, or NULL if unknown.
 */
const HuffEngine *huff_find_engine(const char *name);

/**
 * @brief Container format display name ("HUF1"/"HUF2"/"UNKNOWN").
 * @param fmt Format version constant.
 * @return Static name string.
 */
const char *huff_format_name(uint8_t fmt);

/**
 * @brief Newest (last-registered) engine supporting @p fmt.
 * @param fmt Container format (HUFF_FMT_HUF1/HUF2).
 * @return The engine, or NULL if none registered speaks it.
 */
const HuffEngine *huff_best_engine_for_format(uint8_t fmt);

/**
 * @brief Preferred default engine (newest registered; v3 > v2 > v1).
 * @return The default engine, or NULL if the registry is empty
 *         (all engines compiled out).
 */
const HuffEngine *huff_default_engine(void);

/**
 * @brief Number of currently registered engines.
 * @return Registry size (0..MAX_ENGINES).
 */
size_t huff_engine_count(void);

/**
 * @brief Engine at registry index @p i (NULL when out of range).
 * @param i Zero-based registry index.
 * @return The engine, or NULL.
 */
const HuffEngine *huff_engine_at(size_t i);

/**
 * @brief Print all registered engines, marking @p active, to @p stream.
 * @param stream Destination (stdout for listing, stderr for usage/errors).
 * @param active Engine to mark "[active]" (may be NULL).
 */
void huff_print_engines(FILE *stream, const HuffEngine *active);

/**
 * @brief Ensure builtin engines are registered (idempotent).
 *
 * Called lazily by every find/default/list entry point so library
 * callers (unit tests) see the registry without main() running.
 * Registration itself is guarded against repetition.
 */
void huff_register_builtin_engines(void);

typedef struct {
    FILE *fp;
    uint8_t buf[IO_BUFFER_SIZE];
    size_t buf_pos;
    uint8_t cur_byte;
    uint8_t bit_count; /* Number of bits currently packed into cur_byte (0..7) */
} BitWriter;

typedef struct {
    FILE *fp;
    uint8_t buf[IO_BUFFER_SIZE];
    size_t buf_len;
    size_t buf_pos;
    uint8_t cur_byte;
    uint8_t bits_remaining; /* Unread bits remaining in cur_byte (0..8) */
    bool io_error;
} BitReader;

/**
 * @brief Serialize a uint16_t in little-endian byte order.
 * @param dst Destination buffer; must have room for at least 2 bytes.
 * @param val Value to serialize.
 */
void put_u16_le(uint8_t *dst, uint16_t val);

/**
 * @brief Serialize a uint64_t in little-endian byte order.
 * @param dst Destination buffer; must have room for at least 8 bytes.
 * @param val Value to serialize.
 */
void put_u64_le(uint8_t *dst, uint64_t val);

/**
 * @brief Deserialize a little-endian uint16_t.
 * @param src Source buffer; must have at least 2 valid bytes.
 * @return The decoded uint16_t value.
 */
uint16_t get_u16_le(const uint8_t *src);

/**
 * @brief Deserialize a little-endian uint64_t.
 * @param src Source buffer; must have at least 8 valid bytes.
 * @return The decoded uint64_t value.
 */
uint64_t get_u64_le(const uint8_t *src);

/**
 * @brief Serialize a uint64_t in big-endian byte order (v2 bitstream words).
 * @param dst Destination buffer; must have room for at least 8 bytes.
 * @param val Value to serialize.
 */
void put_u64_be(uint8_t *dst, uint64_t val);

/**
 * @brief Deserialize a big-endian uint64_t.
 * @param src Source buffer; must have at least 8 valid bytes.
 * @return The decoded uint64_t value.
 */
uint64_t get_u64_be(const uint8_t *src);

/* sha256.c: OpenSSL EVP SHA-256 helpers */

/**
 * @brief Print a 32-byte SHA-256 digest as 64 lowercase hex digits.
 * @param hash Digest bytes to print (no newline is emitted).
 */
void print_sha256_hex(const uint8_t hash[SHA256_LEN]);

/**
 * @brief Compute the SHA-256 digest of a file by streaming it in 64 KiB chunks.
 * @param path Path of the file to hash.
 * @param[out] out_hash Receives the raw 32-byte digest on success.
 * @return true on success; false on I/O or OpenSSL failure (message on stderr).
 */
bool compute_file_sha256(const char *path, uint8_t out_hash[SHA256_LEN]);

/**
 * @brief Pass 1 of compression: stream @p fp once, building the frequency
 *        table, total byte count, and SHA-256 digest in a single read.
 * @param fp Input stream, positioned where reading should begin.
 * @param[out] freq Zeroed by this function, then filled with per-byte counts.
 * @param[out] out_size Receives the total number of bytes read.
 * @param[out] out_hash Receives the raw 32-byte SHA-256 digest.
 * @return true on success; false on I/O, overflow, or OpenSSL failure.
 */
bool analyze_input_file(FILE *fp,
                        uint64_t freq[MAX_SYMBOLS],
                        uint64_t *out_size,
                        uint8_t out_hash[SHA256_LEN]);

/**
 * @brief Pass 1 with 4-way interleaved histograms (engine v2 analyze).
 *
 * Identical results to analyze_input_file(); the split tables break
 * store-to-load dependency stalls on repeated identical bytes.
 *
 * @param fp Input stream, positioned where reading should begin.
 * @param[out] freq Zeroed by this function, then filled with per-byte counts.
 * @param[out] out_size Receives the total number of bytes read.
 * @param[out] out_hash Receives the raw 32-byte SHA-256 digest.
 * @return true on success; false on I/O, overflow, or OpenSSL failure.
 */
bool analyze_input_file_v2(FILE *fp,
                           uint64_t freq[MAX_SYMBOLS],
                           uint64_t *out_size,
                           uint8_t out_hash[SHA256_LEN]);

/* huffman.c: deterministic min-heap & Huffman tree construction */

/**
 * @brief Recursively free an entire Huffman tree.
 * @param root Tree root to free; NULL is accepted and ignored.
 */
void free_huffman_tree(HuffmanNode *root);

/**
 * @brief Build the deterministic Huffman tree for a frequency table.
 *
 * Leaves are inserted in ascending byte order (0..255) and frequency ties
 * are broken by a monotonically increasing node id, so the encoder and
 * decoder always rebuild the identical tree.
 *
 * @param freq Per-byte occurrence counts; entries of 0 are skipped.
 * @param[out] alloc_failed Set to true only if allocation failed.
 * @return Root of the tree, or NULL for an all-zero table (empty file)
 *         or on allocation failure.
 */
HuffmanNode *build_huffman_tree(const uint64_t freq[MAX_SYMBOLS],
                                bool *alloc_failed);

/**
 * @brief Generate the Huffman bit code for every symbol via DFS
 *        (left = 0, right = 1). Codes are stored as bit arrays (up to
 *        255 bits) to avoid 64-bit overflow on deep trees.
 * @param root Tree root; NULL yields an all-zero table.
 * @param[out] codes Receives one HuffmanCode per symbol (zero-length
 *             for absent symbols; length 1 / bit 0 for a lone symbol).
 */
void generate_codes(const HuffmanNode *root, HuffmanCode codes[MAX_SYMBOLS]);

/* engine_v2.c: packed codes + flat decoder tables (v2 hot paths) */

#define V2_LUT_BITS  12U
#define V2_LUT_SIZE  (1U << V2_LUT_BITS) /* 4096 entries * 2 bytes = 8 KiB */

/**
 * @brief L1-resident packed code (16 bytes × 256 = 4 KiB table).
 *
 * `bits` is LSB-aligned (code value in the low `length` bits);
 * `length` 1..64 is the fast path, 0 marks rare codes longer than
 * 64 bits (handled via the full HuffmanCode table).
 */
typedef struct {
    uint64_t bits;
    uint8_t length;
} FastCode;

/**
 * @brief Cache-friendly flat tree node (int16 indices, no chasing).
 */
typedef struct {
    int16_t left;
    int16_t right;
    uint8_t symbol;
    uint8_t is_leaf;
} FlatNode;

/**
 * @brief 2-byte LUT slot: len>0 decodes directly; len==0 → flat fallback.
 */
typedef struct {
    uint8_t symbol;
    uint8_t len;
} LutEntry;

/**
 * @brief Build packed fast codes for every symbol (DFS, left=0/right=1).
 * @param root Tree root; NULL yields an all-zero table and 0.
 * @param[out] out Receives one FastCode per symbol (lone symbol: len 1).
 * @return Maximum code length in the tree (0 for an empty tree).
 */
uint16_t build_fast_codes(const HuffmanNode *root, FastCode out[MAX_SYMBOLS]);

/**
 * @brief Flatten a Huffman tree into a contiguous FlatNode array.
 * @param root Tree root; NULL yields a zeroed array.
 * @param[out] out Receives up to MAX_TREE_NODES nodes (index 0 = root).
 */
void build_flat_tree(const HuffmanNode *root, FlatNode out[MAX_TREE_NODES]);

/**
 * @brief Fill the 12-bit lookup table from a tree.
 *
 * Leaves at depth ≤12 replicate their entry over every suffix;
 * subtrees deeper than 12 bits keep len=0 slots (flat fallback).
 *
 * @param root Tree root; NULL leaves the table zeroed.
 * @param[out] lut Receives V2_LUT_SIZE entries.
 */
void fill_lut(const HuffmanNode *root, LutEntry lut[V2_LUT_SIZE]);

/* engine_v3.c: canonical Huffman tables (HUF2, treeless decode) */

/**
 * @brief Canonical decode tables derived purely from code lengths.
 */
typedef struct {
    uint64_t first_code[HUF2_MAX_CODE_BITS + 1U]; /**< First code per length */
    uint16_t bl_count[HUF2_MAX_CODE_BITS + 1U];   /**< Symbols per length */
    uint16_t first_sym[HUF2_MAX_CODE_BITS + 1U];  /**< First sorted index per length */
    uint8_t sorted_syms[MAX_SYMBOLS];             /**< Symbols by (len, symbol) */
    uint8_t max_len;                              /**< Longest code (0 = empty) */
} CanonicalTable;

/**
 * @brief Extract per-symbol code lengths (tree depths) via DFS.
 * @param root Tree root (pre-order; left=0/right=1 irrelevant to depths).
 * @param[out] lengths Receives depth per symbol (0 for absent).
 * @param depth Current depth.
 * @param[in,out] max_depth Running maximum depth.
 */
void extract_depths(const HuffmanNode *root, uint16_t lengths[MAX_SYMBOLS],
                    uint16_t depth, uint16_t *max_depth);

/**
 * @brief Clamp lengths to @p max_bits preserving exact Kraft equality.
 *
 * Over-subscription deepens the longest/lowest-frequency eligible
 * symbols; under-subscription shortens the highest-frequency ones.
 *
 * @param[in,out] lengths Per-symbol lengths to limit (modified in place).
 * @param freq Per-symbol frequencies (tie-break input).
 * @param max_bits Maximum allowed length (HUF2_MAX_CODE_BITS).
 */
void limit_code_lengths(uint16_t lengths[MAX_SYMBOLS],
                        const uint64_t freq[MAX_SYMBOLS],
                        unsigned max_bits);

/**
 * @brief Build canonical tables (and optionally packed encoder codes).
 *
 * Canonical order: (length ascending, symbol ascending); code starts
 * at 0, increments per symbol, shifts left between lengths.
 *
 * @param code_lengths Dense length table (0 = absent).
 * @param[out] canon Receives first_code/bl_count/first_sym/sorted_syms.
 * @param[out] out_fast_codes Optional packed codes (NULL to skip).
 */
void build_canonical_table(const uint8_t code_lengths[MAX_SYMBOLS],
                           CanonicalTable *canon,
                           FastCode *out_fast_codes);

/**
 * @brief Fill the 12-bit LUT from canonical tables.
 * @param canon Canonical tables (from build_canonical_table).
 * @param[out] lut Receives V2_LUT_SIZE entries (len 0 = treeless path).
 */
void fill_canonical_lut(const CanonicalTable *canon, LutEntry lut[V2_LUT_SIZE]);

/* bitstream.c: buffered bitstream I/O (MSB-first within each byte) */

/**
 * @brief Initialize a BitWriter over @p fp (empty buffer, no partial byte).
 * @param bw Writer to initialize.
 * @param fp Destination stream.
 */
void bitwriter_init(BitWriter *bw, FILE *fp);

/**
 * @brief Append one bit (MSB-first) to the output stream.
 * @param bw Active writer.
 * @param bit Bit value; only the low bit is used.
 * @return true on success; false if a buffer flush write failed.
 */
bool bitwriter_write_bit(BitWriter *bw, uint8_t bit);

/**
 * @brief Flush any partial byte (zero-padded on the right) and buffered
 *        bytes, leaving the stream ready for the caller to close.
 * @param bw Active writer.
 * @param[out] out_padding_bits If non-NULL, receives the 0..7 pad bits
 *             added to the final byte (0 when already byte-aligned).
 * @return true on success; false if a write failed.
 */
bool bitwriter_flush(BitWriter *bw, uint8_t *out_padding_bits);

/**
 * @brief Initialize a BitReader over @p fp (empty buffer, no current byte).
 * @param br Reader to initialize.
 * @param fp Source stream.
 */
void bitreader_init(BitReader *br, FILE *fp);

/**
 * @brief Read the next bit (MSB-first) from the stream.
 * @param br Active reader.
 * @param[out] out_bit Receives 0 or 1 on success.
 * @return true if a bit was read; false at EOF (clean) or on I/O error
 *         (in which case @c br->io_error is set).
 */
bool bitreader_read_bit(BitReader *br, uint8_t *out_bit);

/**
 * @brief Verify strict stream-end alignment after decoding: exactly
 *        @p expected_padding zero bits remain in the final byte and no
 *        trailing unread bytes follow in the archive.
 * @param br Reader positioned at end of payload.
 * @param expected_padding Padding bits recorded in the archive header (0..7).
 * @return true if the stream ends cleanly; false (with stderr message) otherwise.
 */
bool bitreader_verify_clean_eof(BitReader *br, uint8_t expected_padding);

/* engine_v2.c: 64-bit accumulator bitstream (MSB-first payload bits) */

typedef struct {
    FILE *fp;
    uint8_t buf[IO_BUFFER_SIZE];
    size_t buf_pos;
    uint64_t accum;     /* Valid bits packed at MSB [63 .. 64-bit_count] */
    uint32_t bit_count; /* Valid bits currently in accum (0..64) */
} BitWriter64;

typedef struct {
    FILE *fp;
    uint8_t buf[IO_BUFFER_SIZE];
    size_t buf_len;
    size_t buf_pos;
    uint64_t accum;      /* Unread bits at MSB [63 .. 64-bits_avail] */
    uint32_t bits_avail; /* Unread bits currently in accum (0..64) */
    bool eof;
    bool io_error;
} BitReader64;

/**
 * @brief Initialize a 64-bit writer over @p fp.
 * @param bw Writer to initialize.
 * @param fp Destination stream.
 */
void bitwriter64_init(BitWriter64 *bw, FILE *fp);

/**
 * @brief Push 1..64 LSB-aligned bits into the MSB-aligned accumulator.
 * @param bw Active writer.
 * @param bits Code bits (only the low @p len bits are used; len ≤ 64).
 * @param len Bit count (1..64).
 * @return true on success; false if a buffer flush write failed.
 */
bool bitwriter64_write_bits(BitWriter64 *bw, uint64_t bits, uint32_t len);

/**
 * @brief Flush whole bytes + one zero-padded final byte from the accumulator.
 * @param bw Active writer.
 * @param[out] out_padding_bits Receives 0..7 pad bits added to the final byte.
 * @return true on success; false if a write failed.
 */
bool bitwriter64_flush(BitWriter64 *bw, uint8_t *out_padding_bits);

/**
 * @brief Initialize a 64-bit reader over @p fp.
 * @param br Reader to initialize.
 * @param fp Source stream.
 */
void bitreader64_init(BitReader64 *br, FILE *fp);

/**
 * @brief Refill the accumulator toward 64 bits (bulk 8-byte fast path).
 *
 * Zero-UB discipline: every shift amount is in 0..63, over-read bytes
 * stay accounted in buf_pos, and true EOF records padding bits exactly
 * (bits_avail ends at the final-byte remainder, never fabricated).
 *
 * @param br Active reader.
 */
void bitreader64_refill(BitReader64 *br);

/**
 * @brief Current accumulator value (MSB-aligned unread bits).
 * @param br Active reader.
 * @return The 64-bit window whose top bits are the next unread bits.
 */
static inline uint64_t bitreader64_peek(const BitReader64 *br) {
    return br->accum;
}

/**
 * @brief Consume @p len bits from the accumulator (len 0..64, pre-checked).
 * @param[in,out] br Active reader.
 * @param len Bits to consume (caller guarantees len ≤ bits_avail).
 */
static inline void bitreader64_consume(BitReader64 *br, uint32_t len) {
    if (len >= 64U) {
        br->accum = 0;
    } else {
        br->accum <<= len;
    }
    br->bits_avail -= len;
}

/**
 * @brief Verify strict stream-end alignment for the 64-bit reader.
 * @param br Reader positioned at end of payload.
 * @param expected_padding Padding bits recorded in the archive header (0..7).
 * @return true iff exactly the padding zero bits remain and no trailing data follows.
 */
bool bitreader64_verify_clean_eof(BitReader64 *br, uint8_t expected_padding);

/* header.c: header serialization & deserialization */

/**
 * @brief Write the fixed 48-byte header followed by the frequency table
 *        (one 9-byte entry per present symbol, ascending by byte value).
 * @param fp Destination stream.
 * @param hdr Header to serialize.
 * @return true on success; false on write failure (message on stderr).
 */
bool write_header(FILE *fp, const HuffHeader *hdr);

/**
 * @brief Read and strictly validate a header + frequency table.
 *
 * Verifies magic, version, padding range, symbol count, strictly ascending
 * non-duplicate symbols, non-zero frequencies, overflow-safe summation
 * (sum(freq) == original_size), and count/size consistency.
 *
 * @param fp Source stream positioned at the header offset.
 * @param[out] hdr Receives the parsed header (zeroed on entry).
 * @return true on success; false (with stderr message) if invalid/truncated.
 */
bool read_header(FILE *fp, HuffHeader *hdr);

/**
 * @brief On-disk header size for @p hdr's format (48 + codec_meta).
 * @param hdr Header (format_version + symbol_count/original_size set).
 * @return Total header bytes (48 for HUF2-empty, 304 HUF2, 48+9N HUF1).
 */
uint64_t huff_header_byte_size(const HuffHeader *hdr);

/**
 * @brief Prepare on-disk metadata + padding/payload size for compression.
 *
 * HUF1: lengths come from generate_codes. HUF2: lengths come from
 * tree depths, clamped to HUF2_MAX_CODE_BITS with Kraft restored,
 * then copied into hdr->code_lengths. Shared overflow-safe padding
 * math fills hdr->padding_bits.
 *
 * @param[in,out] hdr Header (freq/size/count set; format/padding filled).
 * @param root Huffman tree (depth/code source).
 * @param[out] out_payload_bytes Receives exact payload byte count.
 * @return true on success; false on allocation failure.
 */
bool huff_prepare_header(HuffHeader *hdr, const HuffmanNode *root,
                         uint64_t *out_payload_bytes);

/* compress.c: core compress / decompress / verify operations */

/**
 * @brief Compress @p input_path into a self-contained @p output_path archive.
 *
 * Pass 1 counts frequencies and hashes the input; the header (including a
 * pre-computed padding_bits) is written before Pass 2 streams the Huffman
 * bitstream. On any failure the partial output file is removed.
 *
 * @param input_path Source file (must be seekable; rewound for Pass 2).
 * @param output_path Destination archive; must differ from @p input_path.
 * @return true on success; false on any I/O, allocation, or format error.
 */
bool compress_file(const char *input_path, const char *output_path);

/**
 * @brief Compress with an explicit engine (shared container driver).
 * @param engine Engine whose analyze/encode callbacks run (non-NULL).
 * @param input_path Source file (must be seekable; rewound for Pass 2).
 * @param output_path Destination archive; must differ from @p input_path.
 * @return true on success; false on any I/O, allocation, or format error.
 */
bool compress_file_with_engine(const HuffEngine *engine,
                               const char *input_path, const char *output_path);

/**
 * @brief Decompress with an explicit engine (shared container driver).
 * @param engine Engine whose decode callback runs (non-NULL).
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file; removed again on decode/integrity failure.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file_with_engine(const HuffEngine *engine,
                                 const char *compressed_path, const char *output_path);

/**
 * @brief Decompress with explicit/auto engine resolution by format.
 *
 * Detects HUF1/HUF2 from the header magic. When @p strict_match is
 * true, @p requested must speak the archive's format (else clean
 * failure with guidance); when false, the newest registered engine
 * for the detected format is auto-selected (requested used if it
 * already matches). NULL @p requested always auto-selects.
 *
 * @param requested Preferred engine (may be NULL for auto).
 * @param strict_match true = reject format mismatch.
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file; removed again on any failure.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file_ex(const HuffEngine *requested, bool strict_match,
                        const char *compressed_path, const char *output_path);

/**
 * @brief Decompress an archive, then verify the restored file's SHA-256
 *        against the header digest (constant-time CRYPTO_memcmp).
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file; removed again if decoding or the
 *                    integrity check fails.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file(const char *compressed_path, const char *output_path);

/**
 * @brief Independently verify a restored file against an archive's
 *        stored SHA-256 digest without decompressing.
 * @param compressed_path Archive whose header carries the expected digest.
 * @param restored_path Previously decompressed file to hash and compare.
 * @return true iff the digests match.
 */
bool verify_decompressed_file(const char *compressed_path,
                              const char *restored_path);

#endif /* HUFFZIP_H */
