// The game's HD rumble for a Switch Pro Controller over SDL's own driver (#398): SDL_RumbleGamepad has one fixed pair of
// frequencies for both grips, but SDL_SendGamepadEffect passes a whole rumble report on, and that holds each grip's two
// bands as the Switch sends them. The encoding: dekuNukem/Nintendo_Switch_Reverse_Engineering, rumble_data_table.md.
// Checked without a controller by tests/switch_rumble_test.c.
#pragma once
#include <math.h>
#include <stdint.h>

#define SWITCH_RUMBLE_REPORT 10  // (SDL's SwitchCommonOutputPacket_t: report id, number, 4 bytes a grip)

// an amplitude 0..1 as the table's 0..100: 4 steps an octave up to 0.115, 16 to 0.23, 32 from there
static inline unsigned switch_rumble_amp(float a) {
    if (!(a > 0.0075f)) return 0;
    if (a > 1) a = 1;
    float e = a >= 0.23f ? log2f(a * 8.7f) * 32 : a >= 0.115f ? log2f(a * 17) * 16 : 1 + 4 * log2f(a * 100);
    long n = lroundf(e);
    return n < 1 ? 1 : n > 100 ? 100 : (unsigned)n;
}
// (a frequency's place in the table: 32 steps an octave from 10 Hz)
static inline long switch_rumble_freq(float hz, float least, float most) {
    return lroundf(log2f((hz > least ? hz < most ? hz : most : least) / 10) * 32);
}
// v: the low band's amplitude and frequency, the high band's; out: a grip's 4 bytes
static inline void switch_rumble_side(const float v[4], uint8_t out[4]) {
    unsigned la = switch_rumble_amp(v[0]), ha = switch_rumble_amp(v[2]);
    if (!la && !ha) { out[0] = 0x00, out[1] = 0x01, out[2] = 0x40, out[3] = 0x40; return; }  // (the neutral value)
    unsigned hf = (unsigned)(switch_rumble_freq(v[3], 81.75f, 1252.57f) - 0x60) * 4;
    unsigned lf = (unsigned)(switch_rumble_freq(v[1], 40.88f, 626.29f) - 0x40);
    out[0] = (uint8_t)hf;
    out[1] = (uint8_t)(ha * 2 | (hf >> 8 & 1));
    out[2] = (uint8_t)((lf & 0x7f) | (la & 1) << 7);
    out[3] = (uint8_t)(0x40 + la / 2);
}
static inline void switch_rumble_report(const float v[2][4], uint8_t out[SWITCH_RUMBLE_REPORT]) {
    out[0] = 0x10, out[1] = 0;  // (k_eSwitchOutputReportIDs_Rumble; the number is SDL's)
    switch_rumble_side(v[0], out + 2);
    switch_rumble_side(v[1], out + 6);
}
