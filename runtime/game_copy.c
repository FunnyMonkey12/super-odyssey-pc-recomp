// Which copy of the game extracted/ was made from (see game_copy.h).
#include "game_copy.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nxcrypto.h"
#include "platform.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif
#define NOTE ".gamecopy"
#define NOTE_FORMAT 1  // one more when the setup makes something else out of the copy: it is copied once more then
#define ENDS (64u << 10)

// The text the ids are the SHA-256 of
typedef struct { char *p; size_t n, cap; bool bad; } Text;
static void add(Text *t, const char *s) {
    size_t n = strlen(s) + 1;  // (its 0 too: the end of each part)
    if (t->n + n > t->cap) t->p = realloc(t->p, t->cap = (t->n + n) * 2);
    memcpy(t->p + t->n, s, n), t->n += n;
}
static void add_num(Text *t, long long v) {
    char s[32];
    snprintf(s, sizeof s, "%lld", v);
    add(t, s);
}
static void hex(const uint8_t h[32], char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}
static void finish(Text *t, char id[65]) {
    uint8_t h[32];
    nx_sha256(t->p, t->n, h), hex(h, id);
    free(t->p);
}

// The n bytes at at (from the end: negative), fewer if the file is smaller
static void add_bytes(Text *t, const char *path, long long at, size_t n) {
    uint8_t *b = malloc(n + 1), h[32];
    char s[65];
    FILE *f = fopen(path, "rb");
    if (!f || fseeko(f, (off_t)at, at < 0 ? SEEK_END : SEEK_SET)) t->bad = true;
    else {
        size_t got = fread(b, 1, n, f);
        if (ferror(f)) t->bad = true;
        nx_sha256(b, got, h), hex(h, s), add(t, s);
    }
    if (f) fclose(f);
    free(b);
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// Every file under path, in the same order each time. dates: with them; code: and what is in the files
static void add_tree(Text *t, const char *path, bool dates, bool code, int depth) {
    DIR *d = depth < 32 ? opendir(path) : NULL;
    if (!d) { t->bad = true; return; }
    char **v = NULL;
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;  // (as romfs_build.c's scan: not the game's)
        if (!strncmp(e->d_name, "main.patched", 12)) continue;  // (code_patches.c makes it, beside main)
        if (n == cap) v = realloc(v, sizeof *v * (size_t)(cap = cap ? cap * 2 : 64));
        v[n++] = strdup(e->d_name);
    }
    closedir(d);
    if (n) qsort(v, (size_t)n, sizeof *v, by_name);
    for (int i = 0; i < n; i++) {
        size_t len = strlen(path) + strlen(v[i]) + 2;
        char *p = malloc(len);
        snprintf(p, len, "%s/%s", path, v[i]);
        struct stat st;
        add(t, v[i]);
        if (stat(p, &st)) t->bad = true;
        else if (S_ISDIR(st.st_mode)) add(t, "{"), add_tree(t, p, dates, code, depth + 1), add(t, "}");
        else {
            add_num(t, (long long)st.st_size);
            if (dates) add_num(t, (long long)st.st_mtime);
            if (code) add_bytes(t, p, 0, (size_t)st.st_size);
        }
        free(p), free(v[i]);
    }
    free(v);
}

bool game_copy_id(const char *file, const char *exefs, const char *romfs, char id[65]) {
    Text t = {0};
    if (file) {
        struct stat st;
        add(&t, "file"), add(&t, file);
        if (stat(file, &st) || !S_ISREG(st.st_mode)) t.bad = true;
        else {
            add_num(&t, (long long)st.st_size), add_num(&t, (long long)st.st_mtime);
            add_bytes(&t, file, 0, ENDS);
            if (st.st_size > (off_t)ENDS) add_bytes(&t, file, -(long long)ENDS, ENDS);
        }
    } else {
        add(&t, "folder"), add(&t, exefs), add(&t, romfs);
        add_tree(&t, exefs, true, true, 0), add(&t, "romfs"), add_tree(&t, romfs, true, false, 0);
    }
    finish(&t, id);
    return !t.bad;
}

// What the setup made in root: the code files, the videos and the size of the data image
static bool made_id(const char *root, char id[65]) {
    Text t = {0};
    char p[1100];
    struct stat st;
    snprintf(p, sizeof p, "%s/exefs", root), add_tree(&t, p, false, true, 0);
    snprintf(p, sizeof p, "%s/romfs/MovieData", root), add(&t, "romfs"), add_tree(&t, p, false, false, 0);
    snprintf(p, sizeof p, "%s/romfs.bin", root);
    if (stat(p, &st) || !S_ISREG(st.st_mode)) t.bad = true;
    else add_num(&t, (long long)st.st_size);
    finish(&t, id);
    return !t.bad;
}

bool game_copy_same(const char *root, const char *id) {
    char p[1100], from[65] = "", made[65] = "", now[65];
    int format = 0;
    snprintf(p, sizeof p, "%s/" NOTE, root);
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    bool ok = fscanf(f, "%d %64s %64s", &format, from, made) == 3;
    fclose(f);
    return ok && format == NOTE_FORMAT && !strcmp(from, id) && made_id(root, now) && !strcmp(made, now);
}

void game_copy_note(const char *root, const char *id) {
    char p[1100], tmp[1120], made[65];
    if (!made_id(root, made)) return;
    snprintf(p, sizeof p, "%s/romfs.bin", root);
    int fd = open(p, O_RDWR | O_BINARY);  // (all of it on the disk before the note says so)
    bool ok = fd >= 0 && !fsync(fd);
    if (fd >= 0) close(fd);
    if (!ok) return;
    snprintf(p, sizeof p, "%s/" NOTE, root), snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    ok = fprintf(f, "%d %s %s\n", NOTE_FORMAT, id, made) > 0;
    ok = !fflush(f) && !fsync(fileno(f)) && ok;
    ok = !fclose(f) && ok;
    remove(p);  // (Windows' rename doesn't replace)
    if (!ok || rename(tmp, p)) remove(tmp);
}
