// Recordings made and replayed while playing (Controls: "Record", "Replay"). A recording is what the game was given each
// time it read player 1's pad (buttons and both sticks, whatever they came from) and what the mouse turned the camera,
// with where Mario stood and where the camera looked when it began, and where he was in each tick. It is kept as
// recordings/<date> <time>.ride in the game's folder; Replay plays the newest one, or the one ODYSSEY_RIDE names.
//
// A replay first holds Mario at the recording's start for a second and a half (SETTLE ticks: he lands, the camera catches
// up), then gives the game the recorded input in place of the player's, tick by tick (odyssey_stage_ticks: the same at any
// frame rate); the follow camera is kept on its recorded way, and Mario as long as he is within a metre of his. Moving
// platforms, enemies, the crowd, a capture and a jump in progress are not put back, so a replay can still leave the
// recorded path: how far it did is said at its end.
// Not recorded: motion controls, player 2, the menus of the port.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SDL3/SDL.h>

#include "../rt.h"
#include "../input_bind.h"
#include "../odyssey_ride.h"

enum { SETTLE = 90, LET_GO = 300, MAX_TICKS = 60 * 60 * 10, POSE_BYTES = 0x40, STAGE_BYTES = 64 };
// (al::ActorPoseKeeperTQGSV, both builds: translation +8, rotation +0x14, gravity +0x24, scale +0x30, velocity +0x3c)

typedef struct {
    char magic[8];
    uint32_t ticks, polls;
    char stage[STAGE_BYTES];
    uint8_t pose[POSE_BYTES];
    float camera[4];  // the follow camera: angle, its speed, the angle up / down and where that is going
    uint32_t has_pose, has_camera;
    float end[3];
} Header;
typedef struct { float pos[3], mouse[2], camera[4]; uint32_t flags; } Tick;  // (flags: 1 the mouse turned, 2 it held the camera, 4 camera)
typedef struct { uint32_t tick; int32_t ax[4]; uint32_t pad; uint64_t buttons; } Poll;
static const char k_magic[8] = {'S', 'M', 'O', 'R', 'I', 'D', 'E', '1'};

static enum { IDLE, RECORDING, SETTLING, REPLAYING } state;
static _Atomic bool record_pressed, replay_pressed;
static Header head;
static Tick *ticks;
static Poll *polls;
static uint32_t npolls, cap_polls, cur, at;  // (at: the tick within the recording)
static uint64_t start_tick, last_tick, placed_tick;
static bool held;  // (not where the replay puts him)
static bool start_pose;  // (the first tick's pose still to be taken or put back)
static float worst;

extern uint64_t odyssey_stage_ticks(void);
extern bool odyssey_player_position(float p[3]);
extern const char *odyssey_stage_name(void);

void odyssey_ride_key(bool replay) { atomic_store(replay ? &replay_pressed : &record_pressed, true); }

static float distance(const float a[3], const float b[3]) {
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x * x + y * y + z * z);
}
static void drop(void) {
    free(ticks), free(polls);
    ticks = NULL, polls = NULL;
    npolls = cap_polls = 0;
    state = IDLE;
}

static void save(void) {
    char name[64], path[128];
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    strftime(name, sizeof name, "%Y-%m-%d %H-%M-%S", &tm);
    snprintf(path, sizeof path, "recordings/%s.ride", name);
    memcpy(head.magic, k_magic, sizeof k_magic);
    head.ticks = at + 1, head.polls = npolls;
    odyssey_player_position(head.end);
    SDL_CreateDirectory("recordings");
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(&head, sizeof head, 1, f) == 1 && fwrite(ticks, sizeof *ticks, head.ticks, f) == head.ticks &&
              fwrite(polls, sizeof *polls, npolls, f) == npolls;
    if (f && fclose(f)) ok = false;
    if (!ok && f) remove(path);
    const float *s = (const float *)head.pose;
    LOG("[ride] %s %s: %s, %u ticks, from %.0f %.0f %.0f to %.0f %.0f %.0f\n", path, ok ? "saved" : "could not be saved", head.stage,
        head.ticks, s[0], s[1], s[2], head.end[0], head.end[1], head.end[2]);
    menu_message(ok ? "Recording saved: %s" : "The recording could not be saved: %s", name);
    drop();
}

static bool newest(char *out, size_t size) {
    const char *e = getenv("ODYSSEY_RIDE");
    if (e && *e) return snprintf(out, size, "%s", e) < (int)size;
    int n = 0;
    char **names = SDL_GlobDirectory("recordings", "*.ride", 0, &n), *best = NULL;
    for (int i = 0; i < n; i++) if (!best || strcmp(names[i], best) > 0) best = names[i];  // (named by date and time)
    bool ok = best && snprintf(out, size, "recordings/%s", best) < (int)size;
    SDL_free(names);
    return ok;
}
static bool load(void) {
    char path[512];
    if (!newest(path, sizeof path)) { menu_message("There is no recording yet.", NULL); return false; }
    FILE *f = fopen(path, "rb");
    bool ok = f && fread(&head, sizeof head, 1, f) == 1 && !memcmp(head.magic, k_magic, sizeof k_magic) && head.ticks &&
              head.ticks <= MAX_TICKS && head.polls && head.polls <= MAX_TICKS * 16u && head.has_pose;
    if (ok) {
        head.stage[STAGE_BYTES - 1] = 0;
        ticks = malloc(head.ticks * sizeof *ticks), polls = malloc(head.polls * sizeof *polls);
        ok = ticks && polls && fread(ticks, sizeof *ticks, head.ticks, f) == head.ticks &&
             fread(polls, sizeof *polls, head.polls, f) == head.polls;
    }
    if (f) fclose(f);
    LOG("[ride] replay %s: %s\n", path, ok ? head.stage : "could not be read");
    const char *base = strrchr(path, '/');
    if (!ok) { menu_message("The recording could not be read: %s", base ? base + 1 : path); drop(); return false; }
    if (strcmp(head.stage, odyssey_stage_name())) {
        menu_message("This recording belongs to another place: %s", head.stage);
        drop();
        return false;
    }
    npolls = head.polls;
    return true;
}

// The buttons, looked at when the game reads the pad in a new tick
static void keys(uint64_t tick) {
    bool record = atomic_exchange(&record_pressed, false), replay = atomic_exchange(&replay_pressed, false);
    if (!record && !replay) return;
    if (state == RECORDING) { save(); return; }
    if (state != IDLE) { LOG("[ride] replay stopped\n"); menu_message("Replay stopped", NULL); drop(); return; }
    float p[3];
    if (!odyssey_player_position(p)) return;  // (no Mario here: the title screen, a cutscene)
    if (replay) {
        if (!load()) return;
        state = SETTLING;
        start_tick = placed_tick = tick, held = false;
        return;
    }
    memset(&head, 0, sizeof head);
    snprintf(head.stage, sizeof head.stage, "%s", odyssey_stage_name());
    ticks = calloc(MAX_TICKS, sizeof *ticks);  // (its pages are taken as they fill)
    if (!ticks) return;
    state = RECORDING;
    start_tick = tick, start_pose = true;
    menu_message("Recording. The same button stops it.", NULL);
}

static void replay_done(void) {
    float p[3];
    char far[32] = "?";
    if (odyssey_player_position(p)) snprintf(far, sizeof far, "%.1f m", distance(p, head.end) / 100);
    LOG("[ride] replay done: %s from the recorded end, at most %.2f m off on the way\n", far, worst / 100);
    menu_message("Replay finished, %s from where the recording ended", far);
    drop();
}

// Mario keeps the way he faces whatever his pose is set to: the stick turns him to the recorded way (its direction is seen
// from the camera, which looks along its angle + 180 degrees), while he is held in his place.
static void face(int32_t ax[4]) {
    if (!head.has_camera) return;
    const float *q = (const float *)(head.pose + 0xc);
    float x = 2 * (q[0] * q[2] + q[3] * q[1]), z = 1 - 2 * (q[0] * q[0] + q[1] * q[1]), n = sqrtf(x * x + z * z);
    if (n < 0.1f) return;
    float a = (head.camera[0] + 180) * 0.01745329f, fx = sinf(a), fz = cosf(a);
    ax[0] = (int32_t)((fx * z - fz * x) / n * 32767), ax[1] = (int32_t)((fx * x + fz * z) / n * 32767);
}

void odyssey_ride_poll(uint64_t *b, int32_t ax[4]) {
    uint64_t tick = odyssey_stage_ticks();
    if (!tick) return;
    if (tick != last_tick) {
        last_tick = tick;
        keys(tick);
        float p[3];
        if (state == SETTLING && (tick - start_tick == 3 || tick - start_tick == 4)) {
            // (hanging on a ledge or a pole, or in a capture, the game keeps him where he is: ZL lets go of a ledge and
            // of a capture, a jump of a pole)
            held = tick - placed_tick < LET_GO &&
                   (!odyssey_player_position(p) || distance(p, (const float *)head.pose) > 100);
            if (held) start_tick = tick - 3;
        }
        if (state == SETTLING && tick - start_tick >= SETTLE) {
            if (!odyssey_player_position(p) || distance(p, (const float *)head.pose) > 100) {
                LOG("[ride] Mario is not at the recording's start\n");
                menu_message("Mario could not be put where the recording starts.", NULL);
                drop();
                return;
            }
            state = REPLAYING;
            start_tick = tick, cur = 0, worst = 0;
            start_pose = true;
        }
        if (state == RECORDING || state == REPLAYING) {
            at = (uint32_t)(tick - start_tick);
            if (state == RECORDING && at >= MAX_TICKS) { at = MAX_TICKS - 1; save(); return; }
            if (state == REPLAYING && at >= head.ticks) { replay_done(); return; }
            if (at && odyssey_player_position(p)) {  // (where the tick before left him)
                if (state == RECORDING) memcpy(ticks[at].pos, p, sizeof p);
                else {
                    float off = distance(p, ticks[at].pos);
                    if (off > 100 && worst <= 100)
                        LOG("[ride] tick %u of %u: left the recorded path (at %.0f %.0f %.0f, recorded %.0f %.0f %.0f)\n", at, head.ticks,
                            p[0], p[1], p[2], ticks[at].pos[0], ticks[at].pos[1], ticks[at].pos[2]);
                    worst = fmaxf(worst, off);
                }
            }
        }
    }
    if (state == RECORDING) {
        if (npolls == cap_polls) {
            uint32_t n = cap_polls ? cap_polls * 2 : 4096;
            Poll *more = realloc(polls, n * sizeof *polls);
            if (!more) { save(); return; }
            polls = more, cap_polls = n;
        }
        polls[npolls++] = (Poll){.tick = at, .ax = {ax[0], ax[1], ax[2], ax[3]}, .buttons = *b};
    } else if (state != IDLE) {
        *b = 0, ax[0] = ax[1] = ax[2] = ax[3] = 0;
        if (state == SETTLING) {
            uint64_t t = last_tick - placed_tick;
            if (held && t % 30 < 6) *b = 1ull << (t / 30 % 2 ? BIND_B : BIND_ZL);
            if (last_tick - start_tick > 10 && last_tick - start_tick < 40) face(ax);
            return;
        }
        // (the reads of a tick in their order; more of them than were recorded get its last)
        while (cur < npolls && polls[cur].tick < at) cur++;
        if (cur >= npolls || polls[cur].tick != at) return;
        *b = polls[cur].buttons;
        memcpy(ax, polls[cur].ax, sizeof polls[cur].ax);
        if (cur + 1 < npolls && polls[cur + 1].tick == at) cur++;
    }
}

void odyssey_ride_player(uint8_t *pose) {
    float *pos = (float *)(pose + 8);
    if (state == RECORDING && start_pose) memcpy(head.pose, pos, POSE_BYTES), head.has_pose = 1;
    else if (state == SETTLING || (state == REPLAYING && start_pose)) memcpy(pos, head.pose, POSE_BYTES);
    // (the small differences are taken back each tick, or they add up; past a metre something is in his way, and he goes on alone)
    else if (state == REPLAYING && distance(pos, ticks[at].pos) < 100) memcpy(pos, ticks[at].pos, sizeof ticks[at].pos);
    if (state != SETTLING) start_pose = false;
}

void odyssey_ride_camera(float *h, float *speed, float *v, float *v_target) {
    if (!v) return;
    float *now[4] = {h, speed, v, v_target};
    const float *put = state == SETTLING && head.has_camera ? head.camera
                     : state == REPLAYING && ticks[at].flags & 4 ? ticks[at].camera : NULL;
    for (int i = 0; i < 4; i++) {
        if (put) *now[i] = put[i];
        else if (state == RECORDING) ticks[at].camera[i] = *now[i];
    }
    if (state != RECORDING) return;
    ticks[at].flags |= 4;
    if (!head.has_camera) memcpy(head.camera, ticks[at].camera, sizeof head.camera), head.has_camera = 1;
}

void odyssey_ride_mouse(bool *active, float *dh, float *dv, bool *hold) {
    if (state == RECORDING) {
        Tick *t = &ticks[at];
        if (*active) t->mouse[0] += *dh, t->mouse[1] += *dv, t->flags |= 1;
        if (*hold) t->flags |= 2;
    } else if (state != IDLE) {
        const Tick *t = state == REPLAYING ? &ticks[at] : NULL;
        *active = t && t->flags & 1, *hold = t && t->flags & 2;
        *dh = *active ? t->mouse[0] : 0, *dv = *active ? t->mouse[1] : 0;
    }
}

void odyssey_ride_hold(bool *hold) {
    if (state == SETTLING || state == REPLAYING) *hold = state == REPLAYING && ticks[at].flags & 2;
}
