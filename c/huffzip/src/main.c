/*
 * main.c — Interactive Menu & Command-Line Interface (engine selection)
 *
 * Standard : C23 (portable across POSIX and Windows)
 * Crypto   : OpenSSL EVP API (OpenSSL 1.1.x and 3.x compatible)
 * Build    : make   (see Makefile; handles OpenSSL paths on macOS/Linux)
 *
 * Engine selection (order-independent, before/after the command):
 *   -e v2 | --engine v2 | --engine=v2
 * Engine listing: `engines` subcommand or --list-engines.
 * No engine flag -> default (v2 when registered, else first registered).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "huffzip.h"

/**
 * @brief Read one line from stdin into @p buf, stripping trailing
 *        LF/CRLF; over-long input is consumed and discarded.
 * @param buf Destination buffer.
 * @param size Capacity of @p buf in bytes.
 * @return true if a line was read; false on EOF/error before any input.
 */
static bool read_line_trimmed(char *buf, size_t size) {
    if (fgets(buf, (int)size, stdin) == NULL) {
        return false;
    }

    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[len - 1] = '\0';
        len--;
        if (len > 0 && buf[len - 1] == '\r') {
            buf[len - 1] = '\0';
        }
    } else {
        /* Flush remainder of overly long input line */
        int ch;
        while ((ch = getchar()) != '\n' && ch != EOF) {
            /* discard */
        }
    }
    return true;
}

/**
 * @brief Run the interactive menu loop starting with @p engine active.
 *
 * Option 4 lists registered engines and switches the active one live
 * (unknown/empty names are rejected without changing state). Operation
 * failures are reported by the callees and do not terminate the loop.
 *
 * @param engine Initially active engine (non-NULL).
 * @return EXIT_SUCCESS on normal exit (option 5 or EOF).
 */
static int run_interactive_menu(const HuffEngine *engine) {
    char choice_buf[32];
    char eng_buf[64];
    char path1[MAX_PATH_LEN];
    char path2[MAX_PATH_LEN];

    for (;;) {
        printf("\n=== Huffman Compressor & SHA-256 Verifier (Engine: %s [%s]) ===\n",
               engine->name, huff_format_name(engine->format_version));
        printf("  1. Compress a file (writes %s via %s)\n",
               huff_format_name(engine->format_version), engine->name);
        printf("  2. Decompress a file (auto-detects HUF1/HUF2 + SHA-256 check)\n");
        printf("  3. Verify a decompressed file against a HUF1/HUF2 archive\n");
        printf("  4. Switch engine version (current: %s [%s])\n",
               engine->name, huff_format_name(engine->format_version));
        printf("  5. Exit\n");
        printf("Select option [1-5]: ");
        fflush(stdout);

        if (!read_line_trimmed(choice_buf, sizeof(choice_buf))) {
            printf("\nEOF received. Exiting.\n");
            return EXIT_SUCCESS;
        }

        if (strcmp(choice_buf, "1") == 0) {
            printf("Enter input file path       : ");
            fflush(stdout);
            if (!read_line_trimmed(path1, sizeof(path1)) || path1[0] == '\0') {
                fprintf(stderr, "Error: Empty input path.\n");
                continue;
            }
            printf("Enter compressed output path: ");
            fflush(stdout);
            if (!read_line_trimmed(path2, sizeof(path2)) || path2[0] == '\0') {
                fprintf(stderr, "Error: Empty output path.\n");
                continue;
            }
            compress_file_with_engine(engine, path1, path2);

        } else if (strcmp(choice_buf, "2") == 0) {
            printf("Enter compressed file path  : ");
            fflush(stdout);
            if (!read_line_trimmed(path1, sizeof(path1)) || path1[0] == '\0') {
                fprintf(stderr, "Error: Empty compressed path.\n");
                continue;
            }
            printf("Enter restored output path  : ");
            fflush(stdout);
            if (!read_line_trimmed(path2, sizeof(path2)) || path2[0] == '\0') {
                fprintf(stderr, "Error: Empty restored path.\n");
                continue;
            }
            decompress_file_ex(engine, false, path1, path2); /* menu auto-switches decoder */

        } else if (strcmp(choice_buf, "3") == 0) {
            printf("Enter compressed archive path: ");
            fflush(stdout);
            if (!read_line_trimmed(path1, sizeof(path1)) || path1[0] == '\0') {
                fprintf(stderr, "Error: Empty archive path.\n");
                continue;
            }
            printf("Enter restored file path     : ");
            fflush(stdout);
            if (!read_line_trimmed(path2, sizeof(path2)) || path2[0] == '\0') {
                fprintf(stderr, "Error: Empty restored path.\n");
                continue;
            }
            verify_decompressed_file(path1, path2);

        } else if (strcmp(choice_buf, "4") == 0) {
            huff_print_engines(stdout, engine);
            printf("Enter engine name: ");
            fflush(stdout);
            if (!read_line_trimmed(eng_buf, sizeof(eng_buf)) || eng_buf[0] == '\0') {
                fprintf(stderr, "Error: Empty engine name.\n");
                continue;
            }
            const HuffEngine *selected = huff_find_engine(eng_buf);
            if (selected == NULL) {
                fprintf(stderr, "Error: Unknown engine '%s'.\n", eng_buf);
                continue;
            }
            engine = selected;
            printf("Switched active engine to '%s' [%s] (%s).\n",
                   engine->name, huff_format_name(engine->format_version), engine->description);

        } else if (strcmp(choice_buf, "5") == 0) {
            return EXIT_SUCCESS;
        } else {
            fprintf(stderr, "Invalid option '%s'. Enter 1, 2, 3, 4, or 5.\n", choice_buf);
        }
    }
}

/**
 * @brief Print CLI usage (menu + compress/decompress/verify forms) to stderr.
 * @param prog Program name (argv[0]) used in the usage lines.
 * @param def_eng Default engine (for the "Default engine" line).
 */
static void print_usage(const char *prog, const HuffEngine *def_eng) {
    fprintf(stderr,
            "Usage:\n"
            "  %s [-e|--engine <ver>]                                (Launch interactive menu)\n"
            "  %s [-e|--engine <ver>] compress   <input> <out.huf>   (Compress with SHA-256)\n"
            "  %s [-e|--engine <ver>] decompress <in.huf> <output>   (Decompress; auto-detects HUF1/HUF2)\n"
            "  %s verify <in.huf> <restored>                         (Verify HUF1 or HUF2 archive)\n"
            "  %s engines | --list-engines                           (List registered engines)\n"
            "\nDefault compress engine: %s [%s]\n",
            prog, prog, prog, prog, prog,
            def_eng ? def_eng->name : "none",
            def_eng ? huff_format_name(def_eng->format_version) : "none");
    huff_print_engines(stderr, def_eng);
}

/**
 * @brief Program entry point: order-independent engine flags, then dispatch.
 *
 * Flags (`-e`/`--engine`/`--engine=NAME`, `--list-engines`, `-h/--help`)
 * may appear before or after the subcommand; `--` ends flag parsing.
 * With no positional args (or `menu` alone) the interactive menu runs
 * with the selected engine active.
 *
 * @param argc Argument count.
 * @param argv Argument vector.
 * @return EXIT_SUCCESS on success; EXIT_FAILURE on any error or bad usage.
 */
int main(int argc, char *argv[]) {
    huff_register_builtin_engines();

    const HuffEngine *engine = huff_default_engine();
    if (engine == NULL) {
        fprintf(stderr, "Error: No compression engines registered (enable at least one).\n");
        return EXIT_FAILURE;
    }

    const char *pos[4];
    size_t pos_count = 0;
    bool list_engines = false;
    bool engine_explicit = false;
    bool parse_flags = true;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (parse_flags && strcmp(arg, "--") == 0) {
            parse_flags = false;
            continue;
        }
        if (parse_flags && (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)) {
            print_usage(argv[0], engine);
            return EXIT_SUCCESS;
        }
        if (parse_flags && strcmp(arg, "--list-engines") == 0) {
            list_engines = true;
            continue;
        }
        if (parse_flags && (strcmp(arg, "-e") == 0 || strcmp(arg, "--engine") == 0)) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: Missing engine name after '%s'.\n", arg);
                huff_print_engines(stderr, engine);
                return EXIT_FAILURE;
            }
            const char *name = argv[++i];
            const HuffEngine *found = huff_find_engine(name);
            if (found == NULL) {
                fprintf(stderr, "Error: Unknown engine '%s'.\n", name);
                huff_print_engines(stderr, engine);
                return EXIT_FAILURE;
            }
            engine = found;
            engine_explicit = true;
            continue;
        }
        if (parse_flags && strncmp(arg, "--engine=", 9) == 0) {
            const char *name = arg + 9;
            const HuffEngine *found = huff_find_engine(name);
            if (found == NULL) {
                fprintf(stderr, "Error: Unknown engine '%s'.\n", name);
                huff_print_engines(stderr, engine);
                return EXIT_FAILURE;
            }
            engine = found;
            engine_explicit = true;
            continue;
        }

        if (pos_count >= 4U) {
            fprintf(stderr, "Error: Too many arguments.\n");
            print_usage(argv[0], engine);
            return EXIT_FAILURE;
        }
        pos[pos_count++] = arg;
    }

    if (list_engines || (pos_count == 1U && strcmp(pos[0], "engines") == 0)) {
        huff_print_engines(stdout, engine);
        return EXIT_SUCCESS;
    }

    if (pos_count == 0U || (pos_count == 1U && strcmp(pos[0], "menu") == 0)) {
        return run_interactive_menu(engine);
    }

    if (pos_count == 3U && strcmp(pos[0], "compress") == 0) {
        return compress_file_with_engine(engine, pos[1], pos[2]) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (pos_count == 3U && strcmp(pos[0], "decompress") == 0) {
        /* Without -e: auto-pick fastest compatible engine for detected HUF1/HUF2 */
        return decompress_file_ex(engine_explicit ? engine : NULL,
                                  engine_explicit,
                                  pos[1], pos[2])
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }

    if (pos_count == 3U && strcmp(pos[0], "verify") == 0) {
        return verify_decompressed_file(pos[1], pos[2]) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    print_usage(argv[0], engine);
    return EXIT_FAILURE;
}
