// Which copy of the game extracted/ was made from (RecompLauncher's setup step, runtime/ui/setup.mm setup_prepare_cli):
// the launcher runs the step again after every update, with the same copy, and the 5.5 GB needn't be copied again then.
// extracted/.gamecopy notes it once everything is copied; without the note, or with anything different, it is copied.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// What tells the player's copy from another, as hex: a file's (.nup) path, size, date and its first and last 64 KB - a
// .nup begins with the SHA-256 of its list of files, which has each file's; or a folder's exefs and romfs, every file's
// path, size and date, and what is in the code files (exefs). Not seen: a file of the romfs changed with its size and
// date kept. false = something couldn't be read.
bool game_copy_id(const char *file, const char *exefs, const char *romfs, char id[65]);
// root (extracted/) was made from this copy, and what was made then is all still there
bool game_copy_same(const char *root, const char *id);
// Notes that root is made from this copy: called when everything is in place
void game_copy_note(const char *root, const char *id);

#ifdef __cplusplus
}
#endif
