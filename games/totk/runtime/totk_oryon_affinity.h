/* Oryon / Snapdragon 8 Elite (SM8750: 6x 3.53 GHz perf + 2x 4.47 GHz prime) background core affinity.
 * Upstream's <60% capacity heuristic treats 79% (3530/4470) as homogeneous and leaves background workers
 * (totk-vmascan, totk-pcache, totk-seed-io, totk-xlate) unpinned on prime cores 6-7.
 * When TOTK_ORYON_BG_PIN=1 (set by s25_profile.h on SM8750), exclude the highest-tier prime cores
 * when a 2-tier all-big topology (>=4 perf cores + >=2 prime cores, low/high < 88%) is detected. */
#pragma once
#if defined(__linux__)
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline int totk_oryon_bg_pin_enabled(void) {
    const char *e = getenv("TOTK_ORYON_BG_PIN");
    return e && !strcmp(e, "1");
}

static inline int totk_oryon_background_select(const cpu_set_t *allowed,
                                               const unsigned capacity[CPU_SETSIZE],
                                               unsigned low, unsigned high,
                                               cpu_set_t *selected,
                                               const char **decision) {
    if (!totk_oryon_bg_pin_enabled()) return 0;
    if (!allowed || !capacity || !selected || low == 0 || low >= high) return 0;
    /* Require a genuine 2-tier prime/perf gap (e.g. 79% on SM8750 Oryon, < 88%). */
    if ((uint64_t)low * 100 >= (uint64_t)high * 88) return 0;
    cpu_set_t non_prime;
    CPU_ZERO(&non_prime);
    unsigned n_prime = 0, n_non_prime = 0;
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (!CPU_ISSET(cpu, allowed)) continue;
        if (capacity[cpu] >= high) {
            n_prime++;
        } else {
            CPU_SET(cpu, &non_prime);
            n_non_prime++;
        }
    }
    if (n_prime < 2 || n_non_prime < 4) return 0;
    *selected = non_prime;
    if (decision) *decision = "exclude-prime";
    return 1;
}
#endif
