// OpenPak Recomp API client (https://docs.openpak.org/contributors/recomp-api/):
// optional, opt-in browser OAuth 2.0 PKCE (S256) sign-in, token persistence, Switch BAAS
// id_token minting, dynamic endpoint & SPKI TLS pin discovery, and live presence heartbeat.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPENPAK_CLIENT_ID "recomp-smo"
#define OPENPAK_SMO_TITLE_ID "0100000000010000"

enum {
    OPENPAK_IDLE = 0,
    OPENPAK_SIGNING_IN,
    OPENPAK_SIGNED_IN,
    OPENPAK_ERROR,
};

typedef struct {
    int state;
    char handle[64];
    char display_name[64];
    uint64_t pid;
    char error[192];
} OpenPakStatus;

// Lifecycle: load saved tokens (if any) from <data_root>/openpak.json and start presence
// heartbeat when enabled and signed in. Safe to call repeatedly.
void openpak_init(const char *data_root);
void openpak_shutdown(void);

// Snapshot current UI-facing sign-in state.
void openpak_status(OpenPakStatus *out);
bool openpak_signed_in(void);

// Begin browser OAuth 2.0 + PKCE (S256) sign-in on a background thread using a dynamic
// RFC 8252 loopback listener (http://127.0.0.1:<ephemeral>/callback).
void openpak_login_start(const char *data_root);
void openpak_login_cancel(void);
void openpak_logout(const char *data_root);

// Mint or return a cached Switch BAAS JWT id_token for Super Mario Odyssey (0100000000010000).
// Writes NUL-terminated JWT into out_jwt and sets *out_pid to the player's Switch NSA ID.
// Blocking network call — invoke off the guest core gate.
bool openpak_ensure_id_token(char *out_jwt, size_t jwt_cap, uint64_t *out_pid);
uint64_t openpak_cached_pid(void);
bool openpak_cached_display_name(char *out, size_t cap);

// Dynamic Nintendo Switch hostname redirection (from GET /api/recomp/v1/endpoints).
// Returns true and writes 4 network-order IPv4 bytes if host matches an OpenPak Switch domain
// (routing nncs2-* to switch.nat and all other Switch domains to switch.server).
bool openpak_redirect_host(const char *host, uint8_t out_ipv4[4]);
bool openpak_is_switch_host(const char *host);

// SPKI SHA-256 certificate pinning (from GET /api/recomp/v1/tls-pins).
// Returns true if any certificate SPKI SHA-256 digest in a peer chain matches a live pin.
bool openpak_verify_spki_sha256(const uint8_t sha256[32]);

// Helpers exposed for unit testing (tests/openpak_test.c).
size_t openpak_base64url(const uint8_t *in, size_t len, char *out, size_t cap);
bool openpak_pkce_challenge(const char *verifier, char out[64]);
bool openpak_parse_endpoints_json(const char *json);
bool openpak_parse_pins_json(const char *json);
void openpak_set_resolved_ips_for_test(const uint8_t server[4], const uint8_t nat[4]);

#ifdef __cplusplus
}
#endif
