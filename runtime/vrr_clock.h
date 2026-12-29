#pragma once
#include <stdbool.h>
#include <stdint.h>

#define VRR_INTERVAL_NS (1000000000LL / 120)

// 120 Hz render ceiling. Keep the game's 60 Hz logic separate from presentation.
// Phase is the distance to the newest simulated pose, in billionths of a tick.
typedef struct {
    uint64_t last;
    int64_t previous_interval, phase, residual;
} VrrClock;

static inline bool vrr_sample(VrrClock *c, uint64_t now, float *lead) {
    if (!c->previous_interval || now <= c->last || now - c->last >= 100000000) {
        *c = (VrrClock){now, VRR_INTERVAL_NS, -500000000, 0};
        *lead = -0.5f;
        return true;
    }
    // A simulation draw and a draw-only pass have different costs. Average
    // the last two intervals so this difference doesn't produce a visible
    // fast/slow beat. The sum follows the monotonic clock without drift.
    int64_t interval = (int64_t)(now - c->last);
    int64_t advance = (interval + c->previous_interval) * 30 + c->residual;
    // At the ceiling keep an exact half step through sub-millisecond thread
    // jitter. Retain this offset (at most 0.25 ms), never round it away.
    const int64_t tolerance = 250000 * 60;
    c->residual = advance - 500000000;
    if (c->residual > tolerance) c->residual = tolerance;
    if (c->residual < -tolerance) c->residual = -tolerance;
    c->phase += advance - c->residual;
    c->last = now;
    c->previous_interval = interval;
    bool update = c->phase > 0;
    if (update) c->phase -= 1000000000;
    // Retire short debts on later frames without extrapolating, advancing
    // at most one simulation tick and sampling input only on such a tick.
    if (c->phase > 1000000000) c->phase = 1000000000;
    *lead = c->phase >= 0 ? 0.0f : (float)c->phase * 1.e-9f;
    return update;
}

// A missed deadline shifts the time origin. Never wait for the next whole
// vsync or shorten a subsequent frame to make up for a missed refresh.
static inline uint64_t vrr_deadline(uint64_t last, uint64_t now) {
    uint64_t due = last + VRR_INTERVAL_NS;
    return last && now >= last && due > now ? due : now;
}
