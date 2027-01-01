#include "shadow_near.h"
// The game has one map for all of the sun's shadows (New Donk City: 2048 x 2048), bent so that what is near the camera gets
// most of it. How much depends on where the camera looks: level, a texel near Mario is a finger wide; steeply down, nothing
// can be bent and it is as wide as his hat. With a longer Shadow distance it is four times that, and the same shadow
// turned from sharp to a blot when the camera moved a little.
// So what is around the camera has a map of its own, always of the same size: RADIUS to each side, seen straight along the
// sun, its texels fixed to the ground. It is the lower half of the game's map, made twice as high (textures.c). Each draw
// into the game's map is drawn into it once more with this map's matrix in the place of the game's (exec.c draw_), and
// where the map is read (translate.c nearShadow) what lies in it is looked up there, fading over to the game's at its rim.
// Only with a longer Shadow distance than the Switch's. ODYSSEY_SHADOW_NEAR=0: off.
#ifndef __APPLE__
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../settings.h"

static const float RADIUS = 4000, DEPTH = 20000;  // (game units, 100 to a metre; DEPTH: towards the sun and away from it)
static float view[12], light[SHADOW_ENV_FLOATS], near_vp[16], to_near[16];
static bool have_view, have_light;
static uint64_t light_frame;

bool vk_shadow_near_enabled(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ODYSSEY_SHADOW_NEAR"); on = !e || !*e || atoi(e) != 0; }
    return on && g_settings.shadow_distance > 0 && !g_settings.stereo_mode && !g_settings.frame_interp;
}

bool vk_shadow_near_wanted(const NvnTexture *t) {
    return vk_shadow_near_enabled() && t->width >= 2048 && (t->target == 1 || t->depth <= 1);
}

void vk_shadow_near_camera(const float v[12]) { memcpy(view, v, sizeof view), have_view = true; }

static bool invert(const double m[16], double out[16]) {  // (Gauss-Jordan with pivots)
    double a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : j - 4 == i;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int i = c + 1; i < 4; i++) if (fabs(a[i][c]) > fabs(a[p][c])) p = i;
        if (fabs(a[p][c]) < 1e-30) return false;
        for (int j = 0; j < 8; j++) { double t = a[c][j]; a[c][j] = a[p][j], a[p][j] = t; }
        double d = a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] /= d;
        for (int i = 0; i < 4; i++) {
            double f = a[i][c];
            if (i != c) for (int j = 0; j < 8; j++) a[i][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 16; i++) out[i] = a[i / 4][4 + i % 4];
    return true;
}
static void multiply(const double a[16], const double b[16], double out[16]) {
    double r[16];
    for (int i = 0; i < 16; i++) {
        r[i] = 0;
        for (int k = 0; k < 4; k++) r[i] += a[i / 4 * 4 + k] * b[k * 4 + i % 4];
    }
    memcpy(out, r, sizeof r);
}
static double dot(const double *a, const double *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void cross(const double *a, const double *b, double *o) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
}
static bool project(const double m[16], const double c[3], const double d[3], double k, double out[3]) {  // c + d * k
    double p[4] = {c[0] + d[0] * k, c[1] + d[1] * k, c[2] + d[2] * k, 1}, q[4];
    for (int i = 0; i < 4; i++) q[i] = dot(m + i * 4, p) + m[i * 4 + 3];
    for (int i = 0; i < 3; i++) out[i] = q[i] / q[3];
    return q[3] > 0;
}

static bool place(bool minus_one, bool flip_y, uint32_t texels) {
    double m[16], far_inv[16], x[3], y[3], z[3], c[3], p0[3], p1[3], p2[3];
    for (int i = 0; i < 16; i++) m[i] = light[24 + i];
    for (int i = 0; i < 3; i++) z[i] = light[8 + i];  // (the light's view: its third row lies along the sun's rays)
    double n = sqrt(dot(z, z));
    if (!(fabs(n - 1) < 0.01) || !invert(m, far_inv)) return false;
    for (int i = 0; i < 3; i++)  // the camera, and a good half of the radius ahead of it
        c[i] = -(view[i] * view[3] + view[4 + i] * view[7] + view[8 + i] * view[11]) - view[8 + i] * RADIUS * 0.6;
    const double none[3] = {0};
    if (!project(m, c, none, 0, p0) || !project(m, c, z, 100, p1)) return false;
    if (p1[2] > p0[2]) for (int i = 0; i < 3; i++) z[i] = -z[i];  // (z: towards the sun)
    const double up[3] = {0, 0, 1}, side[3] = {1, 0, 0};
    cross(fabs(z[2]) < 0.9 ? up : side, z, x);
    n = sqrt(dot(x, x));
    for (int i = 0; i < 3; i++) x[i] /= n;
    cross(z, x, y);
    // (as the game's map sees it, not mirrored: the draws leave out faces by their winding)
    if (!project(m, c, x, 100, p1) || !project(m, c, y, 100, p2)) return false;
    if ((p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0]) < 0) for (int i = 0; i < 3; i++) x[i] = -x[i];
    double texel = 2 * RADIUS / texels, cx = floor(dot(x, c) / texel) * texel, cy = floor(dot(y, c) / texel) * texel;
    double cz = floor(dot(z, c) / 256) * 256, zk = minus_one ? 1 / DEPTH : 0.5 / DEPTH;
    double near_m[16] = {x[0] / RADIUS, x[1] / RADIUS, x[2] / RADIUS, -cx / RADIUS,
                         y[0] / RADIUS, y[1] / RADIUS, y[2] / RADIUS, -cy / RADIUS,
                         -z[0] * zk, -z[1] * zk, -z[2] * zk, cz * zk + (minus_one ? 0 : 0.5), 0, 0, 0, 1};
    // From a place in the game's map (u, v, depth) to the same in this one
    double s = flip_y ? -1 : 1;
    double to_clip[16] = {2, 0, 0, -1, 0, -2 * s, 0, s, 0, 0, minus_one ? 2 : 1, minus_one ? -1 : 0, 0, 0, 0, 1};
    double to_uv[16] = {0.5, 0, 0, 0.5, 0, -0.5 * s, 0, 0.5, 0, 0, minus_one ? 0.5 : 1, minus_one ? 0.5 : 0, 0, 0, 0, 1};
    double t[16];
    multiply(far_inv, to_clip, t);
    multiply(near_m, t, t);
    multiply(to_uv, t, t);
    double most = 0;
    for (int i = 0; i < 16; i++) most = fmax(most, fabs(t[i]));  // (divided by w in the end: any factor will do)
    for (int i = 0; i < 16; i++) near_vp[i] = (float)near_m[i], to_near[i] = (float)(t[i] / most);
    return true;
}

bool vk_shadow_near_light(const float env[SHADOW_ENV_FLOATS], bool minus_one, bool flip_y, uint32_t texels, const float **near16, bool *changed) {
    extern uint64_t renderer_present_count(void);
    *near16 = near_vp;
    *changed = memcmp(light, env, sizeof light) != 0 || !have_light;
    if (!*changed) { light_frame = renderer_present_count(); return true; }
    memcpy(light, env, sizeof light);
    have_light = have_view && vk_shadow_near_enabled() && place(minus_one, flip_y, texels);
    light_frame = renderer_present_count();
    return have_light;
}

void vk_shadow_near_params(float rows[5][4], float quality, float reach, bool soft) {
    extern uint64_t renderer_present_count(void);
    memset(rows, 0, 5 * sizeof rows[0]);
    bool on = have_light && light_frame + 2 >= renderer_present_count() && vk_shadow_near_enabled();
    float texel = 2 * RADIUS / (2048 * quality);
    rows[0][0] = on, rows[0][1] = fmaxf(3 / texel, 1);             // (the soft edge: 3 cm to each side)
    rows[0][2] = 2 * fmaxf(quality / reach, 1), rows[0][3] = soft;  // (the game's map: translate.c softShadow)
    if (on) memcpy(rows[1], to_near, sizeof to_near);
}
#endif
