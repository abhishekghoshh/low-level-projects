/*
 * huffman.c — Deterministic Min-Heap & Huffman Tree Construction
 */

#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

/**
 * @brief Strict weak ordering for the min-heap: lower frequency first,
 *        ties broken by the unique node id (total order => deterministic).
 * @param a First node to compare.
 * @param b Second node to compare.
 * @return true iff @p a sorts before @p b.
 */
static bool node_less(const HuffmanNode *a, const HuffmanNode *b) {
    if (a->freq != b->freq) {
        return a->freq < b->freq;
    }
    return a->id < b->id;
}

/**
 * @brief Allocate and initialize one Huffman tree node.
 * @param freq Combined frequency (leaf count, or sum of children).
 * @param id Unique tie-breaker id (symbol for leaves, 256+ for internal).
 * @param symbol Byte value for leaves; ignored for internal nodes.
 * @param is_leaf true for a symbol leaf, false for an internal node.
 * @param left Left child (0-branch), or NULL for a leaf.
 * @param right Right child (1-branch), or NULL for a leaf.
 * @return Newly allocated node, or NULL on allocation failure.
 */
static HuffmanNode *create_node(uint64_t freq,
                                uint32_t id,
                                uint8_t symbol,
                                bool is_leaf,
                                HuffmanNode *left,
                                HuffmanNode *right) {
    HuffmanNode *node = malloc(sizeof(HuffmanNode));
    if (node == NULL) {
        return NULL;
    }
    node->freq = freq;
    node->id = id;
    node->symbol = symbol;
    node->is_leaf = is_leaf;
    node->left = left;
    node->right = right;
    return node;
}

/**
 * @brief Recursively free an entire Huffman tree (post-order).
 * @param root Tree root to free; NULL is accepted and ignored.
 */
void free_huffman_tree(HuffmanNode *root) {
    if (root == NULL) {
        return;
    }
    free_huffman_tree(root->left);
    free_huffman_tree(root->right);
    free(root);
}

/**
 * @brief Push a node onto the min-heap and sift it up to its ordered slot.
 * @param heap Heap under construction (caller guarantees capacity).
 * @param node Node to insert; ownership passes to the heap.
 */
static void heap_push(MinHeap *heap, HuffmanNode *node) {
    size_t idx = heap->size++;
    heap->data[idx] = node;

    while (idx > 0) {
        size_t parent = (idx - 1U) / 2U;
        if (node_less(heap->data[idx], heap->data[parent])) {
            HuffmanNode *tmp = heap->data[parent];
            heap->data[parent] = heap->data[idx];
            heap->data[idx] = tmp;
            idx = parent;
        } else {
            break;
        }
    }
}

/**
 * @brief Remove and return the minimum node, sifting the last element
 *        down to restore the heap invariant.
 * @param heap Heap to pop from.
 * @return The minimum node (ownership to caller), or NULL if empty.
 */
static HuffmanNode *heap_pop(MinHeap *heap) {
    if (heap->size == 0) {
        return NULL;
    }
    HuffmanNode *min_node = heap->data[0];
    heap->size--;

    if (heap->size > 0) {
        heap->data[0] = heap->data[heap->size];
        size_t idx = 0;

        for (;;) {
            size_t left = 2U * idx + 1U;
            size_t right = 2U * idx + 2U;
            size_t smallest = idx;

            if (left < heap->size && node_less(heap->data[left], heap->data[smallest])) {
                smallest = left;
            }
            if (right < heap->size && node_less(heap->data[right], heap->data[smallest])) {
                smallest = right;
            }
            if (smallest == idx) {
                break;
            }

            HuffmanNode *tmp = heap->data[idx];
            heap->data[idx] = heap->data[smallest];
            heap->data[smallest] = tmp;
            idx = smallest;
        }
    }
    return min_node;
}

/**
 * @brief Free every tree currently held in the heap (error-path cleanup)
 *        and reset the heap to empty.
 * @param heap Heap whose trees/forest should be released.
 */
static void heap_free_all(MinHeap *heap) {
    for (size_t i = 0; i < heap->size; i++) {
        free_huffman_tree(heap->data[i]);
    }
    heap->size = 0;
}

/**
 * @brief Build the deterministic Huffman tree for a frequency table.
 *
 * Leaves are inserted in ascending byte order (0..255) and frequency ties
 * are broken by a monotonically increasing node id, so the encoder and
 * decoder always rebuild the identical tree.
 *
 * @param freq Per-byte occurrence counts; entries of 0 are skipped.
 * @param[out] alloc_failed Set to true only if allocation failed.
 * @return Root of the tree, or NULL for an all-zero table (empty file)
 *         or on allocation failure.
 */
HuffmanNode *build_huffman_tree(const uint64_t freq[MAX_SYMBOLS],
                                bool *alloc_failed) {
    *alloc_failed = false;
    MinHeap heap;
    heap.size = 0;

    for (unsigned s = 0; s < MAX_SYMBOLS; s++) {
        if (freq[s] > 0) {
            HuffmanNode *leaf = create_node(freq[s], (uint32_t)s, (uint8_t)s,
                                            true, NULL, NULL);
            if (leaf == NULL) {
                heap_free_all(&heap);
                *alloc_failed = true;
                return NULL;
            }
            heap_push(&heap, leaf);
        }
    }

    if (heap.size == 0) {
        return NULL; /* Empty file */
    }

    uint32_t next_id = MAX_SYMBOLS;
    while (heap.size > 1U) {
        HuffmanNode *left = heap_pop(&heap);
        HuffmanNode *right = heap_pop(&heap);

        HuffmanNode *parent = create_node(left->freq + right->freq, next_id++,
                                          0, false, left, right);
        if (parent == NULL) {
            free_huffman_tree(left);
            free_huffman_tree(right);
            heap_free_all(&heap);
            *alloc_failed = true;
            return NULL;
        }
        heap_push(&heap, parent);
    }

    return heap_pop(&heap);
}

/**
 * @brief Depth-first code generation: record @p path at each leaf
 *        (left branch appends 0, right branch appends 1).
 * @param node Current subtree node.
 * @param[out] codes Table being filled, indexed by symbol.
 * @param path Scratch path buffer shared along the recursion.
 * @param depth Current path length (bits so far).
 */
static void generate_codes_rec(const HuffmanNode *node,
                               HuffmanCode codes[MAX_SYMBOLS],
                               uint8_t path[MAX_SYMBOLS],
                               uint16_t depth) {
    if (node->is_leaf) {
        memcpy(codes[node->symbol].bits, path, depth);
        codes[node->symbol].length = depth;
        return;
    }

    path[depth] = 0;
    generate_codes_rec(node->left, codes, path, (uint16_t)(depth + 1U));

    path[depth] = 1;
    generate_codes_rec(node->right, codes, path, (uint16_t)(depth + 1U));
}

/**
 * @brief Generate the Huffman bit code for every symbol.
 * @param root Tree root; NULL yields an all-zero table.
 * @param[out] codes Receives one HuffmanCode per symbol (zero-length for
 *             absent symbols; length 1 / bit 0 for a lone symbol, which
 *             avoids a zero-length code that would loop forever on decode).
 */
void generate_codes(const HuffmanNode *root, HuffmanCode codes[MAX_SYMBOLS]) {
    memset(codes, 0, sizeof(HuffmanCode) * MAX_SYMBOLS);
    if (root == NULL) {
        return;
    }

    /* Special case: file contains only one distinct byte value */
    if (root->is_leaf) {
        codes[root->symbol].bits[0] = 0;
        codes[root->symbol].length = 1;
        return;
    }

    uint8_t path[MAX_SYMBOLS];
    generate_codes_rec(root, codes, path, 0);
}
