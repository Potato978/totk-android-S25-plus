/* Gentle +/-0.4% anti-windup PI slew controller for AAudio real-time ring consumption.
 * Smoothly nudges consumption step in [0.996, 1.004] toward the target prefill level,
 * preventing underrun crackles and gradual USB-C / Bluetooth XR DAC A/V drift under
 * variable 40-60 fps load with zero allocations in the real-time audio callback. */
#pragma once
#include <stdint.h>
#include <stdlib.h>

typedef struct totk_audio_slew {
    double integ;    /* anti-windup integrator state */
    double frac;     /* fractional sample phase in [0.0, 1.0) */
    double ratio;    /* last applied consumption ratio in [0.996, 1.004] */
    int initialized; /* -1 = disabled, 0 = unset, 1 = enabled */
} totk_audio_slew;

static inline int totk_audio_slew_enabled(totk_audio_slew *s) {
    if (s->initialized == 0) {
        const char *e = getenv("TOTK_AUDIO_SLEW");
        s->initialized = (e && atoi(e) == 1) ? 1 : -1;
        s->ratio = 1.0;
        s->integ = 0.0;
        s->frac = 0.0;
    }
    return s->initialized > 0;
}

static inline void totk_audio_slew_reset(totk_audio_slew *s) {
    s->integ = 0.0;
    s->frac = 0.0;
    s->ratio = 1.0;
}

/* Compute next consumption ratio in [0.996, 1.004] given current ring fill `have`
 * and target `target` (typically prefill + 0.5 * device_frames). */
static inline double totk_audio_slew_step(totk_audio_slew *s, uint64_t have, uint64_t target) {
    if (target == 0) return 1.0;
    /* Normalized fill error: positive = buffer fuller than target -> consume slightly faster */
    double err = ((double)have - (double)target) / (double)target;
    if (err > 1.0) err = 1.0;
    if (err < -1.0) err = -1.0;
    /* Deadband of +/-3% around target to avoid unnecessary resampling when locked */
    if (err > -0.03 && err < 0.03) {
        s->integ *= 0.98;
        s->ratio = 1.0 + s->integ;
        if (s->ratio > 1.004) s->ratio = 1.004;
        if (s->ratio < 0.996) s->ratio = 0.996;
        return s->ratio;
    }
    const double kp = 0.0025;
    const double ki = 0.00012;
    const double max_slew = 0.004; /* +/- 0.4% (~7 cents max, inaudible) */
    double p = kp * err;
    double next_i = s->integ + ki * err;
    /* Anti-windup: clamp integrator and only integrate away from saturation */
    if (next_i > max_slew * 0.5) next_i = max_slew * 0.5;
    if (next_i < -max_slew * 0.5) next_i = -max_slew * 0.5;
    double raw = p + next_i;
    if ((raw > max_slew && err > 0.0) || (raw < -max_slew && err < 0.0)) {
        /* Saturated: hold integrator */
    } else {
        s->integ = next_i;
    }
    double delta = p + s->integ;
    if (delta > max_slew) delta = max_slew;
    if (delta < -max_slew) delta = -max_slew;
    s->ratio = 1.0 + delta;
    return s->ratio;
}
