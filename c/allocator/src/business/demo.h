#ifndef ALLOC_DEMO_H
#define ALLOC_DEMO_H

/**
 * @file demo.h
 * @brief Demo workloads over the allocator (the "business" segment).
 *
 * The allocator core (src/core/) is a reusable library; this segment
 * is the domain-policy layer that exercises it the way a real program
 * would: an arena-backed parse-tree build inside a per-request arena,
 * and a thread-pool churn workload over the mem_* heap. src/main.c
 * only dispatches to these entry points.
 */

/**
 * @brief Run the arena demo: build a small tree in one arena, reset it.
 *
 * Allocates a chain of nodes and a string pool from a single arena,
 * prints the contents, then demonstrates arena_reset() reuse by
 * allocating again at offset 0. Self-contained; no arguments.
 */
void demo_arena(void);

/**
 * @brief Run the heap demo: malloc/calloc/realloc/free + stats printout.
 *
 * Exercises the mem_* API end to end on the main thread's heap and
 * prints the resulting AllocStats. Self-contained; no arguments.
 */
void demo_heap(void);

/**
 * @brief Run the threaded demo: per-thread heaps under churn.
 *
 * Spawns worker threads that allocate/free on their own heaps, plus
 * one deliberate cross-thread hand-off freed after the owner exits
 * (the quarantine path). Prints a per-thread stats summary.
 */
void demo_threads(void);

#endif /* ALLOC_DEMO_H */
