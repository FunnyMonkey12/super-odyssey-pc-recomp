#include <assert.h>
#include <math.h>
#include "../runtime/hle/deck_motion.h"

int main(void) {
    DeckSample s = {0};
    unsigned char p[64] = {1, 0, 9, 60, 255, 255, 255, 255};
    assert(!deck_decode(&s, p, 63));
    p[2] = 8;
    assert(!deck_decode(&s, p, sizeof p));
    p[2] = 9;
    assert(deck_decode(&s, p, sizeof p));
    assert(s.ns == 4000000 && !s.accel[0] && !s.accel[1] && !s.accel[2]);
    assert(!deck_decode(&s, p, sizeof p));
    p[4] = p[5] = p[6] = p[7] = 0;
    p[25] = 0x40;
    p[27] = 0x80;
    p[29] = 0xc0;
    p[31] = 0x80;
    p[33] = 0x40;
    p[35] = 0x20;
    assert(deck_decode(&s, p, sizeof p));
    assert(s.ns == 8000000);
    assert(fabsf(s.accel[0] - 9.80665f) < .001f);
    assert(fabsf(s.accel[1] + 9.80665f) < .001f);
    assert(fabsf(s.accel[2] - 19.6133f) < .001f);
    assert(fabsf(s.gyro[0] + 34.90659f) < .001f);
    assert(fabsf(s.gyro[1] - 8.72665f) < .001f);
    assert(fabsf(s.gyro[2] + 17.45329f) < .001f);
    p[4] = 3;
    assert(deck_decode(&s, p, sizeof p) && s.ns == 20000000);
    p[4] = 0;
    assert(deck_decode(&s, p, sizeof p) && s.ns == 24000000);
}
