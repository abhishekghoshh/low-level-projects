#ifndef MINIRedis_DICT_H
#define MINIRedis_DICT_H

#include <stddef.h>
#include <stdint.h>

#include "ds/sds.h"

/*
 * dict — chained hash table with two-table incremental rehashing
 * (Redis-style). The table entry count doubles when the load factor
 * exceeds 1 and shrinks back below 0.1; while rehashing, each
 * operation migrates a small bounded number of entries so no single
 * command pays the whole resize cost.
 *
 * Key/value ownership: dict_add()/dict_replace() take ownership of the
 * key pointer on success (the key is freed by the key destructor when
 * the entry is deleted). On DICT_ERR from dict_add() the caller keeps
 * ownership of both pointers. Destructors may be NULL (no free).
 * Hashing is FNV-1a 64-bit over the raw key bytes (see dict_sds_hash);
 * it is fast and adequate for a single-process teaching server, but it
 * is NOT SipHash — do not expose this dict to adversarial key input
 * expecting hash-flooding resistance.
 */

typedef uint64_t (*dict_hash_fn)(const void *key);
typedef int (*dict_compare_fn)(const void *key1, const void *key2); /* 0 == equal */
typedef void (*dict_dtor_fn)(void *ptr);

#define DICT_OK 0
#define DICT_ERR (-1)

typedef struct dict_entry {
    void *key;
    void *value;
    struct dict_entry *next;
} dict_entry_t;

typedef struct dict_ht {
    dict_entry_t **table;
    unsigned long size;     /* power of two */
    unsigned long sizemask; /* size - 1 */
    unsigned long used;
} dict_ht_t;

typedef struct dict {
    dict_hash_fn hash_fn;
    dict_compare_fn compare_fn;
    dict_dtor_fn key_dtor;
    dict_dtor_fn val_dtor;
    dict_ht_t ht[2];
    long rehashidx;            /* -1 when not rehashing */
    unsigned long iter_count;
} dict_t;

typedef struct dict_iterator {
    dict_t *d;
    int table;
    long index;
    dict_entry_t *entry;
    dict_entry_t *next_entry;
} dict_iterator_t;

dict_t *dict_create(dict_hash_fn hash_fn, dict_compare_fn compare_fn,
                    dict_dtor_fn key_dtor, dict_dtor_fn val_dtor);
void dict_free(dict_t *d);
unsigned long dict_size(const dict_t *d);
int dict_resize(dict_t *d, unsigned long size);
int dict_is_rehashing(dict_t *d);
int dict_rehash(dict_t *d, int steps);
uint64_t dict_hash_fnv1a_raw(const char *key, size_t len);
dict_entry_t *dict_find(dict_t *d, const void *key);
int dict_add(dict_t *d, void *key, void *val);
int dict_replace(dict_t *d, void *key, void *val);
int dict_delete(dict_t *d, const void *key);
int dict_delete_entry(dict_t *d, const void *key, void *val);
dict_entry_t *dict_random_entry(dict_t *d);
dict_iterator_t *dict_get_iterator(dict_t *d);
dict_entry_t *dict_next(dict_iterator_t *iter);
void dict_release_iterator(dict_iterator_t *iter);

/* Ready-made callbacks for sds keys / owned scalar values. */
uint64_t dict_sds_hash(const void *key);
int dict_sds_compare(const void *key1, const void *key2);
void dict_sds_dtor(void *ptr);
void dict_int64_dtor(void *ptr);
void dict_double_dtor(void *ptr);

#endif /* MINIRedis_DICT_H */
