// Test of runtime/nup.c (#324): nup_test <file.nup> <expected folder> <out folder>. The expected folder holds exefs/ and
// romfs/ as the setup should end up with them (the update's files laid over the base game's); the image made from the
// .nup must be byte for byte the one runtime/romfs_build.c makes from that folder. tests/nup_test.py makes both.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "nup.h"
#include "platform.h"
#include "romfs_build.h"

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    rewind(f);
    char *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { fclose(f); free(b); return NULL; }
    fclose(f);
    return b;
}
static int same(const char *a, const char *b) {
    size_t na = 0, nb = 0;
    char *x = slurp(a, &na), *y = slurp(b, &nb);
    int ok = x && y && na == nb && !memcmp(x, y, na);
    if (!ok) fprintf(stderr, "differ: %s (%zu) %s (%zu)\n", a, na, b, nb);
    free(x), free(y);
    return ok;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    char why[512] = "", p[600], q[600];
    Nup *n = nup_open(argv[1], why, sizeof why);
    if (!n) { printf("refused: %s\n", why); return 3; }
    mkdir(argv[3], 0755);
    snprintf(p, sizeof p, "%s/exefs", argv[3]);
    snprintf(q, sizeof q, "%s/romfs.bin", argv[3]);
    if (!nup_extract_exefs(n, p, why, sizeof why) || !nup_extract_romfs(n, q, NULL, why, sizeof why)) {
        printf("refused: %s\n", why);
        nup_close(n);
        return 3;
    }
    printf("update %d, %llu bytes\n", nup_has_update(n), (unsigned long long)nup_romfs_size(n));
    nup_close(n);
    snprintf(p, sizeof p, "%s/romfs", argv[2]);
    snprintf(q, sizeof q, "%s/want.bin", argv[3]);
    if (!romfs_build(p, q, NULL, why, sizeof why)) { printf("%s\n", why); return 1; }
    snprintf(p, sizeof p, "%s/romfs.bin", argv[3]);
    int ok = same(p, q);
    static const char *code[] = {"main", "main.npdm", "sdk"};
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof p, "%s/exefs/%s", argv[3], code[i]);
        snprintf(q, sizeof q, "%s/exefs/%s", argv[2], code[i]);
        ok &= same(p, q);
    }
    printf(ok ? "same\n" : "DIFFERENT\n");
    return !ok;
}
