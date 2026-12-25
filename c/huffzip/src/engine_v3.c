/*
 * engine_v3.c — Canonical Huffman Engine (HUF2 container, treeless decode)
 *
 * Writes compact HUF2 archives: the 48-byte fixed prefix is shared with
 * HUF1 (magic "HUF2", ver 2), followed by a dense code_lengths[256]
 * (omitted for empty files) instead of HUF1's (symbol,freq) table.
 * Compression still builds the deterministic tree to measure optimal
 * depths, caps them at HUF2_MAX_CODE_BITS=56 with exact Kraft equality,
 * then assigns canonical codes (len asc, symbol asc). Decoding never
 * allocates a HuffmanNode/FlatNode: ≤12-bit codes hit the 8 KiB LUT,
 * 13..56-bit codes compare against first_code[]/first_sym[] ranges.
 * Reuses v2's 4-way analyze + 64-bit accumulator via shared helpers
 * declared in huffzip.h / defined alongside v2 (guarded by
 * ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3 at the call sites below).
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"
#include "fast_internal.h"


/* v2 fast primitives are compiled when either fast engine is enabled;
 * v3-only builds still need them, so engine_v2.c guards its helpers
 * with (V2 || V3) as well — see engine_v2.c top-of-file note. */

/**
 * @brief Extract per-symbol code lengths (tree depths) via DFS.
 * @param root Tree root (pre-order; left=0/right=1 irrelevant to depths).
 * @param[out] lengths Receives depth per symbol (0 for absent).
 * @param depth Current depth.
 * @param[in,out] max_depth Running maximum depth.
 */
void extract_depths(const HuffmanNode *root, uint16_t lengths[MAX_SYMBOLS],
                    uint16_t depth, uint16_t *max_depth) {
    if (root == NULL) {
        return;
    }
    if (root->is_leaf) {
        lengths[root->symbol] = depth;
        if (depth > *max_depth) {
            *max_depth = depth;
        }
        return;
    }
    extract_depths(root->left, lengths, (uint16_t)(depth + 1U), max_depth);
    extract_depths(root->right, lengths, (uint16_t)(depth + 1U), max_depth);
}

/**
 * @brief Clamp lengths to @p max_bits preserving exact Kraft equality.
 *
 * Target: sum(2^(max_bits - L_i)) == 2^max_bits for ≥2 symbols.
 * Over-subscription deepens the longest/lowest-frequency eligible
 * symbol; under-subscription shortens the highest-frequency one.
 * Single-symbol tables (len 1) are intentionally untouched.
 *
 * @param[in,out] lengths Per-symbol lengths to limit (modified in place).
 * @param freq Per-symbol frequencies (tie-break input).
 * @param max_bits Maximum allowed length (HUF2_MAX_CODE_BITS).
 */
void limit_code_lengths(uint16_t lengths[MAX_SYMBOLS],
                        const uint64_t freq[MAX_SYMBOLS],
                        unsigned max_bits) {
    const uint64_t target = 1ULL << max_bits;
    uint64_t kraft = 0;

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (lengths[s] > 0U) {
            if (lengths[s] > max_bits) {
                lengths[s] = (uint16_t)max_bits;
            }
            kraft += 1ULL << (max_bits - lengths[s]);
        }
    }

    /* Resolve over-subscription by deepening longest eligible symbol */
    while (kraft > target) {
        int best = -1;
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            if (lengths[s] > 0U && lengths[s] < max_bits) {
                if (best < 0 ||
                    lengths[s] > lengths[best] ||
                    (lengths[s] == lengths[best] && freq[s] < freq[best])) {
                    best = (int)s;
                }
            }
        }
        if (best < 0) {
            break; /* No eligible symbol (degenerate); caller validation catches it */
        }
        lengths[best]++;
        kraft -= 1ULL << (max_bits - lengths[best]);
    }

    /* Reclaim any under-subscription by shortening highest-frequency symbol */
    while (kraft < target) {
        uint64_t deficit = target - kraft;
        int best = -1;
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            if (lengths[s] > 1U) {
                uint64_t gain = 1ULL << (max_bits - lengths[s]);
                if (gain <= deficit) {
                    if (best < 0 || freq[s] > freq[best]) {
                        best = (int)s;
                    }
                }
            }
        }
        if (best < 0) {
            break;
        }
        uint64_t gain = 1ULL << (max_bits - lengths[best]);
        lengths[best]--;
        kraft += gain;
    }
}

/**
 * @brief Build canonical tables (and optionally packed encoder codes).
 *
 * Canonical order: (length ascending, symbol ascending). Code 0 starts
 * the shortest length; each symbol increments, length steps shift left.
 *
 * @param code_lengths Dense length table (0 = absent).
 * @param[out] canon Receives first_code/bl_count/first_sym/sorted_syms.
 * @param[out] out_fast_codes Optional packed codes (NULL to skip).
 */
void build_canonical_table(const uint8_t code_lengths[MAX_SYMBOLS],
                           CanonicalTable *canon,
                           FastCode *out_fast_codes) {
    memset(canon, 0, sizeof(*canon));
    if (out_fast_codes != NULL) {
        memset(out_fast_codes, 0, sizeof(FastCode) * MAX_SYMBOLS);
    }

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        uint8_t len = code_lengths[s];
        if (len > 0U) {
            canon->bl_count[len]++;
            if (len > canon->max_len) {
                canon->max_len = len;
            }
        }
    }

    uint16_t sym_off = 0;
    uint16_t write_pos[HUF2_MAX_CODE_BITS + 1U];
    memset(write_pos, 0, sizeof(write_pos));
    for (unsigned len = 1U; len <= canon->max_len; len++) {
        canon->first_sym[len] = sym_off;
        write_pos[len] = sym_off;
        sym_off = (uint16_t)(sym_off + canon->bl_count[len]);
    }

    uint64_t code = 0;
    for (unsigned len = 1U; len <= canon->max_len; len++) {
        canon->first_code[len] = code;
        code = (code + canon->bl_count[len]) << 1;
    }

    uint64_t next_code[HUF2_MAX_CODE_BITS + 1U];
    memcpy(next_code, canon->first_code, sizeof(next_code));

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        uint8_t len = code_lengths[s];
        if (len > 0U) {
            canon->sorted_syms[write_pos[len]++] = (uint8_t)s;
            if (out_fast_codes != NULL) {
                out_fast_codes[s].bits = next_code[len]++;
                out_fast_codes[s].length = len;
            }
        }
    }
}

/**
 * @brief Fill the 12-bit LUT from canonical tables.
 * @param canon Canonical tables (from build_canonical_table).
 * @param[out] lut Receives V2_LUT_SIZE entries (len 0 = treeless path).
 */
void fill_canonical_lut(const CanonicalTable *canon, LutEntry lut[V2_LUT_SIZE]) {
    unsigned lut_max = (canon->max_len < V2_LUT_BITS) ? canon->max_len : V2_LUT_BITS;
    for (unsigned len = 1U; len <= lut_max; len++) {
        uint32_t shift = V2_LUT_BITS - len;
        uint32_t count = 1U << shift;
        uint16_t sym_idx = canon->first_sym[len];
        uint64_t c = canon->first_code[len];

        for (uint16_t k = 0; k < canon->bl_count[len]; k++) {
            uint32_t base = (uint32_t)(c << shift);
            LutEntry e;
            e.symbol = canon->sorted_syms[sym_idx + k];
            e.len = (uint8_t)len;
            for (uint32_t j = 0; j < count; j++) {
                lut[base + j] = e;
            }
            c++;
        }
    }
}

#if ENABLE_ENGINE_V3

/**
 * @brief v3 Pass 1: delegate to the shared 4-way analyzer.
 * @param in_fp Input stream positioned at start.
 * @param[out] freq Per-byte counts.
 * @param[out] out_size Total bytes read.
 * @param[out] out_hash Raw SHA-256 digest.
 * @return true on success.
 */
static bool v3_analyze(FILE *in_fp,
                       uint64_t freq[MAX_SYMBOLS],
                       uint64_t *out_size,
                       uint8_t out_hash[SHA256_LEN]) {
    return analyze_input_file_v2(in_fp, freq, out_size, out_hash);
}

/**
 * @brief v3 Pass 2: canonical packed-code encode via 64-bit accumulator.
 *
 * Codes derive strictly from hdr->code_lengths (root unused): all
 * HUF2 codes are ≤56 bits, so the packed fast path always applies.
 *
 * @param in_fp Rewound input stream.
 * @param out_fp Destination (positioned after the header).
 * @param root Unused (tree only measured depths during prepare).
 * @param hdr Archive header (code_lengths + precomputed padding).
 * @param in_path Input path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success.
 */
static bool v3_encode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    (void)root;

    FastCode *fast_codes = malloc(sizeof(FastCode) * MAX_SYMBOLS);
    uint8_t *in_buf = malloc(IO_BUFFER_SIZE);
    BitWriter64 *bw = malloc(sizeof(BitWriter64));
    CanonicalTable *canon = malloc(sizeof(CanonicalTable));
    if (fast_codes == NULL || in_buf == NULL || bw == NULL || canon == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v3 encoder.\n");
        free(fast_codes);
        free(in_buf);
        free(bw);
        free(canon);
        return false;
    }

    build_canonical_table(hdr->code_lengths, canon, fast_codes);
    bitwriter64_init(bw, out_fp);

    bool ok = false;
    if (hdr->symbol_count == 1U) {
        ok = encode_single_symbol_fast(in_fp, out_fp, in_buf, bw->buf, hdr, in_path, out_path);
    } else {
        ok = encode_with_fast_codes(in_fp, out_fp, fast_codes, in_buf, bw, hdr, in_path, out_path);
    }

    free(canon);
    free(fast_codes);
    free(in_buf);
    free(bw);
    (void)in_path;
    return ok;
}

/**
 * @brief v3 decode: 12-bit LUT fast path + treeless canonical slow path.
 *
 * Never allocates a tree node. Codes >12 bits compare the top `len`
 * accumulator bits against first_code[len] ranges.
 *
 * @param in_fp Archive stream positioned at payload start.
 * @param out_fp Restored output stream.
 * @param root Unused (always NULL for HUF2).
 * @param hdr Archive header (code_lengths validated on read).
 * @param in_path Archive path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success (clean-EOF verified).
 */
static bool v3_decode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    (void)root; /* HUF2 is treeless on decode */

    BitReader64 *br = malloc(sizeof(BitReader64));
    uint8_t *out_buf = malloc(IO_BUFFER_SIZE);
    LutEntry *lut = calloc(V2_LUT_SIZE, sizeof(LutEntry));
    CanonicalTable *canon = malloc(sizeof(CanonicalTable));
    if (br == NULL || out_buf == NULL || lut == NULL || canon == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v3 decoder.\n");
        free(br);
        free(out_buf);
        free(lut);
        free(canon);
        return false;
    }

    bool ok = false;
    bitreader64_init(br, in_fp);

    if (hdr->original_size > 0U) {
        build_canonical_table(hdr->code_lengths, canon, NULL);

        if (hdr->symbol_count == 1U) {
            uint8_t only_sym = canon->sorted_syms[0];
            if (!decode_single_symbol_fast(br, out_fp, out_buf, only_sym,
                                           hdr->original_size, in_path, out_path)) {
                goto cleanup;
            }
        } else {
            fill_canonical_lut(canon, lut);
            size_t out_pos = 0;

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
                    /* Treeless canonical decode for codes in 13..56 bits */
                    if (br->bits_avail < canon->max_len && !br->eof) {
                        bitreader64_refill(br);
                    }

                    bool matched = false;
                    for (unsigned len = V2_LUT_BITS + 1U; len <= canon->max_len; len++) {
                        if (len > br->bits_avail) {
                            break;
                        }
                        if (canon->bl_count[len] == 0U) {
                            continue;
                        }
                        uint64_t val = br->accum >> (64U - len);
                        if (val >= canon->first_code[len] &&
                            (val - canon->first_code[len]) < canon->bl_count[len]) {
                            size_t sym_pos = (size_t)canon->first_sym[len] +
                                             (size_t)(val - canon->first_code[len]);
                            out_byte = canon->sorted_syms[sym_pos];
                            bitreader64_consume(br, len);
                            matched = true;
                            break;
                        }
                    }

                    if (!matched) {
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

            if (out_pos > 0U && fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
                fprintf(stderr, "Error: Failed to flush decoded output to '%s': %s\n",
                        out_path, strerror(errno));
                goto cleanup;
            }
        }
    }

    if (!bitreader64_verify_clean_eof(br, hdr->padding_bits)) {
        goto cleanup;
    }
    ok = true;

cleanup:
    free(canon);
    free(br);
    free(out_buf);
    free(lut);
    return ok;
}

/** @brief Canonical engine instance (HUF2, treeless decode). */
const HuffEngine ENGINE_V3 = {
    .name = "v3",
    .description = "Canonical Huffman (compact HUF2 header, 64-bit accum, treeless LUT decode)",
    .format_version = HUFF_FMT_HUF2,
    .analyze = v3_analyze,
    .encode_stream = v3_encode_stream,
    .decode_stream = v3_decode_stream,
};

#endif /* ENABLE_ENGINE_V3 */
