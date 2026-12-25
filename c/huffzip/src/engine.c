/*
 * engine.c — Pluggable Engine Registry (format-aware)
 *
 * Engines plug in/out at compile time (-DENABLE_ENGINE_VN=0). Each
 * engine declares the container format it writes (HUF1 or HUF2);
 * decompression auto-selects the newest registered engine speaking
 * the archive's detected format. Builtins register lazily and
 * idempotently so library callers (unit tests) see the registry
 * without main() running. Adding v4: define its callbacks, wrap the
 * instance in #if ENABLE_ENGINE_V4, add one registration line below.
 */

#include <stdio.h>
#include <string.h>

#include "huffzip.h"

/* Builtin engine instances (defined in engine_vN.c). */
#if ENABLE_ENGINE_V1
extern const HuffEngine ENGINE_V1;
#endif
#if ENABLE_ENGINE_V2
extern const HuffEngine ENGINE_V2;
#endif
#if ENABLE_ENGINE_V3
extern const HuffEngine ENGINE_V3;
#endif

static const HuffEngine *g_engines[MAX_ENGINES];
static size_t g_engine_count = 0;
static bool g_builtins_registered = false;

/**
 * @brief Container format display name ("HUF1"/"HUF2"/"UNKNOWN").
 * @param fmt Format version constant.
 * @return Static name string.
 */
const char *huff_format_name(uint8_t fmt) {
    if (fmt == HUFF_FMT_HUF1) {
        return "HUF1";
    }
    if (fmt == HUFF_FMT_HUF2) {
        return "HUF2";
    }
    return "UNKNOWN";
}

/**
 * @brief Register @p engine (rejects NULL/incomplete/bad-format/duplicate/full).
 * @param engine Engine to register (must outlive all calls).
 * @return true if registered.
 */
bool huff_register_engine(const HuffEngine *engine) {
    if (engine == NULL || engine->name == NULL ||
        engine->analyze == NULL || engine->encode_stream == NULL ||
        engine->decode_stream == NULL) {
        return false;
    }
    if (engine->format_version != HUFF_FMT_HUF1 &&
        engine->format_version != HUFF_FMT_HUF2) {
        return false;
    }
    if (g_engine_count >= MAX_ENGINES) {
        return false;
    }
    for (size_t i = 0; i < g_engine_count; i++) {
        if (strcmp(g_engines[i]->name, engine->name) == 0) {
            return false; /* Duplicate name rejected */
        }
    }
    g_engines[g_engine_count++] = engine;
    return true;
}

/**
 * @brief Find a registered engine by exact name.
 * @param name Engine name (e.g. "v3"), or NULL.
 * @return The engine, or NULL if unknown.
 */
const HuffEngine *huff_find_engine(const char *name) {
    huff_register_builtin_engines();
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < g_engine_count; i++) {
        if (strcmp(g_engines[i]->name, name) == 0) {
            return g_engines[i];
        }
    }
    return NULL;
}

/**
 * @brief Newest (last-registered) engine supporting @p fmt.
 * @param fmt Container format (HUFF_FMT_HUF1/HUF2).
 * @return The engine, or NULL if none registered speaks it.
 */
const HuffEngine *huff_best_engine_for_format(uint8_t fmt) {
    huff_register_builtin_engines();
    for (size_t i = g_engine_count; i > 0U; i--) {
        if (g_engines[i - 1U]->format_version == fmt) {
            return g_engines[i - 1U];
        }
    }
    return NULL;
}

/**
 * @brief Preferred default engine (newest registered; v3 > v2 > v1).
 * @return The default engine, or NULL if the registry is empty.
 */
const HuffEngine *huff_default_engine(void) {
    huff_register_builtin_engines();
    const HuffEngine *e = huff_find_engine("v3");
    if (e != NULL) {
        return e;
    }
    e = huff_find_engine("v2");
    if (e != NULL) {
        return e;
    }
    return (g_engine_count > 0U) ? g_engines[g_engine_count - 1U] : NULL;
}

/**
 * @brief Number of currently registered engines.
 * @return Registry size (0..MAX_ENGINES).
 */
size_t huff_engine_count(void) {
    huff_register_builtin_engines();
    return g_engine_count;
}

/**
 * @brief Engine at registry index @p i (NULL when out of range).
 * @param i Zero-based registry index.
 * @return The engine, or NULL.
 */
const HuffEngine *huff_engine_at(size_t i) {
    huff_register_builtin_engines();
    if (i >= g_engine_count) {
        return NULL;
    }
    return g_engines[i];
}

/**
 * @brief Print all registered engines, marking @p active, to @p stream.
 * @param stream Destination (stdout for listing, stderr for usage/errors).
 * @param active Engine to mark "[active]" (may be NULL).
 */
void huff_print_engines(FILE *stream, const HuffEngine *active) {
    huff_register_builtin_engines();
    fprintf(stream, "Available engines:\n");
    for (size_t i = 0; i < g_engine_count; i++) {
        bool is_active = (active != NULL && g_engines[i] == active);
        fprintf(stream, "  %-5s [%-4s]%s %s\n",
                g_engines[i]->name,
                huff_format_name(g_engines[i]->format_version),
                is_active ? " [active]" : "         ",
                g_engines[i]->description ? g_engines[i]->description : "");
    }
}

/**
 * @brief Ensure builtin engines are registered (idempotent).
 */
void huff_register_builtin_engines(void) {
    if (g_builtins_registered) {
        return;
    }
    g_builtins_registered = true;
#if ENABLE_ENGINE_V1
    huff_register_engine(&ENGINE_V1);
#endif
#if ENABLE_ENGINE_V2
    huff_register_engine(&ENGINE_V2);
#endif
#if ENABLE_ENGINE_V3
    huff_register_engine(&ENGINE_V3);
#endif
}
