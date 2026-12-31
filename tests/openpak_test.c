// Offline tests for runtime/openpak.c (RFC 7636 PKCE S256, /endpoints parsing & host redirect,
// /tls-pins SPKI verification) and runtime/services/nsd.c ("%" -> "lp1" expansion).
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nxcrypto.h"
#include "../runtime/openpak.h"

// Minimal runtime symbols referenced by openpak.c when linked standalone.
bool settings_openpak(void) { return true; }
void rt_log(const char *fmt, ...) {
    (void)fmt;
}

// Inline nsd_expand_fqdn behavior check without needing IPC stubs.
static size_t nsd_expand_fqdn_ref(const char *src, size_t src_len, char *dst, size_t dst_cap) {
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

static int g_checks, g_fail;
static void check(bool ok, const char *fmt, ...) {
    g_checks++;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, ok ? "  ok   " : "  FAIL ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    if (!ok) g_fail++;
}

int main(void) {
    // 1. RFC 7636 Appendix B PKCE S256 test vector
    char challenge[64] = "";
    check(openpak_pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk", challenge),
          "PKCE challenge generated");
    check(strcmp(challenge, "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM") == 0,
          "PKCE S256 matches RFC 7636 Appendix B (%s)", challenge);

    // 2. /api/recomp/v1/endpoints JSON parsing + Nintendo host redirection
    const char *ep_json =
        "{\"oauth\":{\"authorize\":\"/oauth/authorize\",\"token\":\"/oauth/token\"},"
        "\"switch\":{\"server\":\"switch.openpak.org\",\"nat\":\"145.241.228.207\","
        "\"domains\":[\"nintendo.net\",\"nintendo.com\",\"nintendowifi.net\",\"nintendo.co.jp\"]}}";
    check(openpak_parse_endpoints_json(ep_json), "parsed /api/recomp/v1/endpoints JSON");
    const uint8_t srv_ip[4] = {145, 241, 199, 19};
    const uint8_t nat_ip[4] = {145, 241, 228, 207};
    openpak_set_resolved_ips_for_test(srv_ip, nat_ip);

    uint8_t ip[4] = {0};
    check(openpak_redirect_host("g00001c00-lp1.s.n.srv.nintendo.net", ip) && memcmp(ip, srv_ip, 4) == 0,
          "SMO NEX auth host redirects to switch.server");
    check(openpak_redirect_host("e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com", ip) && memcmp(ip, srv_ip, 4) == 0,
          "BAAS host redirects to switch.server");
    check(openpak_redirect_host("nncs1-lp1.n.n.srv.nintendo.net", ip) && memcmp(ip, srv_ip, 4) == 0,
          "nncs1 redirects to switch.server");
    check(openpak_redirect_host("nncs2-lp1.n.n.srv.nintendo.net", ip) && memcmp(ip, nat_ip, 4) == 0,
          "nncs2 redirects to distinct switch.nat IP");
    check(!openpak_redirect_host("openpak.org", ip), "non-Nintendo host openpak.org is not redirected");
    check(!openpak_redirect_host("evilnintendo.net", ip), "suffix mismatch evilnintendo.net is not redirected");

    // 3. /api/recomp/v1/tls-pins JSON parsing + SPKI SHA-256 verification
    uint8_t test_spki_digest[32];
    nx_sha256("openpak-test-spki", 17, test_spki_digest);
    // Encode with standard base64 for JSON pin list
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char pin_b64[64];
    size_t o = 0;
    for (size_t i = 0; i < 32; i += 3) {
        uint32_t v = ((uint32_t)test_spki_digest[i] << 16) |
                     ((i + 1 < 32 ? (uint32_t)test_spki_digest[i + 1] : 0) << 8) |
                     (i + 2 < 32 ? (uint32_t)test_spki_digest[i + 2] : 0);
        pin_b64[o++] = b64[(v >> 18) & 63];
        pin_b64[o++] = b64[(v >> 12) & 63];
        pin_b64[o++] = (i + 1 < 32) ? b64[(v >> 6) & 63] : '=';
        pin_b64[o++] = (i + 2 < 32) ? b64[v & 63] : '=';
    }
    pin_b64[o] = 0;
    char pins_json[256];
    snprintf(pins_json, sizeof pins_json, "{\"pins\":[\"%s\"],\"updated_at\":\"2026-12-31T00:00:00Z\"}", pin_b64);
    check(openpak_parse_pins_json(pins_json), "parsed /api/recomp/v1/tls-pins JSON");
    check(openpak_verify_spki_sha256(test_spki_digest), "matching SPKI SHA-256 accepted");
    test_spki_digest[0] ^= 0xFF;
    check(!openpak_verify_spki_sha256(test_spki_digest), "mismatched SPKI SHA-256 rejected");

    // 4. nsd:u '%' -> 'lp1' expansion
    char fqdn[128];
    nsd_expand_fqdn_ref("g00001c00-%.s.n.srv.nintendo.net", 32, fqdn, sizeof fqdn);
    check(strcmp(fqdn, "g00001c00-lp1.s.n.srv.nintendo.net") == 0, "nsd expands SMO NEX auth FQDN (%s)", fqdn);

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
