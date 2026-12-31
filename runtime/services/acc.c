// acc:u0 (one local user) and the preselected-user launch parameter.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../openpak.h"
#include "../paths.h"
#include "../settings.h"

// The one local user. Offline (vanilla) a fixed id; online (settings_online: a code mod's multiplayer, whose servers
// tell players apart by this id) one of this install's own - random, made once and kept in the data root - so two
// players of this port on one server aren't the same player. Its nickname: settings_player_name - ODYSSEY_PLAYER_NAME,
// else the menu's Player name, else "Link".
uint8_t g_user_id[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

void acc_user_id_init(void) {
    static int done;
    if (done || !settings_online()) return;
    done = 1;
    char path[1200];
    snprintf(path, sizeof path, "%s/online-account.bin", rt_data_root());
    uint8_t id[16];
    FILE *f = fopen(path, "rb");
    if (f && fread(id, 1, 16, f) == 16) {
        fclose(f);
        memcpy(g_user_id, id, 16);
        return;
    }
    if (f) fclose(f);
    for (int i = 0; i < 16; i += 4) {
#ifdef _WIN32
        unsigned int r = 0;
        rand_s(&r);
#else
        uint32_t r = arc4random();
#endif
        memcpy(id + i, &r, 4);
    }
    id[15] |= 1;  // (never the zero id: nn::account's "no user")
    if ((f = fopen(path, "wb"))) { fwrite(id, 1, 16, f); fclose(f); }
    memcpy(g_user_id, id, 16);
    LOG("[acc] online: this install's own account id (%s)\n", path);
}

static const char *user_name(void) {
    if (settings_openpak()) {
        static char op_name[64];
        if (openpak_cached_display_name(op_name, sizeof op_name)) return op_name;
    }
    return settings_player_name();
}

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset((void *)(uintptr_t)c->addr, 0, c->size);
    if (c->size >= 16) memcpy((void *)(uintptr_t)c->addr, g_user_id, 16);
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        memcpy(resp->data, g_user_id, 16);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        snprintf((char *)resp->data + 24, 0x21, "%s", user_name());  // (nickname: 0x20 bytes and its terminator)
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset((void *)(uintptr_t)out_buf(req, 0)->addr, 0, out_buf(req, 0)->size);
        break;
    }
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetImageSize
    case 11: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // LoadImage
    default: LOG("[acc] IProfile cmd %u (ok)\n", req->cmd);
    }
}

typedef struct {
    uint32_t event_r;
    uint32_t result;
} AccAsyncState;

static void acc_async_handler(Service *s, IpcReq *req, IpcResp *resp) {
    AccAsyncState *st = s->state;
    switch (req->cmd) {
    case 0:  // GetSystemEvent
        resp->copy_handles[resp->ncopy++] = st->event_r;
        break;
    case 1:  // Cancel
        break;
    case 2:  // HasDone
        OUT(uint8_t, 0) = 1;
        resp_size(resp, 1);
        break;
    case 3:  // GetResult
        resp->result = st->result;
        break;
    default:
        LOG("[acc] IAsyncContext cmd %u (ok)\n", req->cmd);
        break;
    }
}

static void acc_async_close(Service *s) {
    free(s->state);
    s->state = NULL;
}

static Service *acc_async_done(uint32_t result) {
    AccAsyncState *st = calloc(1, sizeof *st);
    if (!st) return NULL;
    uint32_t w = 0, r = 0;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    st->event_r = r;
    st->result = result;
    Service *svc = service_new("IAsyncContext", acc_async_handler, st);
    svc->on_close = acc_async_close;
    return svc;
}

static char g_cached_jwt[8192];

static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:  // CheckAvailability
        if (settings_openpak() && !openpak_signed_in()) resp->result = MAKE_RESULT(124, 100);
        break;
    case 1: {  // GetAccountId (u64 NSA ID)
        uint64_t pid = 0x1234567890abcdefull;
        if (settings_openpak()) {
            uint64_t op_pid = openpak_cached_pid();
            if (!op_pid) {
                kernel_ungated_begin();
                openpak_ensure_id_token(g_cached_jwt, sizeof g_cached_jwt, &op_pid);
                kernel_ungated_end();
            }
            if (op_pid) pid = op_pid;
        }
        OUT(uint64_t, 0) = pid;
        resp_size(resp, 8);
        break;
    }
    case 2: {  // EnsureIdTokenCacheAsync -> IAsyncContext
        uint32_t res = RES_OK;
        if (settings_openpak()) {
            uint64_t op_pid = 0;
            kernel_ungated_begin();
            bool ok = openpak_ensure_id_token(g_cached_jwt, sizeof g_cached_jwt, &op_pid);
            kernel_ungated_end();
            if (!ok) res = MAKE_RESULT(124, 100);
        }
        Service *ctx = acc_async_done(res);
        if (ctx) ipc_return_object(resp, ctx);
        else resp->result = MAKE_RESULT(1, 2);
        break;
    }
    case 3: {  // LoadIdTokenCache -> u32 size, out buffer
        IpcBuf *b = out_buf(req, 0);
        uint32_t n = 0;
        if (settings_openpak() && g_cached_jwt[0] && b && b->size) {
            size_t len = strlen(g_cached_jwt) + 1;
            if (len > b->size) len = (size_t)b->size;
            memcpy((void *)(uintptr_t)b->addr, g_cached_jwt, len);
            ((char *)(uintptr_t)b->addr)[len - 1] = 0;
            n = (uint32_t)(len - 1);
        }
        OUT(uint32_t, 0) = n;
        resp_size(resp, 4);
        break;
    }
    default: LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    acc_user_id_init();
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 1; resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = !memcmp(req->data, g_user_id, 16); resp_size(resp, 1); break;
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: ipc_return_object(resp, service_new("IProfile", profile, NULL)); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: LOG("[acc] acc:u0 cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
