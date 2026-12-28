#pragma once
#include <stdbool.h>
#include <stdint.h>

// Valve Deck state, interface 2. Convert to SDL axes (+right, +up, +toward player)
// and units so calibration and motion history use the same path as SDL sensors.
typedef struct {
    uint32_t packet;
    uint64_t ns;
    float accel[3], gyro[3];
} DeckSample;

static inline int deck_axis(const unsigned char *p) {
    return (int16_t)(p[0] | p[1] << 8);
}

static inline bool deck_decode(DeckSample *s, const unsigned char *p, int len) {
    if (len != 64 || p[0] != 1 || p[1] || p[2] != 9) return false;
    uint32_t packet = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24;
    uint32_t delta = packet - s->packet;
    if (s->ns && !delta) return false;
    // At 250 Hz several reports can arrive in one UI iteration. Keep their spacing.
    s->ns += 4000000ull * (s->ns && delta <= 250 ? delta : 1);
    s->packet = packet;
    const float a = 9.80665f / 16384, g = 34.906585f / 32768; // +/-2 g and +/-2000 deg/s
    s->accel[0] = deck_axis(p + 24) * a;
    s->accel[1] = deck_axis(p + 28) * a;
    s->accel[2] = -deck_axis(p + 26) * a;
    s->gyro[0] = deck_axis(p + 30) * g;
    s->gyro[1] = deck_axis(p + 34) * g;
    s->gyro[2] = -deck_axis(p + 32) * g;
    return true;
}
