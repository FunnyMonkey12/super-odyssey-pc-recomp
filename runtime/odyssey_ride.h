// Recordings made and replayed while playing (runtime/hle/odyssey_ride.c)
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void odyssey_ride_key(bool replay);  // the Record / Replay button: starts it, or stops what runs
void odyssey_ride_poll(uint64_t *buttons, int32_t ax[4]);  // player 1's pad as the game is about to get it
void odyssey_ride_player(uint8_t *pose);  // Mario's pose keeper, before his movement of a tick
void odyssey_ride_camera(float *h, float *speed, float *v, float *v_target);  // the follow camera, before its update (v: NULL unknown)
void odyssey_ride_mouse(bool *active, float *dh, float *dv, bool *hold);  // what the mouse does to it in this tick
void odyssey_ride_hold(bool *hold);  // (the same answer for what follows the camera's movement outside that update)
// The recordings on disk (the menu's Recordings page), newest first
enum { RIDE_NAME_BYTES = 64, RIDE_LIST_MAX = 500 };
typedef struct { char name[RIDE_NAME_BYTES], place[64], stage[64]; int64_t made; int seconds; } RideInfo;
int odyssey_ride_list(RideInfo *out, int max);
int odyssey_ride_serial(void);  // counts up with every change
bool odyssey_ride_playable(const RideInfo *r);  // Mario is in the stage it was made in
bool odyssey_ride_rename(const char *from, const char *to);  // false: said why (menu_message)
void odyssey_ride_play(const char *name);
void odyssey_ride_frame(void);  // a frame of the game was shown
void odyssey_ride_crash(void);  // the game crashed: keeps the recording being made
void menu_message(const char *fmt, ...);  // (ui/menu.mm) a note in the window's corner, for 3 s; translated
#ifdef __cplusplus
}
#endif
