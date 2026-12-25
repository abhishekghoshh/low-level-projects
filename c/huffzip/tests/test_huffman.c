/*
 * test_huffman.c — Unit tests for huffman.c (tree build + code generation).
 *
 * Covers: empty table, single symbol, the deterministic 4-symbol tree
 * (a=5,b=2,c=1,d=1 => a=1, b=00, c=010, d=011), prefix-freeness over all
 * 256 symbols, and NULL-tree safety. Exits 0 iff every check passes.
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
 * @brief Compare a generated code against an expected "0"/"1" string.
 * @param code Code under test.
 * @param expect Expected bit string, e.g. "010".
 * @return true iff length and every bit match @p expect.
 */
static bool code_eq(const HuffmanCode *code, const char *expect) {
    size_t n = strlen(expect);
    if (code->length != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (code->bits[i] != (uint8_t)(expect[i] - '0')) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Test empty-frequency and single-symbol edge cases.
 */
static void test_edge_cases(void) {
    uint64_t freq[MAX_SYMBOLS];
    bool alloc_failed = true;

    /* All-zero table (empty file): NULL root, no alloc failure, safe free. */
    memset(freq, 0, sizeof(freq));
    HuffmanNode *root = build_huffman_tree(freq, &alloc_failed);
    check(root == NULL, "empty freq -> NULL root");
    check(!alloc_failed, "empty freq -> alloc_failed false");
    free_huffman_tree(root); /* must be a safe no-op on NULL */
    free_huffman_tree(NULL);

    /* generate_codes on a NULL root zeroes the whole table. */
    HuffmanCode codes[MAX_SYMBOLS];
    memset(codes, 0xFF, sizeof(codes));
    generate_codes(NULL, codes);
    bool all_zero = true;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (codes[s].length != 0) {
            all_zero = false;
        }
    }
    check(all_zero, "NULL root -> all codes length 0");

    /* Single symbol 'A' x1000: lone leaf root, 1-bit code "0". */
    memset(freq, 0, sizeof(freq));
    freq['A'] = 1000;
    root = build_huffman_tree(freq, &alloc_failed);
    check(root != NULL && root->is_leaf && root->symbol == 'A',
          "single symbol -> leaf root");
    generate_codes(root, codes);
    check(code_eq(&codes['A'], "0"), "single symbol code is \"0\"");
    check(codes['B'].length == 0, "absent symbol code length 0");
    free_huffman_tree(root);
}

/**
 * @brief Test the deterministic tree for a=5, b=2, c=1, d=1.
 *
 * Heap order (freq,id): c(1,99) and d(1,100) merge first, then b(2,98)
 * merges with them, then a(5,97) joins last. Expected codes:
 * a="1", b="00", c="010", d="011".
 */
static void test_deterministic_tree(void) {
    uint64_t freq[MAX_SYMBOLS];
    memset(freq, 0, sizeof(freq));
    freq['a'] = 5;
    freq['b'] = 2;
    freq['c'] = 1;
    freq['d'] = 1;

    bool alloc_failed = false;
    HuffmanNode *root = build_huffman_tree(freq, &alloc_failed);
    check(root != NULL && !root->is_leaf, "4-symbol root is internal");
    check(root != NULL && root->freq == 9, "root freq == total 9");

    HuffmanCode codes[MAX_SYMBOLS];
    generate_codes(root, codes);
    check(code_eq(&codes['a'], "1"), "code a == 1");
    check(code_eq(&codes['b'], "00"), "code b == 00");
    check(code_eq(&codes['c'], "010"), "code c == 010");
    check(code_eq(&codes['d'], "011"), "code d == 011");

    /* Determinism: rebuilding from the same table gives identical codes. */
    HuffmanNode *root2 = build_huffman_tree(freq, &alloc_failed);
    HuffmanCode codes2[MAX_SYMBOLS];
    generate_codes(root2, codes2);
    bool same = true;
    const char syms[] = {'a', 'b', 'c', 'd'};
    for (size_t i = 0; i < sizeof(syms); i++) {
        const HuffmanCode *x = &codes[(unsigned char)syms[i]];
        const HuffmanCode *y = &codes2[(unsigned char)syms[i]];
        if (x->length != y->length ||
            memcmp(x->bits, y->bits, x->length) != 0) {
            same = false;
        }
    }
    check(same, "rebuild is deterministic");

    free_huffman_tree(root);
    free_huffman_tree(root2);
}

/**
 * @brief Return true iff code @p a is a prefix of code @p b.
 * @param a Candidate prefix code.
 * @param b Longer (or equal) code.
 * @return true iff every bit of @p a matches the head of @p b.
 */
static bool is_prefix(const HuffmanCode *a, const HuffmanCode *b) {
    if (a->length > b->length) {
        return false;
    }
    return memcmp(a->bits, b->bits, a->length) == 0;
}

/**
 * @brief Test that codes for all 256 symbols are non-empty and
 *        prefix-free (no code is a prefix of another).
 */
static void test_all_symbols_prefix_free(void) {
    uint64_t freq[MAX_SYMBOLS];
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        freq[s] = (uint64_t)(s + 1); /* skewed: every symbol present */
    }

    bool alloc_failed = false;
    HuffmanNode *root = build_huffman_tree(freq, &alloc_failed);
    check(root != NULL && !alloc_failed, "256-symbol tree builds");

    HuffmanCode codes[MAX_SYMBOLS];
    generate_codes(root, codes);

    bool all_present = true;
    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (codes[s].length == 0) {
            all_present = false;
        }
    }
    check(all_present, "all 256 codes non-empty");

    bool prefix_free = true;
    for (unsigned i = 0; i < MAX_SYMBOLS && prefix_free; i++) {
        for (unsigned j = 0; j < MAX_SYMBOLS; j++) {
            if (i != j && is_prefix(&codes[i], &codes[j])) {
                prefix_free = false;
                break;
            }
        }
    }
    check(prefix_free, "codes are prefix-free");

    free_huffman_tree(root);
}

/**
 * @brief Entry point: run all Huffman checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    test_edge_cases();
    test_deterministic_tree();
    test_all_symbols_prefix_free();
    printf("test_huffman: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
