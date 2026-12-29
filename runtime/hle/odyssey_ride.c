// Recordings made and replayed while playing (Controls: "Record", "Replay"). A recording is what the game was given each
// time it read player 1's pad (buttons and both sticks, whatever they came from) and what the mouse turned the camera,
// with where Mario stood and where the camera looked when it began, and where he was in each tick. It is kept as
// recordings/<date> <time>.ride in the game's folder; the menu's Recordings page lists, plays and renames them. Replay plays
// the one played there last, else the newest (or the one ODYSSEY_RIDE names).
//
// For tests: a replay's end says how fast it ran (the same way each time: two settings, two builds), and a crash while
// recording keeps the recording up to it ("<date> <time> crash").
//
// A recording can only be played in the stage it was made in, and ends when the replay strays into another one.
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
#include "../discord.h"
#include "../input_bind.h"
#include "../odyssey_ride.h"

enum { SETTLE = 90, LET_GO = 300, MAX_TICKS = 60 * 60 * 10, MAX_FRAMES = 1 << 18, POSE_BYTES = 0x40, STAGE_BYTES = 64, NAME_BYTES = RIDE_NAME_BYTES, ELSEWHERE = 60 };
// (al::ActorPoseKeeperTQGSV, both builds: translation +8, rotation +0x14, gravity +0x24, scale +0x30, velocity +0x3c)

typedef struct {
    char magic[8];
    uint32_t ticks, polls;
    int64_t made;  // (seconds since 1970)
    char stage[STAGE_BYTES], kingdom[32];
    uint8_t pose[POSE_BYTES];
    float camera[4];  // the follow camera: angle, its speed, the angle up / down and where that is going
    uint32_t has_pose, has_camera;
    float end[3];
} Header;
typedef struct { float pos[3], mouse[2], camera[4]; uint32_t flags, stage; } Tick;  // (flags: 1 the mouse turned, 2 it held the camera, 4 camera)
typedef struct { uint32_t tick; int32_t ax[4]; uint32_t pad; uint64_t buttons; } Poll;
static const char k_magic[8] = {'S', 'M', 'O', 'R', 'I', 'D', 'E', '1'};

enum { IDLE, RECORDING, SETTLING, REPLAYING };
static _Atomic int state;  // (changed by the game's thread only)
static _Atomic bool record_pressed, replay_pressed, play_pressed;
static _Atomic int serial;  // (the recordings on disk changed)
static pthread_mutex_t chosen_lock = PTHREAD_MUTEX_INITIALIZER;
static char chosen[NAME_BYTES], wanted[NAME_BYTES];  // the recording Replay plays (none: the newest); the menu's pick
static Header head;
static Tick *ticks;
static Poll *polls;
static uint32_t npolls, cap_polls, cur, at;  // (at: the tick within the recording)
static uint64_t start_tick, last_tick, placed_tick;
static bool held;  // (not where the replay puts him)
static bool start_pose;  // (the first tick's pose still to be taken or put back)
static float worst;
static unsigned elsewhere;  // (ticks in a row in another stage than the recording was)
static float frame_ms[MAX_FRAMES];  // (the replay's frames, written by the thread that shows them)
static _Atomic uint32_t nframes;

extern uint64_t odyssey_stage_ticks(void);
extern bool odyssey_player_position(float p[3]);
extern const char *odyssey_stage_name(void);

void odyssey_ride_key(bool replay) {
    float p[3];
    if (state == IDLE && !odyssey_player_position(p)) return;  // (not playing: it must not start with the next scene)
    atomic_store(replay ? &replay_pressed : &record_pressed, true);
}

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

static void stop(const char *why) {
    LOG("[ride] replay stopped: %s\n", why);
    menu_message("Replay stopped");
    drop();
}
static uint32_t stage_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}
static bool at_recorded_stage(void) { return !strcmp(head.stage, odyssey_stage_name()); }
static const char *place(const Header *h) { return h->kingdom[0] ? h->kingdom : h->stage; }
static bool path_of(char *out, size_t size, const char *name) { return snprintf(out, size, "recordings/%s.ride", name) < (int)size; }

static bool write_file(char *name, size_t size, const char *more) {  // (its name: the date, the time and `more`)
    char path[256];
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    size_t n = strftime(name, size, "%Y-%m-%d %H-%M-%S", &tm);
    snprintf(name + n, size - n, "%s", more);
    path_of(path, sizeof path, name);
    memcpy(head.magic, k_magic, sizeof k_magic);
    head.made = t, head.ticks = at + 1, head.polls = npolls;
    SDL_CreateDirectory("recordings");
    SDL_IOStream *f = SDL_IOFromFile(path, "wb");
    size_t tb = head.ticks * sizeof *ticks, pb = npolls * sizeof *polls;
    bool ok = f && SDL_WriteIO(f, &head, sizeof head) == sizeof head && SDL_WriteIO(f, ticks, tb) == tb && SDL_WriteIO(f, polls, pb) == pb;
    if (f && !SDL_CloseIO(f)) ok = false;
    if (!ok && f) SDL_RemovePath(path);
    const float *s = (const float *)head.pose;
    LOG("[ride] %s %s: %s, %u ticks, from %.0f %.0f %.0f to %.0f %.0f %.0f\n", path, ok ? "saved" : "could not be saved", head.stage,
        head.ticks, s[0], s[1], s[2], head.end[0], head.end[1], head.end[2]);
    return ok;
}
static void save(void) {
    char name[NAME_BYTES];
    odyssey_player_position(head.end);
    bool ok = write_file(name, sizeof name, "");
    menu_message(ok ? "Recording saved: %s" : "The recording could not be saved: %s", name);
    pthread_mutex_lock(&chosen_lock);
    chosen[0] = 0;  // (Replay plays the new one)
    pthread_mutex_unlock(&chosen_lock);
    atomic_fetch_add(&serial, 1);
    drop();
}

// (the crash report: diagnostics.c) what was recorded so far, to be replayed for the same crash
void odyssey_ride_crash(void) {
    if (state != RECORDING || !npolls) return;
    char name[NAME_BYTES];
    memcpy(head.end, ticks[at].pos, sizeof head.end);
    write_file(name, sizeof name, " crash");
    state = IDLE;
}

static bool read_head(SDL_IOStream *f, Header *h) {
    if (!f || SDL_ReadIO(f, h, sizeof *h) != sizeof *h || memcmp(h->magic, k_magic, sizeof k_magic) || !h->ticks ||
        h->ticks > MAX_TICKS || !h->polls || h->polls > MAX_TICKS * 16u || !h->has_pose) return false;
    h->stage[STAGE_BYTES - 1] = h->kingdom[sizeof h->kingdom - 1] = 0;
    return true;
}

// ------------------------------------------------------------------ the list (the menu's thread)
static int newer(const void *a, const void *b) {
    const RideInfo *x = a, *y = b;
    return x->made != y->made ? (x->made < y->made ? 1 : -1) : strcmp(y->name, x->name);
}
int odyssey_ride_list(RideInfo *out, int max) {
    int n = 0, count = 0;
    char **names = SDL_GlobDirectory("recordings", "*.ride", 0, &n);
    for (int i = 0; i < n && count < max; i++) {
        size_t len = strlen(names[i]) - 5;  // (.ride)
        if (len >= NAME_BYTES || strchr(names[i], '/')) continue;
        RideInfo *r = &out[count];
        snprintf(r->name, sizeof r->name, "%.*s", (int)len, names[i]);
        char path[256];
        path_of(path, sizeof path, r->name);
        SDL_IOStream *f = SDL_IOFromFile(path, "rb");
        Header h;
        bool ok = read_head(f, &h);
        if (f) SDL_CloseIO(f);
        if (!ok) continue;
        snprintf(r->place, sizeof r->place, "%s", place(&h));
        snprintf(r->stage, sizeof r->stage, "%s", h.stage);
        r->made = h.made, r->seconds = (int)((h.ticks + 30) / 60);
        count++;
    }
    SDL_free(names);
    qsort(out, (size_t)count, sizeof *out, newer);
    return count;
}
int odyssey_ride_serial(void) { return atomic_load(&serial); }
bool odyssey_ride_playable(const RideInfo *r) {
    float p[3];
    return odyssey_player_position(p) && !strcmp(r->stage, odyssey_stage_name());
}
bool odyssey_ride_rename(const char *from, const char *to) {
    char a[256], b[256];
    size_t n = strlen(to);
    if (!strcmp(from, to)) return true;
    bool ok = n && n < NAME_BYTES && to[0] != '.' && to[0] != ' ' && to[n - 1] != ' ' && to[n - 1] != '.' && !strpbrk(to, "/\\:*?\"<>|");
    for (size_t i = 0; i < n; i++) if ((uint8_t)to[i] < 0x20) ok = false;
    if (!ok) { menu_message("A recording can't be called that: %s", to); return false; }
    path_of(a, sizeof a, from), path_of(b, sizeof b, to);
    if (SDL_GetPathInfo(b, NULL)) { menu_message("There is a recording of that name already: %s", to); return false; }
    ok = SDL_RenamePath(a, b);
    LOG("[ride] %s -> %s: %s\n", a, b, ok ? "renamed" : SDL_GetError());
    if (!ok) { menu_message("The recording could not be renamed: %s", from); return false; }
    pthread_mutex_lock(&chosen_lock);
    if (!strcmp(chosen, from)) snprintf(chosen, sizeof chosen, "%s", to);
    pthread_mutex_unlock(&chosen_lock);
    atomic_fetch_add(&serial, 1);
    return true;
}
void odyssey_ride_play(const char *name) {
    pthread_mutex_lock(&chosen_lock);
    snprintf(wanted, sizeof wanted, "%s", name);
    pthread_mutex_unlock(&chosen_lock);
    atomic_store(&play_pressed, true);
}

// ------------------------------------------------------------------ the game's thread
static bool pick(char *out, size_t size) {  // the one played last from the menu, else the newest
    const char *e = getenv("ODYSSEY_RIDE");
    pthread_mutex_lock(&chosen_lock);
    bool ok = chosen[0] && path_of(out, size, chosen);
    pthread_mutex_unlock(&chosen_lock);
    if (ok) return true;
    if (e && *e) return snprintf(out, size, "%s", e) < (int)size;
    RideInfo *all = malloc(RIDE_LIST_MAX * sizeof *all);
    ok = all && odyssey_ride_list(all, RIDE_LIST_MAX) && path_of(out, size, all[0].name);
    free(all);
    return ok;
}
static bool load(void) {
    char path[512];
    if (!pick(path, sizeof path)) { menu_message("There is no recording yet."); return false; }
    SDL_IOStream *f = SDL_IOFromFile(path, "rb");
    bool ok = read_head(f, &head);
    if (ok) {
        size_t tb = head.ticks * sizeof *ticks, pb = head.polls * sizeof *polls;
        ticks = malloc(tb), polls = malloc(pb);
        ok = ticks && polls && SDL_ReadIO(f, ticks, tb) == tb && SDL_ReadIO(f, polls, pb) == pb;
    }
    if (f) SDL_CloseIO(f);
    LOG("[ride] replay %s: %s\n", path, ok ? head.stage : "could not be read");
    const char *base = strrchr(path, '/');
    if (!ok) { menu_message("The recording could not be read: %s", base ? base + 1 : path); drop(); return false; }
    if (!at_recorded_stage()) {
        LOG("[ride] refused: this is %s\n", odyssey_stage_name());
        menu_message("This recording can only be played where it was made: %s", place(&head));
        drop();
        return false;
    }
    npolls = head.polls;
    return true;
}

// The buttons, looked at when the game reads the pad in a new tick
static void keys(uint64_t tick) {
    bool record = atomic_exchange(&record_pressed, false), replay = atomic_exchange(&replay_pressed, false);
    if (atomic_exchange(&play_pressed, false)) {  // (one picked in the menu: whatever runs ends for it)
        if (state == RECORDING) save();
        else if (state != IDLE) drop();
        pthread_mutex_lock(&chosen_lock);
        snprintf(chosen, sizeof chosen, "%s", wanted);
        pthread_mutex_unlock(&chosen_lock);
        record = false, replay = true;
    }
    if (!record && !replay) return;
    if (state == RECORDING) { save(); return; }
    if (state != IDLE) { stop("the button"); return; }
    float p[3];
    if (!odyssey_player_position(p)) return;  // (no Mario here: the title screen, a cutscene)
    if (replay) {
        if (!load()) return;
        state = SETTLING;
        start_tick = placed_tick = tick, held = false, elsewhere = 0;
        return;
    }
    memset(&head, 0, sizeof head);
    snprintf(head.stage, sizeof head.stage, "%s", odyssey_stage_name());
    const char *kingdom = discord_kingdom_now();  // (a sub-area's: the one it was entered from)
    if (kingdom) snprintf(head.kingdom, sizeof head.kingdom, "%s", kingdom);
    ticks = calloc(MAX_TICKS, sizeof *ticks);  // (its pages are taken as they fill)
    if (!ticks) return;
    state = RECORDING;
    start_tick = tick, start_pose = true;
    menu_message("Recording. The same button stops it.");
}

void odyssey_ride_frame(void) {  // (a frame of the game was shown)
    static uint64_t last;
    uint64_t now = plat_now_ns();
    uint32_t n = nframes;
    if (state == REPLAYING && last && n < MAX_FRAMES) frame_ms[n] = (float)(now - last) / 1e6f, nframes = n + 1;
    last = now;
}
static int longer(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void replay_done(void) {
    state = IDLE;  // (no more frames)
    uint32_t n = nframes, slow = n / 100 + 1;
    double all = 0, worst_ms = 0;
    qsort(frame_ms, n, sizeof *frame_ms, longer);
    for (uint32_t i = 0; i < n; i++) all += frame_ms[i], worst_ms += i < slow ? frame_ms[i] : 0;
    double fps = all > 0 ? n * 1000.0 / all : 0, low = worst_ms > 0 ? slow * 1000.0 / worst_ms : 0;
    float p[3];
    char far[32] = "?";
    if (odyssey_player_position(p)) snprintf(far, sizeof far, "%.1f m", distance(p, head.end) / 100);
    LOG("[ride] replay done: %s from the recorded end, at most %.2f m off on the way\n", far, worst / 100);
    LOG("[ride] %u frames in %.1f s: %.1f FPS, the slowest 1%% %.1f FPS, the longest %.1f ms\n", n, all / 1000, fps, low, n ? frame_ms[0] : 0);
    menu_message("Replay finished: %.0f FPS, the slowest 1%% %.0f FPS, %s from the recorded end", fps, low, far);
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
        if (state == SETTLING && !at_recorded_stage()) stop("another stage");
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
                menu_message("Mario could not be put where the recording starts.");
                drop();
                return;
            }
            state = REPLAYING;
            start_tick = tick, cur = 0, worst = 0, nframes = 0;
            start_pose = true;
        }
        if (state == RECORDING || state == REPLAYING) {
            at = (uint32_t)(tick - start_tick);
            if (state == RECORDING && at >= MAX_TICKS) { at = MAX_TICKS - 1; save(); return; }
            if (state == REPLAYING && at >= head.ticks) { replay_done(); return; }
            if (state == RECORDING) ticks[at].stage = stage_hash(odyssey_stage_name());
            else if (ticks[at].stage == stage_hash(odyssey_stage_name())) elsewhere = 0;
            else if (++elsewhere > ELSEWHERE) {  // (a door may take a little longer than it did; no longer than that)
                stop("another stage than the recording's");
                return;
            }
            if (at && !elsewhere && odyssey_player_position(p)) {  // (where the tick before left him)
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
    if (state == SETTLING && !at_recorded_stage()) return;  // (a new scene's first tick)
    if (state == RECORDING && start_pose) memcpy(head.pose, pos, POSE_BYTES), head.has_pose = 1;
    else if (state == SETTLING || (state == REPLAYING && start_pose)) memcpy(pos, head.pose, POSE_BYTES);
    // (the small differences are taken back each tick, or they add up; past a metre something is in his way, and he goes on alone)
    else if (state == REPLAYING && !elsewhere && distance(pos, ticks[at].pos) < 100) memcpy(pos, ticks[at].pos, sizeof ticks[at].pos);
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
