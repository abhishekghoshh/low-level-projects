/*
 * test_engine.c — Unit tests for the pluggable engine layer.
 *
 * Covers: registry (find/default/count/list, duplicates rejected),
 * packed FastCode equivalence with HuffmanCode, flat-tree + LUT
 * contents, 64-bit writer/reader round-trip (incl. >64-bit fallback
 * mixing), big-endian helpers, and clean-EOF accounting.
 * Exits 0 iff every check passes. Built via `make test-unit`.
 */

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
 * @brief Compare FastCode against HuffmanCode for every present symbol.
 * @param root Tree root.
 * @return true iff packed bits/lengths match bit-by-bit codes exactly.
 */
static bool fast_matches_slow(const HuffmanNode *root) {
    FastCode fast[MAX_SYMBOLS];
    HuffmanCode slow[MAX_SYMBOLS];
    uint16_t max_len = build_fast_codes(root, fast);
    generate_codes(root, slow);
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (slow[s].length == 0) {
            if (fast[s].length != 0) return false;
            continue;
        }
        if (slow[s].length > 64U) {
            if (fast[s].length != 0) return false; /* slow-only marker */
            continue;
        }
        if (fast[s].length != slow[s].length) return false;
        uint64_t want = 0;
        for (uint16_t b = 0; b < slow[s].length; b++) {
            want = (want << 1) | slow[s].bits[b];
        }
        if (fast[s].bits != want) return false;
    }
    (void)max_len;
    return true;
}

/**
 * @brief Exercise registry lookups, defaults, and duplicate rejection.
 */
static void test_registry(void) {
    huff_register_builtin_engines();
    huff_register_builtin_engines(); /* idempotent */
    check(huff_engine_count() >= 1, "registry non-empty after lazy builtin registration");

#if ENABLE_ENGINE_V1
    check(huff_find_engine("v1") != NULL, "find v1");
#endif
#if ENABLE_ENGINE_V2
    check(huff_find_engine("v2") != NULL, "find v2");
#endif
    check(huff_find_engine("nope") == NULL, "unknown engine -> NULL");
    check(huff_find_engine(NULL) == NULL, "NULL name -> NULL");
    check(huff_default_engine() != NULL, "default engine exists");
#if ENABLE_ENGINE_V3
    check(huff_default_engine() != NULL &&
          strcmp(huff_default_engine()->name, "v3") == 0, "default prefers v3");
#elif ENABLE_ENGINE_V2
    check(huff_default_engine() != NULL &&
          strcmp(huff_default_engine()->name, "v2") == 0, "default prefers v2");
#endif
    check(huff_engine_at(0) != NULL, "engine_at(0)");
    check(huff_engine_at(9999) == NULL, "engine_at out of range -> NULL");

    /* Duplicate registration rejected without growing the registry. */
    const HuffEngine *first = huff_engine_at(0);
    size_t before = huff_engine_count();
    check(!huff_register_engine(first), "duplicate engine rejected");
    check(huff_engine_count() == before, "count unchanged after duplicate");
    check(!huff_register_engine(NULL), "NULL engine rejected");
}

/**
 * @brief Packed codes, flat tree, and LUT against known trees.
 */
static void test_fast_tables(void) {
    bool failed = false;

    /* "aabbc": freqs a=2,b=2,c=1 */
    uint64_t freq[MAX_SYMBOLS];
    memset(freq, 0, sizeof(freq));
    freq['a'] = 2; freq['b'] = 2; freq['c'] = 1;
    HuffmanNode *root = build_huffman_tree(freq, &failed);
    check(root != NULL && !failed, "build tree for fast tables");
    if (root != NULL) {
        check(fast_matches_slow(root), "fast codes == slow codes (aabbc)");

        FlatNode flat[MAX_TREE_NODES];
        build_flat_tree(root, flat);
        check(flat[0].is_leaf == 0, "flat root is internal");
        /* Exactly 2*n-1 nodes touched for n=3 symbols: walk leaves. */
        int leaves = 0;
        for (size_t i = 0; i < MAX_TREE_NODES; i++) {
            if (flat[i].is_leaf) leaves++;
        }
        check(leaves == 3, "flat tree has 3 leaves");

        LutEntry lut[V2_LUT_SIZE];
        fill_lut(root, lut);
        /* Every slot decodes to some symbol with len in 1..12 or falls
         * back (len 0 only if a code exceeds 12 bits — impossible here). */
        bool lut_ok = true;
        for (size_t i = 0; i < V2_LUT_SIZE; i++) {
            if (lut[i].len == 0 || lut[i].len > V2_LUT_BITS) lut_ok = false;
            if (lut[i].symbol != 'a' && lut[i].symbol != 'b' && lut[i].symbol != 'c') lut_ok = false;
        }
        check(lut_ok, "LUT fully populated for shallow tree");
        free_huffman_tree(root);
    }

    /* NULL safety */
    FastCode fast[MAX_SYMBOLS];
    check(build_fast_codes(NULL, fast) == 0, "fast codes NULL tree -> 0");
    LutEntry lut[V2_LUT_SIZE];
    fill_lut(NULL, lut);
    check(lut[0].len == 0 && lut[V2_LUT_SIZE - 1].len == 0, "LUT NULL tree zeroed");
}

/**
 * @brief 64-bit writer/reader round-trip incl. clean-EOF accounting.
 */
static void test_bitstream64(void) {
    /* BE helpers */
    uint8_t be[8];
    put_u64_be(be, 0x0123456789ABCDEFULL);
    check(be[0] == 0x01 && be[7] == 0xEF, "put_u64_be byte order");
    check(get_u64_be(be) == 0x0123456789ABCDEFULL, "get_u64_be round-trip");

    FILE *mem = tmpfile();
    check(mem != NULL, "tmpfile for bitstream64");
    if (mem == NULL) return;

    BitWriter64 bw;
    bitwriter64_init(&bw, mem);
    bool ok = true;
    /* 64-bit max first (word-aligned), then small codes: exercises
     * both full-word flush and split paths. (A 64-bit code arriving
     * at avail=63 is not a decoder-reachable state: refill only
     * tops up from avail<=56, real decoders consume greedily.) */
    ok = ok && bitwriter64_write_bits(&bw, UINT64_MAX, 64U);
    ok = ok && bitwriter64_write_bits(&bw, 1ULL, 1U);
    ok = ok && bitwriter64_write_bits(&bw, 0x55ULL, 7U);
    ok = ok && bitwriter64_write_bits(&bw, 0ULL, 3U);
    check(ok, "bw64 writes succeed");

    uint8_t pad = 99;
    check(bitwriter64_flush(&bw, &pad), "bw64 flush succeeds");
    /* Total bits = 1+64+7+3 = 75 -> 10 bytes, pad = 80-75 = 5 */
    check(pad == 5U, "bw64 pad == 5");
    check(fseek(mem, 0, SEEK_END) == 0 && ftell(mem) == 10, "bw64 wrote 10 bytes");
    rewind(mem);

    BitReader64 br;
    bitreader64_init(&br, mem);
    const uint64_t want_bits[4] = {UINT64_MAX, 1ULL, 0x55ULL, 0ULL};
    const uint32_t want_len[4] = {64U, 1U, 7U, 3U};
    bool got_ok = true;
    for (int k = 0; k < 4; k++) {
        while (br.bits_avail < want_len[k] && !br.eof) {
            bitreader64_refill(&br);
        }
        if (br.bits_avail < want_len[k]) { got_ok = false; break; }
        uint64_t peeked = bitreader64_peek(&br);
        uint64_t want = want_bits[k];
        uint64_t got = (want_len[k] >= 64U) ? peeked : (peeked >> (64U - want_len[k]));
        if (got != want) got_ok = false;
        bitreader64_consume(&br, want_len[k]);
    }
    check(got_ok, "br64 reads back identical codes");
    check(bitreader64_verify_clean_eof(&br, pad), "br64 clean EOF (pad 5)");
    fclose(mem);
}

/**
 * @brief Canonical assignment + Kraft limiting + HUF2 header round-trip.
 */
static void test_canonical(void) {
#if ENABLE_ENGINE_V3
    /* Lengths: a=1,b=2,c=3,d=3 (Kraft-complete). Canonical order
     * (len,symbol): codes a=0, b=10b, c=110b, d=111b. */
    uint8_t lengths[MAX_SYMBOLS];
    memset(lengths, 0, sizeof(lengths));
    lengths['a'] = 1; lengths['b'] = 2; lengths['c'] = 3; lengths['d'] = 3;

    CanonicalTable canon;
    FastCode fast[MAX_SYMBOLS];
    build_canonical_table(lengths, &canon, fast);
    check(fast['a'].bits == 0 && fast['a'].length == 1, "canon a=0/1");
    check(fast['b'].bits == 2 && fast['b'].length == 2, "canon b=10b/2");
    check(fast['c'].bits == 6 && fast['c'].length == 3, "canon c=110b/3");
    check(fast['d'].bits == 7 && fast['d'].length == 3, "canon d=111b/3");
    check(canon.max_len == 3 && canon.bl_count[1] == 1 && canon.bl_count[3] == 2,
          "canon counts");

    LutEntry lut[V2_LUT_SIZE];
    fill_canonical_lut(&canon, lut);
    check(lut[0].symbol == 'a' && lut[0].len == 1, "LUT a at 0-prefix");
    check(lut[0x800].symbol == 'b' && lut[0x800].len == 2, "LUT b at 10-prefix");
    check(lut[0xC00].symbol == 'c' && lut[0xC00].len == 3, "LUT c at 110-prefix");
    check(lut[0xE00].symbol == 'd' && lut[0xE00].len == 3, "LUT d at 111-prefix");

    /* Kraft limiting: over-deep Fibonacci-ish lengths clamp to 56
     * and restore exact equality sum(2^(56-L)) == 2^56. */
    uint16_t deep[MAX_SYMBOLS];
    uint64_t freq[MAX_SYMBOLS];
    memset(deep, 0, sizeof(deep));
    memset(freq, 0, sizeof(freq));
    for (unsigned s = 0; s < 40; s++) {
        deep[65 + s] = (uint16_t)(70U - s); /* many > 56 */
        freq[65 + s] = (uint64_t)(1ULL << (39U - (s < 39U ? s : 39U)));
    }
    limit_code_lengths(deep, freq, HUF2_MAX_CODE_BITS);
    uint64_t kraft = 0;
    bool bounded = true;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (deep[s] > 0U) {
            if (deep[s] > HUF2_MAX_CODE_BITS) bounded = false;
            kraft += 1ULL << (HUF2_MAX_CODE_BITS - deep[s]);
        }
    }
    check(bounded, "limited lengths all <= 56");
    check(kraft == (1ULL << HUF2_MAX_CODE_BITS), "Kraft equality restored after limiting");

    /* HUF2 header round-trip (304 bytes) + strict rejections */
    HuffHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.format_version = HUFF_FMT_HUF2;
    hdr.version = HUFF_FMT_HUF2;
    hdr.symbol_count = 2;
    hdr.original_size = 5;
    hdr.padding_bits = 2;
    for (size_t i = 0; i < SHA256_LEN; i++) hdr.sha256[i] = (uint8_t)(i * 3U);
    hdr.code_lengths['a'] = 2;
    hdr.code_lengths['b'] = 2;
    hdr.code_lengths['c'] = 2;
    hdr.code_lengths['d'] = 2; /* 4 active but count says 2 -> mismatch below */
    hdr.symbol_count = 4;

    FILE *mem = tmpfile();
    check(mem != NULL, "tmpfile for HUF2 header");
    if (mem != NULL) {
        check(write_header(mem, &hdr), "HUF2 write_header");
        check(huff_header_byte_size(&hdr) == 304, "HUF2 header is 304 bytes");
        rewind(mem);
        HuffHeader back;
        check(read_header(mem, &back), "HUF2 read_header");
        check(back.format_version == HUFF_FMT_HUF2 && back.version == HUFF_FMT_HUF2,
              "HUF2 version round-trips");
        check(back.code_lengths['a'] == 2 && back.code_lengths['d'] == 2,
              "HUF2 lengths round-trip");
        fclose(mem);
    }

    /* Incomplete Kraft (a=1,b=2 only) must be rejected on read. */
    memset(&hdr, 0, sizeof(hdr));
    hdr.format_version = HUFF_FMT_HUF2;
    hdr.version = HUFF_FMT_HUF2;
    hdr.symbol_count = 2;
    hdr.original_size = 3;
    hdr.code_lengths['a'] = 1;
    hdr.code_lengths['b'] = 2;
    mem = tmpfile();
    check(mem != NULL, "tmpfile for Kraft rejection");
    if (mem != NULL) {
        check(write_header(mem, &hdr), "write incomplete-Kraft header (raw)");
        rewind(mem);
        HuffHeader back;
        check(!read_header(mem, &back), "incomplete Kraft rejected");
        fclose(mem);
    }
#endif
}

/**
 * @brief Entry point: run all engine checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    test_registry();
    test_fast_tables();
    test_bitstream64();
    test_canonical();
    printf("test_engine: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
