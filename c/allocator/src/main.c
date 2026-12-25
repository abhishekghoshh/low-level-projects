/*
 * main.c — Entry point: wiring and dispatch ONLY.
 *
 * No allocator logic, no business logic: parse argv, call the demo
 * entry points from src/business/demo.c, map their void returns to
 * EXIT_SUCCESS. All behavior lives in the library (core + business)
 * so unit tests can link everything except this file (LIB_OBJS).
 *
 * Usage:
 *   allocator            -> run every demo (default)
 *   allocator arena      -> arena demo only
 *   allocator heap       -> heap demo only
 *   allocator threads    -> threaded demo only
 *   allocator --help     -> usage
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "allocator.h"
#include "demo.h"

/**
 * @brief Print usage to @p stream.
 * @param stream Destination (stdout for --help, stderr for bad args).
 */
static void print_usage(FILE *stream) {
    fprintf(stream,
            "Usage: allocator [arena|heap|threads|--help]\n"
            "  (no arg)   run all demos\n"
            "  arena      bump-arena demo\n"
            "  heap       malloc/calloc/realloc demo + stats\n"
            "  threads    per-thread heap churn + cross-thread hand-off\n");
}

/**
 * @brief Entry point: dispatch to one demo (or all of them).
 *
 * @param argc Argument count.
 * @param argv Argument vector; argv[1] optionally selects a demo.
 * @return EXIT_SUCCESS on a recognized (or successful) run,
 *         EXIT_FAILURE on an unknown argument.
 */
int main(int argc, char **argv) {
    if (argc == 1) {
        demo_arena();
        demo_heap();
        demo_threads();
        mem_heap_destroy_current_thread();
        return EXIT_SUCCESS;
    }
    if (argc != 2) {
        print_usage(stderr);
        return EXIT_FAILURE;
    }
    if (strcmp(argv[1], "arena") == 0) {
        demo_arena();
    } else if (strcmp(argv[1], "heap") == 0) {
        demo_heap();
    } else if (strcmp(argv[1], "threads") == 0) {
        demo_threads();
    } else if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(stdout);
    } else {
        fprintf(stderr, "Error: unknown demo '%s'\n", argv[1]);
        print_usage(stderr);
        return EXIT_FAILURE;
    }
    mem_heap_destroy_current_thread();
    return EXIT_SUCCESS;
}
