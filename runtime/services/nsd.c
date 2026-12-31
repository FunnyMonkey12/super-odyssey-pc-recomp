// nsd:u / nsd:a (nn::nsd::detail::IManager): Switch environment identifier and FQDN
// placeholder expansion ("%" -> "lp1") used by NEX clients before DNS lookup.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

// Expand every '%' in src to "lp1" (e.g. "g00001c00-%.s.n.srv.nintendo.net" ->
// "g00001c00-lp1.s.n.srv.nintendo.net"), writing NUL-terminated output into dst.
size_t nsd_expand_fqdn(const char *src, size_t src_len, char *dst, size_t dst_cap) {
    if (!dst || !dst_cap) return 0;
    size_t o = 0;
    for (size_t i = 0; i < src_len && src[i] && o + 1 < dst_cap; i++) {
        if (src[i] == '%') {
            const char *env = "lp1";
            for (size_t k = 0; env[k] && o + 1 < dst_cap; k++) dst[o++] = env[k];
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = 0;
    return o;
}

static void nsd_handle(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 12: {  // GetEnvironmentIdentifier -> char[8] out buffer ("lp1")
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) {
            memset((void *)(uintptr_t)b->addr, 0, (size_t)b->size);
            snprintf((char *)(uintptr_t)b->addr, (size_t)b->size, "lp1");
        }
        break;
    }
    case 20:    // Resolve: in Fqdn[0x100] -> out Fqdn[0x100]
    case 21: {  // ResolveEx: in Fqdn[0x100] -> u32 err, out Fqdn[0x100]
        IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
        if (out && out->size) {
            memset((void *)(uintptr_t)out->addr, 0, (size_t)out->size);
            if (in && in->size) {
                nsd_expand_fqdn((const char *)(uintptr_t)in->addr, (size_t)in->size,
                                (char *)(uintptr_t)out->addr, (size_t)out->size);
            }
        }
        if (req->cmd == 21) {
            OUT(uint32_t, 0) = 0;
            resp_size(resp, 4);
        }
        break;
    }
    default:
        LOG("[nsd] %s cmd %u (ok)\n", s->name, req->cmd);
        resp_size(resp, 0x10);
        break;
    }
}

SERVICE("nsd:u", nsd_u) { nsd_handle(s, req, resp); }
SERVICE("nsd:a", nsd_a) { nsd_handle(s, req, resp); }
