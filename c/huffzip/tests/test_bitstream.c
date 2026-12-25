/*
 * test_bitstream.c — Unit tests for bitstream.c (BitWriter/BitReader).
 *
 * Covers: empty flush, byte-aligned flush (pad 0), partial-byte flush
 * (pad bits + zero padding), MSB-first ordering, clean-EOF acceptance,
 * and rejection of wrong padding / non-zero padding / trailing bytes.
 * Exits 0 iff every check passes.
 */

#define _POSIX_C_SOURCE 200809L /* fmemopen() */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void check(bool cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/**
 * @brief Write the given bits to a fresh memory stream via BitWriter.
 * @param bits '0'/'1' characters to write.
 * @param[out] out_len Receives the number of bytes produced.
 * @param[out] out_pad Receives the padding bits reported by the flush.
 * @return true iff every write and the flush succeeded.
 */
static bool write_bits(const char *bits, size_t *out_len, uint8_t *out_pad) {
    static uint8_t storage[64];
    FILE *mem = fmemopen(storage, sizeof(storage), "wb");
    if (mem == NULL) {
        return false;
    }
    BitWriter bw;
    bitwriter_init(&bw, mem);
    for (const char *p = bits; *p != '\0'; p++) {
        if (!bitwriter_write_bit(&bw, (uint8_t)(*p - '0'))) {
            fclose(mem);
            return false;
        }
    }
    uint8_t pad = 0xFF;
    bool ok = bitwriter_flush(&bw, &pad);
    long pos = ftell(mem);
    fclose(mem);
    if (out_len != NULL) {
        *out_len = pos > 0 ? (size_t)pos : 0;
    }
    if (out_pad != NULL) {
        *out_pad = pad;
    }
    return ok;
}

/**
 * @brief Test BitWriter flush padding and MSB-first byte assembly.
 */
static void test_writer(void) {
    uint8_t storage[64];
    size_t len = 0;
    uint8_t pad = 0xFF;

    /* No bits: flush produces nothing, pad 0. */
    check(write_bits("", &len, &pad), "writer empty flush ok");
    check(len == 0 && pad == 0, "empty flush: 0 bytes, pad 0");

    /* Exactly 8 bits "10110010" -> single byte 0xB2, pad 0. */
    FILE *mem = fmemopen(storage, sizeof(storage), "wb");
    check(mem != NULL, "writer fmemopen");
    BitWriter bw;
    bitwriter_init(&bw, mem);
    const char *bits8 = "10110010";
    bool ok = true;
    for (const char *p = bits8; *p != '\0'; p++) {
        ok = ok && bitwriter_write_bit(&bw, (uint8_t)(*p - '0'));
    }
    uint8_t p0 = 0xFF;
    ok = ok && bitwriter_flush(&bw, &p0);
    check(ok && p0 == 0, "8-bit flush pad 0");
    check(ftell(mem) == 1 && storage[0] == 0xB2, "8 bits -> 0xB2 MSB-first");
    fclose(mem);

    /* 3 bits "101" -> byte 10100000 = 0xA0, pad 5. */
    mem = fmemopen(storage, sizeof(storage), "wb");
    bitwriter_init(&bw, mem);
    ok = bitwriter_write_bit(&bw, 1) && bitwriter_write_bit(&bw, 0) &&
         bitwriter_write_bit(&bw, 1);
    uint8_t p5 = 0xFF;
    ok = ok && bitwriter_flush(&bw, &p5);
    check(ok && p5 == 5, "3-bit flush pad 5");
    check(ftell(mem) == 1 && storage[0] == 0xA0, "3 bits -> 0xA0 zero-padded");
    fclose(mem);
}

/**
 * @brief Test BitReader round-trip and clean-EOF verification rules.
 */
static void test_reader(void) {
    /* Round-trip the 9-bit stream "101100101": bytes 0xB2 0x80, pad 7. */
    uint8_t storage[64];
    FILE *wmem = fmemopen(storage, sizeof(storage), "wb");
    BitWriter bw;
    bitwriter_init(&bw, wmem);
    const char *bits = "101100101";
    for (const char *p = bits; *p != '\0'; p++) {
        (void)bitwriter_write_bit(&bw, (uint8_t)(*p - '0'));
    }
    uint8_t pad = 0xFF;
    (void)bitwriter_flush(&bw, &pad);
    long written = ftell(wmem);
    fclose(wmem);
    check(written == 2 && pad == 7, "9-bit write: 2 bytes, pad 7");

    /* Read back (storage still holds the written bytes): all 9 bits must
     * match the originals, then EOF must be clean. */
    FILE *rmem = fmemopen(storage, (size_t)written, "rb");
    BitReader br;
    bitreader_init(&br, rmem);
    bool match = true;
    for (size_t i = 0; bits[i] != '\0'; i++) {
        uint8_t bit = 0xFF;
        if (!bitreader_read_bit(&br, &bit) ||
            bit != (uint8_t)(bits[i] - '0')) {
            match = false;
        }
    }
    check(match, "reader round-trips 9 bits MSB-first");
    check(bitreader_verify_clean_eof(&br, 7), "clean EOF accepted (pad 7)");
    fclose(rmem);

    /* Wrong expected padding must be rejected. */
    rmem = fmemopen(storage, (size_t)written, "rb");
    bitreader_init(&br, rmem);
    uint8_t bit = 0;
    for (int i = 0; i < 9; i++) {
        (void)bitreader_read_bit(&br, &bit);
    }
    check(!bitreader_verify_clean_eof(&br, 3), "wrong pad rejected");
    fclose(rmem);

    /* Non-zero padding bits must be rejected: corrupt the pad bits of 0x80. */
    uint8_t corrupt[2] = {0xB2, 0x81}; /* last pad bit set to 1 */
    rmem = fmemopen(corrupt, sizeof(corrupt), "rb");
    bitreader_init(&br, rmem);
    for (int i = 0; i < 9; i++) {
        (void)bitreader_read_bit(&br, &bit);
    }
    check(!bitreader_verify_clean_eof(&br, 7), "non-zero pad bits rejected");
    fclose(rmem);

    /* Trailing garbage byte past the payload must be rejected. */
    uint8_t trailing[3] = {0xB2, 0x80, 0x00};
    rmem = fmemopen(trailing, sizeof(trailing), "rb");
    bitreader_init(&br, rmem);
    for (int i = 0; i < 9; i++) {
        (void)bitreader_read_bit(&br, &bit);
    }
    check(!bitreader_verify_clean_eof(&br, 7), "trailing byte rejected");
    fclose(rmem);

    /* Reading past the end reports failure without setting io_error. */
    uint8_t one[1] = {0xFF};
    rmem = fmemopen(one, sizeof(one), "rb");
    bitreader_init(&br, rmem);
    bool eight_ok = true;
    for (int i = 0; i < 8; i++) {
        eight_ok = eight_ok && bitreader_read_bit(&br, &bit) && bit == 1;
    }
    check(eight_ok, "read all 8 bits of 0xFF");
    check(!bitreader_read_bit(&br, &bit), "read past EOF fails");
    check(!br.io_error, "clean EOF does not set io_error");
    fclose(rmem);
}

/**
 * @brief Entry point: run all bitstream checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    test_writer();
    test_reader();
    printf("test_bitstream: %d checks, %d failed\n",
           checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
