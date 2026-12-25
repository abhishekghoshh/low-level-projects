/*
 * engine_v1.c — Baseline Engine (bit-by-bit codec, pointer tree walk)
 *
 * The original implementation, unchanged in behavior: per-bit writes,
 * heap-pointer tree traversal. Kept as the correctness reference and
 * for compile-time plug-out (-DENABLE_ENGINE_V1=0). Emits byte-identical
 * HUF1 archives to v2.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

#if ENABLE_ENGINE_V1

/**
 * @brief v1 Pass 1: single-table histogram + size + SHA-256 (baseline).
 * @param in_fp Input stream positioned at start.
 * @param[out] freq Per-byte counts.
 * @param[out] out_size Total bytes read.
 * @param[out] out_hash Raw SHA-256 digest.
 * @return true on success.
 */
static bool v1_analyze(FILE *in_fp,
                       uint64_t freq[MAX_SYMBOLS],
                       uint64_t *out_size,
                       uint8_t out_hash[SHA256_LEN]) {
    return analyze_input_file(in_fp, freq, out_size, out_hash);
}

/**
 * @brief v1 Pass 2: per-bit encode loop over the full code table.
 * @param in_fp Rewound input stream.
 * @param out_fp Destination (positioned after the header).
 * @param root Huffman tree root.
 * @param hdr Archive header (size + precomputed padding).
 * @param in_path Input path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success.
 */
static bool v1_encode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    HuffmanCode *codes = malloc(sizeof(HuffmanCode) * MAX_SYMBOLS);
    uint8_t *in_buf = malloc(IO_BUFFER_SIZE);
    BitWriter *bw = malloc(sizeof(BitWriter));
    if (codes == NULL || in_buf == NULL || bw == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v1 encoder.\n");
        free(codes);
        free(in_buf);
        free(bw);
        return false;
    }

    generate_codes(root, codes);
    bitwriter_init(bw, out_fp);

    bool ok = false;
    size_t nread = 0;
    uint64_t encoded_bytes = 0;

    while ((nread = fread(in_buf, 1, IO_BUFFER_SIZE, in_fp)) > 0) {
        for (size_t i = 0; i < nread; i++) {
            const HuffmanCode *c = &codes[in_buf[i]];
            for (uint16_t b = 0; b < c->length; b++) {
                if (!bitwriter_write_bit(bw, c->bits[b])) {
                    fprintf(stderr, "Error: Write failure while encoding '%s': %s\n",
                            out_path, strerror(errno));
                    goto cleanup;
                }
            }
        }
        encoded_bytes += (uint64_t)nread;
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
    if (!bitwriter_flush(bw, &actual_padding)) {
        fprintf(stderr, "Error: Failed to flush final bitstream bytes: %s\n",
                strerror(errno));
        goto cleanup;
    }
    if (actual_padding != hdr->padding_bits) {
        fprintf(stderr, "Error: Internal padding calculation mismatch (v1).\n");
        goto cleanup;
    }

    ok = true;

cleanup:
    free(codes);
    free(in_buf);
    free(bw);
    return ok;
}

/**
 * @brief v1 decode: per-bit reads + heap-pointer tree walk.
 * @param in_fp Archive stream positioned at payload start.
 * @param out_fp Restored output stream.
 * @param root Rebuilt Huffman tree root.
 * @param hdr Archive header.
 * @param in_path Archive path (for diagnostics).
 * @param out_path Output path (for diagnostics).
 * @return true on success (clean-EOF verified).
 */
static bool v1_decode_stream(FILE *in_fp,
                             FILE *out_fp,
                             const HuffmanNode *root,
                             const HuffHeader *hdr,
                             const char *in_path,
                             const char *out_path) {
    BitReader *br = malloc(sizeof(BitReader));
    uint8_t *out_buf = malloc(IO_BUFFER_SIZE);
    if (br == NULL || out_buf == NULL) {
        fprintf(stderr, "Error: Memory allocation failed for v1 decoder.\n");
        free(br);
        free(out_buf);
        return false;
    }

    bool ok = false;
    bitreader_init(br, in_fp);
    size_t out_pos = 0;

    if (hdr->original_size > 0) {
        if (root->is_leaf) {
            for (uint64_t i = 0; i < hdr->original_size; i++) {
                uint8_t bit = 0;
                if (!bitreader_read_bit(br, &bit)) {
                    fprintf(stderr, "Error: Unexpected EOF while decoding single-symbol stream.\n");
                    goto cleanup;
                }
                if (bit != 0U) {
                    fprintf(stderr, "Error: Corrupted bitstream in single-symbol payload.\n");
                    goto cleanup;
                }
                out_buf[out_pos++] = root->symbol;
                if (out_pos == IO_BUFFER_SIZE) {
                    if (fwrite(out_buf, 1, out_pos, out_fp) != out_pos) {
                        fprintf(stderr, "Error: Write failure on '%s': %s\n",
                                out_path, strerror(errno));
                        goto cleanup;
                    }
                    out_pos = 0;
                }
            }
        } else {
            for (uint64_t i = 0; i < hdr->original_size; i++) {
                const HuffmanNode *curr = root;
                while (!curr->is_leaf) {
                    uint8_t bit = 0;
                    if (!bitreader_read_bit(br, &bit)) {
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
                    curr = (bit == 0U) ? curr->left : curr->right;
                    if (curr == NULL) {
                        fprintf(stderr, "Error: Corrupted Huffman traversal state.\n");
                        goto cleanup;
                    }
                }
                out_buf[out_pos++] = curr->symbol;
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

    if (!bitreader_verify_clean_eof(br, hdr->padding_bits)) {
        goto cleanup;
    }
    ok = true;

cleanup:
    free(br);
    free(out_buf);
    return ok;
}

/** @brief Baseline engine instance (bit-by-bit, pointer walk). */
const HuffEngine ENGINE_V1 = {
    .name = "v1",
    .description = "Baseline bit-by-bit codec with pointer-based tree decoder",
    .format_version = HUFF_FMT_HUF1,
    .analyze = v1_analyze,
    .encode_stream = v1_encode_stream,
    .decode_stream = v1_decode_stream,
};

#endif /* ENABLE_ENGINE_V1 */
