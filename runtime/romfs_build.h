// RomFS image from a folder of game files (runtime/romfs_build.c). The game reads its data through one raw RomFS
// image (romfs.bin, runtime/services/fs.c); players bring their own game files, and the first start builds the image
// from their romfs/ folder.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Writes the RomFS image of the folder `dir` to `out`. progress (may be NULL): bytes of file data written so far and
// the total, now and then. false = failed (why: a short message).
bool romfs_build(const char *dir, const char *out, void (*progress)(uint64_t done, uint64_t total), char *why,
                 size_t why_size);

// The same from a list of files that aren't in a folder (runtime/nup.c): each item's path in the RomFS ("StageData/x.szs")
// and size; copy writes item i's data, exactly its size, to out (false: why is set).
typedef struct { const char *path; uint64_t size; } RomfsItem;
typedef bool (*RomfsCopy)(void *ctx, int i, FILE *out, char *why, size_t why_size);
bool romfs_build_list(const RomfsItem *items, int n, RomfsCopy copy, void *ctx, const char *out,
                      void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_size);

// Bytes of file data under dir (the image is about this plus its tables).
uint64_t romfs_dir_bytes(const char *dir);

// Copies the folder tree src to dst (hard links where the file system allows: no second copy of 6 GB). progress as
// above. false = failed.
bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t done, uint64_t total));

#ifdef __cplusplus
}
#endif
