/*
 * test_slab_guard.c — Slab-membership (stray pointer) guard tests.
 *
 * Pointers that are NOT inside any registered slab — stack, static,
 * heap-from-libc, wild low addresses, interior offsets — must be
 * rejected by mem_free / mem_realloc / mem_check_canary BEFORE any
 * BlockHeader dereference, counted in stray_ptr_rejects, and never
 * fault. This is what makes freeing a wild pointer a clean reject
 * instead of a segfault. Exits 0 iff every check passes.
 */

#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "allocator.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void check(int cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/**
 * @brief Test stray pointers of every flavor are rejected pre-dereference.
 */
static void test_stray_and_wild_pointers(void) {
    mem_heap_destroy_current_thread();

    int stack_var = 123;
    static int static_var = 456;
    void *libc_block = malloc(32); /* Real malloc block: wrong allocator. */
    check(libc_block != NULL, "libc malloc setup succeeds");

    mem_free(&stack_var);    /* Stack pointer. */
    mem_free(&static_var);   /* Static storage. */
    mem_free(libc_block);    /* Foreign allocator's block. */
    mem_free((void *)(uintptr_t)0x10);   /* Wild low address (underflow). */
    mem_free((void *)(uintptr_t)0x1);    /* Below MIN_PAYLOAD_OFFSET. */

    /* Interior offset into a real block is not a payload start: the
     * would-be header lands mid-payload, magic will not validate —
     * either stray-rejected or corruption-rejected, never a crash. */
    char *real = (char *)mem_malloc(64);
    check(real != NULL, "real block for interior-offset test");
    mem_free(real + 8);

    check(mem_check_canary(&stack_var) == 0, "stack canary check rejected");
    check(mem_check_canary(NULL) == 0, "NULL canary check returns 0");
    check(mem_realloc(&stack_var, 64) == NULL, "stack realloc rejected");
    check(mem_realloc((void *)(uintptr_t)0x10, 64) == NULL,
          "wild realloc rejected");

    /* Earlier stray rejects (5 frees) plus real+8 classification and
     * the canary/realloc rejects above must all be accounted. */
    AllocStats st = mem_heap_stats_current_thread();
    check(st.stray_ptr_rejects >= 8,
          "stray rejects counted (stats.stray_ptr_rejects)");
    check(stack_var == 123 && static_var == 456,
          "stray frees did not modify their targets");

    /* Clean up for real: free the actual block and the libc block. */
    mem_free(real);
    free(libc_block);
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test payload alignment invariants on the guarded paths.
 *
 * Every live payload must be max_align_t-aligned (the slab-membership
 * lookup assumes header+canary precede it). Spot-check a size sweep.
 */
static void test_payload_alignment_sweep(void) {
    mem_heap_destroy_current_thread();
    int ok = 1;
    for (size_t sz = 1; sz <= 256; sz++) {
        void *p = mem_malloc(sz);
        if (!p || ((uintptr_t)p % alignof(max_align_t)) != 0) {
            ok = 0;
        }
        mem_free(p);
    }
    check(ok, "payloads of sizes 1..256 all max_align_t-aligned");
    mem_heap_destroy_current_thread();
}

/**
 * @brief Test entry point: stray pointers + alignment sweep. Report counts.
 * @return 0 iff every check passed.
 */
int main(void) {
    test_stray_and_wild_pointers();
    test_payload_alignment_sweep();
    printf("test_slab_guard: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
