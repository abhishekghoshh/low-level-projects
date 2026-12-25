/*
 * compress.c — Core Driver: Compress, Decompress & Verify (format-aware)
 *
 * Owns the shared container pipeline for HUF1 + HUF2: header
 * preparation/write/validation (header.c), deterministic tree build
 * (HUF1 decode/compress only), padding pre-computation, partial-output
 * cleanup, and SHA-256 verification. Hot paths are delegated to the
 * selected HuffEngine. Decompression auto-detects the container format
 * from the header magic and picks the newest compatible engine;
 * an explicit -e engine mismatching the format fails cleanly (503-style
 * guidance) unless interactive auto-switch is requested.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>

#include "huffzip.h"

/**
 * @brief Compress with an explicit engine (shared container driver).
 *
 * Pass 1 (engine analyze) counts frequencies and hashes the input;
 * the tree is built to measure lengths (HUF2) or codes (HUF1); the
 * header (with pre-computed padding) is written before Pass 2
 * (engine encode_stream). On any failure the partial output is removed.
 *
 * @param engine Engine whose callbacks run (non-NULL).
 * @param input_path Source file (must be seekable; rewound for Pass 2).
 * @param output_path Destination archive; must differ from @p input_path.
 * @return true on success; false on any I/O, allocation, or format error.
 */
bool compress_file_with_engine(const HuffEngine *engine,
                               const char *input_path,
                               const char *output_path) {
    if (engine == NULL || engine->analyze == NULL || engine->encode_stream == NULL) {
        fprintf(stderr, "Error: No compression engine selected.\n");
        return false;
    }
    if (strcmp(input_path, output_path) == 0) {
        fprintf(stderr, "Error: Input and output paths must be different.\n");
        return false;
    }

    FILE *in_fp = fopen(input_path, "rb");
    if (in_fp == NULL) {
        fprintf(stderr, "Error: Cannot open input file '%s': %s\n",
                input_path, strerror(errno));
        return false;
    }

    HuffHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.format_version = engine->format_version;
    hdr.version = engine->format_version;

    /* Pass 1 delegated to active engine */
    if (!engine->analyze(in_fp, hdr.freq, &hdr.original_size, hdr.sha256)) {
        fclose(in_fp);
        return false;
    }

    uint16_t unique_symbols = 0;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (hdr.freq[s] > 0) {
            unique_symbols++;
        }
    }
    hdr.symbol_count = unique_symbols;

    bool alloc_failed = false;
    HuffmanNode *root = build_huffman_tree(hdr.freq, &alloc_failed);
    if (alloc_failed) {
        fprintf(stderr, "Error: Out of memory while building Huffman tree.\n");
        fclose(in_fp);
        return false;
    }

    uint64_t payload_bytes = 0;
    if (!huff_prepare_header(&hdr, root, &payload_bytes)) {
        free_huffman_tree(root);
        fclose(in_fp);
        return false;
    }

    if (fseek(in_fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "Error: Cannot rewind input file '%s' (must be a seekable file): %s\n",
                input_path, strerror(errno));
        free_huffman_tree(root);
        fclose(in_fp);
        return false;
    }

    FILE *out_fp = fopen(output_path, "wb");
    if (out_fp == NULL) {
        fprintf(stderr, "Error: Cannot open output file '%s': %s\n",
                output_path, strerror(errno));
        free_huffman_tree(root);
        fclose(in_fp);
        return false;
    }

    bool ok = false;
    if (!write_header(out_fp, &hdr)) {
        goto cleanup;
    }

    /* Pass 2 delegated to active engine */
    if (hdr.original_size > 0) {
        if (!engine->encode_stream(in_fp, out_fp, root, &hdr, input_path, output_path)) {
            goto cleanup;
        }
    }

    if (fclose(out_fp) != 0) {
        out_fp = NULL;
        fprintf(stderr, "Error: Failed to finalize output file '%s': %s\n",
                output_path, strerror(errno));
        goto cleanup;
    }
    out_fp = NULL;
    ok = true;

    uint64_t header_bytes = huff_header_byte_size(&hdr);
    uint64_t compressed_total = header_bytes + payload_bytes;

    printf("Compression complete!\n");
    printf("  Engine / Format : %s [%s] (%s)\n",
           engine->name, huff_format_name(hdr.format_version), engine->description);
    printf("  Input file      : %s (%" PRIu64 " bytes)\n", input_path, hdr.original_size);
    printf("  Output file     : %s (%" PRIu64 " bytes [header: %" PRIu64 ", payload: %" PRIu64 "])\n",
           output_path, compressed_total, header_bytes, payload_bytes);
    if (hdr.original_size > 0) {
        double ratio = 100.0 * ((double)compressed_total / (double)hdr.original_size);
        printf("  Size ratio      : %.2f%% of original\n", ratio);
    } else {
        printf("  Note            : Empty input file compressed (metadata-only archive).\n");
    }
    printf("  Original SHA-256: ");
    print_sha256_hex(hdr.sha256);
    printf("\n");

cleanup:
    if (out_fp != NULL) {
        fclose(out_fp);
    }
    if (!ok) {
        remove(output_path);
    }
    fclose(in_fp);
    free_huffman_tree(root);
    return ok;
}

/**
 * @brief Compress with the default engine (back-compat wrapper).
 * @param input_path Source file (must be seekable).
 * @param output_path Destination archive.
 * @return true on success.
 */
bool compress_file(const char *input_path, const char *output_path) {
    const HuffEngine *engine = huff_default_engine();
    if (engine == NULL) {
        fprintf(stderr, "Error: No compression engines registered (enable at least one).\n");
        return false;
    }
    return compress_file_with_engine(engine, input_path, output_path);
}

/**
 * @brief Decompress with explicit/auto engine resolution by format.
 *
 * Detects HUF1/HUF2 from the header magic. Strict mode requires the
 * requested engine to speak the archive's format (clean failure with
 * guidance); auto mode picks the newest registered engine for the
 * format (requested used when it already matches). HUF1 rebuilds its
 * tree; HUF2 decodes treelessly from code_lengths (root == NULL).
 * Clean-EOF is verified inside the engine, then the restored file is
 * independently hashed and compared. Partial output removed on failure.
 *
 * @param requested Preferred engine (may be NULL for auto).
 * @param strict_match true = reject format mismatch.
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file; removed again on any failure.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file_ex(const HuffEngine *requested, bool strict_match,
                        const char *compressed_path,
                        const char *output_path) {
    if (strcmp(compressed_path, output_path) == 0) {
        fprintf(stderr, "Error: Compressed and output paths must be different.\n");
        return false;
    }

    FILE *in_fp = fopen(compressed_path, "rb");
    if (in_fp == NULL) {
        fprintf(stderr, "Error: Cannot open compressed file '%s': %s\n",
                compressed_path, strerror(errno));
        return false;
    }

    HuffHeader hdr;
    if (!read_header(in_fp, &hdr)) {
        fclose(in_fp);
        return false;
    }

    /* Resolve decoder engine against detected container format (HUF1 vs HUF2) */
    const HuffEngine *engine = NULL;
    if (requested != NULL && requested->format_version == hdr.format_version) {
        engine = requested;
    } else if (strict_match && requested != NULL) {
        fprintf(stderr,
                "Error: Archive '%s' uses format %s, but engine '%s' supports %s.\n"
                "       Omit -e for auto-detection or pick a %s-compatible engine.\n",
                compressed_path,
                huff_format_name(hdr.format_version),
                requested->name,
                huff_format_name(requested->format_version),
                huff_format_name(hdr.format_version));
        huff_print_engines(stderr, requested);
        fclose(in_fp);
        return false;
    } else {
        engine = huff_best_engine_for_format(hdr.format_version);
        if (engine == NULL) {
            fprintf(stderr,
                    "Error: No registered engine supports archive format %s.\n",
                    huff_format_name(hdr.format_version));
            fclose(in_fp);
            return false;
        }
        if (requested != NULL && engine != requested) {
            printf("  Note            : Archive is %s; auto-selected compatible engine '%s'.\n",
                   huff_format_name(hdr.format_version), engine->name);
        }
    }

    /* Only HUF1 requires rebuilding the heap Huffman tree before decoding */
    HuffmanNode *root = NULL;
    if (hdr.format_version == HUFF_FMT_HUF1) {
        bool alloc_failed = false;
        root = build_huffman_tree(hdr.freq, &alloc_failed);
        if (alloc_failed) {
            fprintf(stderr, "Error: Out of memory while rebuilding Huffman tree.\n");
            fclose(in_fp);
            return false;
        }
    }

    FILE *out_fp = fopen(output_path, "wb");
    if (out_fp == NULL) {
        fprintf(stderr, "Error: Cannot create output file '%s': %s\n",
                output_path, strerror(errno));
        free_huffman_tree(root);
        fclose(in_fp);
        return false;
    }

    bool decode_ok = engine->decode_stream(in_fp, out_fp, root, &hdr,
                                           compressed_path, output_path);

    if (fclose(out_fp) != 0) {
        fprintf(stderr, "Error: Failed to finalize restored file '%s': %s\n",
                output_path, strerror(errno));
        decode_ok = false;
    }
    fclose(in_fp);
    free_huffman_tree(root);

    if (!decode_ok) {
        remove(output_path);
        return false;
    }

    uint8_t restored_hash[SHA256_LEN];
    if (!compute_file_sha256(output_path, restored_hash)) {
        return false;
    }

    bool hash_match = (CRYPTO_memcmp(hdr.sha256, restored_hash, SHA256_LEN) == 0);

    printf("Decompression complete!\n");
    printf("  Engine / Format : %s [%s] (%s)\n",
           engine->name, huff_format_name(hdr.format_version), engine->description);
    printf("  Restored file   : %s (%" PRIu64 " bytes)\n", output_path, hdr.original_size);
    printf("  Expected SHA-256: ");
    print_sha256_hex(hdr.sha256);
    printf("\n");
    printf("  Restored SHA-256: ");
    print_sha256_hex(restored_hash);
    printf("\n");

    if (hash_match) {
        printf("  Integrity Check : PASSED (SHA-256 hashes match byte-for-byte)\n");
        return true;
    }
    fprintf(stderr, "  Integrity Check : FAILED (SHA-256 mismatch — file may be corrupted!)\n");
    return false;
}

/**
 * @brief Decompress with an explicit engine (strict format match).
 * @param engine Engine whose decode callback runs (non-NULL).
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file_with_engine(const HuffEngine *engine,
                                 const char *compressed_path,
                                 const char *output_path) {
    return decompress_file_ex(engine, true, compressed_path, output_path);
}

/**
 * @brief Decompress with auto engine selection (back-compat wrapper).
 * @param compressed_path Source .huf archive.
 * @param output_path Restored file.
 * @return true only if decoding succeeded and the hashes match.
 */
bool decompress_file(const char *compressed_path, const char *output_path) {
    return decompress_file_ex(NULL, false, compressed_path, output_path);
}

/**
 * @brief Independently verify a restored file against an archive's
 *        stored SHA-256 digest without decompressing (HUF1 or HUF2).
 * @param compressed_path Archive whose header carries the expected digest.
 * @param restored_path Previously decompressed file to hash and compare.
 * @return true iff the digests match.
 */
bool verify_decompressed_file(const char *compressed_path,
                              const char *restored_path) {
    FILE *in_fp = fopen(compressed_path, "rb");
    if (in_fp == NULL) {
        fprintf(stderr, "Error: Cannot open compressed archive '%s': %s\n",
                compressed_path, strerror(errno));
        return false;
    }

    HuffHeader hdr;
    bool hdr_ok = read_header(in_fp, &hdr);
    fclose(in_fp);
    if (!hdr_ok) {
        return false;
    }

    uint8_t actual_hash[SHA256_LEN];
    if (!compute_file_sha256(restored_path, actual_hash)) {
        return false;
    }

    bool match = (CRYPTO_memcmp(hdr.sha256, actual_hash, SHA256_LEN) == 0);

    printf("Integrity Verification:\n");
    printf("  Archive file    : %s [%s]\n",
           compressed_path, huff_format_name(hdr.format_version));
    printf("  Restored file   : %s\n", restored_path);
    printf("  Expected SHA-256: ");
    print_sha256_hex(hdr.sha256);
    printf("\n");
    printf("  Actual SHA-256  : ");
    print_sha256_hex(actual_hash);
    printf("\n");

    if (match) {
        printf("  Result          : VERIFICATION SUCCEEDED\n");
        return true;
    }
    fprintf(stderr, "  Result          : VERIFICATION FAILED (SHA-256 mismatch)\n");
    return false;
}
