// cc -std=c11 -Wall -Wextra -Werror tests/vrr_clock_test.c -lm -o /tmp/vrr-test
// Synthetic monotonic timestamps. No display, driver or game files required.
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../runtime/vrr_clock.h"

static double interval_ns(int hz, int frame) {
    if (hz > 0) return 1.e9 / hz;
    switch (hz) {
    case 0: return 1.e9 / (frame % 300 < 150 ? 120 : 73);
    case -1: return frame % 2 ? 8333333 : 11666667;  // draw only / update + draw
    case -2: return frame % 407 == 400 ? 36000000 : 8333333;
    case -3: return 1.e9 / (95 + 25 * cos(frame / 37.0));
    default: return 1.e9 / (110 + 10 * sin(frame * .01));
    }
}

static void cadence(int hz) {
    VrrClock c = {0};
    uint64_t now = 10000000000ull, start = now;
    float lead;
    assert(vrr_sample(&c, now, &lead) && lead == -0.5f);
    unsigned ticks = 0;
    double pose = lead, drift = 0, error = 0;
    for (int i = 1; i <= 36000; i++) {
        uint64_t dt = (uint64_t)llround(interval_ns(hz, i));
        now += dt;
        bool tick = vrr_sample(&c, now, &lead);
        ticks += tick;
        double elapsed = (now - start) * 1.e-9;
        double next = ticks + (double)lead;
        double motion_ms = (next - pose) * (1000.0 / 60);
        assert(lead >= -1 && lead <= 0 && next >= pose);
        if (hz == 120) assert(tick == (i % 2 == 0) && (lead == 0 || lead == -0.5f));
        if (hz >= 100) assert(motion_ms < 10.01 && motion_ms > 8.32);
        if (hz >= 60 && i > 16) assert(fabs(motion_ms - 1000.0 / hz) < .001);
        if (hz == -1 && i > 4) assert(fabs(motion_ms - 10.0) < .001);
        if (hz == -4 && i > 4) assert(fabs(motion_ms - dt * 1.e-6) < .05);
        drift = fmax(drift, fabs(ticks - elapsed * 60));
        error = fmax(error, fabs(next + 0.5 - elapsed * 60) * (1000.0 / 60));
        pose = next;
    }
    assert(drift < (hz == -2 ? 2.0 : 1.0));
    assert(error < (hz == -2 ? 22.0 : 4.5));
    double rate = ticks * 1.e9 / (now - start);
    assert(fabs(rate - 60) < .003);
    printf("%4d  %.4f Hz, max update drift %.3f ticks, max motion drift %.3f ms\n", hz, rate, drift, error);
    // Reset across loads, a stopped clock and a clock jumping backwards.
    assert(vrr_sample(&c, now + 100000000, &lead) && lead == -0.5f);
    assert(vrr_sample(&c, now + 100000000, &lead) && lead == -0.5f);
    assert(vrr_sample(&c, start, &lead) && lead == -0.5f);
}

// Change the render rate on every draw, even faster than the measured
// scene. The phase must keep up without ever reversing or gaining time.
static void variable_load(void) {
    VrrClock c = {0};
    float lead;
    uint64_t now = 350000000012300ull, start = now;
    uint32_t random = 0xb7038fd1u;
    assert(vrr_sample(&c, now, &lead));
    unsigned ticks = 0;
    double pose = lead;
    for (int i = 0; i < 1000000; i++) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        uint64_t dt = VRR_INTERVAL_NS + random % 2192983;  // 95 to 120 FPS
        now += dt;
        ticks += vrr_sample(&c, now, &lead);
        double next = ticks + (double)lead;
        double motion = (next - pose) * (1000.0 / 60);
        assert(lead >= -1 && lead <= 0 && next >= pose);
        assert(fabs(motion - dt * 1.e-6) < 1.4);
        assert(fabs((next + 0.5) * (1000.0 / 60) - (now - start) * 1.e-6) < 1.4);
        assert(fabs(ticks - (now - start) * 60.e-9) < 1.0);
        pose = next;
    }
}

int main(void) {
    variable_load();
    const int modes[] = {120, 119, 115, 110, 105, 100, 95, 90, 80, 75, 72, 63, 60, 0, -1, -2, -3, -4};
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; i++) cadence(modes[i]);

    uint64_t t = 10000000000ull;
    assert(vrr_deadline(0, t) == t);
    assert(vrr_deadline(t, t) == t + 8333333);
    assert(vrr_deadline(t, t + 2000000) == t + 8333333);
    assert(vrr_deadline(t, t + 9000000) == t + 9000000);
    assert(vrr_deadline(t, t + 11000000) == t + 11000000);
    assert(vrr_deadline(t + 11000000, t + 15000000) == t + 19333333);
    assert(vrr_deadline(t, t + 999000000) == t + 999000000);
    assert(vrr_deadline(t, t - 5000000) == t - 5000000);
    // A jittery CPU at a stable 120 Hz must not alternate fast and slow movement.
    VrrClock c = {0};
    float lead;
    assert(vrr_sample(&c, t, &lead));
    for (int i = 1; i <= 6000; i++) {
        uint64_t now = t + (uint64_t)i * 1000000000ull / 120 + (i * 7919u) % 190000;
        assert(vrr_sample(&c, now, &lead) == (i % 2 == 0));
        assert(lead == (i % 2 ? 0.0f : -0.5f));
    }
    return 0;
}
