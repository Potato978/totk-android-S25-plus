#ifndef TOTK_AUDIO_SLEW_H
#define TOTK_AUDIO_SLEW_H

typedef struct {
    double target_prefill_ms;
    double kp;
    double ki;
    double max_slew; /* e.g., 0.004 (+/- 0.4% inaudible pitch/rate slew) */
    double integral;
    double last_ratio;
} totk_audio_slew_t;

static inline void totk_audio_slew_init(totk_audio_slew_t *s, double target_ms) {
    s->target_prefill_ms = target_ms > 0.0 ? target_ms : 16.0;
    s->kp = 0.012;
    s->ki = 0.00005;
    s->max_slew = 0.004;
    s->integral = 0.0;
    s->last_ratio = 1.0;
}

/* Returns playback resample ratio in [1.0 - max_slew, 1.0 + max_slew] with anti-windup. */
static inline double totk_audio_slew_step(totk_audio_slew_t *s, double current_fill_ms) {
    double err = current_fill_ms - s->target_prefill_ms;
    double p = s->kp * err;
    double next_i = s->integral + s->ki * err;
    double raw = p + next_i;
    if (raw > s->max_slew) {
        raw = s->max_slew;
        if (err < 0.0) s->integral = next_i;
    } else if (raw < -s->max_slew) {
        raw = -s->max_slew;
        if (err > 0.0) s->integral = next_i;
    } else {
        s->integral = next_i;
    }
    s->last_ratio = 1.0 + raw;
    return s->last_ratio;
}

#endif /* TOTK_AUDIO_SLEW_H */
