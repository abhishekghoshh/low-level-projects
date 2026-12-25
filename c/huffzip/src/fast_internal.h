#ifndef FAST_INTERNAL_H
#define FAST_INTERNAL_H

/* Shared v2/v3 fast-path helpers (defined in engine_v2.c, compiled when
 * ENABLE_ENGINE_V2 || ENABLE_ENGINE_V3): 64-bit writer flush, refill,
 * verify, single-symbol bulk codec, and the register-local encoder loop.
 * Internal to src/ — not part of the public huffzip.h contract. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "huffzip.h"




/**
 * @brief Encode a single-symbol stream as bulk zero bits (v2/v3 shared).
 * @param in_fp Input stream (positioned after header rewind).
 * @param out_fp Destination stream.
 * @param in_buf Scratch input buffer (IO_BUFFER_SIZE).
 * @param zero_buf Zeroed output scratch (IO_BUFFER_SIZE).
 * @param hdr Archive header (original_size).
 * @param in_path/out_path Paths for diagnostics.
 * @return true on success.
 */
bool encode_single_symbol_fast(FILE *in_fp, FILE *out_fp,
                               uint8_t *in_buf, uint8_t *zero_buf,
                               const HuffHeader *hdr,
                               const char *in_path, const char *out_path);

/**
 * @brief Register-local 64-bit accumulator encode (all codes ≤64 bits).
 * @param in_fp Input stream.
 * @param out_fp Destination stream.
 * @param fast_codes Packed code table.
 * @param in_buf Scratch input buffer.
 * @param[in,out] bw Writer (accumulators seeded/finished here).
 * @param hdr Archive header.
 * @param in_path/out_path Paths for diagnostics.
 * @return true on success (padding verified).
 */
bool encode_with_fast_codes(FILE *in_fp, FILE *out_fp,
                            const FastCode fast_codes[MAX_SYMBOLS],
                            uint8_t *in_buf, BitWriter64 *bw,
                            const HuffHeader *hdr,
                            const char *in_path, const char *out_path);

/**
 * @brief Decode a single-symbol stream as bulk zero-bit runs (v2/v3 shared).
 * @param br Active reader (accumulator state advanced).
 * @param out_fp Restored output stream.
 * @param out_buf Scratch output buffer (IO_BUFFER_SIZE).
 * @param symbol The sole symbol to emit.
 * @param total_bytes Bytes to emit (== original_size).
 * @param in_path/out_path Paths for diagnostics.
 * @return true on success.
 */
bool decode_single_symbol_fast(BitReader64 *br, FILE *out_fp,
                               uint8_t *out_buf, uint8_t symbol,
                               uint64_t total_bytes,
                               const char *in_path, const char *out_path);

#endif /* FAST_INTERNAL_H */
