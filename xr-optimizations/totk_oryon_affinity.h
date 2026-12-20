#ifndef TOTK_ORYON_AFFINITY_H
#define TOTK_ORYON_AFFINITY_H

#include <stddef.h>
#include <stdint.h>

#define TOTK_MAX_CPUS 16

typedef struct {
    uint32_t max_freq_khz[TOTK_MAX_CPUS];
    uint32_t cpu_count;
    uint64_t prime_mask; /* Highest-frequency Oryon Prime cluster (e.g., 2x 4.47 GHz) */
    uint64_t perf_mask;  /* Secondary Performance cluster (e.g., 6x 3.53 GHz) */
    uint64_t eff_mask;   /* Optional Efficiency cluster on 3-tier SoCs (e.g., 8 Gen 2) */
} totk_cpu_topology_t;

/* Classifies 2-tier (SM8750 Oryon) or 3-tier (SM8550/SM8650) Android SoCs by max clock. */
static inline void totk_classify_cpu_tiers(totk_cpu_topology_t *topo) {
    topo->prime_mask = 0;
    topo->perf_mask = 0;
    topo->eff_mask = 0;
    if (topo->cpu_count == 0 || topo->cpu_count > TOTK_MAX_CPUS) return;

    uint32_t max_f = 0, min_f = UINT32_MAX;
    for (uint32_t i = 0; i < topo->cpu_count; ++i) {
        if (topo->max_freq_khz[i] > max_f) max_f = topo->max_freq_khz[i];
        if (topo->max_freq_khz[i] < min_f) min_f = topo->max_freq_khz[i];
    }
    if (max_f == min_f) {
        for (uint32_t i = 0; i < topo->cpu_count; ++i) topo->prime_mask |= (1ULL << i);
        return;
    }

    uint32_t mid_f = 0;
    for (uint32_t i = 0; i < topo->cpu_count; ++i) {
        uint32_t f = topo->max_freq_khz[i];
        if (f < max_f && f > min_f) mid_f = f;
    }

    for (uint32_t i = 0; i < topo->cpu_count; ++i) {
        uint32_t f = topo->max_freq_khz[i];
        if (f == max_f) {
            topo->prime_mask |= (1ULL << i);
        } else if (mid_f > 0 && f == min_f) {
            topo->eff_mask |= (1ULL << i);
        } else {
            topo->perf_mask |= (1ULL << i);
        }
    }
}

#endif /* TOTK_ORYON_AFFINITY_H */
