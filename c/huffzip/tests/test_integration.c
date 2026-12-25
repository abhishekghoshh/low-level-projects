/*
 * test_integration.c — Integration tests for compress.c public API.
 *
 * Drives compress_file()/decompress_file()/verify_decompressed_file()
 * on real files in build/: text, empty, single-symbol, and binary
 * round-trips, plus corrupt-archive and tampered-file rejection.
 * Exits 0 iff every check passes.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

static int checks_run = 0;
static int checks_failed = 0;

/** Scratch dir (under build/, removed on exit). Distinct from the
 *  build/test_integration binary name to avoid a file/dir collision. */
static const char *DIR = "build/test_integration_data";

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
 * @brief Join the scratch dir and a leaf name into @p buf.
 * @param[out] buf Destination path buffer.
 * @param buf_size Capacity of @p buf.
 * @param leaf File name to append.
 * @return true iff the path fit without truncation.
 */
static bool join_path(char *buf, size_t buf_size, const char *leaf) {
    int n = snprintf(buf, buf_size, "%s/%s", DIR, leaf);
    return n >= 0 && (size_t)n < buf_size;
}

/**
 * @brief Write a text file.
 * @param path Destination path.
 * @param content NUL-terminated text to write.
 * @return true iff the file was fully written and closed.
 */
static bool write_text(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    size_t len = strlen(content);
    bool ok = fwrite(content, 1, len, fp) == len;
    ok = ok && fclose(fp) == 0;
    return ok;
}

/**
 * @brief Compare two files byte-for-byte.
 * @param path_a First file.
 * @param path_b Second file.
 * @return true iff both exist, have equal size, and equal contents.
 */
static bool files_equal(const char *path_a, const char *path_b) {
    FILE *fa = fopen(path_a, "rb");
    FILE *fb = fopen(path_b, "rb");
    if (fa == NULL || fb == NULL) {
        if (fa != NULL) {
            fclose(fa);
        }
        if (fb != NULL) {
            fclose(fb);
        }
        return false;
    }
    uint8_t bufa[4096];
    uint8_t bufb[4096];
    bool equal = true;
    for (;;) {
        size_t na = fread(bufa, 1, sizeof(bufa), fa);
        size_t nb = fread(bufb, 1, sizeof(bufb), fb);
        if (na != nb || memcmp(bufa, bufb, na) != 0) {
            equal = false;
            break;
        }
        if (na == 0) {
            break;
        }
    }
    fclose(fa);
    fclose(fb);
    return equal;
}

/**
 * @brief Return true iff @p path no longer exists (fopen fails).
 * @param path File to probe.
 */
static bool file_gone(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return true;
    }
    fclose(fp);
    return false;
}

/**
 * @brief Full round-trip: compress -> decompress -> verify, byte-compare.
 * @param tag Label used in failure messages.
 * @param input_path Source file to round-trip.
 */
static void test_round_trip(const char *tag, const char *input_path) {
    char arc[512];
    char out[512];
    char msg[256];

    snprintf(msg, sizeof(msg), "%s: archive path", tag);
    check(join_path(arc, sizeof(arc), "roundtrip.huf") &&
          join_path(out, sizeof(out), "roundtrip.out"), msg);

    snprintf(msg, sizeof(msg), "%s: compress succeeds", tag);
    check(compress_file(input_path, arc), msg);

    snprintf(msg, sizeof(msg), "%s: decompress succeeds", tag);
    check(decompress_file(arc, out), msg);

    snprintf(msg, sizeof(msg), "%s: restored == original", tag);
    check(files_equal(input_path, out), msg);

    snprintf(msg, sizeof(msg), "%s: verify succeeds", tag);
    check(verify_decompressed_file(arc, out), msg);
}

/**
 * @brief Test round-trips plus rejection of corrupted/tampered data.
 */
static void test_all(void) {
    char txt[512], empty[512], single[512], bin[512];
    char small_arc[512], corrupt[512], bad_out[512];
    char tampered[512], restored[512];

    check(join_path(txt, sizeof(txt), "note.txt") &&
          join_path(empty, sizeof(empty), "empty.bin") &&
          join_path(single, sizeof(single), "single.txt") &&
          join_path(bin, sizeof(bin), "bytes.bin") &&
          join_path(small_arc, sizeof(small_arc), "small.huf") &&
          join_path(corrupt, sizeof(corrupt), "corrupt.huf") &&
          join_path(bad_out, sizeof(bad_out), "bad.out") &&
          join_path(tampered, sizeof(tampered), "tampered.txt") &&
          join_path(restored, sizeof(restored), "restored.txt"),
          "build scratch paths");

    /* Fixtures. */
    check(write_text(txt,
                     "Huffman coding assigns shorter bit codes to frequent "
                     "symbols. Huffman coding assigns shorter bit codes to "
                     "frequent symbols.\n"),
          "write text fixture");
    FILE *fp = fopen(empty, "wb");
    check(fp != NULL, "create empty fixture");
    if (fp != NULL) {
        fclose(fp);
    }
    fp = fopen(single, "wb");
    check(fp != NULL, "create single-symbol fixture");
    if (fp != NULL) {
        bool ok = true;
        for (int i = 0; i < 1000; i++) {
            ok = ok && fputc('A', fp) != EOF;
        }
        check(ok && fclose(fp) == 0, "write 1000x'A' fixture");
    }
    fp = fopen(bin, "wb");
    check(fp != NULL, "create binary fixture");
    if (fp != NULL) {
        bool ok = true;
        for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
            ok = ok && fputc((int)s, fp) != EOF;
        }
        check(ok && fclose(fp) == 0, "write all-256-bytes fixture");
    }

    /* Round-trips: text, empty, single-symbol, all-byte-values binary. */
    test_round_trip("text", txt);
    test_round_trip("empty", empty);
    test_round_trip("single-symbol", single);
    test_round_trip("binary", bin);

    /* Guards: same input/output path must be rejected. */
    check(!compress_file(txt, txt), "compress same-path rejected");
    check(!decompress_file(txt, txt), "decompress same-path rejected");

    /* Corrupted archive: flip a mid-payload byte; decompress must fail
     * and must not leave the partial output behind. */
    check(compress_file(txt, small_arc), "compress for corruption test");
    fp = fopen(small_arc, "rb");
    uint8_t *data = NULL;
    size_t size = 0;
    if (fp != NULL) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            long end = ftell(fp);
            if (end > 0) {
                size = (size_t)end;
                data = malloc(size);
                if (data != NULL && fseek(fp, 0, SEEK_SET) == 0 &&
                    fread(data, 1, size, fp) == size) {
                    /* flip one payload byte */
                    data[size / 2] ^= 0xFFU;
                } else {
                    free(data);
                    data = NULL;
                }
            }
        }
        fclose(fp);
    }
    check(data != NULL, "read archive for corruption");
    if (data != NULL) {
        fp = fopen(corrupt, "wb");
        check(fp != NULL && fwrite(data, 1, size, fp) == size &&
              fclose(fp) == 0,
              "write corrupted archive");
        free(data);
        check(!decompress_file(corrupt, bad_out),
              "corrupt archive rejected");
        check(file_gone(bad_out), "no output left for corrupt archive");
    }

    /* Tampered restored file: verify must fail. */
    check(decompress_file(small_arc, restored), "decompress for tamper test");
    fp = fopen(restored, "ab");
    check(fp != NULL && fputs("tampered\n", fp) >= 0 && fclose(fp) == 0,
          "append tamper bytes");
    (void)tampered;
    check(!verify_decompressed_file(small_arc, restored),
          "tampered file caught by verify");
}

/**
 * @brief Entry point: create scratch dir, run tests, clean up.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    /* The shell wrapper creates DIR; tolerate it already existing. */
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "mkdir -p %s", DIR);
    int rc = system(cmd);
    (void)rc;

    test_all();

    /* Best-effort cleanup of scratch files. */
    const char *leaves[] = {"note.txt",   "empty.bin",  "single.txt",
                            "bytes.bin",  "roundtrip.huf", "roundtrip.out",
                            "small.huf",  "corrupt.huf", "bad.out",
                            "tampered.txt", "restored.txt"};
    for (size_t i = 0; i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        char path[512];
        if (join_path(path, sizeof(path), leaves[i])) {
            remove(path);
        }
    }
    snprintf(cmd, sizeof(cmd), "rmdir %s 2>/dev/null", DIR);
    rc = system(cmd);
    (void)rc;

    printf("test_integration: %d checks, %d failed\n",
           checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
