#ifndef TOTK_THERMAL_DRS_H
#define TOTK_THERMAL_DRS_H

#include <stdint.h>

typedef enum {
    TOTK_THERM_TIER_FULL = 0,     /* Headroom < 0.78: 100% DRS, 100% shadows */
    TOTK_THERM_TIER_BALANCED = 1, /* Headroom 0.78..0.90: 85% DRS, 75% shadows */
    TOTK_THERM_TIER_COOL = 2      /* Headroom >= 0.90: 72% DRS, 50% shadows */
} totk_thermal_tier_t;

typedef struct {
    totk_thermal_tier_t tier;
    float               drs_scale;
    float               shadow_scale;
    uint32_t            cooldown_frames;
} totk_thermal_drs_t;

static inline void totk_thermal_drs_init(totk_thermal_drs_t *d) {
    d->tier = TOTK_THERM_TIER_FULL;
    d->drs_scale = 1.0f;
    d->shadow_scale = 1.0f;
    d->cooldown_frames = 0;
}

/* Uses PowerManager.getThermalHeadroom(10) with hysteresis to prevent oscillation. */
static inline void totk_thermal_drs_update(totk_thermal_drs_t *d, float headroom) {
    if (d->cooldown_frames > 0) {
        d->cooldown_frames--;
        return;
    }
    totk_thermal_tier_t next = d->tier;
    if (d->tier == TOTK_THERM_TIER_FULL) {
        if (headroom >= 0.90f) next = TOTK_THERM_TIER_COOL;
        else if (headroom >= 0.78f) next = TOTK_THERM_TIER_BALANCED;
    } else if (d->tier == TOTK_THERM_TIER_BALANCED) {
        if (headroom >= 0.90f) next = TOTK_THERM_TIER_COOL;
        else if (headroom <= 0.72f) next = TOTK_THERM_TIER_FULL;
    } else {
        if (headroom <= 0.82f) next = TOTK_THERM_TIER_BALANCED;
    }
    if (next != d->tier) {
        d->tier = next;
        d->cooldown_frames = 120; /* ~2s at 60 fps */
        if (next == TOTK_THERM_TIER_FULL) { d->drs_scale = 1.00f; d->shadow_scale = 1.00f; }
        else if (next == TOTK_THERM_TIER_BALANCED) { d->drs_scale = 0.85f; d->shadow_scale = 0.75f; }
        else { d->drs_scale = 0.72f; d->shadow_scale = 0.50f; }
    }
}

#endif /* TOTK_THERMAL_DRS_H */
