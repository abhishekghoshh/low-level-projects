#ifndef MINIRedis_SDS_H
#define MINIRedis_SDS_H

#include <stddef.h>
#include <stdint.h>

/*
 * sds — binary-safe, length-prefixed dynamic strings (Redis-style).
 *
 * A string is a plain `char *` pointing at the payload; a typed header
 * (flags/len/alloc, smallest width that fits) sits immediately before it.
 * Lengths come from the header, never from strlen(), so embedded NUL
 * bytes are safe everywhere. All allocations go through zmalloc (mem.h),
 * so every sds byte is honestly counted in used_memory.
 */
typedef char *sds;

/* SDS header type tags (low 3 bits of the header flags byte). */
#define SDS_TYPE_8  1
#define SDS_TYPE_16 2
#define SDS_TYPE_32 3
#define SDS_TYPE_64 4
#define SDS_TYPE_MASK 0x07

sds sdsempty(void);
sds sdsnewlen(const void *init, size_t initlen);
sds sdsnew(const char *init);
sds sdsdup(const sds s);
void sdsfree(sds s);
size_t sdslen(const sds s);
size_t sdsavail(const sds s);
size_t sdsalloc(const sds s);
sds sdsclear(sds s);
sds sdscatlen(sds s, const void *t, size_t len);
sds sdscatsds(sds s, const sds t);
sds sdscat(sds s, const char *t);
sds sdscatprintf(sds s, const char *fmt, ...);
sds sdscatfmt(sds s, const char *fmt, ...);
sds sdscpy(sds s, const char *t);
sds sdsrange(sds s, long start, long end);
sds sdssetlen(sds s, size_t newlen);
sds sds_drop_head(sds s, size_t n);
int sdscmp(const sds s1, const sds s2);

/* Length-aware, case-insensitive equality for command names (ASCII). */
int sds_case_equal(const char *a, size_t alen, const char *b, size_t blen);

#endif /* MINIRedis_SDS_H */
