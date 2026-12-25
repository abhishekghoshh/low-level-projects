/*
 * bitstream.c — Buffered Bitstream I/O (MSB-first within each byte)
 */

#include <errno.h>
#include <string.h>

#include "huffzip.h"

/**
 * @brief Initialize a BitWriter over @p fp (empty buffer, no partial byte).
 * @param bw Writer to initialize.
 * @param fp Destination stream.
 */
void bitwriter_init(BitWriter *bw, FILE *fp) {
    bw->fp = fp;
    bw->buf_pos = 0;
    bw->cur_byte = 0;
    bw->bit_count = 0;
}

/**
 * @brief Append one bit (MSB-first) to the output stream, flushing the
 *        internal 64 KiB buffer whenever it fills.
 * @param bw Active writer.
 * @param bit Bit value; only the low bit is used.
 * @return true on success; false if a buffer flush write failed.
 */
bool bitwriter_write_bit(BitWriter *bw, uint8_t bit) {
    bw->cur_byte = (uint8_t)((bw->cur_byte << 1) | (bit & 1U));
    bw->bit_count++;

    if (bw->bit_count == 8U) {
        bw->buf[bw->buf_pos++] = bw->cur_byte;
        bw->cur_byte = 0;
        bw->bit_count = 0;

        if (bw->buf_pos == IO_BUFFER_SIZE) {
            if (fwrite(bw->buf, 1, bw->buf_pos, bw->fp) != bw->buf_pos) {
                return false;
            }
            bw->buf_pos = 0;
        }
    }
    return true;
}

/**
 * @brief Flush any partial byte (zero-padded on the right) and buffered
 *        bytes, leaving the stream ready for the caller to close.
 * @param bw Active writer.
 * @param[out] out_padding_bits If non-NULL, receives the 0..7 pad bits
 *             added to the final byte (0 when already byte-aligned).
 * @return true on success; false if a write failed.
 */
bool bitwriter_flush(BitWriter *bw, uint8_t *out_padding_bits) {
    uint8_t pad = 0;
    if (bw->bit_count > 0) {
        pad = (uint8_t)(8U - bw->bit_count);
        bw->cur_byte = (uint8_t)(bw->cur_byte << pad);
        bw->buf[bw->buf_pos++] = bw->cur_byte;
        bw->cur_byte = 0;
        bw->bit_count = 0;
    }

    if (bw->buf_pos > 0) {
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

/**
 * @brief Initialize a BitReader over @p fp (empty buffer, no current byte).
 * @param br Reader to initialize.
 * @param fp Source stream.
 */
void bitreader_init(BitReader *br, FILE *fp) {
    br->fp = fp;
    br->buf_len = 0;
    br->buf_pos = 0;
    br->cur_byte = 0;
    br->bits_remaining = 0;
    br->io_error = false;
}

/**
 * @brief Read the next bit (MSB-first) from the stream, refilling the
 *        64 KiB buffer on demand.
 * @param br Active reader.
 * @param[out] out_bit Receives 0 or 1 on success.
 * @return true if a bit was read; false at EOF (clean) or on I/O error
 *         (in which case @c br->io_error is set).
 */
bool bitreader_read_bit(BitReader *br, uint8_t *out_bit) {
    if (br->bits_remaining == 0) {
        if (br->buf_pos == br->buf_len) {
            br->buf_len = fread(br->buf, 1, IO_BUFFER_SIZE, br->fp);
            br->buf_pos = 0;
            if (br->buf_len == 0) {
                if (ferror(br->fp)) {
                    br->io_error = true;
                }
                return false;
            }
        }
        br->cur_byte = br->buf[br->buf_pos++];
        br->bits_remaining = 8;
    }

    *out_bit = (uint8_t)((br->cur_byte >> (br->bits_remaining - 1U)) & 1U);
    br->bits_remaining--;
    return true;
}

/**
 * @brief Verify strict stream-end alignment after decoding.
 *
 * Confirms that exactly @p expected_padding zero bits remain in the final
 * byte and that no unread trailing bytes follow in the compressed stream.
 *
 * @param br Reader positioned at end of payload.
 * @param expected_padding Padding bits recorded in the archive header (0..7).
 * @return true if the stream ends cleanly; false (with stderr message) otherwise.
 */
bool bitreader_verify_clean_eof(BitReader *br, uint8_t expected_padding) {
    if (br->bits_remaining != expected_padding) {
        fprintf(stderr,
                "Error: Corrupted bitstream (expected %u padding bits, found %u).\n",
                (unsigned)expected_padding, (unsigned)br->bits_remaining);
        return false;
    }

    if (expected_padding > 0) {
        uint8_t mask = (uint8_t)((1U << expected_padding) - 1U);
        if ((br->cur_byte & mask) != 0) {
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
