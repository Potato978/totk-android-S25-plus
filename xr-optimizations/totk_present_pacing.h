#ifndef TOTK_PRESENT_PACING_H
#define TOTK_PRESENT_PACING_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int64_t  refresh_period_ns;   /* 16666667 (60Hz) or 8333333 (120Hz) */
    int64_t  target_period_ns;    /* 16666667 (60fps) or 25000000 (40fps) */
    int64_t  guard_ns;            /* TOTK_PRESENT_GUARD_NS (default 0) */
    bool     floor_minus_1ns;     /* TOTK_PRESENT_FLOOR_NS=1 */
    bool     dedupe_half_refresh; /* TOTK_PRESENT_DEDUPE=1 */
    int64_t  last_present_ns;
    uint64_t dedupe_bumps;
    uint64_t floor_clamps;
} totk_present_pacer_t;

static inline void totk_present_pacer_init(totk_present_pacer_t *p,
                                           int64_t refresh_period_ns,
                                           int64_t target_period_ns,
                                           int64_t guard_ns,
                                           bool floor_minus_1ns,
                                           bool dedupe_half_refresh) {
    p->refresh_period_ns   = refresh_period_ns > 0 ? refresh_period_ns : 16666667LL;
    p->target_period_ns    = target_period_ns  > 0 ? target_period_ns  : p->refresh_period_ns;
    p->guard_ns            = guard_ns;
    p->floor_minus_1ns     = floor_minus_1ns;
    p->dedupe_half_refresh = dedupe_half_refresh;
    p->last_present_ns     = 0;
    p->dedupe_bumps        = 0;
    p->floor_clamps        = 0;
}

static inline int64_t totk_present_pacer_next(totk_present_pacer_t *p,
                                              int64_t now_ns,
                                              int64_t next_vsync_ns) {
    int64_t desired = (p->last_present_ns == 0)
        ? next_vsync_ns
        : (p->last_present_ns + p->target_period_ns);

    int64_t min_allowed = now_ns + p->guard_ns;
    if (desired < min_allowed) {
        int64_t delta = min_allowed - next_vsync_ns;
        desired = (delta <= 0)
            ? next_vsync_ns
            : next_vsync_ns + ((delta + p->refresh_period_ns - 1) / p->refresh_period_ns) * p->refresh_period_ns;
    }

    if (p->floor_minus_1ns && p->last_present_ns > 0) {
        int64_t floor_ts = p->last_present_ns + (p->target_period_ns - 1LL);
        if (desired < floor_ts) { desired = floor_ts; p->floor_clamps++; }
    }

    if (p->dedupe_half_refresh && p->last_present_ns > 0) {
        if ((desired - p->last_present_ns) < (p->refresh_period_ns / 2LL)) {
            desired = p->last_present_ns + p->refresh_period_ns;
            p->dedupe_bumps++;
        }
    }

    p->last_present_ns = desired;
    return desired;
}
#endif
