/*
 * sds.c — binary-safe length-prefixed strings (see sds.h).
 *
 * Layout: [header][payload\0]. The terminating NUL is always present so
 * payloads can be used with C string APIs, but the authoritative length
 * is the header. Four header widths (u8/u16/u32/u64) keep empty strings
 * cheap; growth promotes to the smallest width that fits.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ds/sds.h"
#include "mem/mem.h"

struct sdshdr8 {
    uint8_t len;
    uint8_t alloc;
    uint8_t flags;
    char buf[];
};
struct sdshdr16 {
    uint16_t len;
    uint16_t alloc;
    uint8_t flags;
    char buf[];
};
struct sdshdr32 {
    uint32_t len;
    uint32_t alloc;
    uint8_t flags;
    char buf[];
};
struct sdshdr64 {
    uint64_t len;
    uint64_t alloc;
    uint8_t flags;
    char buf[];
};

#define SDS_HDR(flags, s) ((struct sdshdr8 *)(s) - 1)

/*
 * Alignment note: header starts at (payload - hdrsize) and hdr sizes are
 * odd (3, 5, 9, 17), so the struct's wider members can be misaligned.
 * All field access therefore goes through memcpy (well-defined on every
 * target, lowers to plain loads on x86/arm64, UBSan-clean) instead of
 * direct struct member access. Offsets: flags is always the LAST byte
 * of the header, immediately before the payload.
 */

/** @brief Flags byte of an sds (type tag in the low 3 bits). */
static inline uint8_t sds_flag(const sds s)
{
    return (uint8_t)s[-1];
}

/** @brief Read a fixed-width unsigned field at byte offset `off`. */
static inline uint64_t sds_read_field(const unsigned char *hdr, size_t off,
                                      size_t width)
{
    uint64_t v = 0;
    memcpy(&v, hdr + off, width);
    return v;
}

/** @brief Write a fixed-width unsigned field at byte offset `off`. */
static inline void sds_write_field(unsigned char *hdr, size_t off,
                                   size_t width, uint64_t v)
{
    memcpy(hdr + off, &v, width);
}

/** @brief Field widths (len/alloc) per type tag. */
static inline size_t sds_field_width(int type)
{
    switch (type) {
    case SDS_TYPE_8: return 1;
    case SDS_TYPE_16: return 2;
    case SDS_TYPE_32: return 4;
    default: return 8;
    }
}

/**
 * @brief Header byte width for a type tag (explicit 2*w+1, NEVER sizeof:
 *        the sdshdr structs pad to their members' alignment — 6/12/24
 *        instead of 5/9/17 — which would put the flags byte at the
 *        wrong offset from the payload).
 */
static inline size_t sds_hdr_bytes(int type)
{
    switch (type) {
    case SDS_TYPE_8: return 3;  /* 1+1+1 */
    case SDS_TYPE_16: return 5; /* 2+2+1 */
    case SDS_TYPE_32: return 9; /* 4+4+1 */
    default: return 17;         /* 8+8+1 */
    }
}

/** @brief Header pointer (start of the header struct) for a type. */
static inline unsigned char *sds_hdr_ptr(sds s, int type)
{
    return (unsigned char *)s - sds_hdr_bytes(type);
}

/** @brief Write a whole header (len, alloc, flags) for a fresh sds. */
static inline void sds_write_hdr(sds s, int type, size_t len, size_t alloc)
{
    unsigned char *h = sds_hdr_ptr(s, type);
    size_t w = sds_field_width(type);
    sds_write_field(h, 0, w, (uint64_t)len);
    sds_write_field(h, w, w, (uint64_t)alloc);
    h[2 * w] = (unsigned char)type; /* flags byte */
}

/** @brief Payload length of an sds. */
size_t sdslen(const sds s)
{
    int fl = sds_flag(s);
    return (size_t)sds_read_field(sds_hdr_ptr(s, fl), 0, sds_field_width(fl));
}

/** @brief Allocated capacity (bytes) of an sds, excluding header and NUL. */
size_t sdsalloc(const sds s)
{
    int fl = sds_flag(s);
    size_t w = sds_field_width(fl);
    return (size_t)sds_read_field(sds_hdr_ptr(s, fl), w, w);
}

/** @brief Free capacity (alloc - len) of an sds. */
size_t sdsavail(const sds s)
{
    return sdsalloc(s) - sdslen(s);
}

/** @brief Set payload length (keeps the buffer; callers manage content). */
static inline void sds_set_len(sds s, size_t newlen)
{
    int fl = sds_flag(s);
    sds_write_field(sds_hdr_ptr(s, fl), 0, sds_field_width(fl),
                    (uint64_t)newlen);
}

/** @brief Set allocated capacity. */
static inline void sds_set_alloc(sds s, size_t newalloc)
{
    int fl = sds_flag(s);
    size_t w = sds_field_width(fl);
    sds_write_field(sds_hdr_ptr(s, fl), w, w, (uint64_t)newalloc);
}

/**
 * @brief Smallest header type that can hold both len and alloc.
 * @return 1..4 (SDS_TYPE_8..64); 0 when even u64 overflows (never here).
 */
static inline int sds_req_type(size_t string_size)
{
    if (string_size < (1u << 8))
        return SDS_TYPE_8;
    if (string_size < (1u << 16))
        return SDS_TYPE_16;
    if (string_size <= UINT32_MAX)
        return SDS_TYPE_32;
    return SDS_TYPE_64;
}

/** @brief Header byte width for a type tag (see sds_hdr_bytes note). */
static inline size_t sds_hdr_size(int type)
{
    return sds_hdr_bytes(type);
}

/**
 * @brief Create an sds with the given initial contents (copied).
 * @param init Bytes to copy, or NULL for zero-filled.
 * @param initlen Number of bytes to copy.
 * @return New sds string (caller: sdsfree()).
 */
sds sdsnewlen(const void *init, size_t initlen)
{
    void *sh;
    sds s;
    int type = sds_req_type(initlen);
    sh = zmalloc(sds_hdr_size(type) + initlen + 1);
    s = (char *)sh + sds_hdr_size(type);
    sds_write_hdr(s, type, initlen, initlen);
    if (initlen && init)
        memcpy(s, init, initlen);
    else if (initlen)
        memset(s, 0, initlen);
    s[initlen] = '\0';
    return s;
}

/** @brief Create an empty sds string. */
sds sdsempty(void)
{
    return sdsnewlen("", 0);
}

/** @brief Create an sds from a NUL-terminated C string (copied). */
sds sdsnew(const char *init)
{
    size_t initlen = (init == NULL) ? 0 : strlen(init);
    return sdsnewlen(init, initlen);
}

/** @brief Duplicate an sds (binary-safe). */
sds sdsdup(const sds s)
{
    return sdsnewlen(s, sdslen(s));
}

/** @brief Free an sds string (NULL-safe). */
void sdsfree(sds s)
{
    if (s == NULL)
        return;
    zfree((char *)s - sds_hdr_size(sds_flag(s)));
}

/** @brief Reset length to zero, keeping the allocation. */
sds sdsclear(sds s)
{
    sds_set_len(s, 0);
    s[0] = '\0';
    return s;
}

/**
 * @brief Ensure capacity for addlen more bytes, growing geometrically
 *        (newlen < 1MiB: double; otherwise +512KiB steps).
 * @return Possibly relocated string.
 */
static sds sds_make_room_for(sds s, size_t addlen)
{
    void *sh, *newsh;
    size_t len, need, newlen;
    uint8_t oldtype = sds_flag(s);
    int type;
    size_t old_hdr = sds_hdr_size(oldtype);
    sds news;

    len = sdslen(s);
    need = len + addlen;
    type = sds_req_type(need);
    if (type <= oldtype && sdsalloc(s) >= need)
        return s;

    /* Growth policy (Redis-like): */
    newlen = (need < (1024 * 1024)) ? need * 2 : need + (1024 * 512);
    if (newlen <= len)
        newlen = need + 1; /* overflow guard (unreachable in practice) */

    type = sds_req_type(newlen);
    /* Never build a header type smaller than oldtype when relocating. */
    if (type < oldtype)
        type = oldtype;
    newsh = zrealloc((char *)s - old_hdr, sds_hdr_size(type) + newlen + 1);
    sh = newsh;
    news = (char *)sh + sds_hdr_size(type);
    /* NOTE: `s` is stale after realloc (the block may have moved); the
     * old payload now lives at newsh + old_hdr (same relative offset
     * realloc preserved). Copy from there, never from `s`. */
    if (type == oldtype) {
        /* same layout: realloc already preserved header+payload */
        sds_set_alloc(news, newlen);
        return news;
    }
    /* Header widened: copy payload into the new layout. Destination is
     * only (new_hdr - old_hdr) bytes past the source (same block), so
     * this MUST be memmove, not memcpy. */
    memmove(news, (char *)newsh + old_hdr, len + 1);
    sds_write_hdr(news, type, len, newlen);
    return news;
}

/** @brief Append raw bytes (binary-safe). */
sds sdscatlen(sds s, const void *t, size_t len)
{
    size_t curlen = sdslen(s);
    s = sds_make_room_for(s, len);
    if (len) {
        memcpy(s + curlen, t, len);
        sds_set_len(s, curlen + len);
        s[curlen + len] = '\0';
    }
    return s;
}

/** @brief Append another sds (binary-safe). */
sds sdscatsds(sds s, const sds t)
{
    return sdscatlen(s, t, sdslen(t));
}

/** @brief Append a NUL-terminated C string. */
sds sdscat(sds s, const char *t)
{
    return sdscatlen(s, t, strlen(t));
}

/** @brief Overwrite contents with a C string (keeps allocation if it fits). */
sds sdscpy(sds s, const char *t)
{
    size_t len = strlen(t);
    if (sdsalloc(s) < len)
        s = sds_make_room_for(s, len - sdslen(s));
    memcpy(s, t, len);
    s[len] = '\0';
    sds_set_len(s, len);
    return s;
}

/** @brief Duplicate-free range trim (Redis index semantics, inclusive). */
sds sdsrange(sds s, long start, long end)
{
    size_t len = sdslen(s);
    long slen = (long)len;
    if (len == 0)
        return s;
    if (start < 0)
        start = slen + start;
    if (end < 0)
        end = slen + end;
    if (start < 0)
        start = 0;
    if (end < 0)
        end = 0;
    if ((unsigned long)end >= len)
        end = slen - 1;
    if (start > end || (unsigned long)start >= len)
        return sdsclear(s);
    {
        size_t newlen = (size_t)(end - start) + 1;
        memmove(s, s + start, newlen);
        s[newlen] = '\0';
        sds_set_len(s, newlen);
    }
    return s;
}

/** @brief Force a new length (buffer must already hold the bytes). */
sds sdssetlen(sds s, size_t newlen)
{
    if (newlen > sdslen(s) && newlen > sdsalloc(s)) {
        s = sds_make_room_for(s, newlen - sdslen(s));
    }
    sds_set_len(s, newlen);
    s[newlen] = '\0';
    return s;
}

/** @brief Drop the first n bytes (used when consuming a client buffer). */
sds sds_drop_head(sds s, size_t n)
{
    size_t len = sdslen(s);
    if (n == 0)
        return s;
    if (n >= len)
        return sdsclear(s);
    memmove(s, s + n, len - n);
    sds_set_len(s, len - n);
    s[len - n] = '\0';
    return s;
}

/** @brief Compare two sds strings: memcmp on min length, then by length. */
int sdscmp(const sds s1, const sds s2)
{
    size_t l1 = sdslen(s1), l2 = sdslen(s2);
    size_t minlen = (l1 < l2) ? l1 : l2;
    int cmp = memcmp(s1, s2, minlen);
    if (cmp == 0) {
        if (l1 < l2)
            return -1;
        if (l1 > l2)
            return 1;
    }
    return cmp;
}

/** @brief ASCII case-insensitive byte comparison (for command names). */
int sds_case_equal(const char *a, size_t alen, const char *b, size_t blen)
{
    size_t i;
    if (alen != blen)
        return 0;
    for (i = 0; i < alen; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return 1;
}

/**
 * @brief Append formatted text (printf semantics), growing as needed.
 * @return Possibly relocated string.
 */
sds sdscatprintf(sds s, const char *fmt, ...)
{
    va_list ap;
    int needed;
    char stackbuf[1024];
    char *buf = stackbuf;
    va_start(ap, fmt);
    needed = vsnprintf(buf, sizeof(stackbuf), fmt, ap);
    va_end(ap);
    if (needed < 0)
        return s;
    if ((size_t)needed < sizeof(stackbuf)) {
        return sdscatlen(s, buf, (size_t)needed);
    }
    buf = (char *)zmalloc((size_t)needed + 1);
    va_start(ap, fmt);
    (void)vsnprintf(buf, (size_t)needed + 1, fmt, ap);
    va_end(ap);
    s = sdscatlen(s, buf, (size_t)needed);
    zfree(buf);
    return s;
}

/**
 * @brief Append formatted text with %S (sds) and %s (char*) conversions.
 *
 * %S appends an sds (binary-safe); %i/%I append signed/unsigned long long;
 * %U appends unsigned long long; %% is a literal percent. This mirrors
 * Redis' sdscatfmt and is all RESP serialization needs.
 */
sds sdscatfmt(sds s, const char *fmt, ...)
{
    va_list ap;
    const char *p;
    va_start(ap, fmt);
    p = fmt;
    while (*p) {
        char next, *f;
        size_t l;
        long long i;
        unsigned long long u;
        if (*p != '%') {
            /* copy a run of plain text up to the next '%' */
            f = (char *)p;
            while (*p && *p != '%')
                p++;
            l = (size_t)(p - f);
            if (l)
                s = sdscatlen(s, f, l);
            continue;
        }
        p++; /* skip '%' */
        next = *p;
        if (next == '\0') {
            s = sdscatlen(s, "%", 1);
            break;
        }
        p++;
        switch (next) {
        case 's': {
            char *arg = va_arg(ap, char *);
            s = sdscat(s, arg);
            break;
        }
        case 'S': {
            sds arg = va_arg(ap, sds);
            s = sdscatsds(s, arg);
            break;
        }
        case 'i':
            i = va_arg(ap, long long);
            s = sdscatprintf(s, "%lld", i);
            break;
        case 'I':
            u = va_arg(ap, unsigned long long);
            s = sdscatprintf(s, "%llu", u);
            break;
        case 'U':
            u = va_arg(ap, unsigned long long);
            s = sdscatprintf(s, "%llu", u);
            break;
        case '%':
            s = sdscatlen(s, "%", 1);
            break;
        default:
            s = sdscatprintf(s, "%%%c", next);
            break;
        }
    }
    va_end(ap);
    return s;
}
