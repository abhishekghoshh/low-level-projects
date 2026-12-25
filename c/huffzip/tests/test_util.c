/*
 * test_util.c — Unit tests for util.c (little-endian serialization)
 *               and the SHA-256 helpers in sha256.c.
 *
 * Built and run via `make test-unit`. Exits 0 iff every check passes.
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
 * @brief Parse a 64-char lowercase hex string into 32 raw bytes.
 * @param hex Null-terminated hex string (64 chars).
 * @param[out] out Receives the decoded 32 bytes.
 */
static void hex_to_bytes(const char *hex, uint8_t out[SHA256_LEN]) {
    for (size_t i = 0; i < SHA256_LEN; i++) {
        unsigned int byte_val = 0;
        if (sscanf(hex + 2 * i, "%2x", &byte_val) != 1) {
            byte_val = 0;
        }
        out[i] = (uint8_t)byte_val;
    }
}

/**
 * @brief Test little-endian put/get round-trips and known byte patterns.
 */
static void test_endian(void) {
    uint8_t buf[8];

    /* uint16: 0x1234 -> {0x34, 0x12} */
    put_u16_le(buf, 0x1234U);
    check(buf[0] == 0x34 && buf[1] == 0x12, "put_u16_le byte order");
    check(get_u16_le(buf) == 0x1234U, "get_u16_le round-trip");

    /* uint16 extremes */
    put_u16_le(buf, 0U);
    check(get_u16_le(buf) == 0U, "u16 zero round-trip");
    put_u16_le(buf, 0xFFFFU);
    check(get_u16_le(buf) == 0xFFFFU, "u16 max round-trip");

    /* uint64: 0x0102030405060708 -> LSB first */
    put_u64_le(buf, UINT64_C(0x0102030405060708));
    check(buf[0] == 0x08 && buf[1] == 0x07 && buf[7] == 0x01,
          "put_u64_le byte order");
    check(get_u64_le(buf) == UINT64_C(0x0102030405060708),
          "get_u64_le round-trip");

    put_u64_le(buf, 0U);
    check(get_u64_le(buf) == 0U, "u64 zero round-trip");
    put_u64_le(buf, UINT64_MAX);
    check(get_u64_le(buf) == UINT64_MAX, "u64 max round-trip");
}

/**
 * @brief Test compute_file_sha256 + analyze_input_file against known
 *        SHA-256 vectors (empty string, "abc") and frequency counts.
 */
static void test_sha256(void) {
    uint8_t digest[SHA256_LEN];
    uint8_t expected[SHA256_LEN];
    const char *path = "build/test_util_sha.bin";

    /* Empty file -> e3b0c442...b855 */
    FILE *fp = fopen(path, "wb");
    check(fp != NULL, "create SHA test file");
    if (fp != NULL) {
        fclose(fp);
    }
    check(compute_file_sha256(path, digest), "hash empty file");
    hex_to_bytes("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b"
                 "7852b855", expected);
    check(memcmp(digest, expected, SHA256_LEN) == 0, "empty SHA-256 vector");

    /* "abc" -> ba7816bf...15ad */
    fp = fopen(path, "wb");
    check(fp != NULL && fputs("abc", fp) >= 0, "write abc file");
    if (fp != NULL) {
        fclose(fp);
    }
    check(compute_file_sha256(path, digest), "hash abc file");
    hex_to_bytes("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f2"
                 "0015ad", expected);
    check(memcmp(digest, expected, SHA256_LEN) == 0, "abc SHA-256 vector");

    /* Missing file must fail cleanly. */
    check(!compute_file_sha256("build/test_util_no_such_file.bin", digest),
          "hash missing file fails");

    /* analyze_input_file: freq + size + digest in one pass over "aabbc". */
    const char data[] = "aabbc";
    FILE *mem = fmemopen((void *)data, sizeof(data) - 1, "rb");
    check(mem != NULL, "fmemopen analyze input");
    if (mem != NULL) {
        uint64_t freq[MAX_SYMBOLS];
        uint64_t size = 0;
        uint8_t adigest[SHA256_LEN];
        check(analyze_input_file(mem, freq, &size, adigest),
              "analyze_input_file succeeds");
        check(size == 5, "analyze size == 5");
        check(freq['a'] == 2 && freq['b'] == 2 && freq['c'] == 1,
              "analyze freq counts");
        check(freq['d'] == 0, "analyze absent symbol is 0");
        fclose(mem);
    }

    /* Cross-check analyze digest against compute_file_sha256. */
    fp = fopen(path, "wb");
    check(fp != NULL && fwrite(data, 1, sizeof(data) - 1, fp) == 5,
          "write aabbc file");
    if (fp != NULL) {
        fclose(fp);
    }
    check(compute_file_sha256(path, digest), "hash aabbc file");
    FILE *mem2 = fmemopen((void *)data, sizeof(data) - 1, "rb");
    if (mem2 != NULL) {
        uint64_t freq[MAX_SYMBOLS];
        uint64_t size = 0;
        uint8_t adigest[SHA256_LEN];
        check(analyze_input_file(mem2, freq, &size, adigest), "re-analyze");
        check(memcmp(adigest, digest, SHA256_LEN) == 0,
              "analyze digest == file digest");
        fclose(mem2);
    }

    remove(path);
}

/**
 * @brief Entry point: run all util/sha256 checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    test_endian();
    test_sha256();
    printf("test_util: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
