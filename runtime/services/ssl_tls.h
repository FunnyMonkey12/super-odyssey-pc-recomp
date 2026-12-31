// Optional real TLS backend hook for runtime/services/ssl.c (active only when OpenPak online
// is enabled). Registered at runtime so tests/ssl_trace_test.c links ssl.c standalone with no
// network or TLS library dependency.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct SslTlsConn SslTlsConn;

typedef struct SslTlsBackend {
    // Establish a TLS session over guest_fd for host (SNI) with optional ALPN wire list
    // ({u8 len, bytes}...). verify_peer mirrors Switch SslVerifyOption (PeerCa|HostName).
    // Returns a handle on success, or NULL on failure.
    SslTlsConn *(*handshake)(int32_t guest_fd, const char *host, const uint8_t *alpn, uint32_t alpn_len,
                             bool verify_peer);
    // Returns bytes transferred (>0), 0 on clean EOF, -1 on error, -2 on would-block.
    int (*read)(SslTlsConn *c, uint8_t *buf, size_t cap);
    int (*peek)(SslTlsConn *c, uint8_t *buf, size_t cap);
    int (*write)(SslTlsConn *c, const uint8_t *buf, size_t len);
    int (*pending)(SslTlsConn *c);
    // Poll events bitmask (1=read, 2=write, 4=except) with timeout_ms.
    uint32_t (*poll)(SslTlsConn *c, uint32_t events, uint32_t timeout_ms);
    void (*close)(SslTlsConn *c, bool close_socket, int32_t guest_fd);
} SslTlsBackend;

void ssl_register_tls_backend(const SslTlsBackend *backend);
void ssl_tls_init(void);
