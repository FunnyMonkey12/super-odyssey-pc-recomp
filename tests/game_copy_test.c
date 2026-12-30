// Which copy of the game extracted/ was made from (runtime/game_copy.c): the same copy is known again, and anything else
// - another copy, a changed file, something missing in extracted/ - is not, so it is copied. `make test-game-copy`: made-up
// files in a new folder under the current one, removed at the end; no game files.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "../runtime/game_copy.h"
#include "../runtime/platform.h"

static int checks, failures;
static void check(bool ok, const char *what) {
    checks++, failures += !ok;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

#define DATE 1700000000  // (every made-up file's date)
static const char *const FILES[] = {
    "a/exefs/main", "a/exefs/main.npdm", "a/exefs/sdk", "a/romfs/StageData/x.szs", "a/romfs/SystemData/y.szs", "a/romfs/MovieData/m.mp4",
    "b/exefs/main", "b/exefs/main.npdm", "b/exefs/sdk", "b/romfs/StageData/x.szs", "b/romfs/SystemData/y.szs", "b/romfs/MovieData/m.mp4",
    "extracted/exefs/main", "extracted/exefs/main.npdm", "extracted/exefs/sdk", "extracted/romfs/MovieData/m.mp4", "extracted/romfs.bin", "game.nup"};
static const char *const DIRS[] = {"a", "a/exefs", "a/romfs", "a/romfs/StageData", "a/romfs/SystemData", "a/romfs/MovieData",
                                   "b", "b/exefs", "b/romfs", "b/romfs/StageData", "b/romfs/SystemData", "b/romfs/MovieData",
                                   "extracted", "extracted/exefs", "extracted/romfs", "extracted/romfs/MovieData"};
#define COUNT(a) (int)(sizeof a / sizeof *a)

static void put(const char *path, const char *text, long date) {
    FILE *f = fopen(path, "wb");
    if (f) fputs(text, f), fclose(f);
    struct utimbuf t = {date, date};
    utime(path, &t);
}
static bool folder_same(const char *copy) {
    char e[64], r[64], id[65];
    snprintf(e, sizeof e, "%s/exefs", copy), snprintf(r, sizeof r, "%s/romfs", copy);
    return game_copy_id(NULL, e, r, id) && game_copy_same("extracted", id);
}
static bool file_same(void) {
    char id[65];
    return game_copy_id("game.nup", NULL, NULL, id) && game_copy_same("extracted", id);
}

int main(void) {
    char root[64], id[65];
    snprintf(root, sizeof root, "game-copy-test-%ld", (long)getpid());
    if (mkdir(root, 0755) || chdir(root)) { perror(root); return 2; }
    for (int i = 0; i < COUNT(DIRS); i++) mkdir(DIRS[i], 0755);
    for (int i = 0; i < COUNT(FILES); i++) put(FILES[i], "made up", DATE);

    // ---- a folder
    check(!folder_same("a"), "no note (a setup before this version, or one that was stopped): copied");
    check(game_copy_id(NULL, "a/exefs", "a/romfs", id), "a folder's id");
    game_copy_note("extracted", id);
    check(folder_same("a"), "the same folder again");
    check(!folder_same("b"), "another folder with the same files");
    put("a/romfs/StageData/x.szs", "changed!", DATE);
    check(!folder_same("a"), "a romfs file of another size");
    put("a/romfs/StageData/x.szs", "MADE UP", DATE + 60);
    check(!folder_same("a"), "a romfs file of another date");
    put("a/romfs/StageData/x.szs", "made up", DATE);
    check(folder_same("a"), "(as it was)");
    put("a/exefs/main", "MADE UP", DATE);
    check(!folder_same("a"), "another main (game version) with the same size and date");
    put("a/exefs/main", "made up", DATE);
    put("a/romfs/StageData/new.szs", "", DATE);
    check(!folder_same("a"), "a file more");
    unlink("a/romfs/StageData/new.szs");
    unlink("a/exefs/sdk");
    check(!folder_same("a"), "a file less");
    put("a/exefs/sdk", "made up", DATE);
    check(folder_same("a"), "(as it was)");
    check(!game_copy_id(NULL, "gone/exefs", "gone/romfs", id), "a folder that isn't there has no id");

    // ---- what the setup made
    put("extracted/exefs/main.patched", "x", DATE);  // (code_patches.c's)
    check(folder_same("a"), "extracted/: a patched main beside main changes nothing");
    put("extracted/romfs.bin", "made", DATE);
    check(!folder_same("a"), "extracted/: a shorter romfs.bin");
    unlink("extracted/romfs.bin");
    check(!folder_same("a"), "extracted/: no romfs.bin");
    put("extracted/romfs.bin", "made up", DATE);
    put("extracted/exefs/main", "MADE UP", DATE);
    check(!folder_same("a"), "extracted/: another main");
    put("extracted/exefs/main", "made up", DATE);
    unlink("extracted/romfs/MovieData/m.mp4");
    check(!folder_same("a"), "extracted/: a video missing");
    put("extracted/romfs/MovieData/m.mp4", "made up", DATE);
    check(folder_same("a"), "(as it was)");
    put("extracted/.gamecopy", "1 half", DATE);
    check(!folder_same("a"), "a note that isn't whole");

    // ---- a file
    check(game_copy_id("game.nup", NULL, NULL, id), "a file's id");
    game_copy_note("extracted", id);
    check(file_same(), "the same file again");
    check(!folder_same("a"), "a folder instead");
    put("game.nup", "MADE UP", DATE);
    check(!file_same(), "another file with the same size and date");
    put("game.nup", "made up", DATE + 60);
    check(!file_same(), "another date");
    put("game.nup", "made up", DATE);
    check(file_same(), "(as it was)");

    unlink("extracted/exefs/main.patched"), unlink("extracted/.gamecopy");
    for (int i = 0; i < COUNT(FILES); i++) unlink(FILES[i]);
    for (int i = COUNT(DIRS); i-- > 0;) rmdir(DIRS[i]);
    if (chdir("..") || rmdir(root)) perror(root);
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
