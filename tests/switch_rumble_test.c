// gcc -Iruntime tests/switch_rumble_test.c -lm && ./a.out : hle/switch_rumble.h against the published table's own rows
#include <stdio.h>
#include <string.h>
#include "hle/switch_rumble.h"
static int bad;
static void is(const char *what, const uint8_t *got, uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    uint8_t want[4] = {a, b, c, d};
    if (!memcmp(got, want, 4)) return;
    printf("FAIL %s: %02x %02x %02x %02x, wanted %02x %02x %02x %02x\n", what, got[0], got[1], got[2], got[3], a, b, c, d);
    bad++;
}
int main(void) {
    uint8_t o[4], r[SWITCH_RUMBLE_REPORT];
    switch_rumble_side((float[4]){0, 160, 0, 320}, o);
    is("silence", o, 0x00, 0x01, 0x40, 0x40);
    switch_rumble_side((float[4]){1.0f, 160, 1.0f, 320}, o);   // (320 Hz: 0x0100, 160 Hz: 0x40; 1.0: 0xc8 and 0x0072)
    is("full", o, 0x00, 0xc9, 0x40, 0x72);
    switch_rumble_side((float[4]){0, 160, 1.0f, 1252.57f}, o);  // (the highest: 0x01fc)
    is("high only", o, 0xfc, 0xc9, 0x40, 0x40);
    switch_rumble_side((float[4]){1.0f, 40.88f, 0, 320}, o);    // (the lowest: 0x01)
    is("low only", o, 0x00, 0x01, 0x01, 0x72);
    for (float f = 1; f < 3000; f *= 1.1f)
        for (float a = 0; a <= 1.2f; a += 0.01f) {
            switch_rumble_side((float[4]){a, f, a, f}, o);
            if ((o[1] & 0xfe) > 0xc8 || (o[3] & 0x7f) > 0x72 || (o[3] & 0x7f) < 0x40) { printf("FAIL range %f %f\n", a, f); return 1; }
        }
    for (float a = 0, was = 0; a <= 1; a += 0.001f) {
        float e = (float)switch_rumble_amp(a);
        if (e < was) { printf("FAIL not rising at %f\n", a); bad++; break; }
        was = e;
    }
    static const struct { float a; unsigned n; } rows[] = {{0.010f, 1}, {0.020f, 5}, {0.047f, 10}, {0.112f, 15}, {0.123f, 17}, {0.230f, 32}, {1.0f, 100}};
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++)
        if (switch_rumble_amp(rows[i].a) != rows[i].n) printf("FAIL amplitude %.3f: %u, wanted %u\n", rows[i].a, switch_rumble_amp(rows[i].a), rows[i].n), bad++;
    switch_rumble_report((const float[2][4]){{1, 160, 1, 320}, {0, 160, 0, 320}}, r);
    is("right grip", r + 6, 0x00, 0x01, 0x40, 0x40);
    printf("%s\n", bad ? "failed" : "switch_rumble: ok");
    return bad != 0;
}
