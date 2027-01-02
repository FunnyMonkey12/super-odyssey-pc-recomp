// "Own saves for mods" (runtime/services/fs.c mods_save_dir, runtime/save_copy.c): what the game writes with mods on must
// not reach the profile's saves. Included by tests/fs_hostfs_test.c and tests/win_fs_test.c after their service helpers
// and check(); runs in the current folder, an empty temporary one, on made-up saves.
#include <sys/stat.h>

#include "../runtime/save_copy.h"

const char *fs_save_dir(void);

static const char *const SAVE_PARTS[] = {"save_0", "save_1", "sdcard"};

static void put_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (f) fputs(text, f), fclose(f);
}
static bool has_text(const char *path, const char *text) {
    char got[64] = {0};
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(got, 1, sizeof got - 1, f);
    fclose(f);
    return n == strlen(text) && !memcmp(got, text, n);
}
static bool hard_link(const char *from, const char *to) {
#ifdef _WIN32
    return CreateHardLinkA(to, from, NULL);
#else
    return !link(from, to);
#endif
}

// The game's own way to a save file: the file system for part i, OpenFile(read/write), then Write or Read at 0
static bool guest_file(Service *fsp, int part, const char *name, bool write, char *data, size_t n) {
    Call c;
    if (part == 2) call_init(&c, 18);              // OpenSdCardFileSystem
    else call_init(&c, 51), c.raw[0x20] = (uint8_t)part;  // OpenSaveDataFileSystem, attribute.type
    call_run(&c, fsp);
    if (c.resp.nobjects != 1) return false;
    Service *fs = c.resp.objects[0];
    call_init(&c, 8);
    in32(&c, 2);
    buf(&c, (void *)name, strlen(name) + 1, false);
    call_run(&c, fs);
    bool ok = c.resp.result == 0 && c.resp.nobjects == 1;
    if (ok) {
        Service *file = c.resp.objects[0];
        call_init(&c, write ? 1 : 0);
        in32(&c, 0), in32(&c, 0), in64(&c, 0), in64(&c, (int64_t)n);
        buf(&c, data, n, !write);
        call_run(&c, file);
        ok = c.resp.result == 0;
        file->on_close(file);
    }
    fs->on_close(fs);
    return ok;
}
static bool guest_writes(Service *fsp, int part, const char *name, const char *text) {
    return guest_file(fsp, part, name, true, (char *)text, strlen(text));
}
static bool guest_reads(Service *fsp, int part, const char *name, const char *text) {
    char got[64] = {0};
    return guest_file(fsp, part, name, false, got, sizeof got - 1) && !strcmp(got, text);
}

// Every part's two files under dir say text (the second one is in a folder of the part's)
static bool all_say(const char *dir, const char *text) {
    char p[300];
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 2; k++) {
            snprintf(p, sizeof p, "%s/%s/%s", dir, SAVE_PARTS[i], k ? "sub/b.bin" : "a.bin");
            if (!has_text(p, text)) return false;
        }
    return true;
}
static bool write_all(Service *fsp, const char *text) {
    bool ok = true;
    for (int i = 0; i < 3; i++) ok = guest_writes(fsp, i, "/a.bin", text) && guest_writes(fsp, i, "/sub/b.bin", text) && ok;
    return ok;
}
// The files of dir made anew: with text, or (from set) as hard links to from's, as 1.7.0 left them
static bool fill(const char *dir, const char *text, const char *from) {
    char p[300], q[300];
    bool ok = true;
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, SAVE_PARTS[i]), mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/%s/sub", dir, SAVE_PARTS[i]), mkdir(p, 0755);
        for (int k = 0; k < 2; k++) {
            const char *name = k ? "sub/b.bin" : "a.bin";
            snprintf(p, sizeof p, "%s/%s/%s", dir, SAVE_PARTS[i], name);
            if (!from) { put_text(p, text); continue; }
            snprintf(q, sizeof q, "%s/%s/%s", from, SAVE_PARTS[i], name);
            unlink(p);
            ok = hard_link(q, p) && ok;
        }
    }
    return ok;
}
static void clear_saves(const char *dir) {
    char p[300];
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof p, "%s/%s/a.bin", dir, SAVE_PARTS[i]), unlink(p);
        snprintf(p, sizeof p, "%s/%s/sub/b.bin", dir, SAVE_PARTS[i]), unlink(p);
        snprintf(p, sizeof p, "%s/%s/sub", dir, SAVE_PARTS[i]), rmdir(p);
        snprintf(p, sizeof p, "%s/%s", dir, SAVE_PARTS[i]), rmdir(p);
    }
    snprintf(p, sizeof p, "%s/mods.txt", dir), unlink(p);
    rmdir(dir);
}

static void mod_saves_checks(Service *fsp) {
    static char mods[300];
    char p[340], q[340], o[340];
    mkdir("save", 0755);
    for (int profile = 1; profile <= 3; profile += 2) {
        const char *base = profile == 1 ? "save" : "save/profile-3";
        g_settings.save_profile = profile;
        mkdir(base, 0755);
        fill(base, "normal", NULL);

        // ---- a set of mods played for the first time
        g_test_mods = 1, g_settings.save_per_mods = true;
        test_fs_reset();
        snprintf(mods, sizeof mods, "%s", fs_save_dir());
        check(strcmp(mods, base) && !strncmp(mods, base, strlen(base)), "profile %d: the mods' saves are in %s", profile, mods);
        check(all_say(mods, "normal"), "they begin as the profile's");
        check(write_all(fsp, "modded") && all_say(mods, "modded"), "the game writes to them");
        check(all_say(base, "normal"), "a new mods folder: the profile's saves are unchanged");

        // ---- a folder 1.7.0 began: hard links
        check(fill(mods, NULL, base), "(the mods' files as links to the profile's)");
        g_settings.save_per_mods = false;
        test_fs_reset();
        check(!strcmp(fs_save_dir(), base), "option off: the profile's saves");
        snprintf(p, sizeof p, "%s/save_0/a.bin", base), put_text(p, "NORMAL");
        snprintf(q, sizeof q, "%s/save_0/a.bin", mods);
        check(has_text(q, "NORMAL"), "option off: a linked file is left as it is");
        put_text(p, "normal");
        g_settings.save_per_mods = true, g_test_mods = 0;
        test_fs_reset();
        fs_save_dir();
        put_text(p, "NORMAL");
        check(has_text(q, "NORMAL"), "no mods on: a linked file is left as it is");
        put_text(p, "normal");

        // ---- one of them can't be copied (a folder has the temporary name), beside one that isn't linked any more and has
        // newer progress
        g_test_mods = 1;
        unlink(q), put_text(q, "newer!");
        snprintf(p, sizeof p, "%s/save_1/a.bin.own", mods), mkdir(p, 0755);
        test_fs_reset();
        check(!strcmp(fs_save_dir(), mods), "a linked file that can't be copied: the mods' saves all the same");
        check(guest_reads(fsp, 0, "/a.bin", "newer!"), "the game gets the newer progress in a file of its own");
        check(all_say(base, "normal"), "the profile's saves are unchanged");
        snprintf(o, sizeof o, "%s/save_1/a.bin", mods);
        check(has_text(o, "normal"), "the file that couldn't be copied is still whole");
        check(guest_writes(fsp, 0, "/sub/b.bin", "modded") && guest_writes(fsp, 1, "/sub/b.bin", "modded") &&
              guest_writes(fsp, 2, "/a.bin", "modded") && guest_writes(fsp, 2, "/sub/b.bin", "modded") && all_say(base, "normal"),
              "the other linked files have copies of their own");
        rmdir(p);

        put_text(p, "half");  // (a copy an earlier start didn't finish)
        test_fs_reset();
        check(!strcmp(fs_save_dir(), mods) && has_text(o, "normal") && has_text(q, "newer!"),
              "the next start: the mods' saves, with what was in them");
        check(access(p, 0) != 0, "no temporary file is left");
        check(write_all(fsp, "modded") && all_say(mods, "modded"), "the game writes to them");
        check(all_say(base, "normal"), "linked before: the profile's saves are unchanged");
        test_fs_reset();
        fs_save_dir();
        check(all_say(mods, "modded"), "the next start keeps the mods' saves");
        clear_saves(mods);
    }
    test_fs_reset();
    g_test_mods = 0, g_settings.save_per_mods = false, g_settings.save_profile = 1;
    clear_saves("save/profile-3"), clear_saves("save");
}
