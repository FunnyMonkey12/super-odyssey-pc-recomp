// OS-native TLS backend for runtime/services/ssl.c when OpenPak online is enabled:
//   - Linux:   runtime dlopen("libssl.so.3" / "libssl.so.1.1") — zero build-time libssl-dev dep
//   - Windows: native Schannel (-lsecur32 -lcrypt32)
//   - macOS:   native Security.framework (-framework Security)
//
// Redirected Switch hosts (*.nintendo.net / *.nintendo.com / *.nintendowifi.net) verify the peer
// certificate chain's SubjectPublicKeyInfo SHA-256 against OpenPak's live /api/recomp/v1/tls-pins.
// Any other host verifies against the OS trust store.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../nxcrypto.h"
#include "../openpak.h"
#include "../settings.h"
#include "bsd_state.h"
#include "ssl_tls.h"

// Minimal ASN.1 DER extractor for SubjectPublicKeyInfo from a raw X.509 certificate:
// Certificate ::= SEQUENCE { tbsCertificate SEQUENCE { [0] version?, serial, sigAlg, issuer,
//                            validity, subject, subjectPublicKeyInfo SEQUENCE ... }, ... }
// Used on macOS (and available everywhere) so SPKI pinning needs zero external ASN.1 libraries.
static bool der_next_tlv(const uint8_t *buf, size_t len, size_t *off, uint8_t *tag,
                         const uint8_t **val, size_t *vlen, size_t *tlv_start, size_t *tlv_len) {
    if (*off >= len) return false;
    size_t start = *off;
    uint8_t t = buf[(*off)++];
    if (*off >= len) return false;
    uint8_t lb = buf[(*off)++];
    size_t n = 0;
    if ((lb & 0x80) == 0) {
        n = lb;
    } else {
        int nb = lb & 0x7F;
        if (nb == 0 || nb > 4 || *off + (size_t)nb > len) return false;
        for (int i = 0; i < nb; i++) n = (n << 8) | buf[(*off)++];
    }
    if (*off + n > len) return false;
    if (tag) *tag = t;
    if (val) *val = buf + *off;
    if (vlen) *vlen = n;
    if (tlv_start) *tlv_start = start;
    if (tlv_len) *tlv_len = (*off - start) + n;
    *off += n;
    return true;
}

static bool x509_der_spki_sha256(const uint8_t *der, size_t der_len, uint8_t out[32]) {
    size_t off = 0;
    uint8_t tag = 0;
    const uint8_t *cert_val = NULL, *tbs_val = NULL;
    size_t cert_len = 0, tbs_len = 0;
    if (!der_next_tlv(der, der_len, &off, &tag, &cert_val, &cert_len, NULL, NULL) || tag != 0x30) return false;
    size_t coff = 0;
    if (!der_next_tlv(cert_val, cert_len, &coff, &tag, &tbs_val, &tbs_len, NULL, NULL) || tag != 0x30) return false;
    size_t toff = 0;
    // Optional explicit [0] version
    if (toff < tbs_len && tbs_val[toff] == 0xA0) {
        if (!der_next_tlv(tbs_val, tbs_len, &toff, NULL, NULL, NULL, NULL, NULL)) return false;
    }
    // Skip: serialNumber, signature, issuer, validity, subject (5 fields)
    for (int i = 0; i < 5; i++) {
        if (!der_next_tlv(tbs_val, tbs_len, &toff, NULL, NULL, NULL, NULL, NULL)) return false;
    }
    // Next element is SubjectPublicKeyInfo (SEQUENCE)
    size_t spki_start = 0, spki_len = 0;
    if (!der_next_tlv(tbs_val, tbs_len, &toff, &tag, NULL, NULL, &spki_start, &spki_len) || tag != 0x30)
        return false;
    nx_sha256(tbs_val + spki_start, spki_len, out);
    return true;
}

#if defined(__linux__)
// ================================================================== Linux (dlopen OpenSSL 3 / 1.1)
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>

#define OSSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define OSSL_TLSEXT_NAMETYPE_host_name 0
#define OSSL_ERROR_WANT_READ 2
#define OSSL_ERROR_WANT_WRITE 3

typedef struct {
    bool tried, ok;
    void *(*TLS_client_method)(void);
    void *(*SSL_CTX_new)(const void *meth);
    void (*SSL_CTX_free)(void *ctx);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx);
    void *(*SSL_new)(void *ctx);
    void (*SSL_free)(void *ssl);
    int (*SSL_set_fd)(void *ssl, int fd);
    long (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_set_alpn_protos)(void *ssl, const uint8_t *protos, unsigned int len);
    int (*SSL_connect)(void *ssl);
    int (*SSL_read)(void *ssl, void *buf, int num);
    int (*SSL_peek)(void *ssl, void *buf, int num);
    int (*SSL_write)(void *ssl, const void *buf, int num);
    int (*SSL_pending)(const void *ssl);
    int (*SSL_get_error)(const void *ssl, int ret);
    int (*SSL_shutdown)(void *ssl);
    long (*SSL_get_verify_result)(const void *ssl);
    void *(*SSL_get_peer_cert_chain)(const void *ssl);
    void *(*SSL_get1_peer_certificate)(const void *ssl);
    void (*X509_free)(void *x);
    int (*i2d_X509)(void *x, unsigned char **out);
    int (*OPENSSL_sk_num)(const void *sk);
    void *(*OPENSSL_sk_value)(const void *sk, int i);
    void (*CRYPTO_free)(void *ptr, const char *file, int line);
} OsslApi;

static OsslApi g_ossl;

static bool ossl_load(void) {
    if (g_ossl.tried) return g_ossl.ok;
    g_ossl.tried = true;
    void *libssl = dlopen("libssl.so.3", RTLD_LAZY | RTLD_LOCAL);
    void *libcrypto = dlopen("libcrypto.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!libssl || !libcrypto) {
        if (libssl) dlclose(libssl);
        if (libcrypto) dlclose(libcrypto);
        libssl = dlopen("libssl.so.1.1", RTLD_LAZY | RTLD_LOCAL);
        libcrypto = dlopen("libcrypto.so.1.1", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!libssl || !libcrypto) {
        LOG("[ssl-tls] could not load libssl.so.3 or libssl.so.1.1\n");
        return false;
    }
#define LOAD(h, fn) do { *(void **)&g_ossl.fn = dlsym(h, #fn); if (!g_ossl.fn) { LOG("[ssl-tls] missing symbol %s\n", #fn); return false; } } while (0)
    LOAD(libssl, TLS_client_method);
    LOAD(libssl, SSL_CTX_new);
    LOAD(libssl, SSL_CTX_free);
    LOAD(libssl, SSL_CTX_set_default_verify_paths);
    LOAD(libssl, SSL_new);
    LOAD(libssl, SSL_free);
    LOAD(libssl, SSL_set_fd);
    LOAD(libssl, SSL_ctrl);
    LOAD(libssl, SSL_set_alpn_protos);
    LOAD(libssl, SSL_connect);
    LOAD(libssl, SSL_read);
    LOAD(libssl, SSL_peek);
    LOAD(libssl, SSL_write);
    LOAD(libssl, SSL_pending);
    LOAD(libssl, SSL_get_error);
    LOAD(libssl, SSL_shutdown);
    LOAD(libssl, SSL_get_verify_result);
    LOAD(libssl, SSL_get_peer_cert_chain);
    *(void **)&g_ossl.SSL_get1_peer_certificate = dlsym(libssl, "SSL_get1_peer_certificate");
    if (!g_ossl.SSL_get1_peer_certificate)
        *(void **)&g_ossl.SSL_get1_peer_certificate = dlsym(libssl, "SSL_get_peer_certificate");
    LOAD(libcrypto, X509_free);
    LOAD(libcrypto, i2d_X509);
    LOAD(libcrypto, OPENSSL_sk_num);
    LOAD(libcrypto, OPENSSL_sk_value);
    LOAD(libcrypto, CRYPTO_free);
#undef LOAD
    g_ossl.ok = true;
    return true;
}

struct SslTlsConn {
    void *ctx;
    void *ssl;
    int fd;
};

static bool ossl_verify_openpak_pins(void *ssl) {
    bool pinned = false;
    void *chain = g_ossl.SSL_get_peer_cert_chain(ssl);
    if (chain) {
        int n = g_ossl.OPENSSL_sk_num(chain);
        for (int i = 0; i < n && !pinned; i++) {
            void *cert = g_ossl.OPENSSL_sk_value(chain, i);
            unsigned char *der = NULL;
            int dlen = cert ? g_ossl.i2d_X509(cert, &der) : 0;
            if (dlen > 0 && der) {
                uint8_t digest[32];
                if (x509_der_spki_sha256(der, (size_t)dlen, digest) && openpak_verify_spki_sha256(digest))
                    pinned = true;
                g_ossl.CRYPTO_free(der, __FILE__, __LINE__);
            }
        }
    }
    if (!pinned && g_ossl.SSL_get1_peer_certificate) {
        void *leaf = g_ossl.SSL_get1_peer_certificate(ssl);
        if (leaf) {
            unsigned char *der = NULL;
            int dlen = g_ossl.i2d_X509(leaf, &der);
            if (dlen > 0 && der) {
                uint8_t digest[32];
                if (x509_der_spki_sha256(der, (size_t)dlen, digest) && openpak_verify_spki_sha256(digest))
                    pinned = true;
                g_ossl.CRYPTO_free(der, __FILE__, __LINE__);
            }
            g_ossl.X509_free(leaf);
        }
    }
    return pinned;
}

static SslTlsConn *linux_handshake(int32_t guest_fd, const char *host, const uint8_t *alpn, uint32_t alpn_len,
                                   bool verify_peer) {
    if (!ossl_load()) return NULL;
    int fd = (int)bsd_host_fd(guest_fd);
    if (fd < 0) return NULL;
    void *ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_client_method());
    if (!ctx) return NULL;
    g_ossl.SSL_CTX_set_default_verify_paths(ctx);
    void *ssl = g_ossl.SSL_new(ctx);
    if (!ssl) { g_ossl.SSL_CTX_free(ctx); return NULL; }
    g_ossl.SSL_set_fd(ssl, fd);
    if (host && host[0])
        g_ossl.SSL_ctrl(ssl, OSSL_CTRL_SET_TLSEXT_HOSTNAME, OSSL_TLSEXT_NAMETYPE_host_name, (void *)host);
    if (alpn && alpn_len > 0)
        g_ossl.SSL_set_alpn_protos(ssl, alpn, alpn_len);

    int rc = 0;
    for (;;) {
        rc = g_ossl.SSL_connect(ssl);
        if (rc == 1) break;
        int err = g_ossl.SSL_get_error(ssl, rc);
        if (err == OSSL_ERROR_WANT_READ || err == OSSL_ERROR_WANT_WRITE) {
            struct pollfd pfd = {.fd = fd, .events = (short)(err == OSSL_ERROR_WANT_READ ? POLLIN : POLLOUT)};
            if (poll(&pfd, 1, 15000) <= 0) { rc = -1; break; }
            continue;
        }
        break;
    }
    if (rc != 1) {
        LOG("[ssl-tls] handshake failed for \"%s\"\n", host ? host : "");
        g_ossl.SSL_free(ssl);
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    if (verify_peer) {
        bool ok = openpak_is_switch_host(host)
            ? ossl_verify_openpak_pins(ssl)
            : (g_ossl.SSL_get_verify_result(ssl) == 0);
        if (!ok) {
            LOG("[ssl-tls] certificate verification failed for \"%s\"\n", host ? host : "");
            g_ossl.SSL_shutdown(ssl);
            g_ossl.SSL_free(ssl);
            g_ossl.SSL_CTX_free(ctx);
            return NULL;
        }
    }
    SslTlsConn *c = calloc(1, sizeof *c);
    if (!c) { g_ossl.SSL_free(ssl); g_ossl.SSL_CTX_free(ctx); return NULL; }
    c->ctx = ctx; c->ssl = ssl; c->fd = fd;
    return c;
}

static int linux_read(SslTlsConn *c, uint8_t *buf, size_t cap) {
    int n = g_ossl.SSL_read(c->ssl, buf, (int)(cap > 65536 ? 65536 : cap));
    if (n > 0) return n;
    int err = g_ossl.SSL_get_error(c->ssl, n);
    if (err == OSSL_ERROR_WANT_READ || err == OSSL_ERROR_WANT_WRITE) return -2;
    return n == 0 ? 0 : -1;
}

static int linux_peek(SslTlsConn *c, uint8_t *buf, size_t cap) {
    int n = g_ossl.SSL_peek(c->ssl, buf, (int)(cap > 65536 ? 65536 : cap));
    if (n > 0) return n;
    int err = g_ossl.SSL_get_error(c->ssl, n);
    if (err == OSSL_ERROR_WANT_READ || err == OSSL_ERROR_WANT_WRITE) return -2;
    return n == 0 ? 0 : -1;
}

static int linux_write(SslTlsConn *c, const uint8_t *buf, size_t len) {
    int n = g_ossl.SSL_write(c->ssl, buf, (int)(len > 65536 ? 65536 : len));
    if (n > 0) return n;
    int err = g_ossl.SSL_get_error(c->ssl, n);
    if (err == OSSL_ERROR_WANT_READ || err == OSSL_ERROR_WANT_WRITE) return -2;
    return -1;
}

static int linux_pending(SslTlsConn *c) { return g_ossl.SSL_pending(c->ssl); }

static uint32_t linux_poll(SslTlsConn *c, uint32_t events, uint32_t timeout_ms) {
    if ((events & 1) && g_ossl.SSL_pending(c->ssl) > 0) return 1;
    struct pollfd pfd = {.fd = c->fd, .events = 0};
    if (events & 1) pfd.events |= POLLIN;
    if (events & 2) pfd.events |= POLLOUT;
    if (events & 4) pfd.events |= POLLPRI;
    int r = poll(&pfd, 1, (int)timeout_ms);
    if (r <= 0) return 0;
    uint32_t out = 0;
    if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) out |= 1;
    if (pfd.revents & POLLOUT) out |= 2;
    if (pfd.revents & POLLPRI) out |= 4;
    return out & events;
}

static void linux_close(SslTlsConn *c, bool close_socket, int32_t guest_fd) {
    if (c) {
        if (c->ssl) { g_ossl.SSL_shutdown(c->ssl); g_ossl.SSL_free(c->ssl); }
        if (c->ctx) g_ossl.SSL_CTX_free(c->ctx);
        free(c);
    }
    if (close_socket && guest_fd >= 0) bsd_close_fd(guest_fd);
}

static const SslTlsBackend g_backend = {
    .handshake = linux_handshake,
    .read = linux_read,
    .peek = linux_peek,
    .write = linux_write,
    .pending = linux_pending,
    .poll = linux_poll,
    .close = linux_close,
};

#elif defined(_WIN32)
// ================================================================== Windows (native Schannel)
#define SECURITY_WIN32
#include <winsock2.h>
#include <windows.h>
#include <schannel.h>
#define Service win32_ntsecapi_Service
#include <security.h>
#undef Service
#include <wincrypt.h>

struct SslTlsConn {
    SOCKET sock;
    CredHandle cred;
    CtxtHandle ctxt;
    SecPkgContext_StreamSizes sizes;
    bool has_cred, has_ctxt;
    uint8_t *enc_buf;
    size_t enc_len, enc_cap;
    uint8_t *dec_buf;
    size_t dec_off, dec_len, dec_cap;
};

static bool win_send_all(SOCKET s, const uint8_t *p, size_t n) {
    while (n > 0) {
        int k = send(s, (const char *)p, (int)(n > 65536 ? 65536 : n), 0);
        if (k <= 0) return false;
        p += k; n -= (size_t)k;
    }
    return true;
}

static bool win_verify_cert(CtxtHandle *ctxt, const char *host, bool is_switch) {
    PCCERT_CONTEXT peer = NULL;
    if (QueryContextAttributesA(ctxt, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &peer) != SEC_E_OK || !peer)
        return false;
    bool ok = false;
    if (is_switch) {
        // Check leaf first, then every cert in the received/built chain via SPKI SHA-256.
        uint8_t digest[32];
        if (x509_der_spki_sha256(peer->pbCertEncoded, peer->cbCertEncoded, digest) &&
            openpak_verify_spki_sha256(digest)) {
            ok = true;
        } else {
            CERT_CHAIN_PARA para;
            memset(&para, 0, sizeof para);
            para.cbSize = sizeof para;
            PCCERT_CHAIN_CONTEXT chain = NULL;
            if (CertGetCertificateChain(NULL, peer, NULL, peer->hCertStore, &para, 0, NULL, &chain) && chain) {
                for (DWORD i = 0; i < chain->cChain && !ok; i++) {
                    PCERT_SIMPLE_CHAIN sc = chain->rgpChain[i];
                    for (DWORD j = 0; j < sc->cElement && !ok; j++) {
                        PCCERT_CONTEXT ce = sc->rgpElement[j]->pCertContext;
                        if (ce && x509_der_spki_sha256(ce->pbCertEncoded, ce->cbCertEncoded, digest) &&
                            openpak_verify_spki_sha256(digest))
                            ok = true;
                    }
                }
                CertFreeCertificateChain(chain);
            }
        }
    } else {
        CERT_CHAIN_PARA para;
        memset(&para, 0, sizeof para);
        para.cbSize = sizeof para;
        PCCERT_CHAIN_CONTEXT chain = NULL;
        if (CertGetCertificateChain(NULL, peer, NULL, peer->hCertStore, &para, 0, NULL, &chain) && chain) {
            wchar_t whost[256] = {0};
            if (host) MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 256);
            HTTPSPolicyCallbackData pol;
            memset(&pol, 0, sizeof pol);
            pol.cbStruct = sizeof pol;
            pol.dwAuthType = AUTHTYPE_SERVER;
            pol.pwszServerName = whost[0] ? whost : NULL;
            CERT_CHAIN_POLICY_PARA pp;
            memset(&pp, 0, sizeof pp);
            pp.cbSize = sizeof pp;
            pp.pvExtraPolicyPara = &pol;
            CERT_CHAIN_POLICY_STATUS ps;
            memset(&ps, 0, sizeof ps);
            ps.cbSize = sizeof ps;
            if (CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &pp, &ps) && ps.dwError == 0)
                ok = true;
            CertFreeCertificateChain(chain);
        }
    }
    CertFreeCertificateContext(peer);
    return ok;
}

static void win_free_conn(SslTlsConn *c) {
    if (!c) return;
    if (c->has_ctxt) DeleteSecurityContext(&c->ctxt);
    if (c->has_cred) FreeCredentialsHandle(&c->cred);
    free(c->enc_buf);
    free(c->dec_buf);
    free(c);
}

static SslTlsConn *win_handshake(int32_t guest_fd, const char *host, const uint8_t *alpn, uint32_t alpn_len,
                                 bool verify_peer) {
    (void)alpn; (void)alpn_len;
    SOCKET sock = (SOCKET)bsd_host_fd(guest_fd);
    if (sock == INVALID_SOCKET) return NULL;
    SslTlsConn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->sock = sock;
    c->enc_cap = 32768; c->enc_buf = malloc(c->enc_cap);
    c->dec_cap = 32768; c->dec_buf = malloc(c->dec_cap);
    if (!c->enc_buf || !c->dec_buf) { win_free_conn(c); return NULL; }

    SCHANNEL_CRED sc;
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION;
    if (AcquireCredentialsHandleA(NULL, (SEC_CHAR *)UNISP_NAME_A, SECPKG_CRED_OUTBOUND, NULL, &sc,
                                  NULL, NULL, &c->cred, NULL) != SEC_E_OK) {
        win_free_conn(c);
        return NULL;
    }
    c->has_cred = true;

    DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                  ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
    SecBuffer out_buf = {0, SECBUFFER_TOKEN, NULL};
    SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, &out_buf};
    DWORD out_flags = 0;
    SECURITY_STATUS ss = InitializeSecurityContextA(&c->cred, NULL, (SEC_CHAR *)(host ? host : ""),
                                                    flags, 0, 0, NULL, 0, &c->ctxt, &out_desc, &out_flags, NULL);
    if (ss != SEC_I_CONTINUE_NEEDED) { win_free_conn(c); return NULL; }
    c->has_ctxt = true;
    if (out_buf.cbBuffer && out_buf.pvBuffer) {
        bool sent = win_send_all(sock, (const uint8_t *)out_buf.pvBuffer, out_buf.cbBuffer);
        FreeContextBuffer(out_buf.pvBuffer);
        if (!sent) { win_free_conn(c); return NULL; }
    }

    while (ss == SEC_I_CONTINUE_NEEDED || ss == SEC_E_INCOMPLETE_MESSAGE) {
        if (c->enc_len == 0 || ss == SEC_E_INCOMPLETE_MESSAGE) {
            if (c->enc_len == c->enc_cap) {
                size_t nc = c->enc_cap * 2;
                uint8_t *nb = realloc(c->enc_buf, nc);
                if (!nb) { win_free_conn(c); return NULL; }
                c->enc_buf = nb; c->enc_cap = nc;
            }
            int k = recv(sock, (char *)(c->enc_buf + c->enc_len), (int)(c->enc_cap - c->enc_len), 0);
            if (k <= 0) { win_free_conn(c); return NULL; }
            c->enc_len += (size_t)k;
        }
        SecBuffer in_bufs[2] = {
            {(unsigned long)c->enc_len, SECBUFFER_TOKEN, c->enc_buf},
            {0, SECBUFFER_EMPTY, NULL},
        };
        SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in_bufs};
        out_buf.cbBuffer = 0; out_buf.pvBuffer = NULL; out_buf.BufferType = SECBUFFER_TOKEN;
        ss = InitializeSecurityContextA(&c->cred, &c->ctxt, (SEC_CHAR *)(host ? host : ""),
                                        flags, 0, 0, &in_desc, 0, NULL, &out_desc, &out_flags, NULL);
        if (ss == SEC_E_INCOMPLETE_MESSAGE) continue;
        if (out_buf.cbBuffer && out_buf.pvBuffer) {
            bool sent = win_send_all(sock, (const uint8_t *)out_buf.pvBuffer, out_buf.cbBuffer);
            FreeContextBuffer(out_buf.pvBuffer);
            if (!sent) { win_free_conn(c); return NULL; }
        }
        if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
            memmove(c->enc_buf, c->enc_buf + (c->enc_len - in_bufs[1].cbBuffer), in_bufs[1].cbBuffer);
            c->enc_len = in_bufs[1].cbBuffer;
        } else {
            c->enc_len = 0;
        }
        if (ss != SEC_E_OK && ss != SEC_I_CONTINUE_NEEDED) { win_free_conn(c); return NULL; }
    }

    if (QueryContextAttributesA(&c->ctxt, SECPKG_ATTR_STREAM_SIZES, &c->sizes) != SEC_E_OK) {
        win_free_conn(c);
        return NULL;
    }
    if (verify_peer && !win_verify_cert(&c->ctxt, host, openpak_is_switch_host(host))) {
        LOG("[ssl-tls] Schannel certificate verification failed for \"%s\"\n", host ? host : "");
        win_free_conn(c);
        return NULL;
    }
    return c;
}

static int win_fill_dec(SslTlsConn *c) {
    for (;;) {
        if (c->dec_len > c->dec_off) return 1;
        c->dec_off = c->dec_len = 0;
        if (c->enc_len > 0) {
            SecBuffer bufs[4] = {
                {(unsigned long)c->enc_len, SECBUFFER_DATA, c->enc_buf},
                {0, SECBUFFER_EMPTY, NULL},
                {0, SECBUFFER_EMPTY, NULL},
                {0, SECBUFFER_EMPTY, NULL},
            };
            SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};
            SECURITY_STATUS ss = DecryptMessage(&c->ctxt, &desc, 0, NULL);
            if (ss == SEC_E_OK || ss == SEC_I_RENEGOTIATE) {
                for (int i = 0; i < 4; i++) {
                    if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                        if (bufs[i].cbBuffer > c->dec_cap) {
                            uint8_t *nb = realloc(c->dec_buf, bufs[i].cbBuffer);
                            if (!nb) return -1;
                            c->dec_buf = nb; c->dec_cap = bufs[i].cbBuffer;
                        }
                        memcpy(c->dec_buf, bufs[i].pvBuffer, bufs[i].cbBuffer);
                        c->dec_off = 0; c->dec_len = bufs[i].cbBuffer;
                    }
                }
                size_t extra = 0;
                for (int i = 0; i < 4; i++) {
                    if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                        extra = bufs[i].cbBuffer;
                        memmove(c->enc_buf, bufs[i].pvBuffer, extra);
                        break;
                    }
                }
                c->enc_len = extra;
                if (c->dec_len > 0) return 1;
                continue;
            }
            if (ss == SEC_I_CONTEXT_EXPIRED) return 0;
            if (ss != SEC_E_INCOMPLETE_MESSAGE) return -1;
        }
        if (c->enc_len == c->enc_cap) {
            size_t nc = c->enc_cap * 2;
            uint8_t *nb = realloc(c->enc_buf, nc);
            if (!nb) return -1;
            c->enc_buf = nb; c->enc_cap = nc;
        }
        int k = recv(c->sock, (char *)(c->enc_buf + c->enc_len), (int)(c->enc_cap - c->enc_len), 0);
        if (k == 0) return 0;
        if (k < 0) return WSAGetLastError() == WSAEWOULDBLOCK ? -2 : -1;
        c->enc_len += (size_t)k;
    }
}

static int win_read(SslTlsConn *c, uint8_t *buf, size_t cap) {
    int st = win_fill_dec(c);
    if (st <= 0) return st;
    size_t avail = c->dec_len - c->dec_off;
    size_t n = avail < cap ? avail : cap;
    memcpy(buf, c->dec_buf + c->dec_off, n);
    c->dec_off += n;
    return (int)n;
}

static int win_peek(SslTlsConn *c, uint8_t *buf, size_t cap) {
    int st = win_fill_dec(c);
    if (st <= 0) return st;
    size_t avail = c->dec_len - c->dec_off;
    size_t n = avail < cap ? avail : cap;
    memcpy(buf, c->dec_buf + c->dec_off, n);
    return (int)n;
}

static int win_write(SslTlsConn *c, const uint8_t *buf, size_t len) {
    size_t chunk = len > c->sizes.cbMaximumMessage ? c->sizes.cbMaximumMessage : len;
    size_t total = c->sizes.cbHeader + chunk + c->sizes.cbTrailer;
    uint8_t *msg = malloc(total);
    if (!msg) return -1;
    memcpy(msg + c->sizes.cbHeader, buf, chunk);
    SecBuffer bufs[4] = {
        {c->sizes.cbHeader, SECBUFFER_STREAM_HEADER, msg},
        {(unsigned long)chunk, SECBUFFER_DATA, msg + c->sizes.cbHeader},
        {c->sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, msg + c->sizes.cbHeader + chunk},
        {0, SECBUFFER_EMPTY, NULL},
    };
    SecBufferDesc desc = {SECBUFFER_VERSION, 4, bufs};
    if (EncryptMessage(&c->ctxt, 0, &desc, 0) != SEC_E_OK) { free(msg); return -1; }
    size_t wire = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
    bool ok = win_send_all(c->sock, msg, wire);
    free(msg);
    return ok ? (int)chunk : -1;
}

static int win_pending(SslTlsConn *c) { return (int)(c->dec_len - c->dec_off); }

static uint32_t win_poll(SslTlsConn *c, uint32_t events, uint32_t timeout_ms) {
    if ((events & 1) && c->dec_len > c->dec_off) return 1;
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds); FD_ZERO(&wfds); FD_ZERO(&efds);
    if (events & 1) FD_SET(c->sock, &rfds);
    if (events & 2) FD_SET(c->sock, &wfds);
    if (events & 4) FD_SET(c->sock, &efds);
    struct timeval tv = {(long)(timeout_ms / 1000), (long)((timeout_ms % 1000) * 1000)};
    int r = select(0, (events & 1) ? &rfds : NULL, (events & 2) ? &wfds : NULL, (events & 4) ? &efds : NULL, &tv);
    if (r <= 0) return 0;
    uint32_t out = 0;
    if ((events & 1) && FD_ISSET(c->sock, &rfds)) out |= 1;
    if ((events & 2) && FD_ISSET(c->sock, &wfds)) out |= 2;
    if ((events & 4) && FD_ISSET(c->sock, &efds)) out |= 4;
    return out;
}

static void win_close(SslTlsConn *c, bool close_socket, int32_t guest_fd) {
    win_free_conn(c);
    if (close_socket && guest_fd >= 0) bsd_close_fd(guest_fd);
}

static const SslTlsBackend g_backend = {
    .handshake = win_handshake,
    .read = win_read,
    .peek = win_peek,
    .write = win_write,
    .pending = win_pending,
    .poll = win_poll,
    .close = win_close,
};

#elif defined(__APPLE__)
// ================================================================== macOS (native Security.framework)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/SecureTransport.h>
#include <Security/Security.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct SslTlsConn {
    SSLContextRef ctx;
    int fd;
};

static OSStatus mac_io_read(SSLConnectionRef ref, void *data, size_t *len) {
    int fd = (int)(intptr_t)ref;
    size_t want = *len, got = 0;
    while (got < want) {
        ssize_t n = recv(fd, (uint8_t *)data + got, want - got, 0);
        if (n > 0) { got += (size_t)n; continue; }
        *len = got;
        if (n == 0) return got > 0 ? errSSLWouldBlock : errSSLClosedGraceful;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return errSSLWouldBlock;
        return errSSLClosedAbort;
    }
    *len = got;
    return noErr;
}

static OSStatus mac_io_write(SSLConnectionRef ref, const void *data, size_t *len) {
    int fd = (int)(intptr_t)ref;
    size_t want = *len, sent = 0;
    while (sent < want) {
        ssize_t n = send(fd, (const uint8_t *)data + sent, want - sent, 0);
        if (n > 0) { sent += (size_t)n; continue; }
        *len = sent;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return errSSLWouldBlock;
        return errSSLClosedAbort;
    }
    *len = sent;
    return noErr;
}

static bool mac_verify_openpak_pins(SSLContextRef ctx) {
    SecTrustRef trust = NULL;
    if (SSLCopyPeerTrust(ctx, &trust) != noErr || !trust) return false;
    bool ok = false;
    CFIndex n = SecTrustGetCertificateCount(trust);
    for (CFIndex i = 0; i < n && !ok; i++) {
        SecCertificateRef cert = SecTrustGetCertificateAtIndex(trust, i);
        CFDataRef der = cert ? SecCertificateCopyData(cert) : NULL;
        if (der) {
            uint8_t digest[32];
            if (x509_der_spki_sha256(CFDataGetBytePtr(der), (size_t)CFDataGetLength(der), digest) &&
                openpak_verify_spki_sha256(digest))
                ok = true;
            CFRelease(der);
        }
    }
    CFRelease(trust);
    return ok;
}

static SslTlsConn *mac_handshake(int32_t guest_fd, const char *host, const uint8_t *alpn, uint32_t alpn_len,
                                 bool verify_peer) {
    (void)alpn; (void)alpn_len;
    int fd = (int)bsd_host_fd(guest_fd);
    if (fd < 0) return NULL;
    SSLContextRef ctx = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
    if (!ctx) return NULL;
    SSLSetIOFuncs(ctx, mac_io_read, mac_io_write);
    SSLSetConnection(ctx, (SSLConnectionRef)(intptr_t)fd);
    if (host && host[0]) SSLSetPeerDomainName(ctx, host, strlen(host));
    bool is_switch = openpak_is_switch_host(host);
    if (is_switch || !verify_peer) SSLSetSessionOption(ctx, kSSLSessionOptionBreakOnServerAuth, true);

    OSStatus st;
    do {
        st = SSLHandshake(ctx);
        if (st == errSSLServerAuthCompleted) {
            if (verify_peer && is_switch && !mac_verify_openpak_pins(ctx)) {
                SSLClose(ctx);
                CFRelease(ctx);
                return NULL;
            }
            st = errSSLWouldBlock;
            continue;
        }
        if (st == errSSLWouldBlock) {
            struct pollfd pfd = {.fd = fd, .events = POLLIN | POLLOUT};
            if (poll(&pfd, 1, 15000) <= 0) break;
        }
    } while (st == errSSLWouldBlock);
    if (st != noErr) { CFRelease(ctx); return NULL; }
    SslTlsConn *c = calloc(1, sizeof *c);
    if (!c) { SSLClose(ctx); CFRelease(ctx); return NULL; }
    c->ctx = ctx; c->fd = fd;
    return c;
}

static int mac_read(SslTlsConn *c, uint8_t *buf, size_t cap) {
    size_t got = 0;
    OSStatus st = SSLRead(c->ctx, buf, cap, &got);
    if (got > 0) return (int)got;
    if (st == errSSLWouldBlock) return -2;
    if (st == errSSLClosedGraceful || st == errSSLClosedNoNotify) return 0;
    return -1;
}

static int mac_peek(SslTlsConn *c, uint8_t *buf, size_t cap) { return mac_read(c, buf, cap); }

static int mac_write(SslTlsConn *c, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    OSStatus st = SSLWrite(c->ctx, buf, len, &sent);
    if (sent > 0) return (int)sent;
    if (st == errSSLWouldBlock) return -2;
    return -1;
}

static int mac_pending(SslTlsConn *c) {
    size_t n = 0;
    return SSLGetBufferedReadSize(c->ctx, &n) == noErr ? (int)n : 0;
}

static uint32_t mac_poll(SslTlsConn *c, uint32_t events, uint32_t timeout_ms) {
    if ((events & 1) && mac_pending(c) > 0) return 1;
    struct pollfd pfd = {.fd = c->fd, .events = 0};
    if (events & 1) pfd.events |= POLLIN;
    if (events & 2) pfd.events |= POLLOUT;
    int r = poll(&pfd, 1, (int)timeout_ms);
    if (r <= 0) return 0;
    uint32_t out = 0;
    if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) out |= 1;
    if (pfd.revents & POLLOUT) out |= 2;
    return out & events;
}

static void mac_close(SslTlsConn *c, bool close_socket, int32_t guest_fd) {
    if (c) {
        if (c->ctx) { SSLClose(c->ctx); CFRelease(c->ctx); }
        free(c);
    }
    if (close_socket && guest_fd >= 0) bsd_close_fd(guest_fd);
}

#pragma clang diagnostic pop

static const SslTlsBackend g_backend = {
    .handshake = mac_handshake,
    .read = mac_read,
    .peek = mac_peek,
    .write = mac_write,
    .pending = mac_pending,
    .poll = mac_poll,
    .close = mac_close,
};
#endif

void ssl_tls_init(void) {
    if (settings_openpak()) ssl_register_tls_backend(&g_backend);
}
