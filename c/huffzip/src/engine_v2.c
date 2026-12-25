/*
 * engine_v2.c — Optimized Engine (64-bit accumulator, packed codes, flat LUT)
 *
 * Hot-path refactors over v1 with byte-identical HUF1 output:
 *   Pass 1: 4-way interleaved histograms (analyze_input_file_v2).
 *   Encode: L1-resident FastCode table + register-local 64-bit
 *           MSB-aligned accumulator emitting 8-byte BE words; lazy
 *           full-code fallback only for >64-bit codes; single-symbol
 *           bulk-zero fast path.
 *   Decode: 64-bit BitReader64 with bulk refill + 12-bit flat LUT
 *           (one lookup for codes ≤12 bits) + contiguous FlatNode
 *           fallback for longer codes; single-symbol bulk check.
 * Every shift is bounds-checked (0..63) — zero UB by construction.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"
#include "fast_internal.h"

#if ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3

/* ------------------------------------------------------------------ */
/* Packed codes + flat/LUT construction                               */
/* ------------------------------------------------------------------ */

/**
 * @brief DFS packing codes into FastCode (LSB-aligned values).
 * @param node Current subtree node.
 * @param[out] out Table being filled, indexed by symbol.
 * @param cur_bits Code prefix value so far (LSB-aligned).
 * @param depth Current path length in bits.
 * @param[in,out] max_len Running maximum depth seen.
 */
static void build_fast_codes_rec(const HuffmanNode *node,
                                 FastCode out[MAX_SYMBOLS],
                                 uint64_t cur_bits,
                                 uint16_t depth,
                                 uint16_t *max_len) {
    if (node->is_leaf) {
        if (depth > *max_len) {
            *max_len = depth;
        }
        if (depth <= 64U) {
            out[node->symbol].bits = cur_bits;
            out[node->symbol].length = (uint8_t)depth;
        } else {
            out[node->symbol].bits = 0;
            out[node->symbol].length = 0; /* Handled via slow_codes */
        }
        return;
    }

    uint64_t next_left = (depth < 64U) ? (cur_bits << 1) : 0ULL;
    uint64_t next_right = (depth < 64U) ? ((cur_bits << 1) | 1ULL) : 0ULL;

    build_fast_codes_rec(node->left, out, next_left, (uint16_t)(depth + 1U), max_len);
    build_fast_codes_rec(node->right, out, next_right, (uint16_t)(depth + 1U), max_len);
}

/**
 * @brief Build packed fast codes for every symbol.
 * @param root Tree root; NULL yields an all-zero table and 0.
 * @param[out] out Receives one FastCode per symbol (lone symbol: len 1).
 * @return Maximum code length in the tree (0 for an empty tree).
 */
uint16_t build_fast_codes(const HuffmanNode *root, FastCode out[MAX_SYMBOLS]) {
    memset(out, 0, sizeof(FastCode) * MAX_SYMBOLS);
    if (root == NULL) {
        return 0;
    }
    if (root->is_leaf) {
        out[root->symbol].bits = 0;
        out[root->symbol].length = 1U;
        return 1U;
    }
    uint16_t max_len = 0;
    build_fast_codes_rec(root, out, 0ULL, 0U, &max_len);
    return max_len;
}

/**
 * @brief Recursive flattening step for build_flat_tree.
 * @param node Current subtree node.
 * @param[out] out Flat node array being filled.
 * @param[in,out] next_idx Next free flat index.
 * @return Flat index assigned to @p node.
 */
static int16_t build_flat_tree_rec(const HuffmanNode *node,
                                   FlatNode out[MAX_TREE_NODES],
                                   uint16_t *next_idx) {
    int16_t idx = (int16_t)(*next_idx)++;
    if (node->is_leaf) {
        out[idx].left = -1;
        out[idx].right = -1;
        out[idx].symbol = node->symbol;
        out[idx].is_leaf = 1U;
        return idx;
    }
    out[idx].symbol = 0;
    out[idx].is_leaf = 0;
    out[idx].left = build_flat_tree_rec(node->left, out, next_idx);
    out[idx].right = build_flat_tree_rec(node->right, out, next_idx);
    return idx;
}

/**
 * @brief Flatten a Huffman tree into a contiguous FlatNode array.
 * @param root Tree root; NULL yields a zeroed array.
 * @param[out] out Receives up to MAX_TREE_NODES nodes (index 0 = root).
 */
void build_flat_tree(const HuffmanNode *root, FlatNode out[MAX_TREE_NODES]) {
    memset(out, 0, sizeof(FlatNode) * MAX_TREE_NODES);
    if (root == NULL) {
        return;
    }
    uint16_t next_idx = 0;
    (void)build_flat_tree_rec(root, out, &next_idx);
}

/**
 * @brief DFS filling LUT ranges for leaves at depth ≤ V2_LUT_BITS.
 * @param node Current subtree node.
 * @param[out] lut Table being filled (len=0 slots fall back to flat tree).
 * @param prefix Code prefix value so far (depth bits).
 * @param depth Current path length in bits.
 */
static void fill_lut_rec(const HuffmanNode *node,
                         LutEntry lut[V2_LUT_SIZE],
                         uint32_t prefix,
                         uint8_t depth) {
    if (node->is_leaf) {
        uint32_t shift = V2_LUT_BITS - depth;
        uint32_t base = prefix << shift;
        uint32_t count = 1U << shift;
        LutEntry e;
        e.symbol = node->symbol;
        e.len = depth;
        for (uint32_t i = 0; i < count; i++) {
            lut[base + i] = e;
        }
        return;
    }
    if (depth == V2_LUT_BITS) {
        return; /* Leaves slot len=0 so decoder falls back to flat tree */
    }
    fill_lut_rec(node->left, lut, prefix << 1, (uint8_t)(depth + 1U));
    fill_lut_rec(node->right, lut, (prefix << 1) | 1U, (uint8_t)(depth + 1U));
}

/**
 * @brief Fill the 12-bit lookup table from a tree.
 * @param root Tree root; NULL leaves the table zeroed.
 * @param[out] lut Receives V2_LUT_SIZE entries.
 */
void fill_lut(const HuffmanNode *root, LutEntry lut[V2_LUT_SIZE]) {
    memset(lut, 0, sizeof(LutEntry) * V2_LUT_SIZE);
    if (root == NULL) {
        return;
    }
    if (root->is_leaf) {
        /* Lone symbol: code is the single bit 0; every LUT slot whose
         * top bit is 0 decodes (len 1). Slots with top bit 1 stay
         * len=0 and will be rejected by the flat walk's EOF/bit checks
         * exactly as v1 rejects a 1 bit here. */
        for (uint32_t i = 0; i < V2_LUT_SIZE; i++) {
            if ((i >> (V2_LUT_BITS - 1U)) == 0U) {
                lut[i].symbol = root->symbol;
                lut[i].len = 1U;
            }
        }
        return;
    }
    fill_lut_rec(root, lut, 0U, 0U);
}

/* ------------------------------------------------------------------ */
/* 64-bit bitstream writer                                            */
/* ------------------------------------------------------------------ */

/**
 * @brief Initialize a 64-bit writer over @p fp.
 * @param bw Writer to initialize.
 * @param fp Destination stream.
 */
void bitwriter64_init(BitWriter64 *bw, FILE *fp) {
    bw->fp = fp;
    bw->buf_pos = 0;
    bw->accum = 0;
    bw->bit_count = 0;
}

/**
 * @brief Push 1..64 LSB-aligned bits into the MSB-aligned accumulator.
 *
 * Flushes whole 64-bit words (big-endian) when full. Every shift is
 * in 0..63: `bits << (room-len)` with room-len ∈ [0,63], `bits >> rem`
 * with rem ∈ [1,63], `bits << (64-rem)` with (64-rem) ∈ [1,63].
 *
 * @param bw Active writer.
 * @param bits Code bits (only the low @p len bits are used).
 * @param len Bit count (1..64).
 * @return true on success; false if a buffer flush write failed.
 */
bool bitwriter64_write_bits(BitWriter64 *bw, uint64_t bits, uint32_t len) {
    if (len == 0U || len > 64U) {
        return false;
    }
    if (bw->bit_count == 64U) {
        if (bw->buf_pos + 8U > IO_BUFFER_SIZE) {
            if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
                return false;
            }
            bw->buf_pos = 0;
        }
        put_u64_be(bw->buf + bw->buf_pos, bw->accum);
        bw->buf_pos += 8U;
        bw->accum = 0;
        bw->bit_count = 0;
    }

    uint32_t room = 64U - bw->bit_count; /* Strictly 1..64 */
    if (len <= room) {
        bw->accum |= bits << (room - len); /* Shift strictly 0..63 */
        bw->bit_count += len;
    } else {
        uint32_t rem = len - room;         /* Strictly 1..63 */
        bw->accum |= bits >> rem;          /* Shift strictly 1..63 */
        if (bw->buf_pos + 8U > IO_BUFFER_SIZE) {
            if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
                return false;
            }
            bw->buf_pos = 0;
        }
        put_u64_be(bw->buf + bw->buf_pos, bw->accum);
        bw->buf_pos += 8U;
        bw->accum = bits << (64U - rem);   /* Shift strictly 1..63 */
        bw->bit_count = rem;
    }
    return true;
}

/**
 * @brief Flush whole bytes + one zero-padded final byte.
 * @param bw Active writer.
 * @param[out] out_padding_bits Receives 0..7 pad bits added.
 * @return true on success; false if a write failed.
 */
bool bitwriter64_flush(BitWriter64 *bw, uint8_t *out_padding_bits) {
    uint8_t pad = 0;
    while (bw->bit_count >= 8U) {
        if (bw->buf_pos == IO_BUFFER_SIZE) {
            if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
                return false;
            }
            bw->buf_pos = 0;
        }
        bw->buf[bw->buf_pos++] = (uint8_t)(bw->accum >> 56);
        bw->accum <<= 8;
        bw->bit_count -= 8U;
    }
    if (bw->bit_count > 0U) {
        if (bw->buf_pos == IO_BUFFER_SIZE) {
            if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
                return false;
            }
            bw->buf_pos = 0;
        }
        pad = (uint8_t)(8U - bw->bit_count);
        bw->buf[bw->buf_pos++] = (uint8_t)(bw->accum >> 56);
        bw->accum = 0;
        bw->bit_count = 0;
    }
    if (bw->buf_pos > 0U) {
        if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
            return false;
        }
        bw->buf_pos = 0;
    }
    if (out_padding_bits != NULL) {
        *out_padding_bits = pad;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 64-bit bitstream reader                                            */
/* ------------------------------------------------------------------ */

/**
 * @brief Initialize a 64-bit reader over @p fp.
 * @param br Reader to initialize.
 * @param fp Source stream.
 */
void bitreader64_init(BitReader64 *br, FILE *fp) {
    br->fp = fp;
    br->buf_len = 0;
    br->buf_pos = 0;
    br->accum = 0;
    br->bits_avail = 0;
    br->eof = false;
    br->io_error = false;
}

/**
 * @brief Refill the accumulator toward 64 bits (bulk 8-byte fast path).
 *
 * Accounts every consumed byte: the fast path consumes whole bytes
 * (`consumed` ∈ 1..8) and masks the unused low bits to zero so
 * `bits_avail` honestly reports only real payload bits — padding
 * accounting in verify stays exact. Shifts stay in 0..63.
 *
 * @param br Active reader.
 */
void bitreader64_refill(BitReader64 *br) {
    if (br->eof || br->bits_avail > 56U) {
        return;
    }

    /* Fast path: bulk 64-bit load when >= 8 bytes remain in buffer */
    if (br->buf_pos + 8U <= br->buf_len) {
        uint64_t next = get_u64_be(br->buf + br->buf_pos);
        unsigned consumed = (64U - br->bits_avail) >> 3;      /* 1..8 */
        unsigned new_bits = br->bits_avail + (consumed << 3); /* 57..64 */
        unsigned unused_low = 64U - new_bits;                 /* 0..7 */
        uint64_t mask = (unused_low >= 64U) ? 0ULL : (UINT64_MAX << unused_low);
        br->accum |= (next >> br->bits_avail) & mask;
        br->buf_pos += consumed;
        br->bits_avail = new_bits;
        return;
    }

    /* Tail / refill path across fread buffer boundaries */
    while (br->bits_avail <= 56U) {
        if (br->buf_pos == br->buf_len) {
            br->buf_len = fread(br->buf, 1, IO_BUFFER_SIZE, br->fp);
            br->buf_pos = 0;
            if (br->buf_len == 0U) {
                if (ferror(br->fp)) {
                    br->io_error = true;
                }
                br->eof = true;
                break;
            }
        }
        uint64_t byte = br->buf[br->buf_pos++];
        br->accum |= byte << (56U - br->bits_avail); /* Shift strictly 0..56 */
        br->bits_avail += 8U;
    }
}

/**
 * @brief Verify strict stream-end alignment for the 64-bit reader.
 * @param br Reader positioned at end of payload.
 * @param expected_padding Padding bits recorded in the header (0..7).
 * @return true iff exactly the padding zero bits remain and no trailing data follows.
 */
bool bitreader64_verify_clean_eof(BitReader64 *br, uint8_t expected_padding) {
    if (br->io_error) {
        fprintf(stderr, "Error: Read error while decompressing archive.\n");
        return false;
    }
    if (br->bits_avail != expected_padding) {
        fprintf(stderr,
                "Error: Corrupted bitstream (expected %u padding bits, found %u).\n",
                (unsigned)expected_padding, (unsigned)br->bits_avail);
        return false;
    }
    if (expected_padding > 0U) {
        if ((br->accum >> (64U - expected_padding)) != 0ULL) {
            fprintf(stderr, "Error: Corrupted bitstream (non-zero padding bits).\n");
            return false;
        }
    }
    if (br->buf_pos < br->buf_len) {
        fprintf(stderr, "Error: Corrupted archive (unexpected trailing data).\n");
        return false;
    }
    uint8_t extra = 0;
    if (fread(&extra, 1, 1, br->fp) != 0) {
        fprintf(stderr, "Error: Corrupted archive (extra bytes past end of payload).\n");
        return false;
    }
    if (ferror(br->fp)) {
        fprintf(stderr, "Error: I/O read error while checking end of archive: %s\n",
                strerror(errno));
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Shared v2/v3 encode/decode helpers (declared in fast_internal.h)   */
/* ------------------------------------------------------------------ */

/**
 * @brief Encode a single-symbol stream as bulk zero bits (v2/v3 shared).
 * @param in_fp Input stream (positioned after header rewind).
 * @param out_fp Destination stream.
 * @param in_buf Scratch input buffer (IO_BUFFER_SIZE).
 * @param zero_buf Zeroed output scratch (IO_BUFFER_SIZE).
 * @param hdr Archive header (original_size).
 * @param in_path Input path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success.
 */
bool encode_single_symbol_fast(FILE *in_fp, FILE *out_fp,
                               uint8_t *in_buf, uint8_t *zero_buf,
                               const HuffHeader *hdr,
                               const char *in_path, const char *out_path) {
    memset(zero_buf, 0, IO_BUFFER_SIZE);
    size_t nread = 0;
    uint64_t encoded_bytes = 0;

    while ((nread = fread(in_buf, 1, IO_BUFFER_SIZE, in_fp)) > 0) {
        encoded_bytes += (uint64_t)nread;
    }
    if (ferror(in_fp)) {
        fprintf(stderr, "Error: Read error during Pass 2 on '%s': %s\n",
                in_path, strerror(errno));
        return false;
    }
    if (encoded_bytes != hdr->original_size) {
        fprintf(stderr, "Error: Input file size changed during compression.\n");
        return false;
    }

    uint64_t total_out_bytes = (hdr->original_size / 8U) + ((hdr->original_size % 8U) > 0U ? 1U : 0U);
    while (total_out_bytes > 0U) {
        size_t chunk = (total_out_bytes > IO_BUFFER_SIZE)
                           ? IO_BUFFER_SIZE
                           : (size_t)total_out_bytes;
        if (fwrite(zero_buf, 1, chunk, out_fp) != chunk) {
            fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                    out_path, strerror(errno));
            return false;
        }
        total_out_bytes -= (uint64_t)chunk;
    }
    return true;
}

/**
 * @brief Register-local 64-bit accumulator encode (all codes ≤64 bits).
 * @param in_fp Input stream.
 * @param out_fp Destination stream.
 * @param fast_codes Packed code table.
 * @param in_buf Scratch input buffer.
 * @param[in,out] bw Writer (accumulators seeded/finished here).
 * @param hdr Archive header.
 * @param in_path/out_path Paths for diagnostics.
 * @return true on success (padding verified against hdr).
 */
bool encode_with_fast_codes(FILE *in_fp, FILE *out_fp,
                            const FastCode fast_codes[MAX_SYMBOLS],
                            uint8_t *in_buf, BitWriter64 *bw,
                            const HuffHeader *hdr,
                            const char *in_path, const char *out_path) {
    uint64_t accum = 0;
    uint32_t bit_count = 0;
    size_t buf_pos = 0;
    size_t nread = 0;
    uint64_t encoded_bytes = 0;

    while ((nread = fread(in_buf, 1, IO_BUFFER_SIZE, in_fp)) > 0) {
        for (size_t i = 0; i < nread; i++) {
            const FastCode fc = fast_codes[in_buf[i]];
            const uint32_t len = fc.length;
            const uint64_t bits = fc.bits;

            if (bit_count == 64U) {
                if (buf_pos + 8U > IO_BUFFER_SIZE) {
                    if (fwrite(bw->buf, 1, buf_pos, out_fp) != buf_pos) {
                        fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                                out_path, strerror(errno));
                        return false;
                    }
                    buf_pos = 0;
                }
                put_u64_be(bw->buf + buf_pos, accum);
                buf_pos += 8U;
                accum = 0;
                bit_count = 0;
            }

            uint32_t room = 64U - bit_count;
            if (len <= room) {
                accum |= bits << (room - len);
                bit_count += len;
            } else {
                uint32_t rem = len - room;
                accum |= bits >> rem;
                if (buf_pos + 8U > IO_BUFFER_SIZE) {
                    if (fwrite(bw->buf, 1, buf_pos, out_fp) != buf_pos) {
                        fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                                out_path, strerror(errno));
                        return false;
                    }
                    buf_pos = 0;
                }
                put_u64_be(bw->buf + buf_pos, accum);
                buf_pos += 8U;
                accum = bits << (64U - rem);
                bit_count = rem;
            }
        }
        encoded_bytes += (uint64_t)nread;
    }

    if (ferror(in_fp)) {
        fprintf(stderr, "Error: Read error during Pass 2 on '%s': %s\n",
                in_path, strerror(errno));
        return false;
    }
    if (encoded_bytes != hdr->original_size) {
        fprintf(stderr, "Error: Input file size changed during compression.\n");
        return false;
    }

    bw->accum = accum;
    bw->bit_count = bit_count;
    bw->buf_pos = buf_pos;

    uint8_t actual_padding = 0;
    if (!bitwriter64_flush(bw, &actual_padding)) {
        fprintf(stderr, "Error: Failed to flush final bitstream bytes: %s\n",
                strerror(errno));
        return false;
    }
    if (actual_padding != hdr->padding_bits) {
        fprintf(stderr, "Error: Internal padding calculation mismatch.\n");
        return false;
    }
    return true;
}

/**
 * @brief Decode a single-symbol stream as bulk zero-bit runs (v2/v3 shared).
 * @param br Active reader (accumulator state advanced).
 * @param out_fp Restored output stream.
 * @param out_buf Scratch output buffer (IO_BUFFER_SIZE).
 * @param symbol The sole symbol to emit.
 * @param total_bytes Bytes to emit (== original_size).
 * @param in_path Archive path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success.
 */
bool decode_single_symbol_fast(BitReader64 *br, FILE *out_fp,
                               uint8_t *out_buf, uint8_t symbol,
                               uint64_t total_bytes,
                               const char *in_path, const char *out_path) {
    size_t out_pos = 0;
    uint64_t remaining = total_bytes;

    while (remaining > 0U) {
        if (br->bits_avail == 0U) {
            bitreader64_refill(br);
            if (br->bits_avail == 0U) {
                if (br->io_error) {
                    fprintf(stderr, "Error: Read error while decompressing '%s'.\n",
                            in_path);
                } else {
                    fprintf(stderr, "Error: Unexpected EOF while decoding single-symbol stream.\n");
                }
                return false;
            }
        }

        uint64_t n = remaining;
        if (n > br->bits_avail) {
            n = br->bits_avail;
        }
        size_t space = IO_BUFFER_SIZE - out_pos;
        if (n > space) {
            n = (uint64_t)space;
        }

        if ((br->accum >> (64U - (uint32_t)n)) != 0ULL) {
            fprintf(stderr, "Error: Corrupted bitstream in single-symbol payload.\n");
            return false;
        }
        br->accum = (n == 64U) ? 0ULL : (br->accum << (uint32_t)n);
        br->bits_avail -= (uint32_t)n;

        memset(out_buf + out_pos, symbol, (size_t)n);
        out_pos += (size_t)n;
        remaining -= n;

        if (out_pos == IO_BUFFER_SIZE) {
            if (fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
                fprintf(stderr, "Error: Write failure on '%s': %s\n",
                        out_path, strerror(errno));
                return false;
            }
            out_pos = 0;
        }
    }

    if (out_pos > 0U && fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
        fprintf(stderr, "Error: Failed to flush decoded output to '%s': %s\n",
                out_path, strerror(errno));
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* v2 engine callbacks (HUF1 only)                                    */
/* ------------------------------------------------------------------ */
#if ENABLE_ENGINE_V2

/**
 * @brief v2 Pass 1: delegate to the interleaved-histogram analyzer.
 * @param in_fp Input stream positioned at start.
 * @param[out] freq Per-byte counts.
 * @param[out] out_size Total bytes read.
 * @param[out] out_hash Raw SHA-256 digest.
 * @return true on success.
 */
static bool v2_analyze(FILE *in_fp,
                       uint64_t freq[MAX_SYMBOLS],
                       uint64_t *out_size,
                       uint8_t out_hash[SHA256_LEN]) {
    return analyze_input_file_v2(in_fp, freq, out_size, out_hash);
}

/**
 * @brief v2 Pass 2: 64-bit accumulator encode (packed fast path).
 *
 * Three shapes: single-symbol bulk zeros; all-codes-≤64 register-local
 * hot loop; rare >64-bit trees mixing packed codes with the full
 * per-bit fallback table. Output bytes are identical to v1.
 *
 * @param in_fp Rewound input stream.
 * @param out_fp Destination (positioned after the header).
 * @param root Huffman tree root.
 * @param hdr Archive header (size + precomputed padding).
 * @param in_path Input path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success.
 */
static bool v2_encode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    FastCode *fast_codes = malloc(sizeof(FastCode) * MAX_SYMBOLS);
    uint8_t *in_buf = malloc(IO_BUFFER_SIZE);
    BitWriter64 *bw = malloc(sizeof(BitWriter64));
    HuffmanCode *slow_codes = NULL;
    if (fast_codes == NULL || in_buf == NULL || bw == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v2 encoder.\n");
        free(fast_codes);
        free(in_buf);
        free(bw);
        return false;
    }

    uint16_t max_len = build_fast_codes(root, fast_codes);
    bitwriter64_init(bw, out_fp);

    bool ok = false;
    size_t nread = 0;
    uint64_t encoded_bytes = 0;

    if (root->is_leaf) {
        ok = encode_single_symbol_fast(in_fp, out_fp, in_buf, bw->buf, hdr, in_path, out_path);
        goto cleanup;
    }

    if (max_len <= 64U) {
        ok = encode_with_fast_codes(in_fp, out_fp, fast_codes, in_buf, bw, hdr, in_path, out_path);
        goto cleanup;
    } else {
        /* Rare pathological tree (> 64-bit codes): mix packed fast & full codes */
        slow_codes = malloc(sizeof(HuffmanCode) * MAX_SYMBOLS);
        if (slow_codes == NULL) {
            fprintf(stderr, "Error: Memory allocation failed for >64-bit code table.\n");
            goto cleanup;
        }
        generate_codes(root, slow_codes);

        while ((nread = fread(in_buf, 1, IO_BUFFER_SIZE, in_fp)) > 0) {
            for (size_t i = 0; i < nread; i++) {
                uint8_t sym = in_buf[i];
                const FastCode fc = fast_codes[sym];
                if (fc.length != 0U) {
                    if (!bitwriter64_write_bits(bw, fc.bits, fc.length)) {
                        fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                                out_path, strerror(errno));
                        goto cleanup;
                    }
                } else {
                    const HuffmanCode *sc = &slow_codes[sym];
                    for (uint16_t b = 0; b < sc->length; b++) {
                        if (!bitwriter64_write_bits(bw, sc->bits[b], 1U)) {
                            fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                                    out_path, strerror(errno));
                            goto cleanup;
                        }
                    }
                }
            }
            encoded_bytes += (uint64_t)nread;
        }
    }

    if (ferror(in_fp)) {
        fprintf(stderr, "Error: Read error during Pass 2 on '%s': %s\n",
                in_path, strerror(errno));
        goto cleanup;
    }
    if (encoded_bytes != hdr->original_size) {
        fprintf(stderr, "Error: Input file size changed during compression.\n");
        goto cleanup;
    }

    uint8_t actual_padding = 0;
    if (!bitwriter64_flush(bw, &actual_padding)) {
        fprintf(stderr, "Error: Failed to flush final bitstream bytes: %s\n",
                strerror(errno));
        goto cleanup;
    }
    if (actual_padding != hdr->padding_bits) {
        fprintf(stderr, "Error: Internal padding calculation mismatch (v2).\n");
        goto cleanup;
    }

    ok = true;

cleanup:
    free(slow_codes);
    free(fast_codes);
    free(in_buf);
    free(bw);
    return ok;
}

/**
 * @brief v2 decode: 12-bit LUT fast path + flat-array fallback walk.
 * @param in_fp Archive stream positioned at payload start.
 * @param out_fp Restored output stream.
 * @param root Rebuilt Huffman tree root.
 * @param hdr Archive header.
 * @param in_path Archive path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success (clean-EOF verified).
 */
static bool v2_decode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    BitReader64 *br = malloc(sizeof(BitReader64));
    uint8_t *out_buf = malloc(IO_BUFFER_SIZE);
    LutEntry *lut = calloc(V2_LUT_SIZE, sizeof(LutEntry));
    FlatNode *flat_nodes = malloc(sizeof(FlatNode) * MAX_TREE_NODES);
    if (br == NULL || out_buf == NULL || lut == NULL || flat_nodes == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v2 decoder.\n");
        free(br);
        free(out_buf);
        free(lut);
        free(flat_nodes);
        return false;
    }

    bool ok = false;
    bitreader64_init(br, in_fp);
    size_t out_pos = 0;

    if (hdr->original_size > 0) {
        if (root->is_leaf) {
            if (!decode_single_symbol_fast(br, out_fp, out_buf, root->symbol,
                                           hdr->original_size, in_path, out_path)) {
                goto cleanup;
            }
        } else {
            /* Build 12-bit flat LUT (8 KiB) and contiguous fallback tree (4 KiB) */
            fill_lut(root, lut);
            build_flat_tree(root, flat_nodes);

            for (uint64_t i = 0; i < hdr->original_size; i++) {
                if (br->bits_avail < V2_LUT_BITS && !br->eof) {
                    bitreader64_refill(br);
                }
                if (br->bits_avail == 0U) {
                    if (br->io_error) {
                        fprintf(stderr, "Error: Read error while decompressing '%s'.\n",
                                in_path);
                    } else {
                        fprintf(stderr,
                                "Error: Unexpected EOF at byte %" PRIu64 " of %" PRIu64 ".\n",
                                i, hdr->original_size);
                    }
                    goto cleanup;
                }

                uint32_t idx = (uint32_t)(br->accum >> (64U - V2_LUT_BITS));
                LutEntry e = lut[idx];
                uint8_t out_byte = 0;

                if (e.len != 0U) {
                    if (e.len > br->bits_avail) {
                        if (br->io_error) {
                            fprintf(stderr, "Error: Read error while decompressing '%s'.\n",
                                    in_path);
                        } else {
                            fprintf(stderr,
                                    "Error: Unexpected EOF at byte %" PRIu64 " of %" PRIu64 ".\n",
                                    i, hdr->original_size);
                        }
                        goto cleanup;
                    }
                    bitreader64_consume(br, e.len);
                    out_byte = e.symbol;
                } else {
                    /* Rare code > 12 bits: walk cache-friendly flat node array */
                    int16_t node_idx = 0;
                    while (!flat_nodes[node_idx].is_leaf) {
                        if (br->bits_avail == 0U) {
                            bitreader64_refill(br);
                            if (br->bits_avail == 0U) {
                                if (br->io_error) {
                                    fprintf(stderr, "Error: Read error while decompressing '%s'.\n",
                                            in_path);
                                } else {
                                    fprintf(stderr,
                                            "Error: Unexpected EOF at byte %" PRIu64 " of %" PRIu64 ".\n",
                                            i, hdr->original_size);
                                }
                                goto cleanup;
                            }
                        }
                        uint8_t bit = (uint8_t)(br->accum >> 63);
                        bitreader64_consume(br, 1U);
                        node_idx = (bit == 0U) ? flat_nodes[node_idx].left
                                               : flat_nodes[node_idx].right;
                        if (node_idx < 0 || node_idx >= (int16_t)MAX_TREE_NODES) {
                            fprintf(stderr, "Error: Corrupted flat Huffman traversal state.\n");
                            goto cleanup;
                        }
                    }
                    out_byte = flat_nodes[node_idx].symbol;
                }

                out_buf[out_pos++] = out_byte;
                if (out_pos == IO_BUFFER_SIZE) {
                    if (fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
                        fprintf(stderr, "Error: Write failure on '%s': %s\n",
                                out_path, strerror(errno));
                        goto cleanup;
                    }
                    out_pos = 0;
                }
            }
        }

        if (out_pos > 0U && fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
            fprintf(stderr, "Error: Failed to flush decoded output to '%s': %s\n",
                    out_path, strerror(errno));
            goto cleanup;
        }
    }

    if (!bitreader64_verify_clean_eof(br, hdr->padding_bits)) {
        goto cleanup;
    }
    ok = true;

cleanup:
    free(br);
    free(out_buf);
    free(lut);
    free(flat_nodes);
    return ok;
}

/** @brief Optimized engine instance (64-bit accumulator + 12-bit LUT). */
const HuffEngine ENGINE_V2 = {
    .name = "v2",
    .description = "64-bit accumulator, packed codes, 4-way histogram & 12-bit flat LUT",
    .format_version = HUFF_FMT_HUF1,
    .analyze = v2_analyze,
    .encode_stream = v2_encode_stream,
    .decode_stream = v2_decode_stream,
};

#endif /* ENABLE_ENGINE_V2 */
#endif /* ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3 */
