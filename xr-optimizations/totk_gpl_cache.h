#ifndef TOTK_GPL_CACHE_H
#define TOTK_GPL_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TOTK_GPL_PART_COUNT 4 /* 0=VI, 1=PRE_RAST, 2=FRAG_SHADER, 3=FRAG_OUT */
#define TOTK_GPL_BUCKET_CAP 256

typedef struct {
    uint64_t key;
    uint64_t handle;
    bool     occupied;
} totk_gpl_entry_t;

typedef struct {
    totk_gpl_entry_t tables[TOTK_GPL_PART_COUNT][TOTK_GPL_BUCKET_CAP];
    uint64_t         hits[TOTK_GPL_PART_COUNT];
    uint64_t         misses[TOTK_GPL_PART_COUNT];
} totk_gpl_cache_t;

static inline bool totk_gpl_lookup(totk_gpl_cache_t *c,
                                   uint32_t part,
                                   uint64_t key,
                                   uint64_t *out_handle) {
    if (part >= TOTK_GPL_PART_COUNT) return false;
    size_t idx = (size_t)(key % TOTK_GPL_BUCKET_CAP);
    for (size_t step = 0; step < TOTK_GPL_BUCKET_CAP; ++step) {
        size_t slot = (idx + step) % TOTK_GPL_BUCKET_CAP;
        if (!c->tables[part][slot].occupied) break;
        if (c->tables[part][slot].key == key) {
            if (out_handle) *out_handle = c->tables[part][slot].handle;
            c->hits[part]++;
            return true;
        }
    }
    c->misses[part]++;
    return false;
}

static inline bool totk_gpl_insert(totk_gpl_cache_t *c,
                                   uint32_t part,
                                   uint64_t key,
                                   uint64_t handle) {
    if (part >= TOTK_GPL_PART_COUNT) return false;
    size_t idx = (size_t)(key % TOTK_GPL_BUCKET_CAP);
    for (size_t step = 0; step < TOTK_GPL_BUCKET_CAP; ++step) {
        size_t slot = (idx + step) % TOTK_GPL_BUCKET_CAP;
        if (!c->tables[part][slot].occupied || c->tables[part][slot].key == key) {
            c->tables[part][slot] = (totk_gpl_entry_t){ key, handle, true };
            return true;
        }
    }
    return false;
}

#endif /* TOTK_GPL_CACHE_H */
