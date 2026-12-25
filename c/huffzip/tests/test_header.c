/*
 * test_header.c — Unit tests for header.c (write_header/read_header).
 *
 * Covers: field-for-field round-trip, empty-file header, and rejection
 * of bad magic, wrong version, out-of-range padding, unsorted/duplicate
 * symbols, zero frequency, and frequency-sum mismatch. Exits 0 iff
 * every check passes.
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
 * @brief Build a canonical valid header: 'a'=2, 'b'=3, size 5, pad 2.
 * @param[out] hdr Receives the header to serialize.
 */
static void make_valid_header(HuffHeader *hdr) {
    memset(hdr, 0, sizeof(*hdr));
    hdr->version = HUFF_VERSION;
    hdr->format_version = HUFF_FMT_HUF1;
    hdr->padding_bits = 2;
    hdr->symbol_count = 2;
    hdr->original_size = 5;
    for (size_t i = 0; i < SHA256_LEN; i++) {
        hdr->sha256[i] = (uint8_t)i;
    }
    hdr->freq['a'] = 2;
    hdr->freq['b'] = 3;
}

/**
 * @brief Serialize @p hdr into a fresh memory stream.
 * @param hdr Header to write.
 * @param[out] out_len Receives bytes written (48 + 9*symbol_count).
 * @return Memory stream positioned at the start, or NULL on failure.
 */
static FILE *write_to_mem(const HuffHeader *hdr, size_t *out_len) {
    static uint8_t storage[512];
    FILE *mem = fmemopen(storage, sizeof(storage), "wb");
    if (mem == NULL) {
        return NULL;
    }
    if (!write_header(mem, hdr)) {
        fclose(mem);
        return NULL;
    }
    long pos = ftell(mem);
    if (out_len != NULL) {
        *out_len = pos > 0 ? (size_t)pos : 0;
    }
    rewind(mem);
    /* fmemopen in "wb" mode cannot be read back; reopen read-only. */
    fclose(mem);
    return fmemopen(storage, *out_len, "rb");
}

/**
 * @brief Test write/read round-trip and the empty-file header.
 */
static void test_round_trip(void) {
    HuffHeader hdr;
    make_valid_header(&hdr);

    size_t len = 0;
    FILE *mem = write_to_mem(&hdr, &len);
    check(mem != NULL, "write valid header");
    check(len == FIXED_HDR_SIZE + 9U * 2U, "header size == 48 + 9*count");

    HuffHeader back;
    check(mem != NULL && read_header(mem, &back), "read valid header");
    check(back.version == hdr.version, "version round-trips");
    check(back.padding_bits == hdr.padding_bits, "padding round-trips");
    check(back.symbol_count == hdr.symbol_count, "count round-trips");
    check(back.original_size == hdr.original_size, "size round-trips");
    check(memcmp(back.sha256, hdr.sha256, SHA256_LEN) == 0,
          "digest round-trips");
    check(back.freq['a'] == 2 && back.freq['b'] == 3, "freq round-trips");
    check(back.freq['c'] == 0, "absent symbol freq 0");
    if (mem != NULL) {
        fclose(mem);
    }

    /* Empty-file header: 0 symbols, size 0, pad 0 -> 48 bytes total. */
    HuffHeader empty;
    memset(&empty, 0, sizeof(empty));
    empty.version = HUFF_VERSION;
    empty.format_version = HUFF_FMT_HUF1;
    mem = write_to_mem(&empty, &len);
    check(mem != NULL && len == FIXED_HDR_SIZE, "empty header is 48 bytes");
    HuffHeader empty_back;
    check(mem != NULL && read_header(mem, &empty_back),
          "read empty header");
    check(empty_back.symbol_count == 0 && empty_back.original_size == 0,
          "empty header fields");
    if (mem != NULL) {
        fclose(mem);
    }
}

/**
 * @brief Attempt to read a header built from raw bytes.
 * @param bytes Raw archive bytes.
 * @param n Number of valid bytes in @p bytes.
 * @return true iff read_header accepted the bytes.
 */
static bool try_read(const uint8_t *bytes, size_t n) {
    FILE *mem = fmemopen((void *)bytes, n, "rb");
    if (mem == NULL) {
        return false;
    }
    HuffHeader hdr;
    bool ok = read_header(mem, &hdr);
    fclose(mem);
    return ok;
}

/**
 * @brief Serialize @p hdr to a mutable byte buffer.
 * @param hdr Header to serialize.
 * @param[out] out Buffer receiving the bytes (must hold >= 66 bytes).
 * @return Number of bytes written.
 */
static size_t header_bytes(const HuffHeader *hdr, uint8_t *out) {
    FILE *mem = fmemopen(out, 512, "wb");
    if (mem == NULL) {
        return 0;
    }
    (void)write_header(mem, hdr);
    long pos = ftell(mem);
    fclose(mem);
    return pos > 0 ? (size_t)pos : 0;
}

/**
 * @brief Test that corrupted headers are rejected.
 */
static void test_rejections(void) {
    HuffHeader hdr;
    uint8_t bytes[512];
    size_t n;

    /* Bad magic. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[0] = 'X';
    check(!try_read(bytes, n), "reject bad magic");

    /* Unsupported version. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[4] = 99;
    check(!try_read(bytes, n), "reject bad version");

    /* padding_bits out of range (8). */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[5] = 8;
    check(!try_read(bytes, n), "reject padding_bits > 7");

    /* Truncated fixed header. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    check(!try_read(bytes, FIXED_HDR_SIZE - 1), "reject truncated header");

    /* Truncated frequency table (cut mid-entry). */
    check(!try_read(bytes, FIXED_HDR_SIZE + 4), "reject truncated freq table");

    /* Unsorted symbols: swap the two freq entries ('b' before 'a'). */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    uint8_t first[9];
    memcpy(first, bytes + FIXED_HDR_SIZE, 9);
    memcpy(bytes + FIXED_HDR_SIZE, bytes + FIXED_HDR_SIZE + 9, 9);
    memcpy(bytes + FIXED_HDR_SIZE + 9, first, 9);
    check(!try_read(bytes, n), "reject unsorted symbols");

    /* Duplicate symbol: second entry repeats 'a'. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[FIXED_HDR_SIZE + 9] = 'a';
    check(!try_read(bytes, n), "reject duplicate symbol");

    /* Zero frequency entry. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    memset(bytes + FIXED_HDR_SIZE + 1, 0, 8); /* freq of first entry */
    check(!try_read(bytes, n), "reject zero frequency");

    /* Frequency sum != original_size (bump first freq by 1). */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[FIXED_HDR_SIZE + 1] += 1;
    check(!try_read(bytes, n), "reject freq-sum mismatch");

    /* symbol_count inconsistent with original_size. */
    make_valid_header(&hdr);
    hdr.original_size = 0; /* count=2 but size=0 */
    n = header_bytes(&hdr, bytes);
    check(!try_read(bytes, n), "reject count/size inconsistency");

    /* Non-zero padding for an empty file. */
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = HUFF_VERSION;
    hdr.padding_bits = 3;
    n = header_bytes(&hdr, bytes);
    check(!try_read(bytes, n), "reject empty-file padding");

    /* symbol_count beyond 256. */
    make_valid_header(&hdr);
    n = header_bytes(&hdr, bytes);
    bytes[6] = 0x01; /* count = 257 = 0x0101 little-endian */
    bytes[7] = 0x01;
    check(!try_read(bytes, n), "reject symbol_count > 256");
}

/**
 * @brief Entry point: run all header checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    test_round_trip();
    test_rejections();
    printf("test_header: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
