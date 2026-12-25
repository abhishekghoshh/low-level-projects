/*
 * sha256.c — SHA-256 Cryptographic Helpers (OpenSSL EVP API)
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>

#include "huffzip.h"

/**
 * @brief Print a 32-byte SHA-256 digest as 64 lowercase hex digits.
 * @param hash Digest bytes to print (no newline is emitted).
 */
void print_sha256_hex(const uint8_t hash[SHA256_LEN]) {
    for (size_t i = 0; i < SHA256_LEN; i++) {
        printf("%02x", hash[i]);
    }
}

/**
 * @brief Compute the SHA-256 digest of a file by streaming it in 64 KiB
 *        chunks, without loading the entire file into memory.
 * @param path Path of the file to hash.
 * @param[out] out_hash Receives the raw 32-byte digest on success.
 * @return true on success; false on I/O or OpenSSL failure (message on stderr).
 */
bool compute_file_sha256(const char *path, uint8_t out_hash[SHA256_LEN]) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Error: Cannot open '%s' for SHA-256 calculation: %s\n",
                path, strerror(errno));
        return false;
    }

    uint8_t *buf = malloc(IO_BUFFER_SIZE);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (buf == NULL || ctx == NULL) {
        fprintf(stderr, "Error: Memory allocation failed during SHA-256 setup.\n");
        free(buf);
        EVP_MD_CTX_free(ctx);
        fclose(fp);
        return false;
    }

    bool ok = false;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestInit_ex failed.\n");
        goto cleanup;
    }

    size_t nread = 0;
    while ((nread = fread(buf, 1, IO_BUFFER_SIZE, fp)) > 0) {
        if (EVP_DigestUpdate(ctx, buf, nread) != 1) {
            fprintf(stderr, "Error: OpenSSL EVP_DigestUpdate failed.\n");
            goto cleanup;
        }
    }

    if (ferror(fp)) {
        fprintf(stderr, "Error: I/O read error on '%s': %s\n",
                path, strerror(errno));
        goto cleanup;
    }

    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, out_hash, &digest_len) != 1 ||
        digest_len != SHA256_LEN) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestFinal_ex failed.\n");
        goto cleanup;
    }

    ok = true;

cleanup:
    free(buf);
    EVP_MD_CTX_free(ctx);
    fclose(fp);
    return ok;
}

/**
 * @brief Pass 1 of compression: stream @p fp once to simultaneously build
 *        the 256-byte frequency table, count total bytes, and compute SHA-256.
 * @param fp Input stream, positioned where reading should begin.
 * @param[out] freq Zeroed by this function, then filled with per-byte counts.
 * @param[out] out_size Receives the total number of bytes read.
 * @param[out] out_hash Receives the raw 32-byte SHA-256 digest.
 * @return true on success; false on I/O, overflow, or OpenSSL failure.
 */
bool analyze_input_file(FILE *fp,
                        uint64_t freq[MAX_SYMBOLS],
                        uint64_t *out_size,
                        uint8_t out_hash[SHA256_LEN]) {
    memset(freq, 0, sizeof(uint64_t) * MAX_SYMBOLS);
    *out_size = 0;

    uint8_t *buf = malloc(IO_BUFFER_SIZE);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (buf == NULL || ctx == NULL) {
        fprintf(stderr, "Error: Memory allocation failed during file analysis.\n");
        free(buf);
        EVP_MD_CTX_free(ctx);
        return false;
    }

    bool ok = false;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestInit_ex failed.\n");
        goto cleanup;
    }

    uint64_t total = 0;
    size_t nread = 0;
    while ((nread = fread(buf, 1, IO_BUFFER_SIZE, fp)) > 0) {
        if (nread > UINT64_MAX - total) {
            fprintf(stderr, "Error: Input file size exceeds 64-bit limit.\n");
            goto cleanup;
        }
        total += (uint64_t)nread;

        for (size_t i = 0; i < nread; i++) {
            freq[buf[i]]++;
        }

        if (EVP_DigestUpdate(ctx, buf, nread) != 1) {
            fprintf(stderr, "Error: OpenSSL EVP_DigestUpdate failed.\n");
            goto cleanup;
        }
    }

    if (ferror(fp)) {
        fprintf(stderr, "Error: Read failure while analyzing input file: %s\n",
                strerror(errno));
        goto cleanup;
    }

    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, out_hash, &digest_len) != 1 ||
        digest_len != SHA256_LEN) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestFinal_ex failed.\n");
        goto cleanup;
    }

    *out_size = total;
    ok = true;

cleanup:
    free(buf);
    EVP_MD_CTX_free(ctx);
    return ok;
}

/**
 * @brief Pass 1 (v2): 4-way interleaved histograms (f0..f3) summed at end.
 *
 * Identical results to analyze_input_file(); splitting the counter
 * table into four independent arrays breaks the store-to-load
 * dependency chain when one byte value repeats back-to-back.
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
                           uint8_t out_hash[SHA256_LEN]) {
    memset(freq, 0, sizeof(uint64_t) * MAX_SYMBOLS);
    *out_size = 0;

    uint8_t *buf = malloc(IO_BUFFER_SIZE);
    uint64_t *hist = calloc(4U * MAX_SYMBOLS, sizeof(uint64_t));
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (buf == NULL || hist == NULL || ctx == NULL) {
        fprintf(stderr, "Error: Memory allocation failed during v2 analysis.\n");
        free(buf);
        free(hist);
        EVP_MD_CTX_free(ctx);
        return false;
    }

    uint64_t *f0 = hist;
    uint64_t *f1 = hist + MAX_SYMBOLS;
    uint64_t *f2 = hist + 2U * MAX_SYMBOLS;
    uint64_t *f3 = hist + 3U * MAX_SYMBOLS;

    bool ok = false;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestInit_ex failed.\n");
        goto cleanup;
    }

    uint64_t total = 0;
    size_t nread = 0;
    while ((nread = fread(buf, 1, IO_BUFFER_SIZE, fp)) > 0) {
        if (nread > UINT64_MAX - total) {
            fprintf(stderr, "Error: Input file size exceeds 64-bit limit.\n");
            goto cleanup;
        }
        total += (uint64_t)nread;

        size_t i = 0;
        for (; i + 4U <= nread; i += 4U) {
            f0[buf[i]]++;
            f1[buf[i + 1U]]++;
            f2[buf[i + 2U]]++;
            f3[buf[i + 3U]]++;
        }
        for (; i < nread; i++) {
            f0[buf[i]]++;
        }

        if (EVP_DigestUpdate(ctx, buf, nread) != 1) {
            fprintf(stderr, "Error: OpenSSL EVP_DigestUpdate failed.\n");
            goto cleanup;
        }
    }

    if (ferror(fp)) {
        fprintf(stderr, "Error: Read failure while analyzing input file: %s\n",
                strerror(errno));
        goto cleanup;
    }

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        freq[s] = f0[s] + f1[s] + f2[s] + f3[s];
    }

    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, out_hash, &digest_len) != 1 ||
        digest_len != SHA256_LEN) {
        fprintf(stderr, "Error: OpenSSL EVP_DigestFinal_ex failed.\n");
        goto cleanup;
    }

    *out_size = total;
    ok = true;

cleanup:
    free(buf);
    free(hist);
    EVP_MD_CTX_free(ctx);
    return ok;
}
