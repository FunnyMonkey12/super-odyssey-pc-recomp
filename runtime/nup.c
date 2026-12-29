// Reading a .nup file (nup.h). Everything in it is checked before use: the table of contents by its SHA-256, every
// offset against its table and the file, each file's data by its own SHA-256. Names are labels, never paths of the PC:
// one with a separator in it is refused.
#include "nup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "nxcrypto.h"
#include "platform.h"  // (Windows: POSIX mkdir)
#include "romfs_build.h"
#include "rt.h"

#ifndef __APPLE__
#include <zstd.h>
#endif

#define BASE_TITLE 0x0100000000010000ull
#define UPDATE_TITLE 0x0100000000010800ull
#define NONE 0xFFFFFFFFu
#define CHUNK (1u << 20)
#define FAIL(...) do { if (why && why_size) snprintf(why, why_size, __VA_ARGS__); goto fail; } while (0)

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

typedef struct { char *path; uint32_t file; } Item;
typedef struct { Item *v; int n, cap; } Items;
struct Nup {
    FILE *f;
    uint64_t size, blob;
    uint8_t *toc;
    const uint8_t *dirs, *files, *children, *pool;
    uint64_t ndirs, nfiles, nchildren, npool;
    Items exefs, romfs;
    bool update;
};

static FILE *open_u8(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t w[1100], m[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1100) || !MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 8)) return NULL;
    return _wfopen(w, m);
#else
    return fopen(path, mode);
#endif
}
static bool seek64(FILE *f, uint64_t at, int whence) {
#ifdef _WIN32
    return _fseeki64(f, (long long)at, whence) == 0;
#else
    return fseeko(f, (off_t)at, whence) == 0;
#endif
}
static uint64_t tell64(FILE *f) {
#ifdef _WIN32
    return (uint64_t)_ftelli64(f);
#else
    return (uint64_t)ftello(f);
#endif
}

static void items_free(Items *t) {
    for (int i = 0; i < t->n; i++) free(t->v[i].path);
    free(t->v);
    *t = (Items){0};
}

static int by_path(const void *a, const void *b) { return strcmp(((const Item *)a)->path, ((const Item *)b)->path); }

// The files under directory d, with their paths below it. false: the table is broken.
static bool walk(const Nup *n, uint32_t d, const char *prefix, int depth, Items *out) {
    if (d >= n->ndirs || depth > 32) return false;
    const uint8_t *e = n->dirs + (uint64_t)d * 0x18;
    uint64_t first = le32(e + 8), count = le32(e + 12);
    if (first + count > n->nchildren) return false;
    for (uint64_t i = first; i < first + count; i++) {
        uint32_t id = le32(n->children + i * 4);
        bool dir = id < n->ndirs;
        if (!dir && id - n->ndirs >= n->nfiles) return false;
        const uint8_t *c = dir ? n->dirs + (uint64_t)id * 0x18 : n->files + (id - n->ndirs) * 0x50;
        uint64_t no = le32(c), nl = le32(c + 4);
        if (!nl || nl > 255 || no + nl > n->npool) return false;
        char name[256];
        memcpy(name, n->pool + no, nl), name[nl] = 0;
        if (strlen(name) != nl || strpbrk(name, "/\\:") || !strcmp(name, ".") || !strcmp(name, "..")) return false;
        if (name[0] == '.') continue;  // (.DS_Store, .listing: not the game's)
        size_t len = strlen(prefix) + nl + 2;
        char *path = malloc(len);
        if (!path) return false;
        snprintf(path, len, "%s%s%s", prefix, *prefix ? "/" : "", name);
        if (dir) {
            bool ok = walk(n, id, path, depth + 1, out);
            free(path);
            if (!ok) return false;
            continue;
        }
        if (out->n == out->cap) {
            int cap = out->cap ? out->cap * 2 : 256;
            Item *v = realloc(out->v, sizeof *v * (size_t)cap);
            if (!v) { free(path); return false; }
            out->v = v, out->cap = cap;
        }
        out->v[out->n++] = (Item){path, (uint32_t)(id - n->ndirs)};
    }
    return true;
}

// over's files laid over base's: the same path is replaced, others are added. base takes them; both end up sorted.
static bool overlay(Items *base, Items *over) {
    qsort(base->v, (size_t)base->n, sizeof *base->v, by_path);
    int nb = base->n;
    for (int i = 0; i < over->n; i++) {
        Item *hit = nb ? bsearch(&over->v[i], base->v, (size_t)nb, sizeof *base->v, by_path) : NULL;
        if (hit) { hit->file = over->v[i].file; continue; }
        if (base->n == base->cap) {
            int cap = base->cap ? base->cap * 2 : 256;
            Item *v = realloc(base->v, sizeof *v * (size_t)cap);
            if (!v) return false;
            base->v = v, base->cap = cap;
        }
        base->v[base->n++] = over->v[i];
        over->v[i].path = NULL;  // (moved)
    }
    qsort(base->v, (size_t)base->n, sizeof *base->v, by_path);
    return true;
}

Nup *nup_open(const char *path, char *why, size_t why_size) {
    Items over = {0};
    Nup *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    uint8_t sb[0x80], h[32];
    n->f = open_u8(path, "rb");
    if (!n->f || !seek64(n->f, 0, SEEK_END)) FAIL("The game file couldn't be opened.");
    n->size = tell64(n->f);
    if (!seek64(n->f, 0, SEEK_SET) || fread(sb, 1, sizeof sb, n->f) != sizeof sb || memcmp(sb, "NUP", 3))
        FAIL("That file is not a valid NUP file.");
    uint64_t toc_off = le64(sb + 8), toc_size = le64(sb + 0x10);
    uint32_t npkg = le32(sb + 0x48);
    n->blob = le64(sb + 0x38);
    if (sb[3] != 1 || le32(sb + 0x4C)) FAIL("That NUP file is of a newer kind than this version reads.");
    if (le64(sb + 0x40) != n->size) FAIL("The NUP file is incomplete: its size isn't what it says. Copy or make it again.");
    if (toc_off < 0x80 || toc_size < 0x30 || toc_size > (256u << 20) || toc_off > n->size || toc_size > n->size - toc_off ||
        n->blob < toc_off + toc_size || n->blob > n->size)
        FAIL("The NUP file is damaged.");
    n->toc = malloc(toc_size);
    if (!n->toc || !seek64(n->f, toc_off, SEEK_SET) || fread(n->toc, 1, toc_size, n->f) != toc_size) FAIL("The NUP file couldn't be read.");
    nx_sha256(n->toc, toc_size, h);
    if (memcmp(h, sb + 0x18, 32)) FAIL("The NUP file fails its hash check: it is damaged. Copy or make it again.");
    n->ndirs = le64(n->toc + 8), n->nfiles = le64(n->toc + 0x10);
    uint64_t pool = le64(n->toc + 0x18);
    n->npool = le64(n->toc + 0x20);
    if (memcmp(n->toc, "TOC\1", 4) || !npkg || npkg != le32(n->toc + 4) || npkg > 4096 || n->ndirs > 1u << 24 || n->nfiles > 1u << 24 ||
        pool > toc_size || n->npool > toc_size - pool)
        FAIL("The NUP file is damaged.");
    uint64_t dirs = 0x30 + (uint64_t)npkg * 0x40, files = dirs + n->ndirs * 0x18, children = files + n->nfiles * 0x50;
    if (children > pool) FAIL("The NUP file is damaged.");
    n->dirs = n->toc + dirs, n->files = n->toc + files, n->children = n->toc + children, n->pool = n->toc + pool;
    n->nchildren = (pool - children) / 4;

    const uint8_t *base = NULL, *upd = NULL;
    for (uint32_t i = 0; i < npkg; i++) {
        const uint8_t *p = n->toc + 0x30 + (uint64_t)i * 0x40;
        uint64_t title = le64(p);
        if (title != BASE_TITLE && title != UPDATE_TITLE) continue;
        if (p[0x18] == 0) base = p;
        else if (p[0x18] == 1 && (!upd || le32(p + 0x14) > le32(upd + 0x14))) upd = p;
    }
    if (!base) FAIL(upd ? "That NUP file only holds an update. Choose one with the base game in it."
                        : "That NUP file isn't Super Mario Odyssey.");
    const uint8_t *code = upd && le32(upd + 0xC) != NONE ? upd : base;
    if (le32(code + 0xC) == NONE || le32(base + 0x10) == NONE) FAIL("That NUP file has no exefs or no romfs of the base game in it.");
    n->update = code == upd;
    if (!walk(n, le32(code + 0xC), "", 0, &n->exefs) || !walk(n, le32(base + 0x10), "", 0, &n->romfs)) FAIL("The NUP file is damaged.");
    if (upd && le32(upd + 0x10) != NONE && (!walk(n, le32(upd + 0x10), "", 0, &over) || !overlay(&n->romfs, &over)))
        FAIL("The NUP file is damaged.");
    items_free(&over);
    LOG("[nup] %s: %u packages, version %#x%s, %d files\n", path, npkg, le32(code + 0x14), n->update ? " (update over the base game)" : "",
        n->romfs.n);
    return n;
fail:
    LOG("[nup] %s: %s\n", path, why ? why : "failed");
    items_free(&over);
    nup_close(n);
    return NULL;
}

void nup_close(Nup *n) {
    if (!n) return;
    if (n->f) fclose(n->f);
    items_free(&n->exefs), items_free(&n->romfs);
    free(n->toc);
    free(n);
}

bool nup_has_update(const Nup *n) { return n->update; }

uint64_t nup_romfs_size(const Nup *n) {
    uint64_t t = 0;
    for (int i = 0; i < n->romfs.n; i++) t += le64(n->files + (uint64_t)n->romfs.v[i].file * 0x50 + 8);
    return t;
}

// one file's data to out, unpacked and checked
static bool put(Nup *n, const Item *it, FILE *out, char *why, size_t why_size) {
    const uint8_t *e = n->files + (uint64_t)it->file * 0x50;
    uint64_t size = le64(e + 8), at = le64(e + 0x10), left = le64(e + 0x18), done = 0;
    int codec = e[0x40];
    uint8_t *in = NULL, *buf = NULL, h[32];
#ifndef __APPLE__
    ZSTD_DCtx *z = NULL;
#endif
    NxSha sha;
    nx_sha_init(&sha);
    if (codec > 1) FAIL("%s is packed in a way this version doesn't read.", it->path);
    if (size && (at < n->blob || at > n->size || left > n->size - at || (!codec && left != size))) FAIL("The NUP file is damaged (%s).", it->path);
    if (size) {
        in = malloc(CHUNK), buf = malloc(CHUNK);
        if (!in || !buf || !seek64(n->f, at, SEEK_SET)) FAIL("The NUP file couldn't be read (%s).", it->path);
#ifdef __APPLE__
        if (codec) FAIL("Compressed NUP files aren't supported on macOS yet: make one without compression.");
#else
        if (codec && !(z = ZSTD_createDCtx())) FAIL("Not enough memory.");
#endif
    }
    while (size && left) {
        size_t got = left < CHUNK ? (size_t)left : CHUNK;
        if (fread(in, 1, got, n->f) != got) FAIL("The NUP file couldn't be read (%s).", it->path);
        left -= got;
        if (!codec) {
            nx_sha_add(&sha, in, got);
            if (fwrite(in, 1, got, out) != got) FAIL("Writing the game data failed (disk full?).");
            done += got;
            continue;
        }
#ifndef __APPLE__
        ZSTD_inBuffer ib = {in, got, 0};
        bool more = true;
        while (more) {
            ZSTD_outBuffer ob = {buf, CHUNK, 0};
            size_t r = ZSTD_decompressStream(z, &ob, &ib);
            if (ZSTD_isError(r) || ob.pos > size - done) FAIL("The NUP file is damaged (%s).", it->path);
            nx_sha_add(&sha, buf, ob.pos);
            if (fwrite(buf, 1, ob.pos, out) != ob.pos) FAIL("Writing the game data failed (disk full?).");
            done += ob.pos;
            more = ib.pos < ib.size || ob.pos == ob.size;
        }
#endif
    }
    nx_sha_end(&sha, h);
    if (done != size || memcmp(h, e + 0x20, 32)) FAIL("The NUP file is damaged: %s fails its hash check.", it->path);
#ifndef __APPLE__
    ZSTD_freeDCtx(z);
#endif
    free(in), free(buf);
    return true;
fail:
    LOG("[nup] %s\n", why ? why : "failed");
#ifndef __APPLE__
    ZSTD_freeDCtx(z);
#endif
    free(in), free(buf);
    return false;
}

bool nup_extract_exefs(Nup *n, const char *dir, char *why, size_t why_size) {
    mkdir(dir, 0755);
    for (int i = 0; i < n->exefs.n; i++) {
        const Item *it = &n->exefs.v[i];
        if (strchr(it->path, '/')) continue;
        char out[1100];
        snprintf(out, sizeof out, "%s/%s", dir, it->path);
        FILE *f = open_u8(out, "wb");
        if (!f) { snprintf(why, why_size, "Writing %s failed.", out); return false; }
        bool ok = put(n, it, f, why, why_size);
        if (fclose(f) != 0 && ok) { snprintf(why, why_size, "Writing %s failed (disk full?).", out); return false; }
        if (!ok) return false;
    }
    return true;
}

static bool put_romfs(void *ctx, int i, FILE *out, char *why, size_t why_size) {
    Nup *n = ctx;
    return put(n, &n->romfs.v[i], out, why, why_size);
}
bool nup_extract_romfs(Nup *n, const char *out, void (*progress)(uint64_t, uint64_t), char *why, size_t why_size) {
    RomfsItem *it = malloc(sizeof *it * (size_t)(n->romfs.n ? n->romfs.n : 1));
    if (!it) { snprintf(why, why_size, "Not enough memory."); return false; }
    for (int i = 0; i < n->romfs.n; i++)
        it[i] = (RomfsItem){n->romfs.v[i].path, le64(n->files + (uint64_t)n->romfs.v[i].file * 0x50 + 8)};
    bool ok = romfs_build_list(it, n->romfs.n, put_romfs, n, out, progress, why, why_size);
    free(it);
    return ok;
}
