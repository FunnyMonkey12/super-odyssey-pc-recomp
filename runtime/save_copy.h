// Copies of save files (runtime/services/fs.c "Own saves for mods"): always files of their own. romfs_copy_tree
// (romfs_build.h) makes hard links where it can, which is right for the 6 GB of game files nobody writes to; the game
// writes into a save file in place, and through a hard link that is the other folder's save too.
#pragma once
#include <stdbool.h>

// Copies the folder tree src to dst, every file's data written out. false = something couldn't be copied (it stops there).
bool save_copy_tree(const char *src, const char *dst);

// Gives each file under dir that has another name on the disk (a hard link) a copy of its own: written beside it as
// <name>.own and renamed over it when whole. The other name keeps the file as it is. A file with one name isn't
// touched, and one that can't be copied stays as it is while the others go on. false = a file is still shared.
bool save_own_files(const char *dir);
