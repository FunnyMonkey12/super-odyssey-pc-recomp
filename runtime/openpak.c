// OpenPak Recomp API client (MIT): browser OAuth 2.0 + PKCE (S256), token persistence,
// Switch BAAS id_token minting, dynamic /endpoints + /tls-pins discovery, and presence.
//
// Uses the runtime's zero-extra-dep HTTPS pattern: WinHTTP on Windows, /usr/bin/curl on macOS,
// and curl on Linux — adding no new build or CI dependencies. Never logs tokens or secrets.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
typedef SOCKET op_sock_t;
#define OP_SOCK_BAD INVALID_SOCKET
#define op_close_sock closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
typedef int op_sock_t;
#define OP_SOCK_BAD (-1)
#define op_close_sock close
extern char **environ;
#endif

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nxcrypto.h"
#include "openpak.h"
#include "rt.h"
#include "settings.h"
#include "utf8file.h"
#include "version.h"

#define OP_MAX_DOMAINS 16
#define OP_MAX_PINS 16
#define OP_TOKEN_CAP 2048
#define OP_JWT_CAP 8192

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_inited;
static char g_data_root[1200];

static int g_state = OPENPAK_IDLE;
static char g_handle[64];
static char g_display_name[64];
static char g_error[192];

static char g_access_token[OP_TOKEN_CAP];
static char g_refresh_token[OP_TOKEN_CAP];
static int64_t g_access_exp;

static char g_id_token[OP_JWT_CAP];
static uint64_t g_pid;
static int64_t g_id_token_exp;

static bool g_endpoints_loaded;
static int64_t g_endpoints_at;
static char g_server_host[128] = "switch.openpak.org";
static char g_nat_host[128] = "145.241.228.207";
static uint8_t g_server_ip[4];
static uint8_t g_nat_ip[4];
static bool g_server_ip_ok;
static bool g_nat_ip_ok;
static char g_domains[OP_MAX_DOMAINS][64] = {
    "nintendo.net", "nintendo.com", "nintendowifi.net", "nintendo.co.jp",
};
static int g_ndomains = 4;

static bool g_pins_loaded;
static int64_t g_pins_at;
static uint8_t g_pins[OP_MAX_PINS][32];
static int g_npins;

static atomic_bool g_login_busy;
static atomic_bool g_login_cancel;
static atomic_bool g_hb_running;
static atomic_bool g_hb_stop;
static pthread_t g_hb_thread;

static const char *openpak_os_name(void) {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

static const char *openpak_base_url(void) {
    const char *env = getenv("ODYSSEY_OPENPAK_URL");
    if (env && (strncmp(env, "https://", 8) == 0 ||
                strncmp(env, "http://127.0.0.1", 16) == 0 ||
                strncmp(env, "http://localhost", 16) == 0))
        return env;
    return "https://openpak.org";
}

static void openpak_client_header(char *out, size_t cap) {
    snprintf(out, cap, "%s/%s (%s)", OPENPAK_CLIENT_ID, APP_VERSION, openpak_os_name());
}

static int64_t now_epoch(void) { return (int64_t)time(NULL); }

// ---- crypto / encoding helpers

static bool fill_random(uint8_t *dst, size_t n) {
#ifdef _WIN32
    return BCryptGenRandom(NULL, dst, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
    arc4random_buf(dst, n);
    return true;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    bool ok = fread(dst, 1, n, f) == n;
    fclose(f);
    return ok;
#endif
}

size_t openpak_base64url(const uint8_t *in, size_t len, char *out, size_t cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t a = in[i];
        uint32_t b = (i + 1 < len) ? in[i + 1] : 0;
        uint32_t c = (i + 2 < len) ? in[i + 2] : 0;
        uint32_t v = (a << 16) | (b << 8) | c;
        if (o + 2 >= cap) break;
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        if (i + 1 < len && o + 1 < cap) out[o++] = tbl[(v >> 6) & 0x3F];
        if (i + 2 < len && o + 1 < cap) out[o++] = tbl[v & 0x3F];
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
}

static int b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode(const char *s, uint8_t *out, size_t cap) {
    size_t o = 0;
    uint32_t buf = 0;
    int bits = 0;
    for (; *s; s++) {
        if (*s == '=' || isspace((unsigned char)*s)) continue;
        int v = b64_val((unsigned char)*s);
        if (v < 0) return 0;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < cap) out[o++] = (uint8_t)((buf >> bits) & 0xFF);
        }
    }
    return o;
}

bool openpak_pkce_challenge(const char *verifier, char out[64]) {
    if (!verifier || !verifier[0]) return false;
    uint8_t digest[32];
    nx_sha256(verifier, strlen(verifier), digest);
    return openpak_base64url(digest, sizeof digest, out, 64) == 43;
}

static void url_encode(const char *in, char *out, size_t cap) {
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < cap; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[o++] = (char)*p;
        } else if (o + 3 < cap) {
            out[o++] = '%';
            out[o++] = hx[*p >> 4];
            out[o++] = hx[*p & 15];
        } else {
            break;
        }
    }
    if (cap) out[o] = 0;
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *in, size_t len, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        if (in[i] == '%' && i + 2 < len) {
            int hi = hex_digit((unsigned char)in[i + 1]);
            int lo = hex_digit((unsigned char)in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[o++] = in[i] == '+' ? ' ' : in[i];
    }
    if (cap) out[o] = 0;
}

// ---- minimal JSON extractors (flat strings, uint64s, string arrays)

static const char *json_find_key(const char *json, const char *key) {
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    size_t pl = strlen(pat);
    for (const char *p = json; *p; p++) {
        if (*p != '"') continue;
        if (strncmp(p, pat, pl) == 0) {
            const char *q = p + pl;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                return q;
            }
        }
        // Skip over string literal contents so escaped keys inside strings are ignored.
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            p++;
        }
        if (!*p) break;
    }
    return NULL;
}

static bool json_get_str(const char *json, const char *key, char *out, size_t cap) {
    out[0] = 0;
    const char *q = json_find_key(json, key);
    if (!q || *q != '"') return false;
    q++;
    size_t o = 0;
    while (*q && *q != '"') {
        if (*q == '\\' && q[1]) {
            q++;
            char ch = *q;
            if (ch == 'n') ch = '\n';
            else if (ch == 'r') ch = '\r';
            else if (ch == 't') ch = '\t';
            if (o + 1 < cap) out[o++] = ch;
        } else {
            if (o + 1 < cap) out[o++] = *q;
        }
        q++;
    }
    if (cap) out[o] = 0;
    return *q == '"';
}

static bool json_get_u64(const char *json, const char *key, uint64_t *out) {
    const char *q = json_find_key(json, key);
    if (!q) return false;
    if (*q == '"') q++;
    if (!isdigit((unsigned char)*q)) return false;
    char *end = NULL;
    unsigned long long v = strtoull(q, &end, 10);
    if (end == q) return false;
    *out = (uint64_t)v;
    return true;
}

static int json_get_str_array(const char *json, const char *key, char (*items)[64], int max_items) {
    const char *q = json_find_key(json, key);
    if (!q || *q != '[') return 0;
    q++;
    int n = 0;
    while (*q && *q != ']' && n < max_items) {
        while (*q && *q != '"' && *q != ']') q++;
        if (*q != '"') break;
        q++;
        size_t o = 0;
        while (*q && *q != '"') {
            if (*q == '\\' && q[1]) q++;
            if (o + 1 < 64) items[n][o++] = *q;
            q++;
        }
        items[n][o] = 0;
        if (*q == '"') q++;
        if (items[n][0]) n++;
    }
    return n;
}

static void json_write_escaped(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { fputc('\\', f); fputc(*s, f); }
        else if ((unsigned char)*s >= 0x20) fputc(*s, f);
    }
    fputc('"', f);
}

// ---- HTTPS transport (WinHTTP on Windows, curl on Linux/macOS; zero extra build deps)

static int openpak_http_request(const char *method, const char *path, const char *content_type,
                                const char *bearer, const char *body, char *resp, size_t resp_cap) {
    if (resp && resp_cap) resp[0] = 0;
    char url[512], client_hdr[128];
    snprintf(url, sizeof url, "%s%s", openpak_base_url(), path);
    openpak_client_header(client_hdr, sizeof client_hdr);

#ifdef _WIN32
    URL_COMPONENTSW uc;
    memset(&uc, 0, sizeof uc);
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {0}, upath[512] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = upath;
    uc.dwUrlPathLength = 512;
    wchar_t wurl[512] = {0};
    MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 512);
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return -1;

    HINTERNET hSess = WinHttpOpen(L"SuperOdysseyRecomp-OpenPak", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) return -1;
    WinHttpSetTimeouts(hSess, 10000, 10000, 15000, 15000);
    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return -1; }
    wchar_t wmethod[16] = {0};
    MultiByteToWideChar(CP_UTF8, 0, method, -1, wmethod, 16);
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConn, wmethod, upath, NULL, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); return -1; }

    char hdrs[OP_TOKEN_CAP + 256];
    int hn = snprintf(hdrs, sizeof hdrs, "X-OpenPak-Client: %s\r\nAccept: application/json\r\n", client_hdr);
    if (content_type && content_type[0])
        hn += snprintf(hdrs + hn, sizeof hdrs - (size_t)hn, "Content-Type: %s\r\n", content_type);
    if (bearer && bearer[0])
        snprintf(hdrs + hn, sizeof hdrs - (size_t)hn, "Authorization: Bearer %s\r\n", bearer);
    wchar_t whdrs[OP_TOKEN_CAP + 256];
    MultiByteToWideChar(CP_UTF8, 0, hdrs, -1, whdrs, (int)(sizeof whdrs / sizeof whdrs[0]));
    WinHttpAddRequestHeaders(hReq, whdrs, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    DWORD blen = body ? (DWORD)strlen(body) : 0;
    int status = -1;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           (LPVOID)(blen ? body : WINHTTP_NO_REQUEST_DATA), blen, blen, 0) &&
        WinHttpReceiveResponse(hReq, NULL)) {
        DWORD sc = 0, sclen = sizeof sc;
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &sc, &sclen, WINHTTP_NO_HEADER_INDEX))
            status = (int)sc;
        size_t got = 0;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
            char tmp[4096];
            DWORD to_read = avail < sizeof tmp ? avail : (DWORD)sizeof tmp;
            DWORD rd = 0;
            if (!WinHttpReadData(hReq, tmp, to_read, &rd) || rd == 0) break;
            if (resp && got + 1 < resp_cap) {
                size_t copy = rd;
                if (got + copy >= resp_cap) copy = resp_cap - 1 - got;
                memcpy(resp + got, tmp, copy);
                got += copy;
                resp[got] = 0;
            }
        }
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return status;
#else
    int out_p[2], in_p[2] = {-1, -1};
    if (pipe(out_p) != 0) return -1;
    if (body && pipe(in_p) != 0) { close(out_p[0]); close(out_p[1]); return -1; }

    // Pass bearer via stdin-config or -H (never logged; only short-lived child process).
    char hdr_client[160], hdr_ct[128], hdr_auth[OP_TOKEN_CAP + 32];
    snprintf(hdr_client, sizeof hdr_client, "X-OpenPak-Client: %s", client_hdr);
    const char *argv[32];
    int n = 0;
    argv[n++] = "curl";
    argv[n++] = "-sS";
    if (strncmp(url, "https://", 8) == 0) {
        argv[n++] = "--proto"; argv[n++] = "=https";
        argv[n++] = "--proto-redir"; argv[n++] = "=https";
    }
    argv[n++] = "--connect-timeout"; argv[n++] = "10";
    argv[n++] = "--max-time"; argv[n++] = "20";
    argv[n++] = "-X"; argv[n++] = method;
    argv[n++] = "-H"; argv[n++] = hdr_client;
    argv[n++] = "-H"; argv[n++] = "Accept: application/json";
    if (content_type && content_type[0]) {
        snprintf(hdr_ct, sizeof hdr_ct, "Content-Type: %s", content_type);
        argv[n++] = "-H"; argv[n++] = hdr_ct;
    }
    if (bearer && bearer[0]) {
        snprintf(hdr_auth, sizeof hdr_auth, "Authorization: Bearer %s", bearer);
        argv[n++] = "-H"; argv[n++] = hdr_auth;
    }
    if (body) {
        argv[n++] = "--data-binary"; argv[n++] = "@-";
    }
    argv[n++] = "-w"; argv[n++] = "\n%{http_code}";
    argv[n++] = "--"; argv[n++] = url;
    argv[n] = NULL;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], 1);
    posix_spawn_file_actions_addclose(&fa, out_p[0]);
    posix_spawn_file_actions_addclose(&fa, out_p[1]);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    if (body) {
        posix_spawn_file_actions_adddup2(&fa, in_p[0], 0);
        posix_spawn_file_actions_addclose(&fa, in_p[0]);
        posix_spawn_file_actions_addclose(&fa, in_p[1]);
    }
    pid_t pid;
#ifdef __APPLE__
    int err = posix_spawn(&pid, "/usr/bin/curl", &fa, NULL, (char *const *)argv, environ);
#else
    int err = posix_spawnp(&pid, "curl", &fa, NULL, (char *const *)argv, environ);
#endif
    posix_spawn_file_actions_destroy(&fa);
    close(out_p[1]);
    if (body) close(in_p[0]);
    if (err != 0) {
        close(out_p[0]);
        if (body) close(in_p[1]);
        return -1;
    }
    if (body) {
        size_t blen = strlen(body), off = 0;
        while (off < blen) {
            ssize_t wr = write(in_p[1], body + off, blen - off);
            if (wr <= 0) break;
            off += (size_t)wr;
        }
        close(in_p[1]);
    }

    size_t buf_cap = resp_cap + 32;
    char *raw = malloc(buf_cap);
    size_t got = 0;
    if (raw) {
        for (;;) {
            ssize_t rd = read(out_p[0], raw + got, buf_cap - 1 - got);
            if (rd <= 0) break;
            got += (size_t)rd;
            if (got + 1 >= buf_cap) break;
        }
        raw[got] = 0;
    }
    close(out_p[0]);
    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    int code = -1;
    if (raw && got > 0) {
        char *nl = strrchr(raw, '\n');
        if (nl) {
            code = atoi(nl + 1);
            *nl = 0;
            if (resp && resp_cap) snprintf(resp, resp_cap, "%s", raw);
        }
    }
    free(raw);
    return (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0 && code > 0) ? code : -1;
#endif
}

static void open_browser_url(const char *url) {
#ifdef _WIN32
    wchar_t wurl[1024] = {0};
    MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024);
    ShellExecuteW(NULL, L"open", wurl, NULL, NULL, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    const char *argv[] = {"open", url, NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/usr/bin/open", NULL, NULL, (char *const *)argv, environ) == 0)
        waitpid(pid, NULL, WNOHANG);
#else
    const char *argv[] = {"xdg-open", url, NULL};
    pid_t pid;
    if (posix_spawnp(&pid, "xdg-open", NULL, NULL, (char *const *)argv, environ) == 0)
        waitpid(pid, NULL, WNOHANG);
#endif
}

// ---- persistence (<data_root>/openpak.json)

static void token_file_path(char *out, size_t cap) {
    snprintf(out, cap, "%s/openpak.json", g_data_root);
}

static void save_tokens_locked(void) {
    if (!g_data_root[0]) return;
    char path[1300], tmp[1320];
    token_file_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = rt_fopen_utf8(tmp, "wb");
    if (!f) return;
    fprintf(f, "{\n  \"access_token\": "); json_write_escaped(f, g_access_token);
    fprintf(f, ",\n  \"refresh_token\": "); json_write_escaped(f, g_refresh_token);
    fprintf(f, ",\n  \"expires_at\": %lld", (long long)g_access_exp);
    fprintf(f, ",\n  \"handle\": "); json_write_escaped(f, g_handle);
    fprintf(f, ",\n  \"display_name\": "); json_write_escaped(f, g_display_name);
    fprintf(f, ",\n  \"pid\": %llu\n}\n", (unsigned long long)g_pid);
    fclose(f);
#ifndef _WIN32
    chmod(tmp, 0600);
#endif
    remove(path);
    rename(tmp, path);
}

static void load_tokens_locked(void) {
    if (!g_data_root[0]) return;
    char path[1300];
    token_file_path(path, sizeof path);
    FILE *f = rt_fopen_utf8(path, "rb");
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    uint64_t exp = 0, pid = 0;
    json_get_str(buf, "access_token", g_access_token, sizeof g_access_token);
    json_get_str(buf, "refresh_token", g_refresh_token, sizeof g_refresh_token);
    if (json_get_u64(buf, "expires_at", &exp)) g_access_exp = (int64_t)exp;
    json_get_str(buf, "handle", g_handle, sizeof g_handle);
    json_get_str(buf, "display_name", g_display_name, sizeof g_display_name);
    if (json_get_u64(buf, "pid", &pid)) g_pid = pid;
    if (g_refresh_token[0] || g_access_token[0]) g_state = OPENPAK_SIGNED_IN;
}

// ---- endpoints & TLS pins

static bool resolve_ipv4(const char *host, uint8_t out[4]) {
    if (!host || !host[0]) return false;
    struct in_addr addr;
    if (inet_pton(AF_INET, host, &addr) == 1) {
        memcpy(out, &addr.s_addr, 4);
        return true;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;
    bool ok = false;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        if (a->ai_family == AF_INET && a->ai_addrlen >= sizeof(struct sockaddr_in)) {
            memcpy(out, &((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr, 4);
            ok = true;
            break;
        }
    }
    freeaddrinfo(res);
    return ok;
}

bool openpak_parse_endpoints_json(const char *json) {
    if (!json || !json[0]) return false;
    char srv[128] = "", nat[128] = "";
    char doms[OP_MAX_DOMAINS][64];
    int nd = json_get_str_array(json, "domains", doms, OP_MAX_DOMAINS);
    bool got_srv = json_get_str(json, "server", srv, sizeof srv) && srv[0];
    bool got_nat = json_get_str(json, "nat", nat, sizeof nat) && nat[0];
    if (!got_srv && nd == 0) return false;
    pthread_mutex_lock(&g_mu);
    if (got_srv) snprintf(g_server_host, sizeof g_server_host, "%s", srv);
    if (got_nat) snprintf(g_nat_host, sizeof g_nat_host, "%s", nat);
    if (nd > 0) {
        g_ndomains = nd;
        for (int i = 0; i < nd; i++) snprintf(g_domains[i], sizeof g_domains[i], "%s", doms[i]);
    }
    g_endpoints_loaded = true;
    g_endpoints_at = now_epoch();
    pthread_mutex_unlock(&g_mu);
    return true;
}

bool openpak_parse_pins_json(const char *json) {
    if (!json || !json[0]) return false;
    char raw[OP_MAX_PINS][64];
    int n = json_get_str_array(json, "pins", raw, OP_MAX_PINS);
    uint8_t decoded[OP_MAX_PINS][32];
    int valid = 0;
    for (int i = 0; i < n && valid < OP_MAX_PINS; i++) {
        if (b64_decode(raw[i], decoded[valid], 32) == 32) valid++;
    }
    if (valid == 0) return false;
    pthread_mutex_lock(&g_mu);
    g_npins = valid;
    memcpy(g_pins, decoded, (size_t)valid * 32);
    g_pins_loaded = true;
    g_pins_at = now_epoch();
    pthread_mutex_unlock(&g_mu);
    return true;
}

void openpak_set_resolved_ips_for_test(const uint8_t server[4], const uint8_t nat[4]) {
    pthread_mutex_lock(&g_mu);
    memcpy(g_server_ip, server, 4); g_server_ip_ok = true;
    memcpy(g_nat_ip, nat, 4); g_nat_ip_ok = true;
    g_endpoints_loaded = true;
    g_endpoints_at = now_epoch();
    pthread_mutex_unlock(&g_mu);
}

static void ensure_endpoints_fresh(void) {
    pthread_mutex_lock(&g_mu);
    bool fresh = g_endpoints_loaded && g_server_ip_ok && (now_epoch() - g_endpoints_at < 300);
    pthread_mutex_unlock(&g_mu);
    if (fresh) return;

    char resp[4096];
    if (openpak_http_request("GET", "/api/recomp/v1/endpoints", NULL, NULL, NULL, resp, sizeof resp) == 200)
        openpak_parse_endpoints_json(resp);

    char srv[128], nat[128];
    pthread_mutex_lock(&g_mu);
    snprintf(srv, sizeof srv, "%s", g_server_host);
    snprintf(nat, sizeof nat, "%s", g_nat_host);
    pthread_mutex_unlock(&g_mu);

    uint8_t sip[4], nip[4];
    bool sok = resolve_ipv4(srv, sip);
    bool nok = resolve_ipv4(nat, nip);
    pthread_mutex_lock(&g_mu);
    if (sok) { memcpy(g_server_ip, sip, 4); g_server_ip_ok = true; }
    if (nok) { memcpy(g_nat_ip, nip, 4); g_nat_ip_ok = true; }
    g_endpoints_loaded = true;
    g_endpoints_at = now_epoch();
    pthread_mutex_unlock(&g_mu);
}

static void ensure_pins_fresh(void) {
    pthread_mutex_lock(&g_mu);
    bool fresh = g_pins_loaded && g_npins > 0 && (now_epoch() - g_pins_at < 300);
    pthread_mutex_unlock(&g_mu);
    if (fresh) return;

    char resp[2048];
    if (openpak_http_request("GET", "/api/recomp/v1/tls-pins", NULL, NULL, NULL, resp, sizeof resp) == 200)
        openpak_parse_pins_json(resp);
}

static bool ascii_suffix_match(const char *host, const char *domain) {
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl < dl) return false;
#ifdef _WIN32
    if (_stricmp(host + hl - dl, domain) != 0) return false;
#else
    if (strcasecmp(host + hl - dl, domain) != 0) return false;
#endif
    return hl == dl || host[hl - dl - 1] == '.';
}

bool openpak_is_switch_host(const char *host) {
    if (!host || !host[0]) return false;
    pthread_mutex_lock(&g_mu);
    bool match = false;
    for (int i = 0; i < g_ndomains; i++) {
        if (ascii_suffix_match(host, g_domains[i])) { match = true; break; }
    }
    pthread_mutex_unlock(&g_mu);
    return match;
}

bool openpak_redirect_host(const char *host, uint8_t out_ipv4[4]) {
    if (!openpak_is_switch_host(host)) return false;
    ensure_endpoints_fresh();
    bool is_nncs2 = (strncasecmp(host, "nncs2-", 6) == 0 || strncasecmp(host, "nncs2.", 6) == 0);
    pthread_mutex_lock(&g_mu);
    bool ok = false;
    if (is_nncs2 && g_nat_ip_ok) {
        memcpy(out_ipv4, g_nat_ip, 4);
        ok = true;
    } else if (g_server_ip_ok) {
        memcpy(out_ipv4, g_server_ip, 4);
        ok = true;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

bool openpak_verify_spki_sha256(const uint8_t sha256[32]) {
    ensure_pins_fresh();
    pthread_mutex_lock(&g_mu);
    bool match = false;
    for (int i = 0; i < g_npins; i++) {
        if (memcmp(g_pins[i], sha256, 32) == 0) { match = true; break; }
    }
    pthread_mutex_unlock(&g_mu);
    return match;
}

// ---- OAuth refresh, /me, Switch id_token, presence

static bool refresh_access_token_if_needed(char *out_access, size_t cap) {
    char refresh[OP_TOKEN_CAP] = "";
    pthread_mutex_lock(&g_mu);
    if (g_access_token[0] && now_epoch() + 60 < g_access_exp) {
        snprintf(out_access, cap, "%s", g_access_token);
        pthread_mutex_unlock(&g_mu);
        return true;
    }
    snprintf(refresh, sizeof refresh, "%s", g_refresh_token);
    pthread_mutex_unlock(&g_mu);
    if (!refresh[0]) return false;

    char enc_ref[OP_TOKEN_CAP * 2], body[OP_TOKEN_CAP * 2 + 128];
    url_encode(refresh, enc_ref, sizeof enc_ref);
    snprintf(body, sizeof body, "grant_type=refresh_token&client_id=%s&refresh_token=%s",
             OPENPAK_CLIENT_ID, enc_ref);
    char resp[4096];
    int code = openpak_http_request("POST", "/oauth/token", "application/x-www-form-urlencoded",
                                    NULL, body, resp, sizeof resp);
    if (code != 200) {
        LOG("[openpak] token refresh failed (HTTP %d)\n", code);
        return false;
    }
    char acc[OP_TOKEN_CAP] = "", nref[OP_TOKEN_CAP] = "";
    uint64_t exp_in = 3600;
    if (!json_get_str(resp, "access_token", acc, sizeof acc) || !acc[0]) return false;
    json_get_str(resp, "refresh_token", nref, sizeof nref);
    json_get_u64(resp, "expires_in", &exp_in);

    pthread_mutex_lock(&g_mu);
    snprintf(g_access_token, sizeof g_access_token, "%s", acc);
    if (nref[0]) snprintf(g_refresh_token, sizeof g_refresh_token, "%s", nref);
    g_access_exp = now_epoch() + (int64_t)exp_in;
    g_state = OPENPAK_SIGNED_IN;
    save_tokens_locked();
    snprintf(out_access, cap, "%s", g_access_token);
    pthread_mutex_unlock(&g_mu);
    return true;
}

static void fetch_me(const char *access) {
    char resp[4096];
    if (openpak_http_request("GET", "/api/recomp/v1/me", NULL, access, NULL, resp, sizeof resp) != 200)
        return;
    char handle[64] = "", dname[64] = "";
    uint64_t pid = 0;
    json_get_str(resp, "handle", handle, sizeof handle);
    json_get_str(resp, "display_name", dname, sizeof dname);
    json_get_u64(resp, "pid", &pid);
    pthread_mutex_lock(&g_mu);
    if (handle[0]) snprintf(g_handle, sizeof g_handle, "%s", handle);
    if (dname[0]) snprintf(g_display_name, sizeof g_display_name, "%s", dname);
    if (pid) g_pid = pid;
    save_tokens_locked();
    pthread_mutex_unlock(&g_mu);
}

bool openpak_ensure_id_token(char *out_jwt, size_t jwt_cap, uint64_t *out_pid) {
    pthread_mutex_lock(&g_mu);
    if (g_id_token[0] && now_epoch() + 60 < g_id_token_exp) {
        if (out_jwt && jwt_cap) snprintf(out_jwt, jwt_cap, "%s", g_id_token);
        if (out_pid) *out_pid = g_pid;
        pthread_mutex_unlock(&g_mu);
        return true;
    }
    pthread_mutex_unlock(&g_mu);

    char access[OP_TOKEN_CAP];
    if (!refresh_access_token_if_needed(access, sizeof access)) return false;

    char req_body[128], resp[OP_JWT_CAP + 1024];
    snprintf(req_body, sizeof req_body, "{\"title_id\":\"%s\",\"os\":\"%s\"}",
             OPENPAK_SMO_TITLE_ID, openpak_os_name());
    int code = openpak_http_request("POST", "/api/recomp/v1/switch/id-token", "application/json",
                                    access, req_body, resp, sizeof resp);
    if (code != 200) {
        LOG("[openpak] switch id-token failed (HTTP %d)\n", code);
        return false;
    }
    char jwt[OP_JWT_CAP] = "", nick[64] = "";
    uint64_t pid = 0, exp_in = 3600;
    if (!json_get_str(resp, "id_token", jwt, sizeof jwt) || !jwt[0]) return false;
    json_get_u64(resp, "pid", &pid);
    json_get_u64(resp, "expires_in", &exp_in);
    json_get_str(resp, "nickname", nick, sizeof nick);

    pthread_mutex_lock(&g_mu);
    snprintf(g_id_token, sizeof g_id_token, "%s", jwt);
    if (pid) g_pid = pid;
    if (nick[0] && !g_display_name[0]) snprintf(g_display_name, sizeof g_display_name, "%s", nick);
    g_id_token_exp = now_epoch() + (int64_t)exp_in;
    if (out_jwt && jwt_cap) snprintf(out_jwt, jwt_cap, "%s", g_id_token);
    if (out_pid) *out_pid = g_pid;
    pthread_mutex_unlock(&g_mu);
    LOG("[openpak] minted Switch BAAS id_token (pid %llu)\n", (unsigned long long)g_pid);
    return true;
}

uint64_t openpak_cached_pid(void) {
    pthread_mutex_lock(&g_mu);
    uint64_t p = g_pid;
    pthread_mutex_unlock(&g_mu);
    return p;
}

bool openpak_cached_display_name(char *out, size_t cap) {
    pthread_mutex_lock(&g_mu);
    const char *src = g_display_name[0] ? g_display_name : g_handle;
    bool ok = src[0] != 0;
    if (ok && out && cap) snprintf(out, cap, "%s", src);
    pthread_mutex_unlock(&g_mu);
    return ok;
}

static void send_presence(const char *state) {
    char access[OP_TOKEN_CAP];
    if (!refresh_access_token_if_needed(access, sizeof access)) return;
    char body[256], resp[256];
    snprintf(body, sizeof body, "{\"state\":\"%s\",\"app_id\":\"%s\",\"os\":\"%s\"}",
             state, OPENPAK_SMO_TITLE_ID, openpak_os_name());
    openpak_http_request("POST", "/api/recomp/v1/presence", "application/json",
                         access, body, resp, sizeof resp);
}

static void *heartbeat_main(void *arg) {
    (void)arg;
    ensure_endpoints_fresh();
    ensure_pins_fresh();
    while (!atomic_load(&g_hb_stop)) {
        if (settings_openpak() && openpak_signed_in()) send_presence("playing");
        for (int i = 0; i < 45 && !atomic_load(&g_hb_stop); i++) {
#ifdef _WIN32
            Sleep(1000);
#else
            sleep(1);
#endif
        }
    }
    if (openpak_signed_in()) send_presence("offline");
    atomic_store(&g_hb_running, false);
    return NULL;
}

static void start_heartbeat_if_needed(void) {
    if (!settings_openpak() || !openpak_signed_in()) return;
    bool expected = false;
    if (atomic_compare_exchange_strong(&g_hb_running, &expected, true)) {
        atomic_store(&g_hb_stop, false);
        if (pthread_create(&g_hb_thread, NULL, heartbeat_main, NULL) != 0)
            atomic_store(&g_hb_running, false);
    }
}

// ---- browser OAuth 2.0 PKCE loopback login

static bool query_param(const char *query, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *p = query; *p;) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            url_decode(p + kl + 1, seg - kl - 1, out, cap);
            return true;
        }
        p += seg + (amp ? 1 : 0);
    }
    return false;
}

static void *login_thread(void *arg) {
    (void)arg;
#ifdef _WIN32
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
#endif
    uint8_t rv[32], rs[16];
    if (!fill_random(rv, sizeof rv) || !fill_random(rs, sizeof rs)) {
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "Could not generate random PKCE verifier");
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }
    char verifier[64], challenge[64], state[40];
    openpak_base64url(rv, sizeof rv, verifier, sizeof verifier);
    openpak_pkce_challenge(verifier, challenge);
    openpak_base64url(rs, sizeof rs, state, sizeof state);

    op_sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == OP_SOCK_BAD) {
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "Could not open local sign-in listener");
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(srv, 4) != 0) {
        op_close_sock(srv);
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "Could not bind 127.0.0.1 callback port");
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }
    socklen_t alen = sizeof addr;
    getsockname(srv, (struct sockaddr *)&addr, &alen);
    int port = (int)ntohs(addr.sin_port);

    char redirect[96], enc_redirect[160], auth_url[768];
    snprintf(redirect, sizeof redirect, "http://127.0.0.1:%d/callback", port);
    url_encode(redirect, enc_redirect, sizeof enc_redirect);
    snprintf(auth_url, sizeof auth_url,
             "%s/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s"
             "&scope=identity+friends+presence+game:switch+bcat&code_challenge=%s"
             "&code_challenge_method=S256&state=%s",
             openpak_base_url(), OPENPAK_CLIENT_ID, enc_redirect, challenge, state);

    LOG("[openpak] opening browser for OAuth PKCE sign-in (callback port %d)\n", port);
    open_browser_url(auth_url);

    char code[512] = "", got_state[64] = "", oauth_err[96] = "";
    bool got_cb = false;
    int64_t deadline = now_epoch() + 180;
    while (!atomic_load(&g_login_cancel) && now_epoch() < deadline && !got_cb) {
#ifdef _WIN32
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        struct timeval tv = {0, 250000};
        if (select(0, &rfds, NULL, NULL, &tv) <= 0) continue;
#else
        struct pollfd pfd = {.fd = srv, .events = POLLIN};
        if (poll(&pfd, 1, 250) <= 0) continue;
#endif
        op_sock_t c = accept(srv, NULL, NULL);
        if (c == OP_SOCK_BAD) continue;
        char req[4096];
        int rn = recv(c, req, (int)(sizeof req - 1), 0);
        if (rn > 0) {
            req[rn] = 0;
            char method[16] = "", target[1024] = "";
            if (sscanf(req, "%15s %1023s", method, target) == 2 && strncmp(target, "/callback?", 10) == 0) {
                const char *q = target + 10;
                query_param(q, "code", code, sizeof code);
                query_param(q, "state", got_state, sizeof got_state);
                query_param(q, "error", oauth_err, sizeof oauth_err);
                got_cb = true;
                const char *html = oauth_err[0]
                    ? "<!doctype html><html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Sign-in cancelled</h2><p>You can close this tab and return to Super Mario Odyssey.</p></body></html>"
                    : "<!doctype html><html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Signed in to OpenPak</h2><p>You can close this tab and return to Super Mario Odyssey.</p></body></html>";
                char resp[512];
                int n = snprintf(resp, sizeof resp,
                                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                 "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                                 strlen(html), html);
                send(c, resp, n, 0);
            } else {
                const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send(c, nf, (int)strlen(nf), 0);
            }
        }
        op_close_sock(c);
    }
    op_close_sock(srv);

    if (atomic_load(&g_login_cancel)) {
        pthread_mutex_lock(&g_mu);
        g_state = g_refresh_token[0] ? OPENPAK_SIGNED_IN : OPENPAK_IDLE;
        g_error[0] = 0;
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }
    if (!got_cb || oauth_err[0] || !code[0] || strcmp(got_state, state) != 0) {
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "%s",
                 oauth_err[0] ? oauth_err : (!got_cb ? "Sign-in timed out" : "Invalid OAuth callback state"));
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }

    char enc_code[1024], body[2048], resp[4096];
    url_encode(code, enc_code, sizeof enc_code);
    snprintf(body, sizeof body,
             "grant_type=authorization_code&client_id=%s&code=%s&redirect_uri=%s&code_verifier=%s",
             OPENPAK_CLIENT_ID, enc_code, enc_redirect, verifier);
    int status = openpak_http_request("POST", "/oauth/token", "application/x-www-form-urlencoded",
                                      NULL, body, resp, sizeof resp);
    char acc[OP_TOKEN_CAP] = "", ref[OP_TOKEN_CAP] = "";
    uint64_t exp_in = 3600;
    if (status != 200 || !json_get_str(resp, "access_token", acc, sizeof acc) || !acc[0]) {
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "Token exchange failed (HTTP %d)", status);
        pthread_mutex_unlock(&g_mu);
        atomic_store(&g_login_busy, false);
        return NULL;
    }
    json_get_str(resp, "refresh_token", ref, sizeof ref);
    json_get_u64(resp, "expires_in", &exp_in);

    pthread_mutex_lock(&g_mu);
    snprintf(g_access_token, sizeof g_access_token, "%s", acc);
    snprintf(g_refresh_token, sizeof g_refresh_token, "%s", ref);
    g_access_exp = now_epoch() + (int64_t)exp_in;
    g_id_token[0] = 0;
    g_id_token_exp = 0;
    g_state = OPENPAK_SIGNED_IN;
    g_error[0] = 0;
    save_tokens_locked();
    pthread_mutex_unlock(&g_mu);

    fetch_me(acc);
    ensure_endpoints_fresh();
    ensure_pins_fresh();
    start_heartbeat_if_needed();
    LOG("[openpak] sign-in complete\n");
    atomic_store(&g_login_busy, false);
    return NULL;
}

// ---- public lifecycle

void openpak_init(const char *data_root) {
    pthread_mutex_lock(&g_mu);
    if (data_root && data_root[0]) snprintf(g_data_root, sizeof g_data_root, "%s", data_root);
    if (!g_inited) {
        g_inited = true;
        load_tokens_locked();
    }
    pthread_mutex_unlock(&g_mu);
    start_heartbeat_if_needed();
}

void openpak_shutdown(void) {
    atomic_store(&g_login_cancel, true);
    if (atomic_load(&g_hb_running)) {
        atomic_store(&g_hb_stop, true);
        pthread_join(g_hb_thread, NULL);
    }
}

void openpak_status(OpenPakStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_mu);
    out->state = g_state;
    snprintf(out->handle, sizeof out->handle, "%s", g_handle);
    snprintf(out->display_name, sizeof out->display_name, "%s", g_display_name);
    out->pid = g_pid;
    snprintf(out->error, sizeof out->error, "%s", g_error);
    pthread_mutex_unlock(&g_mu);
}

bool openpak_signed_in(void) {
    pthread_mutex_lock(&g_mu);
    bool ok = (g_state == OPENPAK_SIGNED_IN) && (g_access_token[0] != 0 || g_refresh_token[0] != 0);
    pthread_mutex_unlock(&g_mu);
    return ok;
}

void openpak_login_start(const char *data_root) {
    openpak_init(data_root);
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_login_busy, &expected, true)) return;
    atomic_store(&g_login_cancel, false);
    pthread_mutex_lock(&g_mu);
    g_state = OPENPAK_SIGNING_IN;
    g_error[0] = 0;
    pthread_mutex_unlock(&g_mu);
    pthread_t th;
    if (pthread_create(&th, NULL, login_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        atomic_store(&g_login_busy, false);
        pthread_mutex_lock(&g_mu);
        g_state = OPENPAK_ERROR;
        snprintf(g_error, sizeof g_error, "Could not start sign-in thread");
        pthread_mutex_unlock(&g_mu);
    }
}

void openpak_login_cancel(void) {
    atomic_store(&g_login_cancel, true);
}

void openpak_logout(const char *data_root) {
    openpak_init(data_root);
    char ref[OP_TOKEN_CAP] = "";
    pthread_mutex_lock(&g_mu);
    snprintf(ref, sizeof ref, "%s", g_refresh_token);
    nx_wipe(g_access_token, sizeof g_access_token);
    nx_wipe(g_refresh_token, sizeof g_refresh_token);
    nx_wipe(g_id_token, sizeof g_id_token);
    g_access_exp = 0;
    g_id_token_exp = 0;
    g_handle[0] = 0;
    g_display_name[0] = 0;
    g_pid = 0;
    g_state = OPENPAK_IDLE;
    g_error[0] = 0;
    char path[1300];
    token_file_path(path, sizeof path);
    remove(path);
    pthread_mutex_unlock(&g_mu);

    if (ref[0]) {
        char enc[OP_TOKEN_CAP * 2], body[OP_TOKEN_CAP * 2 + 128], resp[256];
        url_encode(ref, enc, sizeof enc);
        snprintf(body, sizeof body, "token=%s&client_id=%s", enc, OPENPAK_CLIENT_ID);
        openpak_http_request("POST", "/oauth/revoke", "application/x-www-form-urlencoded",
                             NULL, body, resp, sizeof resp);
    }
}
