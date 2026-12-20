#ifndef TOTK_DESC_STOCK_H
#define TOTK_DESC_STOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TOTK_DESC_MAX_EPOCHS 8

typedef enum { TOTK_EPOCH_FREE = 0, TOTK_EPOCH_ACTIVE = 1, TOTK_EPOCH_INFLIGHT = 2 } totk_epoch_state_t;

typedef struct {
    uint32_t           pool_id;
    uint32_t           capacity;
    uint32_t           used;
    uint64_t           fence_seq;
    totk_epoch_state_t state;
} totk_desc_epoch_t;

typedef struct {
    totk_desc_epoch_t epochs[TOTK_DESC_MAX_EPOCHS];
    uint32_t          epoch_count, active_idx;
    uint64_t          resets_performed, pool_exhaustions;
} totk_desc_stock_t;

typedef struct {
    uint32_t pool_id, slot_index;
    bool     needs_vk_reset, ok;
} totk_desc_alloc_t;

static inline void totk_desc_stock_init(totk_desc_stock_t *s, uint32_t epoch_count, uint32_t sets_per_pool) {
    if (epoch_count == 0) epoch_count = 1;
    if (epoch_count > TOTK_DESC_MAX_EPOCHS) epoch_count = TOTK_DESC_MAX_EPOCHS;
    *s = (totk_desc_stock_t){ .epoch_count = epoch_count, .active_idx = 0 };
    for (uint32_t i = 0; i < epoch_count; ++i) {
        s->epochs[i] = (totk_desc_epoch_t){
            .pool_id = i, .capacity = sets_per_pool,
            .state = (i == 0) ? TOTK_EPOCH_ACTIVE : TOTK_EPOCH_FREE
        };
    }
}

static inline uint32_t totk_desc_stock_retire(totk_desc_stock_t *s, uint64_t completed_fence_seq) {
    uint32_t reclaimed = 0;
    for (uint32_t i = 0; i < s->epoch_count; ++i) {
        if (s->epochs[i].state == TOTK_EPOCH_INFLIGHT && s->epochs[i].fence_seq <= completed_fence_seq) {
            s->epochs[i].state = TOTK_EPOCH_FREE;
            s->epochs[i].used = 0;
            reclaimed++;
        }
    }
    return reclaimed;
}

static inline bool totk_desc_stock_seal_and_advance(totk_desc_stock_t *s, uint64_t submit_fence_seq,
                                                    uint32_t *out_reset_pool_id) {
    totk_desc_epoch_t *cur = &s->epochs[s->active_idx];
    if (cur->used > 0) { cur->fence_seq = submit_fence_seq; cur->state = TOTK_EPOCH_INFLIGHT; }
    else { cur->state = TOTK_EPOCH_FREE; }

    for (uint32_t step = 1; step <= s->epoch_count; ++step) {
        uint32_t cand = (s->active_idx + step) % s->epoch_count;
        if (s->epochs[cand].state == TOTK_EPOCH_FREE) {
            s->active_idx = cand;
            s->epochs[cand].state = TOTK_EPOCH_ACTIVE;
            s->epochs[cand].used = 0;
            s->resets_performed++;
            if (out_reset_pool_id) *out_reset_pool_id = s->epochs[cand].pool_id;
            return true;
        }
    }
    s->pool_exhaustions++;
    return false;
}

static inline totk_desc_alloc_t totk_desc_stock_alloc(totk_desc_stock_t *s, uint32_t count,
                                                      uint64_t current_fence_seq) {
    totk_desc_alloc_t out = { 0, 0, false, false };
    totk_desc_epoch_t *cur = &s->epochs[s->active_idx];
    if (count == 0 || count > cur->capacity) return out;
    if (cur->state != TOTK_EPOCH_ACTIVE || (cur->used + count > cur->capacity)) {
        uint32_t reset_id = 0;
        if (!totk_desc_stock_seal_and_advance(s, current_fence_seq, &reset_id)) return out;
        cur = &s->epochs[s->active_idx];
        out.needs_vk_reset = true;
    }
    out.pool_id = cur->pool_id;
    out.slot_index = cur->used;
    cur->used += count;
    out.ok = true;
    return out;
}
#endif
