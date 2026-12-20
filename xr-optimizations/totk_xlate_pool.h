#ifndef TOTK_XLATE_POOL_H
#define TOTK_XLATE_POOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TOTK_XLATE_MAX_QUEUE 256

typedef enum {
    TOTK_STAGE_COMPUTE = 0,
    TOTK_STAGE_VERTEX  = 1,
    TOTK_STAGE_FRAG    = 2
} totk_shader_stage_t;

typedef struct {
    uint64_t            hash;
    totk_shader_stage_t stage;
    bool                in_use;
} totk_xlate_job_t;

typedef struct {
    totk_xlate_job_t jobs[TOTK_XLATE_MAX_QUEUE];
    size_t           count;
    uint64_t         dedupe_hits;
} totk_xlate_queue_t;

static inline bool totk_xlate_enqueue(totk_xlate_queue_t *q,
                                      uint64_t shader_hash,
                                      totk_shader_stage_t stage) {
    for (size_t i = 0; i < q->count; ++i) {
        if (q->jobs[i].in_use && q->jobs[i].hash == shader_hash) {
            if (stage > q->jobs[i].stage) q->jobs[i].stage = stage;
            q->dedupe_hits++;
            return true;
        }
    }
    if (q->count >= TOTK_XLATE_MAX_QUEUE) return false;
    q->jobs[q->count++] = (totk_xlate_job_t){ shader_hash, stage, true };
    return true;
}

/* Pops highest-priority shader (FRAG/VERTEX ahead of COMPUTE). */
static inline bool totk_xlate_pop_next(totk_xlate_queue_t *q, totk_xlate_job_t *out) {
    if (q->count == 0) return false;
    size_t best = 0;
    for (size_t i = 1; i < q->count; ++i) {
        if (q->jobs[i].stage > q->jobs[best].stage) best = i;
    }
    *out = q->jobs[best];
    q->jobs[best] = q->jobs[q->count - 1];
    q->count--;
    return true;
}

#endif /* TOTK_XLATE_POOL_H */
