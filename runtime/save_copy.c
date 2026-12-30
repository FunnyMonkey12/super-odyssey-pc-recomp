// Copies of save files that share nothing with the original (see save_copy.h).
#include "save_copy.h"

#include "platform.h"  // (Windows: POSIX mkdir, fsync)

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

static bool copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
    bool ok = in && out;
    char buf[1 << 14];
    for (size_t n; ok && (n = fread(buf, 1, sizeof buf, in)) > 0;) ok = fwrite(buf, 1, n, out) == n;
    if (in && ferror(in)) ok = false;
    if (out && (fflush(out) || fsync(fileno(out)))) ok = false;  // (on the disk before it takes a save's place)
    if (in) fclose(in);
    if (out && fclose(out)) ok = false;
    if (out && !ok) unlink(dst);
    return ok;
}

// More than one name for the file at p. One that can't be asked counts as shared: a copy too many does no harm.
static bool shared(const char *p) {
#ifdef _WIN32  // (the C runtime's st_nlink isn't the number of links)
    BY_HANDLE_FILE_INFORMATION i;
    HANDLE h = CreateFileA(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool one = GetFileInformationByHandle(h, &i) && i.nNumberOfLinks <= 1;
    CloseHandle(h);
    return !one;
#else
    struct stat l, f;  // (l: a symbolic link can have two names as well, and both lead to the same file)
    return lstat(p, &l) || stat(p, &f) || l.st_nlink > 1 || f.st_nlink > 1;
#endif
}

static bool own_file(const char *p) {
    if (!shared(p)) return true;
    char tmp[2100];
    if (snprintf(tmp, sizeof tmp, "%s.own", p) >= (int)sizeof tmp || !copy_file(p, tmp)) return false;
#ifdef _WIN32  // (rename doesn't replace there)
    if (MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
#else
    if (!rename(tmp, p)) return true;
#endif
    unlink(tmp);
    return false;
}

// Every file under src: copied to dst, up to the first that can't be; or (dst NULL) made one of its own, going on after
// one that can't be
static bool walk(const char *src, const char *dst, int depth) {
    DIR *d = depth < 32 ? opendir(src) : NULL;
    if (!d) return false;
    bool ok = !dst || !mkdir(dst, 0755) || errno == EEXIST;
    for (struct dirent *e; (ok || !dst) && (errno = 0, e = readdir(d));) {
        if (e->d_name[0] == '.') continue;  // (".", "..", and hidden files such as .DS_Store aren't the game's)
        char from[2048], to[2048];
        struct stat st;
        if (snprintf(from, sizeof from, "%s/%s", src, e->d_name) >= (int)sizeof from ||
            (dst && snprintf(to, sizeof to, "%s/%s", dst, e->d_name) >= (int)sizeof to)) {
            ok = false;
        } else if (stat(from, &st)) {
            if (dst || errno != ENOENT) ok = false;  // (else a temporary name, listed before own_file renamed it)
        } else if (S_ISDIR(st.st_mode)) {
            if (!walk(from, dst ? to : NULL, depth + 1)) ok = false;
        } else if (S_ISREG(st.st_mode)) {
            if (!(dst ? copy_file(from, to) : own_file(from))) ok = false;
        }
    }
    if (errno) ok = false;  // (the folder couldn't be read to its end)
    closedir(d);
    return ok;
}

bool save_copy_tree(const char *src, const char *dst) { return walk(src, dst, 0); }
bool save_own_files(const char *dir) { return walk(dir, NULL, 0); }
