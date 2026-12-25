/*
 * header.c — Container Header Serialization & Deserialization (HUF1 + HUF2)
 *
 * Both formats share the fixed 48-byte prefix (magic, version, padding,
 * count, size, SHA-256); only codec_meta differs:
 *   HUF1: sorted (symbol,freq) pairs, 9*N bytes, tree rebuild to decode.
 *   HUF2: dense code_lengths[256] (48-byte headers for empty files),
 *         strict integer Kraft validation, treeless canonical decode.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

const uint8_t HUFF_MAGIC[HUFF_MAGIC_LEN] = {'H', 'U', 'F', '1'};
const uint8_t HUFF_MAGIC_V1[HUFF_MAGIC_LEN] = {'H', 'U', 'F', '1'};
const uint8_t HUFF_MAGIC_V2[HUFF_MAGIC_LEN] = {'H', 'U', 'F', '2'};

/**
 * @brief On-disk header size for @p hdr's format (48 + codec_meta).
 * @param hdr Header (format_version + symbol_count/original_size set).
 * @return Total header bytes (48 HUF2-empty, 304 HUF2, 48+9N HUF1).
 */
uint64_t huff_header_byte_size(const HuffHeader *hdr) {
    if (hdr == NULL) {
        return FIXED_HDR_SIZE;
    }
    if (hdr->format_version == HUFF_FMT_HUF1) {
        return FIXED_HDR_SIZE + 9ULL * hdr->symbol_count;
    }
    if (hdr->format_version == HUFF_FMT_HUF2) {
        return FIXED_HDR_SIZE + ((hdr->original_size > 0U) ? (uint64_t)MAX_SYMBOLS : 0ULL);
    }
    return FIXED_HDR_SIZE;
}

/**
 * @brief Prepare on-disk metadata + padding/payload size for compression.
 *
 * HUF1 lengths come from generate_codes; HUF2 lengths come from tree
 * depths (clamped to HUF2_MAX_CODE_BITS with Kraft restored when the
 * cap binds). Shared overflow-safe padding math fills padding_bits.
 *
 * @param[in,out] hdr Header (freq/size/count set; format/padding filled).
 * @param root Huffman tree (depth/code source; NULL only if empty).
 * @param[out] out_payload_bytes Receives exact payload byte count.
 * @return true on success; false on allocation failure.
 */
bool huff_prepare_header(HuffHeader *hdr, const HuffmanNode *root,
                         uint64_t *out_payload_bytes) {
    *out_payload_bytes = 0;
    hdr->padding_bits = 0;
    hdr->version = hdr->format_version;

    if (hdr->original_size == 0U) {
        return true;
    }
    if (root == NULL) {
        fprintf(stderr, "Error: Internal header preparation without a tree.\n");
        return false;
    }

    uint16_t lengths[MAX_SYMBOLS];
    memset(lengths, 0, sizeof(lengths));

    if (hdr->format_version == HUFF_FMT_HUF1) {
        HuffmanCode *codes = malloc(sizeof(HuffmanCode) * MAX_SYMBOLS);
        if (codes == NULL) {
            fprintf(stderr, "Error: Memory allocation failed for HUF1 padding calculation.\n");
            return false;
        }
        generate_codes(root, codes);
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            lengths[s] = codes[s].length;
        }
        free(codes);
    } else if (hdr->format_version == HUFF_FMT_HUF2) {
        if (root->is_leaf) {
            lengths[root->symbol] = 1U;
        } else {
            uint16_t max_depth = 0;
            extract_depths(root, lengths, 0U, &max_depth);
            if (max_depth > HUF2_MAX_CODE_BITS) {
                limit_code_lengths(lengths, hdr->freq, HUF2_MAX_CODE_BITS);
            }
        }
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            hdr->code_lengths[s] = (uint8_t)lengths[s];
        }
    } else {
        fprintf(stderr, "Error: Unsupported format version %u.\n",
                (unsigned)hdr->format_version);
        return false;
    }

    uint64_t total_bits_mod8 = 0;
    uint64_t bit_acc = 0;
    uint64_t payload_bytes = 0;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (hdr->freq[s] > 0U) {
            total_bits_mod8 =
                (total_bits_mod8 + (hdr->freq[s] % 8U) * (lengths[s] % 8U)) % 8U;
            payload_bytes += (hdr->freq[s] / 8U) * lengths[s];
            bit_acc += (hdr->freq[s] % 8U) * lengths[s];
        }
    }
    payload_bytes += (bit_acc + 7U) / 8U;
    hdr->padding_bits = (total_bits_mod8 == 0U) ? 0U : (uint8_t)(8U - total_bits_mod8);
    *out_payload_bytes = payload_bytes;
    return true;
}

/**
 * @brief Write the fixed 48-byte header followed by format codec_meta.
 * @param fp Destination stream.
 * @param hdr Header to serialize.
 * @return true on success; false on write failure (message on stderr).
 */
bool write_header(FILE *fp, const HuffHeader *hdr) {
    uint8_t fixed[FIXED_HDR_SIZE];

    if (hdr->format_version == HUFF_FMT_HUF1) {
        memcpy(fixed, HUFF_MAGIC_V1, HUFF_MAGIC_LEN);
    } else if (hdr->format_version == HUFF_FMT_HUF2) {
        memcpy(fixed, HUFF_MAGIC_V2, HUFF_MAGIC_LEN);
    } else {
        fprintf(stderr, "Error: Unknown container format %u.\n",
                (unsigned)hdr->format_version);
        return false;
    }

    fixed[4] = hdr->format_version;
    fixed[5] = hdr->padding_bits;
    put_u16_le(&fixed[6], hdr->symbol_count);
    put_u64_le(&fixed[8], hdr->original_size);
    memcpy(&fixed[16], hdr->sha256, SHA256_LEN);

    if (fwrite(fixed, 1, FIXED_HDR_SIZE, fp) != FIXED_HDR_SIZE) {
        fprintf(stderr, "Error: Failed to write archive header: %s\n",
                strerror(errno));
        return false;
    }

    if (hdr->format_version == HUFF_FMT_HUF1) {
        uint8_t entry[9];
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            if (hdr->freq[s] > 0U) {
                entry[0] = (uint8_t)s;
                put_u64_le(&entry[1], hdr->freq[s]);
                if (fwrite(entry, 1, sizeof(entry), fp) != sizeof(entry)) {
                    fprintf(stderr, "Error: Failed to write HUF1 frequency table: %s\n",
                            strerror(errno));
                    return false;
                }
            }
        }
    } else if (hdr->format_version == HUFF_FMT_HUF2) {
        if (hdr->original_size > 0U) {
            if (fwrite(hdr->code_lengths, 1, MAX_SYMBOLS, fp) != MAX_SYMBOLS) {
                fprintf(stderr, "Error: Failed to write HUF2 code-length table: %s\n",
                        strerror(errno));
                return false;
            }
        }
    }

    return true;
}

/**
 * @brief Read + strictly validate the HUF1 frequency table meta.
 * @param fp Stream positioned after the fixed header.
 * @param[in,out] hdr Header being filled (count/size already parsed).
 * @return true on success; false (with stderr message) if invalid/truncated.
 */
static bool read_huf1_meta(FILE *fp, HuffHeader *hdr) {
    int prev_symbol = -1;
    uint64_t freq_sum = 0;
    uint8_t entry[9];

    for (uint16_t i = 0; i < hdr->symbol_count; i++) {
        if (fread(entry, 1, sizeof(entry), fp) != sizeof(entry)) {
            fprintf(stderr, "Error: Truncated or unreadable HUF1 frequency table.\n");
            return false;
        }

        uint8_t sym = entry[0];
        uint64_t freq = get_u64_le(&entry[1]);

        if ((int)sym <= prev_symbol) {
            fprintf(stderr, "Error: Corrupted HUF1 table (unsorted or duplicate symbol).\n");
            return false;
        }
        if (freq == 0U) {
            fprintf(stderr, "Error: Corrupted HUF1 table (zero frequency entry).\n");
            return false;
        }
        if (freq > UINT64_MAX - freq_sum) {
            fprintf(stderr, "Error: Corrupted HUF1 table (frequency sum overflow).\n");
            return false;
        }

        hdr->freq[sym] = freq;
        freq_sum += freq;
        prev_symbol = (int)sym;
    }

    if (freq_sum != hdr->original_size) {
        fprintf(stderr,
                "Error: Corrupted HUF1 header (frequency sum %" PRIu64 " != original_size %" PRIu64 ").\n",
                freq_sum, hdr->original_size);
        return false;
    }
    return true;
}

/**
 * @brief Read + strictly validate the HUF2 code-length meta (incl. Kraft).
 * @param fp Stream positioned after the fixed header.
 * @param[in,out] hdr Header being filled (count/size already parsed).
 * @return true on success; false (with stderr message) if invalid/truncated.
 */
static bool read_huf2_meta(FILE *fp, HuffHeader *hdr) {
    if (hdr->original_size == 0U) {
        return true; /* Empty file carries no code-length table */
    }

    if (fread(hdr->code_lengths, 1, MAX_SYMBOLS, fp) != MAX_SYMBOLS) {
        fprintf(stderr, "Error: Truncated or unreadable HUF2 code-length table.\n");
        return false;
    }

    uint16_t active_count = 0;
    uint8_t single_len = 0;

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        uint8_t len = hdr->code_lengths[s];
        if (len > HUF2_MAX_CODE_BITS) {
            fprintf(stderr,
                    "Error: Corrupted HUF2 table (symbol %u length %u exceeds max %u).\n",
                    s, (unsigned)len, HUF2_MAX_CODE_BITS);
            return false;
        }
        if (len > 0U) {
            active_count++;
            single_len = len;
        }
    }

    if (active_count != hdr->symbol_count) {
        fprintf(stderr,
                "Error: Corrupted HUF2 table (active symbols %u != header symbol_count %u).\n",
                (unsigned)active_count, (unsigned)hdr->symbol_count);
        return false;
    }

    if (active_count == 1U) {
        if (single_len != 1U) {
            fprintf(stderr, "Error: Corrupted HUF2 table (single-symbol code length must be 1).\n");
            return false;
        }
        return true;
    }

    /* Verify exact Kraft equality: sum(2^(56 - len)) == 2^56 */
    const uint64_t target = 1ULL << HUF2_MAX_CODE_BITS;
    uint64_t kraft_sum = 0;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        uint8_t len = hdr->code_lengths[s];
        if (len > 0U) {
            uint64_t weight = 1ULL << (HUF2_MAX_CODE_BITS - len);
            if (weight > target - kraft_sum) {
                fprintf(stderr, "Error: Corrupted HUF2 table (over-subscribed Kraft sum).\n");
                return false;
            }
            kraft_sum += weight;
        }
    }

    if (kraft_sum != target) {
        fprintf(stderr, "Error: Corrupted HUF2 table (incomplete canonical prefix tree).\n");
        return false;
    }

    return true;
}

/**
 * @brief Read and strictly validate a HUF1 or HUF2 header + codec_meta.
 *
 * Dispatches on magic ("HUF1"/"HUF2"), cross-checks the version byte
 * against the magic, then applies the format's strict meta checks
 * (HUF1: ascending/non-zero/sum; HUF2: bounds + exact Kraft).
 *
 * @param fp Source stream positioned at the header offset.
 * @param[out] hdr Receives the parsed header (zeroed on entry).
 * @return true on success; false (with stderr message) if invalid/truncated.
 */
bool read_header(FILE *fp, HuffHeader *hdr) {
    memset(hdr, 0, sizeof(*hdr));

    uint8_t fixed[FIXED_HDR_SIZE];
    if (fread(fixed, 1, FIXED_HDR_SIZE, fp) != FIXED_HDR_SIZE) {
        if (ferror(fp)) {
            fprintf(stderr, "Error: I/O failure reading archive header: %s\n",
                    strerror(errno));
        } else {
            fprintf(stderr, "Error: Invalid or truncated compressed file (header too short).\n");
        }
        return false;
    }

    uint8_t expected_ver = 0;
    if (memcmp(fixed, HUFF_MAGIC_V1, HUFF_MAGIC_LEN) == 0) {
        expected_ver = HUFF_FMT_HUF1;
    } else if (memcmp(fixed, HUFF_MAGIC_V2, HUFF_MAGIC_LEN) == 0) {
        expected_ver = HUFF_FMT_HUF2;
    } else {
        fprintf(stderr, "Error: Not a valid HUF1/HUF2 archive (bad magic bytes).\n");
        return false;
    }

    hdr->format_version = fixed[4];
    if (hdr->format_version != expected_ver) {
        fprintf(stderr, "Error: Header magic/version mismatch (expected version %u, found %u).\n",
                (unsigned)expected_ver, (unsigned)hdr->format_version);
        return false;
    }
    hdr->version = hdr->format_version;

    hdr->padding_bits = fixed[5];
    if (hdr->padding_bits > 7U) {
        fprintf(stderr, "Error: Corrupted header (invalid padding_bits=%u).\n",
                (unsigned)hdr->padding_bits);
        return false;
    }

    hdr->symbol_count = get_u16_le(&fixed[6]);
    if (hdr->symbol_count > MAX_SYMBOLS) {
        fprintf(stderr, "Error: Corrupted header (symbol_count=%u exceeds 256).\n",
                (unsigned)hdr->symbol_count);
        return false;
    }

    hdr->original_size = get_u64_le(&fixed[8]);
    memcpy(hdr->sha256, &fixed[16], SHA256_LEN);

    if ((hdr->symbol_count == 0U && hdr->original_size != 0U) ||
        (hdr->symbol_count != 0U && hdr->original_size == 0U)) {
        fprintf(stderr, "Error: Corrupted header (symbol_count inconsistent with original_size).\n");
        return false;
    }

    if (hdr->original_size == 0U && hdr->padding_bits != 0U) {
        fprintf(stderr, "Error: Corrupted header (non-zero padding for empty file).\n");
        return false;
    }

    if (hdr->format_version == HUFF_FMT_HUF1) {
        return read_huf1_meta(fp, hdr);
    }
    return read_huf2_meta(fp, hdr);
}
