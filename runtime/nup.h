// A .nup file (NX Package Format 1.0: github.com/a55uka/nup, SPEC.md): the player's own game, already extracted, in one
// file - the base game's exefs and romfs, and optionally its update's, no keys needed (runtime/nup.c, #324).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Nup Nup;

// Opens the file and checks its table of contents. The base game is used, with the newest update in the file over it.
// NULL: not usable (why: a short message for the player).
Nup *nup_open(const char *path, char *why, size_t why_size);
void nup_close(Nup *n);
bool nup_has_update(const Nup *n);

// Bytes of the game data (the RomFS image is about this plus its tables).
uint64_t nup_romfs_size(const Nup *n);

// The code modules into the folder dir (created) / the game data as a RomFS image. Every file's SHA-256 is checked.
bool nup_extract_exefs(Nup *n, const char *dir, char *why, size_t why_size);
bool nup_extract_romfs(Nup *n, const char *out, void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_size);

#ifdef __cplusplus
}
#endif
