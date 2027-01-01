// SoftAP + HTTPS-only web UI. Security layer ported from the v1 node (_archive_v1/docs/SECURITY.md):
// esp_https_server, per-device self-signed EC P-256 certificate in NVS, admin password as salted PBKDF2
// hash, 128-bit session cookie (HttpOnly, Secure, SameSite=Strict), per-session CSRF token in a header
// on every POST, escalating login lockout, hardening headers with a per-request CSP nonce.
//
// Two modes (docs/FLEET_DESIGN.md section 4, phase 1):
// - SETUP (unconfigured, no admin password): open, visible AP "node-XXXX-setup" on channel 1 with a
//   captive portal: a DNS server answers every name with 192.168.4.1, and a plain-HTTP server on port 80
//   answers every path (OS connectivity checks included) with one static page that links to
//   https://192.168.4.1/ -- the ONLY plain-HTTP content, it carries no data. HTTPS serves the setup page
//   and POST /api/setup (admin password, optional hotspot), which creates the fleet identity and answers
//   with the fleet WiFi credentials; the node then reboots (never while armed) as the fleet AP.
// - CONFIGURED: visible WPA2 AP "nodes-XXXX" (fleet SSID, generated password; a hidden SSID adds no
//   security, design section 11), normal UI and API, login with the admin password. No plain HTTP.
//
// The web server never drives hardware: it posts "@web ..." commands to the safety task or raises
// the STOP flag. Firing additionally needs the firmware arm state (self-tests, OE readback, loaded
// battery check) and, by default, a press of the BOOT button on the node itself.
#include "board.h"
#if OFW_SHOW
#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include "wifiman.h"
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include <esp_https_server.h>
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/oid.h"
#include "mbedtls/asn1.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "net.h"
#include "identity.h"
#include "model.h"
#include "safety.h"
#include "olog.h"
#include "stacks.h"
#include "webui.h"
#include "ota.h"
#include "mesh.h"
#include "esp_ota_ops.h"
#include "tlsdyn.h"
#include "leds.h"
#include "wsdelta.h"
#include "esp_heap_caps.h"
#include "bb.h"
#include "lwip/sockets.h"
#include <unistd.h>
#include <esp_wifi.h>

// 2026-12-30: the WiFi driver's own buffers are capped. The Arduino core starts it with 32 dynamic RX and 32 dynamic
// TX buffers of ~2.3 kB each (WiFiGeneric.cpp): up to ~148 kB, more than this node ever has free. A burst of
// traffic (DMX streams, several browsers, scans of other programs) let the driver take the heap down to < 1 kB for a
// moment (measured on board 1 with heapwatch.cpp: every allocation below 20 kB free was esf_buf_alloc_dynamic).
// 12 RX + 16 TX bound it to ~65 kB; frames over that are dropped by the driver (TCP sends them again, the mesh
// repeats its commands and the DMX stream sends the next frame anyway). rx_ba_win 6 stays <= 12 and <= 2 x static 4.
// build.sh wraps esp_wifi_init for every variant.
static const int WIFI_RX_DYN = 12, WIFI_TX_DYN = 16;
extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t *config);
extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t *config)
{
    wifi_init_config_t c = *config;
#if OFW_WIFI_NOCAP  // bench A/B only
    return __real_esp_wifi_init(&c);
#endif
    if (c.dynamic_rx_buf_num > WIFI_RX_DYN) c.dynamic_rx_buf_num = WIFI_RX_DYN;
    if (c.tx_buf_type == 1 && c.dynamic_tx_buf_num > WIFI_TX_DYN) c.dynamic_tx_buf_num = WIFI_TX_DYN;
    if (c.rx_ba_win > c.dynamic_rx_buf_num) c.rx_ba_win = c.dynamic_rx_buf_num;
    return __real_esp_wifi_init(&c);
}

// Web sessions are stateless and valid on every node of the fleet (design section 2, phase 4): the cookie
// is a token ver | era | expiry | random | MAC, MAC = HMAC-SHA256(K_tok, token fields | password version |
// key version) truncated to 16 bytes, K_tok = HKDF-SHA256(fleet secret, "ofw-tok-v1"). Expiry counts on the
// fleet session clock (mesh_session_clock: an era chosen by the first master + seconds, carried in the
// FLEET record, kept across master changes; a whole-fleet restart starts a new era = everyone logs in
// again). The CSRF token is HMAC(K_tok, "csrf" | random): the same on every node. A password change (any
// node, replicated) or a fleet key rotation ends every session fleet-wide; logout ends it on this node only.
static const uint32_t SESS_TTL_S = 30u * 60u;
struct Tok {
    uint8_t ver;
    uint32_t era, exp;
    uint8_t rnd[8];
    uint8_t mac[16];
} __attribute__((packed));
struct Session {
    Tok t;
    uint8_t csrf[16];
};
static Session s_cur;                       // the session of the request being served (httpd: one at a time)
static uint8_t s_ktok[32];
static volatile bool s_ktok_ok = false;     // K_tok cached (net_keys_changed() clears it)
static uint8_t s_ktok_kv = 0;
static uint8_t s_logout[6][8];              // random parts logged out on this node
static uint32_t s_logout_exp[6];
static int s_logout_i = 0;
static volatile uint32_t s_last_auth_ms = 0;  // last request with a valid session (LED, HELLO client flag)
static char s_renew_cookie[160];            // sliding expiry: re-issued cookie for the current response
static uint32_t s_fails = 0, s_lock_until = 0;
static httpd_handle_t s_httpd = nullptr;
static httpd_handle_t s_http80 = nullptr;  // port 80: redirect to https://192.168.4.1/ (setup mode and fleet AP)
static DNSServer *s_dns = nullptr;         // captive DNS on the AP (setup mode and fleet AP; AsyncUDP, own task)
static volatile bool s_revoke = false;     // USB resetpw / fleet password adopted: drop every session
static volatile uint32_t s_revoke_gen = 0; // +1 per revocation (a login that straddles one is refused)
static bool s_setup_mode = false;
static char *s_cert = nullptr, *s_key = nullptr;
static size_t s_cert_len = 0, s_key_len = 0;
static bool s_up = false;

// ---------------------------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------------------------
static int hexnib(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int from_hex(const char *s, uint8_t *out, int maxn)
{
    int n = 0;
    while (s[0] && s[1] && n < maxn) {
        int h = hexnib(s[0]), l = hexnib(s[1]);
        if (h < 0 || l < 0) break;
        out[n++] = (uint8_t)((h << 4) | l);
        s += 2;
    }
    return n;
}

// Request work memory: on the heap only while a request needs it (static buffers would take that heap from
// the TLS sessions all the time). Wiped and freed at the end of the handler.
struct ReqBuf {
    uint8_t *p;
    size_t n;
    explicit ReqBuf(size_t len) : p((uint8_t *)malloc(len)), n(len) {}
    ~ReqBuf()
    {
        if (p) {
            memset(p, 0, n);
            free(p);
        }
    }
};

static bool ct_eq_str(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b), m = la > lb ? la : lb;
    uint8_t d = (uint8_t)(la ^ lb);
    for (size_t i = 0; i < m; ++i) d |= (uint8_t)((i < la ? a[i] : 0) ^ (i < lb ? b[i] : 0));
    return d == 0;
}

static void json_str(String &j, const char *s)  // JSON string with escaping
{
    j += '"';
    for (; *s; ++s) {
        char c = *s;
        if (c == '"' || c == '\\') {
            j += '\\';
            j += c;
        } else if ((uint8_t)c < 0x20) {
            j += ' ';
        } else {
            j += c;
        }
    }
    j += '"';
}

static void sec_headers(httpd_req_t *r, const char *nonce)
{
    httpd_resp_set_hdr(r, "Strict-Transport-Security", "max-age=63072000");
    httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    static char csp[300];  // the httpd task serves one request at a time
    if (nonce) {
        snprintf(csp, sizeof(csp),
                 "default-src 'none'; script-src 'nonce-%s'; style-src 'nonce-%s'; connect-src 'self'; "
                 "img-src 'self'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'",
                 nonce, nonce);
    } else {
        snprintf(csp, sizeof(csp), "default-src 'none'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'");
    }
    httpd_resp_set_hdr(r, "Content-Security-Policy", csp);
}

static esp_err_t send_json(httpd_req_t *r, const char *status, const char *body)
{
    httpd_resp_set_status(r, status);
    sec_headers(r, nullptr);
    httpd_resp_set_type(r, "application/json");
    size_t n = strlen(body);
    if (n <= 2048) return httpd_resp_send(r, body, n);
    // phase 6a: a big answer in 1.4 kB pieces (chunked): a TLS record buffer of ~1.7 kB instead of the whole
    // answer (+340 B) and less in the TCP / WiFi buffers at once (the heap of the other clients)
    for (size_t o = 0; o < n; o += 1400) {
        size_t k = n - o < 1400 ? n - o : 1400;
        if (httpd_resp_send_chunk(r, body + o, k) != ESP_OK) return ESP_FAIL;
    }
    return httpd_resp_send_chunk(r, nullptr, 0);
}

// phase 6a: a big answer (JSON of several kB + its TLS record) while the heap is low (another client's TLS
// handshake right now): a clean 503 with Retry-After instead of failing half way; the page asks again
static uint32_t s_low503_n = 0;
static bool low_heap(httpd_req_t *r, uint32_t need)
{
    if (esp_get_free_heap_size() >= need) return false;
    s_low503_n++;
    httpd_resp_set_hdr(r, "Retry-After", "1");
    send_json(r, "503 Service Unavailable", "{\"error\":\"busy, retry\"}");
    return true;
}

static int read_body(httpd_req_t *r, char *buf, int max)
{
    int total = r->content_len;
    if (total < 0 || total >= max) return -1;
    int got = 0;
    while (got < total) {
        int k = httpd_req_recv(r, buf + got, total - got);
        if (k <= 0) return -1;
        got += k;
    }
    buf[got] = 0;
    return got;
}

static bool form_field(const char *body, const char *key, char *out, int max)
{
    int kl = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            int o = 0;
            while (*p && *p != '&' && o < max - 1) {
                char c = *p++;
                if (c == '+') {
                    c = ' ';
                } else if (c == '%' && p[0] && p[1]) {
                    int h = hexnib(p[0]), l = hexnib(p[1]);
                    if (h >= 0 && l >= 0) {
                        c = (char)((h << 4) | l);
                        p += 2;
                    }
                }
                out[o++] = c;
            }
            out[o] = 0;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static bool get_cookie(httpd_req_t *r, const char *name, char *out, int max)
{
    size_t len = httpd_req_get_hdr_value_len(r, "Cookie");
    if (!len || len > 511) return false;
    char c[512];
    if (httpd_req_get_hdr_value_str(r, "Cookie", c, sizeof(c)) != ESP_OK) return false;
    int nl = strlen(name);
    char *p = c;
    while (p && *p) {
        while (*p == ' ') p++;
        if (!strncmp(p, name, nl) && p[nl] == '=') {
            p += nl + 1;
            int o = 0;
            while (*p && *p != ';' && o < max - 1) out[o++] = *p++;
            out[o] = 0;
            return true;
        }
        p = strchr(p, ';');
        if (p) p++;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// sessions, lockout
// ---------------------------------------------------------------------------------------------
static bool locked(void) { return (int32_t)(millis() - s_lock_until) < 0; }

static void note_fail(void)
{
    s_fails++;
    // capped at 30 s: one client on the AP must not lock the operator out for long (review 2 #12)
    uint32_t b = s_fails < 3 ? 0 : s_fails < 5 ? 2000 : s_fails < 8 ? 10000 : 30000;
    if (b) s_lock_until = millis() + b;
    model_event("web login failed (%lu in a row)", (unsigned long)s_fails);
}

static bool ktok(uint8_t out[32])  // httpd task
{
    uint8_t kv = mesh_kver();
    if (!s_ktok_ok || kv != s_ktok_kv) {
        static const char info[] = "ofw-tok-v1";
        uint8_t sec[32];
        if (!id_fleet_secret(sec)) return false;  // a copy under the identity lock (a rotation may be storing)
        int e = mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), nullptr, 0, sec, sizeof(sec),
                             (const unsigned char *)info, sizeof(info) - 1, s_ktok, sizeof(s_ktok));
        if (!e) {
            // phase 6a: TLS session ticket key: random, per node, new at every key rotation (never derived from the
            // fleet secret: a node being removed holds that and could decrypt the tickets = the sessions)
            uint8_t tk[36];
            id_random_bytes(tk, sizeof(tk));
            tlsdyn_ticket_key(tk);
            memset(tk, 0, sizeof(tk));
        }
        memset(sec, 0, sizeof(sec));
        if (e) return false;
        s_ktok_kv = kv;
        s_ktok_ok = true;
    }
    memcpy(out, s_ktok, 32);
    return true;
}

static bool hmac16(const uint8_t key[32], const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint8_t out[16])
{
    uint8_t h[32];
    mbedtls_md_context_t c;
    mbedtls_md_init(&c);
    bool ok = !mbedtls_md_setup(&c, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) && !mbedtls_md_hmac_starts(&c, key, 32) &&
              !mbedtls_md_hmac_update(&c, a, al) && (!bl || !mbedtls_md_hmac_update(&c, b, bl)) &&
              !mbedtls_md_hmac_finish(&c, h);
    mbedtls_md_free(&c);
    memcpy(out, h, 16);
    return ok;
}

static bool tok_mac(const uint8_t key[32], const Tok &t, uint8_t out[16])
{
    const FleetIdentity *f = id_fleet();
    uint8_t ext[3] = {(uint8_t)(f ? f->rsv : 0), (uint8_t)(f ? f->rsv >> 8 : 0), mesh_kver()};  // password + key version
    return hmac16(key, (const uint8_t *)&t, offsetof(Tok, mac), ext, sizeof(ext), out);
}

static bool tok_csrf(const uint8_t key[32], const Tok &t, uint8_t out[16])
{
    return hmac16(key, (const uint8_t *)"csrf", 4, t.rnd, sizeof(t.rnd), out);
}

static void revoke_pending(void)  // httpd task only; set by another task (USB resetpw, mesh password adoption)
{
    // stateless tokens end by the password version in their MAC (fleet-wide once the new hash replicated)
    s_revoke = false;
}

static void cookie_of(const Tok &t, char *out, size_t n, uint32_t max_age)
{
    char hx[2 * sizeof(Tok) + 1];
    id_to_hex((const uint8_t *)&t, sizeof(Tok), hx);
    snprintf(out, n, "sid=%s; HttpOnly; Secure; SameSite=Strict; Path=/; Max-Age=%lu", hx, (unsigned long)max_age);
}

static Session *sess_new(void)  // nullptr: no fleet clock yet
{
    revoke_pending();
    uint32_t era, sec;
    uint8_t key[32];
    if (!mesh_session_clock(&era, &sec) || !ktok(key)) return nullptr;
    Session &s = s_cur;
    memset(&s, 0, sizeof(s));
    s.t.ver = 1;
    s.t.era = era;
    s.t.exp = sec + SESS_TTL_S;
    id_random_bytes(s.t.rnd, sizeof(s.t.rnd));
    bool ok = tok_mac(key, s.t, s.t.mac) && tok_csrf(key, s.t, s.csrf);
    memset(key, 0, sizeof(key));
    if (!ok) return nullptr;
    s_last_auth_ms = millis() | 1;
    return &s;
}

// A token is valid: era, expiry, MAC (password + key version), not logged out on this node.
static bool tok_valid(const Tok &t, uint8_t key[32], uint32_t *sec_out)
{
    uint32_t era, sec;
    uint8_t mac[16];
    if (t.ver != 1 || !mesh_session_clock(&era, &sec) || t.era != era || (int32_t)(t.exp - sec) <= 0 ||
        t.exp - sec > SESS_TTL_S + 60 || !ktok(key) || !tok_mac(key, t, mac) || !id_ct_eq(mac, t.mac, 16))
        return false;
    for (int i = 0; i < 6; ++i)
        if (s_logout_exp[i] && (int32_t)(s_logout_exp[i] - sec) > 0 && id_ct_eq(s_logout[i], t.rnd, 8)) return false;
    if (sec_out) *sec_out = sec;
    return true;
}

static Session *session_of(httpd_req_t *r)
{
    revoke_pending();
    s_renew_cookie[0] = 0;
    char hx[2 * sizeof(Tok) + 4];
    Tok t;
    if (!get_cookie(r, "sid", hx, sizeof(hx)) || strlen(hx) != 2 * sizeof(Tok) ||
        from_hex(hx, (uint8_t *)&t, sizeof(Tok)) != (int)sizeof(Tok) || t.ver != 1)
        return nullptr;
    uint32_t sec = 0;
    uint8_t key[32];
    if (!tok_valid(t, key, &sec)) {
        memset(key, 0, sizeof(key));
        return nullptr;
    }
    Session &s = s_cur;
    s.t = t;
    tok_csrf(key, t, s.csrf);
    // sliding expiry (30 min after the last use): re-issued when more than 5 min of it are used up
    if (t.exp - sec < SESS_TTL_S - 300) {
        s.t.exp = sec + SESS_TTL_S;
        if (tok_mac(key, s.t, s.t.mac)) {
            cookie_of(s.t, s_renew_cookie, sizeof(s_renew_cookie), SESS_TTL_S);
            httpd_resp_set_hdr(r, "Set-Cookie", s_renew_cookie);
        }
    }
    memset(key, 0, sizeof(key));
    s_last_auth_ms = millis() | 1;
    return &s;
}

static Session *need_session(httpd_req_t *r)
{
    Session *s = session_of(r);
    if (!s) send_json(r, "401 Unauthorized", "{\"error\":\"auth\"}");
    return s;
}

static Session *guard_post(httpd_req_t *r)
{
    Session *s = need_session(r);
    if (!s) return nullptr;
    char hv[40], want[33];
    id_to_hex(s->csrf, 16, want);
    if (httpd_req_get_hdr_value_str(r, "X-CSRF-Token", hv, sizeof(hv)) != ESP_OK || !ct_eq_str(hv, want)) {
        send_json(r, "403 Forbidden", "{\"error\":\"csrf\"}");
        return nullptr;
    }
    return s;
}

// ---------------------------------------------------------------------------------------------
// TLS material
// ---------------------------------------------------------------------------------------------
// nb/na: >= 40 bytes. "YYYYMMDDhhmmss" from __DATE__ ("Nov 22 2026"), notAfter = +825 days (approximate calendar).
static void cert_validity(char *nb, char *na)
{
    static const char *M = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {__DATE__[0], __DATE__[1], __DATE__[2], 0};
    int m = (int)((strstr(M, mon) - M) / 3) + 1;
    int d = atoi(__DATE__ + 4), y = atoi(__DATE__ + 7);
    snprintf(nb, 40, "%04d%02d%02d000000", y, m, d);
    // 825 days = 2 years + 95 days: move 2 years and 3 months, clamp the day to 28
    int y2 = y + 2, m2 = m + 3;
    if (m2 > 12) {
        m2 -= 12;
        y2++;
    }
    snprintf(na, 40, "%04d%02d%02d000000", y2, m2, d > 28 ? 28 : d);
}

// EC P-256 self-signed certificate. cn: subject; dns1/dns2: subjectAltName DNS entries (dns2 may be
// nullptr); the IP SAN is always 192.168.4.1. Returns PEM text.
static bool tls_generate(const char *cn_name, const char *dns1, const char *dns2, String &cert_out, String &key_out)
{
    mbedtls_pk_context key;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_x509write_cert crt;
    mbedtls_pk_init(&key);
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_x509write_crt_init(&crt);
    // heap, only while generating (setup mode; was 1.6 kB of static RAM)
    unsigned char *cbuf = (unsigned char *)malloc(1024), *kbuf = (unsigned char *)malloc(640);
    bool ok = false;
    const char *pers = "node-tls";
    do {
        if (!cbuf || !kbuf) break;
        if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const unsigned char *)pers, strlen(pers))) break;
        if (mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) break;
        if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), mbedtls_ctr_drbg_random, &drbg)) break;
        char cn[40];
        snprintf(cn, sizeof(cn), "CN=%s", cn_name);
        mbedtls_x509write_crt_set_subject_key(&crt, &key);
        mbedtls_x509write_crt_set_issuer_key(&crt, &key);
        if (mbedtls_x509write_crt_set_subject_name(&crt, cn)) break;
        if (mbedtls_x509write_crt_set_issuer_name(&crt, cn)) break;
        mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
        uint8_t serial[8];
        id_random_bytes(serial, 8);
        serial[0] = (serial[0] & 0x7F) | 0x01;
        if (mbedtls_x509write_crt_set_serial_raw(&crt, serial, 8)) break;
        // No RTC: validity from the firmware build date for 825 days (Apple limit), plus serverAuth EKU
        // (review 3 #H). The phone checks it against its own clock.
        char nb[40], na[40];
        cert_validity(nb, na);
        if (mbedtls_x509write_crt_set_validity(&crt, nb, na)) break;
        {
            static const char oid_sa[] = MBEDTLS_OID_SERVER_AUTH;
            mbedtls_asn1_sequence eku = {};
            eku.buf.tag = MBEDTLS_ASN1_OID;
            eku.buf.p = (unsigned char *)oid_sa;
            eku.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
            if (mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku)) break;
        }
        mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
        // subjectAltName: IP 192.168.4.1 and DNS node-XXXX.local (browsers ignore the CN), review 2 #13
        static unsigned char ip[4] = {192, 168, 4, 1};
        mbedtls_x509_san_list san_dns = {}, san_dns2 = {}, san_ip = {};
        san_ip.node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        san_ip.node.san.unstructured_name.p = ip;
        san_ip.node.san.unstructured_name.len = 4;
        san_dns.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san_dns.node.san.unstructured_name.p = (unsigned char *)dns1;
        san_dns.node.san.unstructured_name.len = strlen(dns1);
        san_dns.next = &san_ip;
        if (dns2) {
            san_dns2.node.type = MBEDTLS_X509_SAN_DNS_NAME;
            san_dns2.node.san.unstructured_name.p = (unsigned char *)dns2;
            san_dns2.node.san.unstructured_name.len = strlen(dns2);
            san_dns2.next = &san_ip;
            san_dns.next = &san_dns2;
        }
        if (mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san_dns)) break;
        if (mbedtls_x509write_crt_pem(&crt, cbuf, 1024, mbedtls_ctr_drbg_random, &drbg)) break;
        if (mbedtls_pk_write_key_pem(&key, kbuf, 640)) break;
        cert_out = (const char *)cbuf;
        key_out = (const char *)kbuf;
        ok = true;
    } while (0);
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
    if (kbuf) mbedtls_platform_zeroize(kbuf, 640);
    free(kbuf);
    free(cbuf);
    return ok;
}

// ---- phase 6a: fleet TLS key + certificate derived from the access seed (FLEET_DESIGN 12d) ----
// Every member computes the same certificate from (seed, day, SSID): the private key is HKDF(seed) (a P-256
// scalar; the next counter if out of range), serial = HKDF(seed), validity from the rotation's UTC day - 2 for
// 824 days (Apple's 825-day limit), and the signature is deterministic ECDSA (RFC 6979, enabled in the core's
// mbedtls): no certificate has to travel over the mesh, and a browser accepts it once for the whole fleet.
static void civil_of_day(int32_t z, int *y, int *m, int *d)  // days since 1970-01-01 -> date (H. Hinnant)
{
    z += 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int32_t yy = (int32_t)yoe + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}

static int drbg_ctr(void *ctx, unsigned char *b, size_t n)  // blinding only (the result does not depend on it)
{
    (void)ctx;
    id_random_bytes(b, n);
    return 0;
}

static bool tls_derive(const uint8_t seed[32], uint16_t day, const char *ssid, String &cert_out, String &key_out)
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_pk_context key;
    mbedtls_x509write_cert crt;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&crt);
    unsigned char *cbuf = (unsigned char *)malloc(1024), *kbuf = (unsigned char *)malloc(640);
    bool ok = false;
    uint8_t d[32];
    do {
        if (!cbuf || !kbuf) break;
        if (mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) break;
        bool got = false;
        for (uint8_t ctr = 0; ctr < 8 && !got; ++ctr) {
            char info[20];
            int il = snprintf(info, sizeof(info), "ofw-tls-key-v1|%u", ctr);
            if (mbedtls_hkdf(md, nullptr, 0, seed, 32, (const uint8_t *)info, il, d, 32)) break;
            got = !mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), d, 32);  // checks 1 <= d < n
        }
        if (!got || mbedtls_ecp_keypair_calc_public(mbedtls_pk_ec(key), drbg_ctr, nullptr)) break;
        char cn[40];
        snprintf(cn, sizeof(cn), "CN=%s", ssid);
        mbedtls_x509write_crt_set_subject_key(&crt, &key);
        mbedtls_x509write_crt_set_issuer_key(&crt, &key);
        if (mbedtls_x509write_crt_set_subject_name(&crt, cn)) break;
        if (mbedtls_x509write_crt_set_issuer_name(&crt, cn)) break;
        mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
        uint8_t serial[8];
        if (mbedtls_hkdf(md, nullptr, 0, seed, 32, (const uint8_t *)"ofw-tls-serial-v1", 17, serial, 8)) break;
        serial[0] = (serial[0] & 0x7F) | 0x01;
        if (mbedtls_x509write_crt_set_serial_raw(&crt, serial, 8)) break;
        char nb[24], na[24];
        int y, m, dd;
        civil_of_day((int32_t)day - 2, &y, &m, &dd);
        snprintf(nb, sizeof(nb), "%04d%02d%02d000000", y, m, dd);
        civil_of_day((int32_t)day - 2 + 824, &y, &m, &dd);
        snprintf(na, sizeof(na), "%04d%02d%02d000000", y, m, dd);
        if (mbedtls_x509write_crt_set_validity(&crt, nb, na)) break;
        {
            static const char oid_sa[] = MBEDTLS_OID_SERVER_AUTH;
            mbedtls_asn1_sequence eku = {};
            eku.buf.tag = MBEDTLS_ASN1_OID;
            eku.buf.p = (unsigned char *)oid_sa;
            eku.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
            if (mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku)) break;
        }
        mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
        static unsigned char ip[4] = {192, 168, 4, 1};
        char d1[32];
        snprintf(d1, sizeof(d1), "%s.local", ssid);
        static const char d2[] = "nodes.local";
        mbedtls_x509_san_list san_dns = {}, san_dns2 = {}, san_ip = {};
        san_ip.node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        san_ip.node.san.unstructured_name.p = ip;
        san_ip.node.san.unstructured_name.len = 4;
        san_dns.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san_dns.node.san.unstructured_name.p = (unsigned char *)d1;
        san_dns.node.san.unstructured_name.len = strlen(d1);
        san_dns2.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san_dns2.node.san.unstructured_name.p = (unsigned char *)d2;
        san_dns2.node.san.unstructured_name.len = sizeof(d2) - 1;
        san_dns2.next = &san_ip;
        san_dns.next = &san_dns2;
        if (mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san_dns)) break;
        if (mbedtls_x509write_crt_pem(&crt, cbuf, 1024, drbg_ctr, nullptr)) break;
        if (mbedtls_pk_write_key_pem(&key, kbuf, 640)) break;
        cert_out = (const char *)cbuf;
        key_out = (const char *)kbuf;
        ok = true;
    } while (0);
    memset(d, 0, sizeof(d));
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    if (kbuf) memset(kbuf, 0, 640);
    free(cbuf);
    free(kbuf);
    return ok;
}

// Boot, before the AP starts: a newer access record (rotation / catch-up) than the stored WiFi password + TLS
// material were made from -> derive both, store them as the fleet's (identity marks the record applied).
static uint32_t s_acc_derive_ms = 0;
static void access_apply_boot(void)
{
    FleetAccess a;
    if (!id_configured() || !id_access_get(&a) || a.applied == a.aid) {
        memset(&a, 0, sizeof(a));
        return;
    }
    uint32_t t0 = millis();
    String c, k;
    char pw[13];
    id_access_wifi_pass(a.seed, pw);
    bool ok = tls_derive(a.seed, a.day, id_ap_ssid(), c, k) && id_access_apply(a.aid, pw, c.c_str(), k.c_str());
    s_acc_derive_ms = millis() - t0;
    memset(pw, 0, sizeof(pw));
    if (k.length()) memset((void *)k.c_str(), 0, k.length());  // (the TLS private key PEM)
    model_event("fleet access v%u %s: new WiFi password + TLS certificate (%lu ms)", a.aid, ok ? "applied" : "NOT applied",
                (unsigned long)s_acc_derive_ms);
    memset(&a, 0, sizeof(a));
}

// Configured: the fleet certificate (the same on every member, so a browser accepts it once; it comes with
// the join bundle; the founder #1 creates it at its first configured boot). Setup mode: the device certificate.
static bool tls_load(void)
{
    String c, k;
    bool fleet = false;
    if (id_configured()) {
        fleet = id_fleet_tls_get(&c, &k);
        if (!fleet && id_fleet()->node_num == 1) {
            olog("net: generating the fleet TLS certificate (EC P-256)...\n");
            char d1[32];
            snprintf(d1, sizeof(d1), "%s.local", id_ap_ssid());
            // first configured boot: nothing else writes NVS yet and arming waits for safety_net_ready()
            fleet = tls_generate(id_ap_ssid(), d1, "nodes.local", c, k) && id_fleet_tls_put(c.c_str(), k.c_str());
            if (fleet) model_event("fleet TLS certificate created (shared with every node that joins)");
        }
    }
    if (!fleet) {
        Preferences p;
        p.begin("ofw", false);
        if (!p.isKey("tlscert") || !p.isKey("tlskey")) {
            olog("net: generating the device TLS certificate (EC P-256)...\n");
            char d1[32];
            snprintf(d1, sizeof(d1), "%s.local", id_node_name());
            if (!tls_generate(id_node_name(), d1, nullptr, c, k)) {
                p.end();
                return false;
            }
            p.putString("tlscert", c);
            p.putString("tlskey", k);
        }
        c = p.getString("tlscert", "");
        k = p.getString("tlskey", "");
        p.end();
    }
    if (!c.length() || !k.length()) return false;
    s_cert_len = c.length();
    s_cert = (char *)malloc(s_cert_len + 1);
    s_key_len = k.length();
    s_key = (char *)malloc(s_key_len + 1);
    if (!s_cert || !s_key) return false;
    memcpy(s_cert, c.c_str(), s_cert_len + 1);
    memcpy(s_key, k.c_str(), s_key_len + 1);
    k.clear();
    return true;
}

void net_tls_pem(const char **cert, size_t *cert_len, const char **key, size_t *key_len)
{
    *cert = s_cert;
    *cert_len = s_cert_len;
    *key = s_key;
    *key_len = s_key_len;
}

// ---------------------------------------------------------------------------------------------
// status JSON
// ---------------------------------------------------------------------------------------------
static const char *ST_NAME[] = {"BOOT", "SAFE", "ARMED", "FAULT"};
static const char *CLS[] = {"unknown", "short", "ok", "open", "noplug"};
static const char *FR[] = {"", "ok", "ok-bridge", "aborted", "error"};
static const char *TRN[] = {"-", "pass", "FAIL", "skip"};

static void add_f(String &j, const char *k, float v, int dec)
{
    j += '"';
    j += k;
    j += "\":";
    if (isnan(v)) {
        j += "null";
    } else {
        j += String(v, dec);
    }
    j += ',';
}

static void add_u(String &j, const char *k, uint32_t v)
{
    j += '"';
    j += k;
    j += "\":";
    j += String((unsigned long)v);
    j += ',';
}

static void add_s(String &j, const char *k, const char *v)
{
    j += '"';
    j += k;
    j += "\":";
    json_str(j, v);
    j += ',';
}

static const int STATUS_EV = 25;  // events in /api/status
struct StatusBuf {
    DevInfo d;
    ChanInfo ch[NCH];
    Event ev[STATUS_EV];
};
static void build_status2(String &j, Session *s, StatusBuf *b);
struct DevInfo;
static uint32_t status_rev(const DevInfo &d, const ChanInfo *ch, const Event *ev0);
static void build_status(String &j, Session *s)
{
    // web capacity (FLEET_DESIGN 12h): the snapshot (~4 kB) lives on the heap for the request only (was static RAM)
    StatusBuf *b = (StatusBuf *)malloc(sizeof(StatusBuf));
    if (!b || !model_snapshot(&b->d, b->ch, 200)) {
        free(b);
        j = "{\"error\":\"busy\"}";
        return;
    }
    build_status2(j, s, b);
    free(b);
}
static void build_status2(String &j, Session *s, StatusBuf *b)
{
    DevInfo &d = b->d;
    ChanInfo *ch = b->ch;
    Event *ev = b->ev;
    j.reserve(9000);
    j = "{";
    add_s(j, "state", ST_NAME[d.state & 3]);
    add_s(j, "fault", d.fault);
    add_s(j, "fw", OFW_FW_VERSION);
    add_s(j, "build", OFW_BUILD_HASH);
    {
        const esp_partition_t *rp = esp_ota_get_running_partition();
        add_s(j, "slot", rp ? rp->label : "?");
    }
    add_s(j, "variant", OFW_BENCH ? "bench" : "show");
    add_s(j, "serial", id_serial_str());
    add_u(j, "birthUnknown", id_serial()->flags & 1);
    add_s(j, "name", id_settings()->name);
    add_s(j, "ssid", id_ap_ssid());
    add_s(j, "node", id_node_name());
    add_u(j, "nodeNum", id_fleet() ? id_fleet()->node_num : 0);
    add_u(j, "uptime", d.uptime_ms);
    add_f(j, "vsys", d.vsys, 2);
    add_f(j, "vrest", d.vsys_rest, 2);
    add_f(j, "vfire", d.vfire, 2);
    add_f(j, "v5led", d.v5led_est, 2);
    add_f(j, "temp", d.temp_c, 1);
    add_u(j, "oeRb", d.oe_rb);
    add_u(j, "fwOe", d.fw_oe);
    add_u(j, "fwArm", d.fw_arm);
    add_u(j, "armBtn", d.arm_button_required);
    add_u(j, "armPending", d.arm_pending);
    add_u(j, "armPendingMs", d.arm_pending_left_ms);
    add_u(j, "armedMs", d.armed_ms ? d.uptime_ms - d.armed_ms : 0);
    add_u(j, "armTimeoutS", d.arm_timeout_s);
    add_f(j, "pulse", d.pulse_ms, 1);
    add_u(j, "seqRun", d.seq_running);
    add_u(j, "seqIdx", d.seq_idx);
    add_u(j, "seqN", d.seq_n);
    add_u(j, "seqT", d.seq_t_ms);
    add_u(j, "wdt", d.wdt_ms);
    char lw[12];
    snprintf(lw, sizeof(lw), "%08lx", (unsigned long)d.latched);
    add_s(j, "latched", lw);
    // self-test items
    j += "\"st\":{";
    const struct {
        const char *k;
        uint8_t v;
    } st[] = {{"boot", d.st.boot}, {"T0", d.st.t0}, {"T1", d.st.t1}, {"scan", d.st.scan}, {"OE_RB", d.st.oe_rb},
              {"T2", d.st.t2},     {"T5", d.st.t5}, {"T4", d.st.t4}, {"T3", d.st.t3},     {"all", d.st.overall}};
    for (auto &x : st) add_s(j, x.k, TRN[x.v & 3]);
    add_u(j, "at", d.st.at_ms);
    j.remove(j.length() - 1);
    j += "},\"batt\":{";
    add_f(j, "rest", d.batt.rest_v, 2);
    add_f(j, "load", d.batt.load_v, 2);
    add_f(j, "loadMa", d.batt.load_ma, 0);
    add_f(j, "r", d.batt.r_ohm, 2);
    add_f(j, "ipred", d.batt.i_pred_a, 2);
    add_s(j, "ok", TRN[d.batt.ok & 3]);
    add_u(j, "at", d.batt.at_ms);
    j.remove(j.length() - 1);
    j += "},";
    // network
    wifi_sta_list_t sl = {};
    int rssi_min = 0;
    if (esp_wifi_ap_get_sta_list(&sl) == ESP_OK) {
        for (int i = 0; i < sl.num; ++i)
            if (sl.sta[i].rssi < rssi_min || rssi_min == 0) rssi_min = sl.sta[i].rssi;
    }
    add_u(j, "clients", sl.num);
    j += "\"rssiMin\":";
    j += String(rssi_min);
    j += ',';
    // channels
    j += "\"ch\":[";
    for (int i = 0; i < NCH; ++i) {
        const ChanInfo &c = ch[i];
        j += '{';
        add_s(j, "cls", CLS[c.cls % 5]);
        add_f(j, "v", c.v_pin, 3);
        add_f(j, "r", c.r_est_ohm, 0);
        add_u(j, "age", c.meas_ms ? d.uptime_ms - c.meas_ms : 0);
        add_u(j, "fired", c.fired);
        add_u(j, "firedAgo", c.fired ? d.uptime_ms - c.fired_ms : 0);
        add_s(j, "res", FR[c.fire_res % 5]);
        add_f(j, "fms", c.fire_ms, 2);
        add_f(j, "fvmin", c.fire_vsys_min, 2);
        add_u(j, "ovr", c.override_fire);
        add_u(j, "elig", c.eligible);
        add_s(j, "t2", TRN[c.t2 & 3]);
        add_s(j, "t3", TRN[c.t3 & 3]);
        add_s(j, "t5", TRN[c.t5 & 3]);
        add_s(j, "fault", c.fault);
        j.remove(j.length() - 1);
        j += '}';
        if (i < NCH - 1) j += ',';
    }
    j += "],\"led\":\"";  // the channel LEDs as they are lit now (web channel view)
    {
        char lh[NCH * 6 + 1];
        leds_ch_hex(lh);
        j += lh;
    }
    j += "\",\"ev\":[";
    int n = model_events(ev, STATUS_EV);
    for (int i = 0; i < n; ++i) {
        j += "{\"t\":";
        j += String((unsigned long)ev[i].t_ms);
        j += ",\"m\":";
        json_str(j, ev[i].msg);
        j += '}';
        if (i < n - 1) j += ',';
    }
    j += ']';
    j += ",\"rev\":\"";  // 12i: as in /api/nstat (the page compares them)
    {
        char r[12];
        snprintf(r, sizeof(r), "%08lx", (unsigned long)status_rev(d, ch, n ? &ev[0] : nullptr));
        j += r;
    }
    j += '"';
    if (s) {
        char cs[33];
        id_to_hex(s->csrf, 16, cs);
        j += ",\"csrf\":\"";
        j += cs;
        j += '"';
    }
    j += '}';
}

// 12i: "rev" = a hash of everything /api/status carries that the compact status (/api/nstat) leaves out (settings,
// fault texts, self-test, battery, per-channel test results and pulse minimum, the newest event): the page fetches the
// full status only when it changes
static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 16777619u;
    return h;
}
static uint32_t status_rev(const DevInfo &d, const ChanInfo *ch, const Event *ev0)
{
    uint32_t h = 2166136261u;
    h = fnv(h, d.fault, strnlen(d.fault, sizeof(d.fault)));
    const char *nm = id_settings()->name;
    h = fnv(h, nm, strlen(nm));
    uint8_t bu = id_serial()->flags & 1;
    h = fnv(h, &bu, 1);
    h = fnv(h, &d.pulse_ms, sizeof(d.pulse_ms));
    h = fnv(h, &d.arm_button_required, sizeof(d.arm_button_required));
    h = fnv(h, &d.arm_timeout_s, sizeof(d.arm_timeout_s));
    h = fnv(h, &d.wdt_ms, sizeof(d.wdt_ms));
    h = fnv(h, &d.latched, sizeof(d.latched));
    h = fnv(h, &d.st, sizeof(d.st));
    h = fnv(h, &d.batt, sizeof(d.batt));
    for (int i = 0; i < NCH; ++i) {
        const ChanInfo &c = ch[i];
        h = fnv(h, &c.fire_vsys_min, sizeof(c.fire_vsys_min));
        uint8_t t[3] = {c.t2, c.t3, c.t5};
        h = fnv(h, t, 3);
        h = fnv(h, c.fault, strnlen(c.fault, sizeof(c.fault)));
    }
    if (ev0) {
        h = fnv(h, &ev0->t_ms, sizeof(ev0->t_ms));
        h = fnv(h, ev0->msg, strnlen(ev0->msg, sizeof(ev0->msg)));
    }
    return h;
}
static void add_rev(String &j, uint32_t rev)
{
    char r[12];
    snprintf(r, sizeof(r), "%08lx", (unsigned long)rev);
    add_s(j, "rev", r);
}

// 12i: the compact status of this node (~1.5 kB instead of ~9 kB) for the "This node" page, which asks for it every
// second over its WebSocket: what changes from second to second (state, voltages, arming, sequence, WiFi clients, the
// channel tiles as arrays [cls, v, r, fired, firedAgo, res, fms, ovr, elig], the channel LED colours "led") + "rev"
// (see status_rev)
struct NstatBuf {
    DevInfo d;
    ChanInfo ch[NCH];
    Event ev;
};
static void build_nstat(String &j)
{
    NstatBuf *b = (NstatBuf *)malloc(sizeof(NstatBuf));
    if (!b || !model_snapshot(&b->d, b->ch, 200)) {
        free(b);
        j = "{\"error\":\"busy\"}";
        return;
    }
    const DevInfo &d = b->d;
    int ne = model_events(&b->ev, 1);
    j.reserve(2080);
    j = "{";
    add_s(j, "state", ST_NAME[d.state & 3]);
    add_rev(j, status_rev(d, b->ch, ne ? &b->ev : nullptr));
    add_u(j, "uptime", d.uptime_ms);
    add_f(j, "vsys", d.vsys, 2);
    add_f(j, "vrest", d.vsys_rest, 2);
    add_f(j, "vfire", d.vfire, 2);
    add_f(j, "v5led", d.v5led_est, 2);
    add_f(j, "temp", d.temp_c, 1);
    add_u(j, "oeRb", d.oe_rb);
    add_u(j, "fwOe", d.fw_oe);
    add_u(j, "fwArm", d.fw_arm);
    add_u(j, "armPending", d.arm_pending);
    add_u(j, "armPendingMs", d.arm_pending_left_ms);
    add_u(j, "armedMs", d.armed_ms ? d.uptime_ms - d.armed_ms : 0);
    add_u(j, "seqRun", d.seq_running);
    add_u(j, "seqIdx", d.seq_idx);
    add_u(j, "seqN", d.seq_n);
    add_u(j, "seqT", d.seq_t_ms);
    wifi_sta_list_t sl = {};
    int rssi_min = 0;
    if (esp_wifi_ap_get_sta_list(&sl) == ESP_OK) {
        for (int i = 0; i < sl.num; ++i)
            if (sl.sta[i].rssi < rssi_min || rssi_min == 0) rssi_min = sl.sta[i].rssi;
    }
    add_u(j, "clients", sl.num);
    {
        char lh[NCH * 6 + 1];  // the channel LEDs as they are lit now (web channel view)
        leds_ch_hex(lh);
        add_s(j, "led", lh);
    }
    j += "\"rssiMin\":" + String(rssi_min) + ",\"ch\":[";
    for (int i = 0; i < NCH; ++i) {
        const ChanInfo &c = b->ch[i];
        j += i ? ",[\"" : "[\"";
        j += CLS[c.cls % 5];
        j += "\",";
        j += isnan(c.v_pin) ? String("null") : String(c.v_pin, 3);
        j += ',';
        j += isnan(c.r_est_ohm) ? String("null") : String(c.r_est_ohm, 0);
        j += ',' + String((unsigned)c.fired) + ',' + String((unsigned long)(c.fired ? d.uptime_ms - c.fired_ms : 0)) + ",\"";
        j += FR[c.fire_res % 5];
        j += "\",";
        j += isnan(c.fire_ms) ? String("null") : String(c.fire_ms, 2);
        j += ',' + String((unsigned)c.override_fire) + ',' + String((unsigned)c.eligible) + ']';
    }
    j += "]}";
    free(b);
}

// ---------------------------------------------------------------------------------------------
// handlers
// ---------------------------------------------------------------------------------------------
// The fleet page (2026-12-30): built once (tools/gen_webui.py) as gzip with its CSP (hashes of its one style and
// one script block, no per-request nonce) and an ETag. A browser that has it gets 304 (a few hundred bytes); a
// load sends ~34 kB in 1.4 kB pieces instead of 96 kB in 3 kB pieces (less heap in the TLS and TCP buffers
// meanwhile, a third of the airtime). Every current browser takes gzip.
static esp_err_t h_root(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Strict-Transport-Security", "max-age=63072000");
    httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");  // keep it, but ask every time (ETag)
    httpd_resp_set_hdr(r, "ETag", WEBUI_ETAG);
    httpd_resp_set_hdr(r, "Content-Security-Policy", WEBUI_CSP);
    char inm[24];
    if (httpd_req_get_hdr_value_str(r, "If-None-Match", inm, sizeof(inm)) == ESP_OK && !strcmp(inm, WEBUI_ETAG)) {
        httpd_resp_set_status(r, "304 Not Modified");
        return httpd_resp_send(r, nullptr, 0);
    }
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    for (size_t o = 0; o < WEBUI_GZ_LEN;) {
        size_t k = WEBUI_GZ_LEN - o > 1400 ? 1400 : WEBUI_GZ_LEN - o;
        if (httpd_resp_send_chunk(r, (const char *)WEBUI_GZ + o, k) != ESP_OK) return ESP_FAIL;
        o += k;
    }
    return httpd_resp_send_chunk(r, nullptr, 0);
}

// ---------------------------------------------------------------------------------------------
// WebSocket /ws (phase 5): the fleet state pushed every second and at once when it changes, to every
// signed-in client of this node (the same token as the cookie; checked again before every push). The
// clients only send a keep-alive; commands stay POST + CSRF (serialised at the master).
// ---------------------------------------------------------------------------------------------
// web capacity (FLEET_DESIGN 12h): 4 live clients per node (PC, tablet, phones); a 5th one gets "busy, retry"
// (ticket 503 / a {"t":"busy"} frame) and gets in when one leaves -- the heap a 5th push session and its handshake
// would need is what keeps the pushes of the four at >= 1 per second and the free heap >= 25 kB.
static const int WS_MAX = 4;
struct WsC {
    int fd;
    void *tls;  // the socket's TLS session: a socket number reused by another connection is not this client
    Tok t;
    uint32_t since_ms, sent, skipped;
    uint32_t stall_ms;  // phase 6a: not writable since (0 = writable at the last try)
    bool owed;  // phase 6a: the latest record not sent yet (held back for lack of heap): the next 250 ms tick
    bool full;  // the next push must be the full record (new client, out of sequence, asked for it, every 30 min)
    uint32_t seq;      // 12h: the last record this client got (a delta needs seq == record - 1)
    uint32_t full_ms;  // when it got the last full record (or asked for one)
    uint32_t rx_ms;    // 12h: its last frame (the page sends "p" at least every 5 s): silent for 20 s = gone, slot freed
};
static const uint32_t WS_SILENT_MS = 20000;
static WsC s_ws[WS_MAX];  // httpd task only
static volatile bool s_push_queued = false, s_push_force = false;
static uint32_t s_push_ms = 0, s_push_sig = 0, s_pushes = 0, s_push_bytes = 0, s_push_us_max = 0, s_ws_drop = 0;
static uint32_t s_push_len_max = 0, s_push_lowheap = 0;
static esp_timer_handle_t s_push_timer = nullptr;
static uint32_t s_ws_hs = 0, s_ws_noauth = 0, s_ws_origin = 0, s_ws_full = 0, s_ws_rx = 0, s_push_work = 0;
static uint32_t s_ws_rpc = 0;  // phase 6a: requests over the WebSocket
static uint32_t s_ws_busy = 0;  // 12h: clients told "busy, retry" (ticket or socket)
static uint32_t s_ws_silent = 0;  // 12h: clients dropped after WS_SILENT_MS without a frame
// The server of the Arduino core answers the WebSocket handshake itself and calls the handler only for frames
// (no handshake callback in its sdkconfig), so the cookie cannot be checked at the upgrade. Instead the page
// gets a one-time ticket over HTTPS (GET /api/wsticket: session, same-site cookie, a foreign page cannot read
// the answer) and sends it as the first frame ("t <ticket>"); a socket without a valid ticket within 5 s is
// closed. The ticket carries the session token, which is checked again before every push.
struct WsTicket {
    uint8_t t[12];
    Tok tok;
    uint32_t exp_ms;
};
static WsTicket s_tk[6];
static int s_tk_i = 0;
struct WsPend {
    int fd;
    uint32_t first_ms;
};
static WsPend s_wsp[8];
// last request per socket (request connections, not the WebSocket): idle ones are closed
static const uint32_t IDLE_CLOSE_MS = 5000;
struct SockAct {
    int fd;
    uint32_t ms;
};
static SockAct s_act[10];
static uint32_t s_idle_closed = 0;
static void act_mark(int fd)  // httpd task
{
    SockAct *v = nullptr;
    for (auto &a : s_act)
        if (a.fd == fd) v = &a;
    if (!v)
        for (auto &a : s_act)
            if (!a.fd || !v || (int32_t)(a.ms - v->ms) < 0) v = &a;  // a free one, else the oldest
    v->fd = fd;
    v->ms = millis() | 1;
}

static int ws_count(void)
{
    int n = 0;
    for (auto &c : s_ws) n += c.fd > 0;
    return n;
}

static void ws_drop(WsC &c, bool close)
{
    if (close && s_httpd) httpd_sess_trigger_close(s_httpd, c.fd);
    memset(&c, 0, sizeof(c));
    s_ws_drop++;
}

static bool fd_writable(int fd)
{
    fd_set w;
    FD_ZERO(&w);
    FD_SET(fd, &w);
    struct timeval tv = {0, 0};
    return select(fd + 1, nullptr, &w, nullptr, &tv) > 0 && FD_ISSET(fd, &w);
}

static uint32_t s_sock_max = 0, s_af_n = 0, s_af_size = 0;  // most client sockets seen; failed heap allocations
static void alloc_failed(size_t size, uint32_t caps, const char *fn)
{
    s_af_n++;
    if (size > s_af_size) s_af_size = size;
}
static void ws_reap(uint32_t now);
static void ws_push_work2(void);
static void ws_push_work(void *)  // httpd task (httpd_queue_work)
{
    tlsdyn_lm_begin();
    ws_push_work2();
    tlsdyn_lm_end(TLM_PUSH);
}
// phase 6a: the heap a push may use is checked per client: the record buffer + the TCP send buffer that holds
// the frame until the phone acknowledges it (~ its length each, for every client in a row) must leave
// PUSH_RESERVE free; a client that does not fit now is "owed" and gets the latest state at the next 250 ms tick.
static const uint32_t PUSH_RESERVE = 25000;
static uint32_t s_push_owed_n = 0, s_push_depth = 0;
// 12h: what one send takes for moments beyond the reserve, measured with /api/diag ws.pushDepth (the lowest free heap
// during a send below the free heap before it): ~2 x the message (TLS record, TCP send buffer until the ACK, WiFi TX
// copy) + WiFi RX buffers of the other clients meanwhile
// Measured (/api/diag ws.depthFull / ws.depthDelta, 4 clients + a 5th retrying + reconnects): a full record of 6.7 kB
// went up to 18.9 kB deep (2.8 x), a delta of <= 2.8 kB up to 15 kB (other tasks' allocations meanwhile included): a full
// record counts 2.5 x + 6 kB, a delta 2 x + 10 kB
static uint32_t send_need(size_t len, bool full = false)
{
    return full ? 5 * (uint32_t)len / 2 + 6000 + PUSH_RESERVE : 2 * (uint32_t)len + 10000 + PUSH_RESERVE;
}
static const uint32_t DELTA_CAP = 4096;  // largest delta (measured with 4 nodes: 1.4 kB); bigger = the full record
// 12h: one record built per tick, for all clients (one serialisation), sent as a delta (wsdelta.cpp) to the clients
// that got the previous record and in full to the others. s_dmsg keeps the delta of the latest record until the next
// one (and s_dprev the one before): a client held back for lack of heap gets them at the next tick without a new build,
// and a client that missed one record gets the two deltas instead of the full record (~6 kB, the heap peak of a push).
static WsdBase s_wsd;
static uint32_t s_rec_seq = 0, s_slow_ms = 0;
static char *s_dmsg = nullptr;  // delta of record s_rec_seq (from s_rec_seq - 1), nullptr = none
static size_t s_dmsg_len = 0;
static char *s_dprev = nullptr;  // delta of record s_rec_seq - 1 (from s_rec_seq - 2), nullptr = none
static size_t s_dprev_len = 0;
static uint32_t s_push_full_n = 0, s_push_delta_n = 0, s_push_delta_bytes = 0, s_push_shape_n = 0, s_push_ask_n = 0;
static uint32_t s_delta_len_max = 0, s_push_gap_max = 0, s_push_two_n = 0, s_depth_full = 0, s_depth_delta = 0;
// One text message in fragments of 1.4 kB (RFC 6455 fragmentation; browsers join them): each piece is one small
// TLS record, and TCP / WiFi buffer the message piece by piece instead of all at once.
static const size_t WS_FRAG = 1400;
static esp_err_t ws_send_frag(int fd, const uint8_t *p, size_t n)
{
    for (size_t o = 0; o < n || !n; o += WS_FRAG) {
        httpd_ws_frame_t f = {};
        f.type = o ? HTTPD_WS_TYPE_CONTINUE : HTTPD_WS_TYPE_TEXT;
        f.fragmented = true;
        f.final = o + WS_FRAG >= n;
        f.payload = (uint8_t *)p + o;
        f.len = n - o < WS_FRAG ? n - o : WS_FRAG;
        esp_err_t e = httpd_ws_send_frame_async(s_httpd, fd, &f);
        if (e != ESP_OK || !n) return e;
    }
    return ESP_OK;
}
static void ws_text(int fd, const char *t)  // a short text frame (if the socket takes it now)
{
    httpd_ws_frame_t a = {};
    a.type = HTTPD_WS_TYPE_TEXT;
    a.final = true;
    a.payload = (uint8_t *)t;
    a.len = strlen(t);
    if (fd_writable(fd)) httpd_ws_send_frame_async(s_httpd, fd, &a);
}
static void dmsg_drop(void)
{
    free(s_dmsg);
    free(s_dprev);
    s_dmsg = s_dprev = nullptr;
    s_dmsg_len = s_dprev_len = 0;
}
// a client may take the stored delta: it got the record before it and needs no full one
static bool delta_ok(const WsC &c)
{
    return s_dmsg && !c.full && c.seq && (c.seq + 1 == s_rec_seq || (s_dprev && c.seq + 2 == s_rec_seq));
}
// one round over the owed clients: full = the full record of this tick (nullptr on a tick without a new build)
static void push_round(const char *full, size_t full_len, uint32_t now)
{
    uint8_t key[32];
    static int rr = 0;  // round robin: a client held back is not always the last one
    rr = (rr + 1) % WS_MAX;
    // the clients that need the full record first (the largest heap need, before the deltas of the others are in flight)
    for (int ci = 0; ci < 2 * WS_MAX; ++ci) {
        WsC &c = s_ws[(ci + rr) % WS_MAX];
        if (c.fd <= 0 || !c.owed || (ci < WS_MAX) == delta_ok(c)) continue;
        if (httpd_ws_get_fd_info(s_httpd, c.fd) != HTTPD_WS_CLIENT_WEBSOCKET ||
            httpd_sess_get_transport_ctx(s_httpd, c.fd) != c.tls) {  // closed (the number may be reused)
            ws_drop(c, false);
            continue;
        }
        if (!tok_valid(c.t, key, nullptr)) {  // expired, logged out, password changed, key rotated
            ws_text(c.fd, "{\"t\":\"auth\"}");
            ws_drop(c, true);
            continue;
        }
        bool d = delta_ok(c);
        if (!d && !full) continue;  // needs the full record: the next tick that builds one
        const char *m = d ? s_dmsg : full;
        size_t ml = d ? s_dmsg_len : full_len;
        bool two = d && c.seq + 2 == s_rec_seq;  // missed one record: the delta before this one first
        uint32_t fr = esp_get_free_heap_size();
        if (fr < send_need(two ? ml + s_dprev_len : ml, !d)) {
            s_push_lowheap++;
            s_push_owed_n++;
            continue;  // this one at the next tick (a smaller delta for the next client may still fit)
        }
        if (!fd_writable(c.fd)) {  // a stalled client must not block the server: skip it, close after 10 s
            c.skipped++;
            if (!c.stall_ms) c.stall_ms = now | 1;
            else if (now - c.stall_ms > 10000) ws_drop(c, true);  // (by time: owed clients are retried every 250 ms)
            continue;
        }
        c.stall_ms = 0;
        uint32_t m0 = esp_get_minimum_free_heap_size();
        if ((two && ws_send_frag(c.fd, (const uint8_t *)s_dprev, s_dprev_len) != ESP_OK) ||
            ws_send_frag(c.fd, (const uint8_t *)m, ml) != ESP_OK) {
            ws_drop(c, true);
            continue;
        }
        uint32_t m1 = esp_get_minimum_free_heap_size();  // a new low during this send: how deep it went
        if (m1 < m0 && fr - m1 > s_push_depth) s_push_depth = fr - m1;
        uint32_t &dk = d ? s_depth_delta : s_depth_full;  // (the free heap right after the send: a lower bound of the depth
        uint32_t fa = esp_get_free_heap_size();           //  when no new low was reached)
        uint32_t dep = m1 < m0 ? fr - m1 : (fr > fa ? fr - fa : 0);
        if (dep > dk) dk = dep;
        c.owed = false;
        c.seq = s_rec_seq;
        if (d) {
            s_push_delta_n++;
            s_push_delta_bytes += ml;
            if (two) s_push_two_n++;
        } else {
            c.full = false;
            c.full_ms = now;
            s_push_full_n++;
        }
        c.skipped = 0;
        c.sent++;
        s_pushes++;
        s_push_bytes += ml;
    }
    memset(key, 0, sizeof(key));
}
static void ws_push_work2(void)
{
    s_push_queued = false;
    s_push_work++;
    uint32_t now = millis();
    ws_reap(now);
    if (!ws_count()) {  // nobody listens: no base, no stored delta (the next client gets a full record anyway)
        if (s_wsd.h) wsd_reset(&s_wsd);
        dmsg_drop();
        s_push_ms = 0;
        return;
    }
    uint32_t sig = mesh_push_sig();
    bool due = s_push_force || sig != s_push_sig || now - s_push_ms >= 800;  // 250 ms ticks: every 0.8-1.05 s
    bool owed = false, owed_full = false;
    for (auto &c : s_ws)
        if (c.fd > 0) {
            if (now - c.rx_ms > WS_SILENT_MS) {  // a page that left without closing (or an orphaned socket): free the slot
                s_ws_silent++;
                ws_drop(c, true);
                continue;
            }
            if (now - c.full_ms > 1800000) c.full = true;  // a full record every 30 min (belt and braces for the delta)
            if (c.owed) {
                owed = true;
                owed_full |= !delta_ok(c);
            }
        }
    if (!due && !owed) return;
    static uint32_t len_full = 6144;  // size of the last full record
    // the build: the record (len_full + 512) + either the mesh snapshot (~5 kB, while the record is written) or the delta
    // buffer (DELTA_CAP) + the new and the old leaf hashes and root members (while the delta is made)
    uint32_t dpart = DELTA_CAP + 8u * s_wsd.n + 1024;
    uint32_t build_need = PUSH_RESERVE + len_full + 512 + (dpart > 5000 ? dpart : 5000);
    // only clients held back that can take a stored delta, or no room for a client that needs the full record (a new
    // build would mark everyone owed again): no new build now
    if (!due && (!owed_full || esp_get_free_heap_size() < build_need + send_need(len_full, true) - PUSH_RESERVE)) {
        push_round(nullptr, 0, now);
        return;
    }
    // no room even to build the record now (another client's TLS handshake): the next tick
    if (esp_get_free_heap_size() < build_need) {
        s_push_lowheap++;
        return;
    }
    s_push_force = false;
    s_push_sig = sig;
    if (s_push_ms && now - s_push_ms > s_push_gap_max) s_push_gap_max = now - s_push_ms;
    s_push_ms = now;
    int64_t t0 = esp_timer_get_time();
    String j;
    // the size of the last one + 512 B (no waste; and never grown on the way: a growing String needs the
    // old + the new size at once)
    j.reserve(len_full + 512);
    mesh_json_fleet2(j, false);
    if (j.length() < 2) return;
    len_full = j.length() + 200;  // (+ the "web" part below)
    // this node's web side
    j.remove(j.length() - 1);
    j += ",\"web\":{\"ws\":" + String(ws_count()) + ",\"heap\":" + String((unsigned long)esp_get_free_heap_size()) +
         ",\"heapMin\":" + String((unsigned long)esp_get_minimum_free_heap_size()) + ",\"ap\":" + String(net_clients()) + "}}";
    // the delta against the previous record (and the base becomes this one); the last delta becomes the previous one
    free(s_dprev);
    s_dprev = s_dmsg;
    s_dprev_len = s_dmsg_len;
    s_dmsg = nullptr;
    s_dmsg_len = 0;
    s_rec_seq++;
    if (!s_rec_seq) s_rec_seq = 1;  // (0 = "got nothing yet")
    // alarmLog leaves are compared every 10 s -- and whenever a client gets the full record now: the base must then hold
    // their current values (else a value that returns to the old one by the next 10-s point would never reach it)
    bool any_full = false;
    for (auto &c : s_ws)
        if (c.fd > 0) any_full |= c.full || !c.seq || !(c.seq + 1 == s_rec_seq || (s_dprev && c.seq + 2 == s_rec_seq));
    bool slow = any_full || now - s_slow_ms >= 10000;
    if (slow) s_slow_ms = now;
    char pre[80];
    snprintf(pre, sizeof(pre), "{\"t\":\"d\",\"seq\":%lu,\"base\":%lu,\"ms\":%lu", (unsigned long)s_rec_seq,
             (unsigned long)(s_rec_seq - 1), (unsigned long)now);  // (ms: when it was built, for diagnostics)
    bool had_base = s_wsd.valid;
    size_t dcap = j.length() < DELTA_CAP ? j.length() : DELTA_CAP;  // (a bigger delta: the full record instead)
    char *dbuf = (char *)malloc(dcap);
    size_t dl = wsd_delta(&s_wsd, j.c_str(), j.length(), slow, pre, dbuf, dbuf ? dcap : 0);
    if (dl) {
        char *k = (char *)realloc(dbuf, dl);  // shrink to its size (kept until the next record)
        s_dmsg = k ? k : dbuf;
        s_dmsg_len = dl;
        if (dl > s_delta_len_max) s_delta_len_max = dl;
    } else {
        free(dbuf);
        free(s_dprev);  // (no chain across a full record)
        s_dprev = nullptr;
        s_dprev_len = 0;
        if (had_base) s_push_shape_n++;  // (the root's keys changed / no room / no memory: everyone gets it in full)
    }
    for (auto &c : s_ws)
        if (c.fd > 0) c.owed = true;
    if (j.length() > s_push_len_max) s_push_len_max = j.length();
    bool need_full = false;
    for (auto &c : s_ws) need_full |= c.fd > 0 && !delta_ok(c);
    if (!need_full) {  // deltas only: the record's 6 kB are free again before the sends
        j = String();
        push_round(nullptr, 0, now);
    } else {
        // the full record carries its number
        j.remove(j.length() - 1);
        j += ",\"seq\":" + String((unsigned long)s_rec_seq) + "}";
        push_round(j.c_str(), j.length(), now);
    }
    uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
    if (dt > s_push_us_max) s_push_us_max = dt;
}

static void push_tick(void *)  // esp_timer task, every 250 ms
{
    if (!s_httpd || s_push_queued) return;
    s_push_queued = true;
    if (httpd_queue_work(s_httpd, ws_push_work, nullptr) != ESP_OK) s_push_queued = false;
}

// Every socket close (any reason: peer, LRU purge, timeout, our trigger) runs here, in the server task: the socket's
// WebSocket client, pending-ticket and activity entries go with it, so a reused socket number never inherits another
// client's session (review 2026-11-29). The server leaves the close() to this function.
static void sess_closed(httpd_handle_t hd, int fd)
{
    (void)hd;
    for (auto &c : s_ws)
        if (c.fd == fd) memset(&c, 0, sizeof(c));
    for (auto &p : s_wsp)
        if (p.fd == fd) p.fd = 0;
    for (auto &a : s_act)
        if (a.fd == fd) a.fd = 0;
    close(fd);
}

static WsC *ws_find(int fd)
{
    for (auto &c : s_ws)
        if (c.fd == fd) return &c;
    return nullptr;
}

// phase 6a: requests over the open WebSocket (no new TLS handshake for a command): frame
// "r <id> <GET|POST> <path>\n<form body>", answer {"t":"r","id":<id>,"s":<HTTP status>,"b":<JSON>}. Only on a
// socket that presented a valid ticket; its session token is checked again (as before every push). No CSRF
// token needed: a foreign page can neither get a ticket nor open this socket with one.
static const size_t WS_RPC_MAX = 1300;
static int rpc_do(const char *m, const char *path, char *body, String &out);
static esp_err_t ws_rpc_frame(httpd_req_t *r, int fd, char *b)
{
    char *sp1 = strchr(b + 2, ' ');
    char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : nullptr;
    char *nl = sp2 ? strchr(sp2 + 1, '\n') : nullptr;
    if (!nl) return ESP_OK;
    *sp1 = *sp2 = *nl = 0;
    long id = strtol(b + 2, nullptr, 10);
    String out;
    int st;
    WsC *c = ws_find(fd);
    uint8_t key[32];
    if (c && httpd_sess_get_transport_ctx(s_httpd, fd) != c->tls) {  // not the connection that showed the ticket
        memset(c, 0, sizeof(*c));
        c = nullptr;
    }
    if (!c || !tok_valid(c->t, key, nullptr)) {
        st = 401;
        out = "{\"error\":\"auth\"}";
    } else {
        st = rpc_do(sp1 + 1, sp2 + 1, nl + 1, out);
        s_last_auth_ms = millis() | 1;
        s_ws_rpc++;
    }
    memset(key, 0, sizeof(key));
    // the answer as the pushes: in fragments, and only with the heap for it (else a short 503: the page asks again)
    // 2026-12-30: the copy below (out -> j, sent in fragments) needs ~2 x the answer, plus the fragment's TLS record;
    // send_need() also kept the 25 kB push reserve, which refused the ~9 kB status on a node with one client
    if (esp_get_free_heap_size() < 2 * (uint32_t)out.length() + 12000) {
        st = 503;
        out = "{\"error\":\"busy, retry\"}";
        s_low503_n++;
    }
    String j = "{\"t\":\"r\",\"id\":" + String(id) + ",\"s\":" + String(st) + ",\"b\":";
    j += out.length() ? out : String("{}");
    j += '}';
    out.clear();
    ws_send_frag(fd, (const uint8_t *)j.c_str(), j.length());
    return ESP_OK;
}

static esp_err_t h_ws2(httpd_req_t *r);
static esp_err_t h_ws(httpd_req_t *r)
{
    tlsdyn_lm_begin();
    esp_err_t e = h_ws2(r);
    tlsdyn_lm_end(TLM_WS);
    return e;
}
static esp_err_t h_ws2(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r);
    if (r->method == HTTP_GET) return ESP_OK;  // (a handshake callback, if the server ever calls it)
    s_ws_rx++;
    httpd_ws_frame_t f = {};
    if (httpd_ws_recv_frame(r, &f, 0) != ESP_OK || f.len > WS_RPC_MAX) return ESP_FAIL;
    uint8_t sb[65];
    ReqBuf big(f.len > 64 ? f.len + 1 : 0);  // phase 6a: a request over the socket (heap only while used)
    uint8_t *b = f.len > 64 ? big.p : sb;
    if (!b) return ESP_OK;  // no memory now: the page falls back to a normal request
    f.payload = b;
    if (f.len && httpd_ws_recv_frame(r, &f, f.len) != ESP_OK) return ESP_FAIL;
    b[f.len] = 0;
    {
        WsC *c = ws_find(fd);  // a sign of life of this client (only from the TLS session that showed the ticket)
        if (c && httpd_sess_get_transport_ctx(s_httpd, fd) == c->tls) c->rx_ms = millis();
    }
    if (f.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;
    if (f.len > 4 && b[0] == 'r' && b[1] == ' ') return ws_rpc_frame(r, fd, (char *)b);
    if (f.len == 26 && b[0] == 't' && b[1] == ' ') {  // "t <24 hex>": the ticket
        s_ws_hs++;
        uint8_t t[12];
        if (from_hex((const char *)b + 2, t, 12) != 12) return ESP_FAIL;
        uint32_t now = millis();
        WsTicket *k = nullptr;
        for (auto &x : s_tk)
            if (x.exp_ms && (int32_t)(x.exp_ms - now) > 0 && id_ct_eq(x.t, t, 12)) k = &x;
        uint8_t key[32];
        bool ok = k && tok_valid(k->tok, key, nullptr);
        memset(key, 0, sizeof(key));
        if (!ok) {
            s_ws_noauth++;
            return ESP_FAIL;  // closes the socket
        }
        WsC *v = ws_find(fd);
        if (!v) v = ws_find(0);
        if (!v) {  // full (12h): "busy, retry" -- the page shows it and tries again after retryS (no polling meanwhile)
            s_ws_full++;
            s_ws_busy++;
            memset(k, 0, sizeof(*k));
            ws_text(fd, "{\"t\":\"busy\",\"retryS\":5}");
            return ESP_FAIL;
        }
        v->fd = fd;
        v->tls = httpd_sess_get_transport_ctx(s_httpd, fd);
        v->t = k->tok;
        // a push must never hold the server task (STOP is served by it): short send timeout on this socket,
        // a client that cannot take a push within it is dropped
        struct timeval to = {0, 300000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
        v->since_ms = now;
        v->sent = v->skipped = 0;
        v->owed = v->full = true;
        v->seq = 0;
        v->full_ms = now;
        v->rx_ms = now;
        v->stall_ms = 0;
        memset(k, 0, sizeof(*k));  // one use
        for (auto &p : s_wsp)
            if (p.fd == fd) p.fd = 0;
        s_push_force = true;  // the first state at once
        push_tick(nullptr);
        return ESP_OK;
    }
    if (f.len == 1 && b[0] == 'f') {  // 12h: the page could not apply a delta: the full record at the next tick
        WsC *c = ws_find(fd);
        uint32_t now = millis();
        if (c && httpd_sess_get_transport_ctx(s_httpd, fd) == c->tls) {
            c->full = true;  // its next push is the full record (the next tick that is due anyway, <= 1 s)
            if (now - c->full_ms > 2000) {  // ... or at once, at most every 2 s (a build for it alone)
                c->owed = true;
                c->full_ms = now;
            }
            s_push_ask_n++;
        }
        return ESP_OK;
    }
    if (f.len == 1 && b[0] == 's') {  // STOP over the open socket (no TLS handshake first; like POST /api/stop)
        safety_stop("web");
        mesh_stop_flood("web");
        safety_stop_kick();
        return ESP_OK;
    }
    return ESP_OK;  // keep-alive ("p"): the server's LRU sees the socket in use
}

// GET /api/wsticket: a one-time ticket (20 s) for the WebSocket, bound to this session
static esp_err_t h_wsticket(httpd_req_t *r)
{
    Session *s = need_session(r);
    if (!s) return ESP_OK;
    // 12h: the page's request connection is closed after the ticket answer (it next opens the WebSocket; its commands go
    // over that): its TLS session (~4.3 kB) is not held for the 5 s idle time while the WebSocket's handshake runs
    httpd_sess_trigger_close(s_httpd, httpd_req_to_sockfd(r));
    if (ws_count() >= WS_MAX) {  // 12h: every live slot taken: "busy, retry" (no ticket, no WebSocket handshake)
        s_ws_busy++;
        httpd_resp_set_hdr(r, "Retry-After", "5");
        return send_json(r, "503 Service Unavailable", "{\"error\":\"busy, retry\",\"busy\":1,\"retryS\":5}");
    }
    WsTicket &k = s_tk[s_tk_i];
    s_tk_i = (s_tk_i + 1) % 6;
    id_random_bytes(k.t, sizeof(k.t));
    k.tok = s->t;
    k.exp_ms = millis() + 20000;
    if (!k.exp_ms) k.exp_ms = 1;
    char hx[25], out[48];
    id_to_hex(k.t, 12, hx);
    snprintf(out, sizeof(out), "{\"ticket\":\"%s\"}", hx);
    return send_json(r, "200 OK", out);
}

// WebSocket sockets without a valid ticket: closed after 5 s (they hold a TLS session)
static void ws_reap(uint32_t now)
{
    size_t n = 10;
    int fds[10];
    if (httpd_get_client_list(s_httpd, &n, fds) != ESP_OK) return;
    if (n > s_sock_max) s_sock_max = n;
    for (auto &p : s_wsp) {  // forget closed ones
        bool alive = false;
        for (size_t i = 0; i < n; ++i) alive |= fds[i] == p.fd;
        if (!alive) p.fd = 0;
    }
    for (auto &a : s_act) {  // forget closed ones
        bool alive = false;
        for (size_t i = 0; i < n; ++i) alive |= fds[i] == a.fd;
        if (!alive) a.fd = 0;
    }
    for (size_t i = 0; i < n; ++i) {
        int fd = fds[i];
        if (httpd_ws_get_fd_info(s_httpd, fd) == HTTPD_WS_CLIENT_HTTP) {  // a request connection
            SockAct *a = nullptr;
            for (auto &x : s_act)
                if (x.fd == fd) a = &x;
            if (!a) {
                act_mark(fd);  // accepted, no request yet: count from now
            } else if (now - a->ms > IDLE_CLOSE_MS) {
                httpd_sess_trigger_close(s_httpd, fd);
                a->fd = 0;
                s_idle_closed++;
            }
            continue;
        }
        if (httpd_ws_get_fd_info(s_httpd, fd) != HTTPD_WS_CLIENT_WEBSOCKET || ws_find(fd)) continue;
        WsPend *p = nullptr;
        for (auto &x : s_wsp)
            if (x.fd == fd) p = &x;
        if (!p) {
            for (auto &x : s_wsp)
                if (!x.fd) {
                    x.fd = fd;
                    x.first_ms = now;
                    break;
                }
        } else if (now - p->first_ms > 5000) {
            httpd_sess_trigger_close(s_httpd, fd);
            p->fd = 0;
            s_ws_origin++;  // counted as "no ticket"
        }
    }
}

static esp_err_t h_cert(httpd_req_t *r)
{
    sec_headers(r, nullptr);
    httpd_resp_set_type(r, "application/x-pem-file");
    httpd_resp_set_hdr(r, "Content-Disposition", "attachment; filename=\"node-cert.pem\"");
    return httpd_resp_send(r, s_cert ? s_cert : "", HTTPD_RESP_USE_STRLEN);
}

// ~9 kB JSON + the 4 kB snapshot; send_json sends it in 1.4 kB chunks. 2026-12-30: was 54000 (from before the WiFi
// buffer cap, net.cpp __wrap_esp_wifi_init). The node idles at ~62 kB free and one open TLS session takes ~20 kB, so
// with the page's own connection open the status was refused (503) nearly always and the board stayed empty.
static const uint32_t STATUS_HEAP = 34000;
static esp_err_t h_status(httpd_req_t *r)
{
    Session *s = need_session(r);
    if (!s || low_heap(r, STATUS_HEAP)) return ESP_OK;
    String j;
    build_status(j, s);
    return send_json(r, "200 OK", j.c_str());
}
// 12i: GET /api/nstat, the compact status (build_nstat): a ~1.5 kB answer + the 4 kB snapshot
static const uint32_t NSTAT_HEAP = 40000;
static esp_err_t h_nstat(httpd_req_t *r)
{
    Session *s = need_session(r);
    if (!s || low_heap(r, NSTAT_HEAP)) return ESP_OK;
    String j;
    build_nstat(j);
    return send_json(r, "200 OK", j.c_str());
}

static esp_err_t h_login(httpd_req_t *r)
{
    if (locked()) return send_json(r, "429 Too Many Requests", "{\"error\":\"locked\"}");
    char body[160], pw[80];
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, "password", pw, sizeof(pw)))
        return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    uint32_t gen = s_revoke_gen;
    // the page tries an empty password first (no sign-in set): not a failed attempt when a password is set
    if (!pw[0] && !id_pw_is_empty()) return send_json(r, "401 Unauthorized", "{\"error\":\"bad\"}");
    bool ok = id_pw_verify(pw);
    memset(pw, 0, sizeof(pw));
    memset(body, 0, sizeof(body));
    // the password hash changed during the ~0.5 s check (fleet password change adopted): try again
    if (ok && gen != s_revoke_gen) return send_json(r, "409 Conflict", "{\"error\":\"retry\"}");
    if (!ok) {
        note_fail();
        return send_json(r, "401 Unauthorized", "{\"error\":\"bad\"}");
    }
    s_fails = 0;
    s_lock_until = 0;
    Session *s = sess_new();
    if (!s) return send_json(r, "503 Service Unavailable", "{\"error\":\"no fleet clock yet, retry\"}");
    char csrf[33], out[80];
    static char cookie[160];  // httpd task; kept until the response is sent
    id_to_hex(s->csrf, 16, csrf);
    cookie_of(s->t, cookie, sizeof(cookie), SESS_TTL_S);
    httpd_resp_set_hdr(r, "Set-Cookie", cookie);
    snprintf(out, sizeof(out), "{\"ok\":1,\"csrf\":\"%s\"}", csrf);
    model_event("web login ok");
    return send_json(r, "200 OK", out);
}

static esp_err_t h_logout(httpd_req_t *r)
{
    Session *s = guard_post(r);
    if (!s) return ESP_OK;
    memcpy(s_logout[s_logout_i], s->t.rnd, 8);  // this node refuses it from now on (stateless elsewhere)
    s_logout_exp[s_logout_i] = s->t.exp;
    s_logout_i = (s_logout_i + 1) % 6;
    httpd_resp_set_hdr(r, "Set-Cookie", "sid=; HttpOnly; Secure; SameSite=Strict; Path=/; Max-Age=0");
    return send_json(r, "200 OK", "{\"ok\":1}");
}

static esp_err_t h_passwd(httpd_req_t *r)
{
    Session *s = guard_post(r);
    if (!s) return ESP_OK;
    char body[200], oldp[80], newp[80];
    bool ok = read_body(r, body, sizeof(body)) >= 0 && form_field(body, "old", oldp, sizeof(oldp)) &&
              form_field(body, "new", newp, sizeof(newp)) && id_pw_verify(oldp);
    if (ok) {
        // NVS write: never while armed or arming (flash writes stall the CPU), review 1 #18
        if (!safety_nvs_begin()) {
            memset(oldp, 0, sizeof(oldp));
            memset(newp, 0, sizeof(newp));
            return send_json(r, "409 Conflict", "{\"error\":\"armed\"}");
        }
        ok = id_pw_set(newp);  // bumps the config version: the fleet adopts the new hash
        safety_nvs_end();
        if (ok) mesh_cfg_changed();
    }
    memset(body, 0, sizeof(body));
    memset(oldp, 0, sizeof(oldp));
    memset(newp, 0, sizeof(newp));
    if (ok) model_event("web password changed");
    return send_json(r, ok ? "200 OK" : "400 Bad Request", ok ? "{\"ok\":1}" : "{\"error\":\"passwd\"}");
}

// STOP is deliberately allowed WITHOUT a session: it can only make the node safer (disarm, cancel a
// sequence or an arm request), and it must work even when a session expired mid-show.
static esp_err_t h_stop(httpd_req_t *r)
{
    safety_stop("web");
    mesh_stop_flood("web");  // every node of the fleet stops too (flood)
    safety_stop_kick();      // (the mesh task, higher priority, sent the flood already)
    return send_json(r, "200 OK", "{\"ok\":1}");
}

// Generic POST -> command for the safety task. fmt gets the (validated) fields.
static int post_core(const char *cmd, String &out)
{
    char line[100];
    snprintf(line, sizeof(line), "@web %s", cmd);
    if (!safety_post_command(line)) return out = "{\"error\":\"busy\"}", 503;
    return out = "{\"ok\":1}", 202;
}
static esp_err_t send_st(httpd_req_t *r, int st, const String &out)
{
    const char *s = st == 200 ? "200 OK" : st == 202 ? "202 Accepted" : st == 400 ? "400 Bad Request" : st == 404 ? "404 Not Found"
                  : st == 409 ? "409 Conflict" : "503 Service Unavailable";
    return send_json(r, s, out.c_str());
}
static esp_err_t post_cmd(httpd_req_t *r, const char *cmd)
{
    String o;
    int st = post_core(cmd, o);
    return send_st(r, st, o);
}

static bool body_int(const char *body, const char *k, int lo, int hi, int *out)
{
    char v[16];
    if (!form_field(body, k, v, sizeof(v))) return false;
    char *e = nullptr;
    long x = strtol(v, &e, 10);
    if (!v[0] || e == v || !e || *e || x < lo || x > hi) return false;
    *out = (int)x;
    return true;
}
static bool int_field(httpd_req_t *r, const char *k, int lo, int hi, int *out)
{
    char body[120], v[16];
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, k, v, sizeof(v))) return false;
    char *e = nullptr;
    long x = strtol(v, &e, 10);
    if (!v[0] || e == v || !e || *e || x < lo || x > hi) return false;  // empty value rejected (review 3 #D)
    *out = (int)x;
    return true;
}

static esp_err_t h_simple(httpd_req_t *r)  // /api/arm, /api/scan, /api/selftest, /api/seqstart, /api/seqclear
{
    if (!guard_post(r)) return ESP_OK;
    const char *u = r->uri;
    if (!strcmp(u, "/api/arm")) return post_cmd(r, "arm");
    if (!strcmp(u, "/api/scan")) return post_cmd(r, "scan");
    if (!strcmp(u, "/api/selftest")) return post_cmd(r, "selftest");
    if (!strcmp(u, "/api/seqstart")) return post_cmd(r, "seq start");
    if (!strcmp(u, "/api/seqclear")) return post_cmd(r, "seq clear");
    if (!strcmp(u, "/api/batt")) return post_cmd(r, "batt");
    return send_json(r, "404 Not Found", "{\"error\":\"uri\"}");
}

static int fire_core(const char *body, String &out)
{
    int ch;
    if (!body_int(body, "ch", 0, NCH - 1, &ch)) return out = "{\"error\":\"ch\"}", 400;
    char c[24];
    snprintf(c, sizeof(c), "fire %d", ch);
    return post_core(c, out);
}
static esp_err_t h_fire(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[120];
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"ch\"}");
    String o;
    int st = fire_core(body, o);
    return send_st(r, st, o);
}

static int override_core(const char *body, String &out)
{
    char v1[8], v2[8];
    if (!form_field(body, "ch", v1, sizeof(v1)) || !form_field(body, "on", v2, sizeof(v2))) return out = "{\"error\":\"body\"}", 400;
    char *e = nullptr;
    long ch = strtol(v1, &e, 10);  // strict (review 2 #11)
    if (!v1[0] || !e || *e || ch < 0 || ch >= NCH || (strcmp(v2, "0") && strcmp(v2, "1"))) return out = "{\"error\":\"ch\"}", 400;
    char c[32];
    snprintf(c, sizeof(c), "override %ld %s", ch, v2[0] == '1' ? "on" : "off");
    return post_core(c, out);
}
static esp_err_t h_override(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[80];
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    String o;
    int st = override_core(body, o);
    return send_st(r, st, o);
}

static esp_err_t h_pulse(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    int ms10;
    if (!int_field(r, "ms10", 20, 150, &ms10)) return send_json(r, "400 Bad Request", "{\"error\":\"ms10\"}");
    char c[24];
    snprintf(c, sizeof(c), "pulse %.1f", ms10 / 10.0f);
    return post_cmd(r, c);
}

static esp_err_t h_name(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[100], v[24];
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, "name", v, sizeof(v)) || !v[0])
        return send_json(r, "400 Bad Request", "{\"error\":\"name\"}");
    for (char *p = v; *p; ++p)
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') *p = '_';
    char c[40];
    snprintf(c, sizeof(c), "name %s", v);
    return post_cmd(r, c);
}

static esp_err_t h_birth(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[80], v[24];
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, "epochMs", v, sizeof(v)))
        return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    char c[48];
    snprintf(c, sizeof(c), "birthtime %llu", (unsigned long long)strtoull(v, nullptr, 10));
    return post_cmd(r, c);
}

// Cue text: one cue per line "<seconds> <channel 1-24>" (channel as on the jack); sorted by time. n = cues.
static bool cues_parse(char *text, Cue *cues, int maxn, int *nout, char *err, size_t errlen)
{
    int n = 0;
    err[0] = 0;
    char *save = nullptr;
    for (char *ln = strtok_r(text, "\n", &save); ln; ln = strtok_r(nullptr, "\n", &save)) {
        while (*ln == ' ' || *ln == '\t' || *ln == '\r') ln++;
        if (!*ln || *ln == '#') continue;
        float sec = -1;
        int jack = -1;
        if (sscanf(ln, "%f %d", &sec, &jack) != 2 || !isfinite(sec) || sec < 0 || sec > 3600.0f || jack < 1 ||
            jack > NCH || n >= maxn) {
            snprintf(err, errlen, "line %d: \"<seconds> <channel 1-24>\" (max %d)", n + 1, maxn);
            return false;
        }
        cues[n].t_ms = (uint32_t)(sec * 1000.0f + 0.5f);
        cues[n].ch = (uint8_t)(jack - 1);
        n++;
    }
    for (int i = 1; i < n; ++i) {  // sort by time (stable insertion sort)
        Cue k = cues[i];
        int j = i - 1;
        while (j >= 0 && cues[j].t_ms > k.t_ms) {
            cues[j + 1] = cues[j];
            j--;
        }
        cues[j + 1] = k;
    }
    *nout = n;
    return true;
}

// Cue list: body "cues=<text>", one cue per line: "<seconds> <channel 1-24>" (channel as on the jack).
static esp_err_t h_seq(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    ReqBuf rb(4096 + 3072 + sizeof(Cue) * MAX_CUES);
    if (!rb.p) return send_json(r, "503 Service Unavailable", "{\"error\":\"memory\"}");
    char *body = (char *)rb.p, *text = body + 4096;
    Cue *cues = (Cue *)(rb.p + 4096 + 3072);
    if (read_body(r, body, 4096) < 0 || !form_field(body, "cues", text, 3072))
        return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    int n = 0;
    char err[64] = "";
    if (cues_parse(text, cues, MAX_CUES, &n, err, sizeof(err))) safety_seq_upload(cues, n, err, sizeof(err));
    char out[120];
    if (err[0]) {
        snprintf(out, sizeof(out), "{\"error\":\"%s\"}", err);
        return send_json(r, "400 Bad Request", out);
    }
    snprintf(out, sizeof(out), "{\"ok\":1,\"n\":%d}", n);
    return send_json(r, "200 OK", out);
}

// ---------------------------------------------------------------------------------------------
// mesh / fleet API (mesh.cpp builds the JSON; no secrets in any of it)
// ---------------------------------------------------------------------------------------------
// Diagnostics: configured = admin session; setup mode = header X-Diag: 1 (read-only, a foreign page cannot
// send the header without a CORS preflight, which is never answered).
static String lm_json(void)
{
    uint32_t m[TLM_N];
    tlsdyn_lm(m);
    static const char *const N[TLM_N] = {"other", "request", "push", "wsFrame", "handshake", "connSetup"};
    String o = "{";
    for (int i = 0; i < TLM_N; ++i) o += String(i ? "," : "") + "\"" + N[i] + "\":" + String((unsigned long)m[i]);
    return o + "}";
}
// RAM diagnostics (web capacity work, FLEET_DESIGN 12h): free heap at the boot milestones, total heap, and every
// task's stack high-water mark (bytes never used since boot) with its priority
static void diag_mem(String &j)
{
    const uint32_t *bh = boot_heap_marks();
    j += ",\"heapTotal\":" + String((unsigned long)heap_caps_get_total_size(MALLOC_CAP_8BIT)) + ",\"bootHeap\":[";
    for (int i = 0; i < BH_N; ++i) j += String(i ? "," : "") + String((unsigned long)bh[i]);
    j += "],\"tasks\":[";
    UBaseType_t n = uxTaskGetNumberOfTasks() + 2;
    TaskStatus_t *ts = (TaskStatus_t *)malloc(n * sizeof(TaskStatus_t));
    if (ts) {
        n = uxTaskGetSystemState(ts, n, nullptr);
        for (UBaseType_t i = 0; i < n; ++i) {
            if (i) j += ',';
            j += "[\"";
            j += ts[i].pcTaskName;
            j += "\"," + String((unsigned)ts[i].uxCurrentPriority) + "," + String((unsigned long)ts[i].usStackHighWaterMark) + "]";
        }
        stacks_fold(ts, (int)n);
        free(ts);
    }
    j += ']';
    stacks_json(j);  // 12i: the lowest mark per task on this build since power-on (kept over resets), our stack sizes
}
static esp_err_t h_diag(httpd_req_t *r)
{
    if (s_setup_mode) {
        char xh[4];
        if (httpd_req_get_hdr_value_str(r, "X-Diag", xh, sizeof(xh)) != ESP_OK || strcmp(xh, "1"))
            return send_json(r, "403 Forbidden", "{\"error\":\"header\"}");
    } else if (!need_session(r)) {
        return ESP_OK;
    }
    if (low_heap(r, 52000)) return ESP_OK;  // (as /api/fleet)
    String j;
    j.reserve(7600);
    mesh_json_diag(j);
    if (j.length() > 2) {
        TlsDynStats t;
        tlsdyn_stats(&t);
        uint32_t bbf = 0, bbs = mesh_bb_stats(&bbf);
        j.remove(j.length() - 1);
        j += ",\"tls\":{\"sessions\":" + String((unsigned long)t.sessions) + ",\"open\":" + String((unsigned long)t.open) +
             ",\"hsOk\":" + String((unsigned long)t.hs_ok) + ",\"hsFail\":" + String((unsigned long)t.hs_fail) +
             ",\"reads\":" + String((unsigned long)t.reads) + ",\"writes\":" + String((unsigned long)t.writes) +
             ",\"allocFail\":" + String((unsigned long)t.alloc_fail) + ",\"tableFull\":" + String((unsigned long)t.table_full) +
             ",\"heapMinOp\":" + String((unsigned long)t.heap_min_op) + ",\"sizedReads\":" + String((unsigned long)t.sized_reads) +
             ",\"guard\":" + String((unsigned long)t.guard) + ",\"lowHeapRefused\":" + String((unsigned long)t.refused) + ",\"grown\":" + String((unsigned long)t.grown) + ",\"untracked\":" + String((unsigned long)t.untracked) + ",\"hdrOnly\":" + String((unsigned long)t.hdr_only) + ",\"hdrEof\":" + String((unsigned long)t.hdr_eof) + ",\"hdrNone\":" + String((unsigned long)t.hdr_none) +
             ",\"refusedCount\":" + String((unsigned long)t.refused_count) + ",\"hsUseMax\":" + String((unsigned long)t.hs_use_max) +
             ",\"hsMsMax\":" + String((unsigned long)t.hs_ms_max) + ",\"admitFree\":" + String((unsigned long)tlsdyn_admit_free()) +
             ",\"tickets\":" + String((unsigned long)t.tickets) + ",\"resumed\":" + String((unsigned long)t.resumed) +
             ",\"ticketBad\":" + String((unsigned long)t.ticket_bad) + ",\"hsUseLast\":" + String((unsigned long)t.hs_use_last) + ",\"hsLowMin\":" + String((unsigned long)t.hs_low_min) + ",\"heapLow\":" + lm_json() + ",\"ownFreed\":" + String((unsigned long)t.own_freed) + ",\"ownFreedBytes\":" + String((unsigned long)t.own_freed_bytes) + ",\"accDeriveMs\":" + String((unsigned long)s_acc_derive_ms) + "},\"ws\":{\"clients\":" + String(ws_count()) +
             ",\"pushes\":" + String((unsigned long)s_pushes) + ",\"bytes\":" + String((unsigned long)s_push_bytes) +
             ",\"lenMax\":" + String((unsigned long)s_push_len_max) + ",\"buildUsMax\":" + String((unsigned long)s_push_us_max) +
             ",\"dropped\":" + String((unsigned long)s_ws_drop) + ",\"handshakes\":" + String((unsigned long)s_ws_hs) +
             ",\"noAuth\":" + String((unsigned long)s_ws_noauth) + ",\"noTicket\":" + String((unsigned long)s_ws_origin) +
             ",\"full\":" + String((unsigned long)s_ws_full) + ",\"rxFrames\":" + String((unsigned long)s_ws_rx) +
             ",\"work\":" + String((unsigned long)s_push_work) + ",\"idleClosed\":" + String((unsigned long)s_idle_closed) + ",\"lowHeapSkips\":" + String((unsigned long)s_push_lowheap) + ",\"rpc\":" + String((unsigned long)s_ws_rpc) + ",\"owed\":" + String((unsigned long)s_push_owed_n) + ",\"pushDepth\":" + String((unsigned long)s_push_depth) + ",\"pushFull\":" + String((unsigned long)s_push_full_n) + ",\"delta\":" + String((unsigned long)s_push_delta_n) + ",\"deltaBytes\":" + String((unsigned long)s_push_delta_bytes) + ",\"deltaLenMax\":" + String((unsigned long)s_delta_len_max) + ",\"shapeChanges\":" + String((unsigned long)s_push_shape_n) + ",\"askedFull\":" + String((unsigned long)s_push_ask_n) + ",\"busy\":" + String((unsigned long)s_ws_busy) + ",\"buildGapMaxMs\":" + String((unsigned long)s_push_gap_max) + ",\"silentDropped\":" + String((unsigned long)s_ws_silent) + ",\"depthFull\":" + String((unsigned long)s_depth_full) + ",\"depthDelta\":" + String((unsigned long)s_depth_delta) + ",\"replaced\":" + String((unsigned long)s_wsd.replaced) + ",\"twoDeltas\":" + String((unsigned long)s_push_two_n) + ",\"max\":" + String(WS_MAX) +
             ",\"low503\":" + String((unsigned long)s_low503_n) + ",\"socketsMax\":" + String((unsigned long)s_sock_max) +
             "},\"allocFailed\":{\"n\":" + String((unsigned long)s_af_n) + ",\"maxSize\":" + String((unsigned long)s_af_size) + "},\"bbServed\":" + String((unsigned long)bbs) +
             ",\"bbFrames\":" + String((unsigned long)bbf) + ",";
        bb_json_info(j);
        diag_mem(j);
        j += '}';
    }
    return send_json(r, "200 OK", j.c_str());
}

static esp_err_t h_mesh(httpd_req_t *r)
{
    if (!need_session(r) || low_heap(r, 40000)) return ESP_OK;
    String j;
    j.reserve(4800);
    mesh_json_mesh(j);
    return send_json(r, "200 OK", j.c_str());
}

static esp_err_t h_ota_status(httpd_req_t *r)
{
    if (!need_session(r)) return ESP_OK;
    String j;
    j.reserve(1500);
    mesh_json_fota(j);
    return send_json(r, "200 OK", j.c_str());
}

static esp_err_t h_candidates(httpd_req_t *r)
{
    if (!need_session(r)) return ESP_OK;
    String j;
    mesh_json_candidates(j);
    return send_json(r, "200 OK", j.c_str());
}

static esp_err_t send_err(httpd_req_t *r, const char *status, const char *e)
{
    String j = "{";
    add_s(j, "error", e);
    j.remove(j.length() - 1);
    j += '}';
    return send_json(r, status, j.c_str());
}

// POST /api/join serial=<serial from /api/candidates>[&t=<browser epoch ms>]
static esp_err_t h_join(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[240], sn[64], t[24], code[16] = "";
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, "serial", sn, sizeof(sn)))
        return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    uint32_t epoch_s = form_field(body, "t", t, sizeof(t)) ? (uint32_t)(strtoull(t, nullptr, 10) / 1000ULL) : 0;
    // phase 5: the join code read on the new node's setup page is required and must match its key
    if (!form_field(body, "code", code, sizeof(code)) || !code[0]) return send_json(r, "400 Bad Request", "{\"error\":\"join code\"}");
    for (char *p = code; *p; ++p) *p = (char)tolower((unsigned char)*p);
    char err[56];
    if (!mesh_join2(sn, code, epoch_s, err, sizeof(err))) return send_err(r, "409 Conflict", err);
    model_event("web: join of %.40s requested", sn);
    return send_json(r, "202 Accepted", "{\"ok\":1}");
}

// ---- phase 6a: a removal (and a rotation with access) changes the fleet WiFi password + TLS key ----
// The page that asked gets the new WiFi password (QR code) before the coordinated restart: it registers a
// random 128-bit claim with the request (confirmed with the admin password: a session token alone is not
// enough, a removed node could still mint one until the rotation switched); POST /api/rotation claim=<hex>
// (no session: every session ends with the key rotation) answers with the new password once this node holds
// the new access record. Claims live 5 min, RAM only.
static void qr_esc(String &o, const char *s);
struct RotClaim {
    uint8_t c[16];
    uint8_t aid_before;
    uint32_t ms;
    uint32_t ready_ms;  // first answer with the password: the claim ends 60 s later
};
static RotClaim s_rc[4];
static int s_rc_i = 0;

// Shared by remove and rekey: current password (required), claim (optional). Returns nullptr on success, else the
// error; *claimed: a claim was registered. ("Also change the admin password" is done by the page AFTER the restart,
// over the new certificate: before it, the removed node still holds the WiFi password and the old TLS key.)
static const char *rot_prepare(const char *body, bool *claimed)
{
    char pw[80], cl[40];
    *claimed = false;
    if (locked()) return "locked";
    if (!form_field(body, "pw", pw, sizeof(pw))) return "admin password needed";
    bool ok = id_pw_verify(pw);
    memset(pw, 0, sizeof(pw));
    if (!ok) {
        note_fail();
        return "wrong admin password";
    }
    if (mesh_rotation_busy()) return "a key rotation runs";
    uint8_t c[16];
    if (form_field(body, "claim", cl, sizeof(cl)) && from_hex(cl, c, 16) == 16) {
        RotClaim &k = s_rc[s_rc_i];
        s_rc_i = (s_rc_i + 1) % 4;
        memcpy(k.c, c, 16);
        k.aid_before = mesh_access_aid(nullptr);
        k.ms = millis() | 1;
        k.ready_ms = 0;
        *claimed = true;
    }
    memset(c, 0, sizeof(c));
    return nullptr;
}

static uint32_t req_epoch_s(const char *body)
{
    char t[24];
    return form_field(body, "t", t, sizeof(t)) ? (uint32_t)(strtoull(t, nullptr, 10) / 1000ULL) : 0;
}

// POST /api/remove num=<n>&pw=<admin password>[&claim=<32 hex>][&newpw=<new admin password>][&t=<ms>]
static esp_err_t h_remove(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[640];
    int num;
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body too long\"}");
    if (!body_int(body, "num", 1, 99, &num)) return send_json(r, "400 Bad Request", "{\"error\":\"num\"}");
    bool claimed;
    const char *e = rot_prepare(body, &claimed);
    uint32_t es = req_epoch_s(body);
    memset(body, 0, sizeof(body));
    if (e) return send_err(r, !strcmp(e, "wrong admin password") ? "401 Unauthorized" : "409 Conflict", e);
    char err[48];
    if (!mesh_remove2(num, es, err, sizeof(err))) return send_err(r, "409 Conflict", err);
    model_event("web: remove of #%d requested (fleet key, WiFi password and TLS key rotate)", num);
    return send_json(r, "202 Accepted", claimed ? "{\"ok\":1,\"claim\":1}" : "{\"ok\":1}");
}

// POST /api/rotation claim=<32 hex> (no session): the new fleet WiFi password for the page that asked
static esp_err_t h_rotation(httpd_req_t *r)
{
    char body[96], cl[40];
    uint8_t c[16];
    if (low_heap(r, 30000)) return ESP_OK;
    if (read_body(r, body, sizeof(body)) < 0 || !form_field(body, "claim", cl, sizeof(cl)) || from_hex(cl, c, 16) != 16)
        return send_json(r, "400 Bad Request", "{\"error\":\"claim\"}");
    uint32_t now = millis();
    RotClaim *k = nullptr;
    for (auto &x : s_rc)
        if (x.ms && now - x.ms < 300000 && (!x.ready_ms || now - x.ready_ms < 60000) && id_ct_eq(x.c, c, 16)) k = &x;
    memset(c, 0, sizeof(c));
    if (!k) return send_json(r, "404 Not Found", "{\"error\":\"unknown claim\"}");
    int32_t rs;
    uint8_t aid = mesh_access_aid(&rs);
    FleetAccess a;
    bool ready = aid != k->aid_before && id_access_get(&a) && a.aid == aid;
    String j = "{";
    add_u(j, "ready", ready);
    add_s(j, "ssid", id_ap_ssid());
    add_u(j, "aid", aid);
    j += "\"restartInMs\":" + String((long)rs) + ",";
    if (ready) {
        if (!k->ready_ms) k->ready_ms = now | 1;
        char pw[13];
        id_access_wifi_pass(a.seed, pw);
        String qr = "WIFI:T:WPA;S:";
        qr_esc(qr, id_ap_ssid());
        qr += ";P:";
        qr_esc(qr, pw);
        qr += ";;";
        add_s(j, "pass", pw);
        add_s(j, "qr", qr.c_str());
        memset(pw, 0, sizeof(pw));
        memset((void *)qr.c_str(), 0, qr.length());
        qr.clear();
    }
    memset(&a, 0, sizeof(a));
    j += "\"ok\":1}";
    esp_err_t e = send_json(r, "200 OK", j.c_str());
    memset((void *)j.c_str(), 0, j.length());  // (the WiFi password)
    j.clear();
    return e;
}

// POST /api/meshctl [lrrx=0|1][&lrtx=0|1][&hello=0|1][&rxdrop=<0-100>[&rxmask=<hex>]][&revert=<s>][&fleet=1 | &node=<n>]:
// radio tests, RAM only (they revert; a reboot restores the defaults)
static esp_err_t h_meshctl(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[200], v[12];
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    auto f01 = [&](const char *k) -> int {
        if (!form_field(body, k, v, sizeof(v))) return -1;
        return !strcmp(v, "1") ? 1 : !strcmp(v, "0") ? 0 : -2;
    };
    MeshCtl c;
    int fleet = f01("fleet");
    c.lr_rx = f01("lrrx");
    c.lr_tx = f01("lrtx");
    c.hello = f01("hello");
    long rv = form_field(body, "revert", v, sizeof(v)) ? strtol(v, nullptr, 10) : 0;
    long dr = form_field(body, "rxdrop", v, sizeof(v)) ? strtol(v, nullptr, 10) : -1;
    unsigned long mk = form_field(body, "rxmask", v, sizeof(v)) ? strtoul(v, nullptr, 16) : 0;
    long nd = form_field(body, "node", v, sizeof(v)) ? strtol(v, nullptr, 10) : 0;
    if (c.lr_rx < -1 || c.lr_tx < -1 || c.hello < -1 || fleet < -1 || rv < 0 || rv > 3600 || dr < -1 || dr > 100 || nd < 0 ||
        nd > 99)
        return send_json(r, "400 Bad Request", "{\"error\":\"args\"}");
    c.rxdrop = (int)dr;
    c.rxmask = (uint32_t)mk;
    c.revert_s = (uint32_t)rv;
    c.fleet = fleet == 1;
    c.node = (int)nd;
    if (!mesh_ctl2(c)) return send_json(r, "409 Conflict", "{\"error\":\"mesh\"}");
    return send_json(r, "200 OK", "{\"ok\":1}");
}

// POST /api/hotspot ssid=<1..32>&pass=<"" or 8..63> | clear=1 (phase 6b): the phone hotspot / external WiFi the master
// joins (replicated with the fleet config; the password is never shown again).
static esp_err_t h_hotspot(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[320], ss[40] = "", pw[80] = "", cl[4] = "";
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    bool clear = form_field(body, "clear", cl, sizeof(cl)) && !strcmp(cl, "1");
    const char *err = nullptr;
    if (!clear) {
        if (!form_field(body, "ssid", ss, sizeof(ss)) || !form_field(body, "pass", pw, sizeof(pw))) err = "body";
        else if (!ss[0] || strlen(ss) > 32) err = "SSID: 1 to 32 characters";
        else if (pw[0] && (strlen(pw) < 8 || strlen(pw) > 63)) err = "password: empty (open network) or 8 to 63 characters";
    } else {
        ss[0] = pw[0] = 0;
    }
    if (!err) {
        if (!safety_nvs_begin()) {
            err = "armed";
        } else {
            if (!id_hotspot_set(ss, pw)) err = "invalid characters";
            safety_nvs_end();
        }
    }
    memset(body, 0, sizeof(body));
    memset(pw, 0, sizeof(pw));
    if (err) return send_err(r, !strcmp(err, "armed") ? "409 Conflict" : "400 Bad Request", err);
    mesh_cfg_changed();
    model_event("web: hotspot %s%s", clear ? "cleared" : "set to ", ss);
    return send_json(r, "200 OK", "{\"ok\":1}");
}

// POST /api/channel (phase 6b): re-evaluate the fleet channel now (the master scans with every node, never while live);
// ch=<1..13>: move the whole fleet to that channel (coordinated switch 3 s ahead; not while live / on the hotspot)
static esp_err_t h_channel(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[40] = "", v[8] = "", e[40];
    long ch = 0;
    if (read_body(r, body, sizeof(body)) >= 0 && form_field(body, "ch", v, sizeof(v))) {
        char *end;
        ch = strtol(v, &end, 10);
        if (*end || ch < 1 || ch > 13) return send_err(r, "400 Bad Request", "channel 1..13");
    }
    if (!mesh_chan_set((int)ch, e, sizeof(e))) return send_err(r, "409 Conflict", e);
    return send_json(r, "202 Accepted", "{\"ok\":1}");
}

// GET /api/fleet: every node of the fleet (from the master's FLEET record) + alarms; the same on any node
static esp_err_t h_fleet(httpd_req_t *r)
{
    // snapshot + JSON ~12 kB, sending ~2.5 x the 7 kB answer (12h: measured 24 kB deep with 4 live clients), 25 kB reserve
    if (!need_session(r) || low_heap(r, 52000)) return ESP_OK;
    String j;
    j.reserve(7168);  // (never grown on the way: a growing String needs old + new size at once)
    mesh_json_fleet(j);
    if (j.length() > 2) {
        j.remove(j.length() - 1);
        j += ",\"web\":{\"ws\":" + String(ws_count()) + ",\"heap\":" + String((unsigned long)esp_get_free_heap_size()) +
             ",\"heapMin\":" + String((unsigned long)esp_get_minimum_free_heap_size()) + ",\"ap\":" + String(net_clients()) + "}}";
    }
    return send_json(r, "200 OK", j.c_str());
}

// GET /api/session: the CSRF token and this node (light; the page calls it after loading)
static esp_err_t h_session(httpd_req_t *r)
{
    Session *s = need_session(r);
    if (!s) return ESP_OK;
    char cs[33];
    id_to_hex(s->csrf, 16, cs);
    String j = "{";
    add_s(j, "csrf", cs);
    add_u(j, "self", id_fleet() ? id_fleet()->node_num : 0);
    add_s(j, "name", id_settings()->name);
    add_s(j, "node", id_node_name());
    add_s(j, "ssid", id_ap_ssid());
    add_s(j, "build", OFW_BUILD_HASH);
    add_u(j, "ttlS", SESS_TTL_S);
    j.remove(j.length() - 1);
    j += '}';
    return send_json(r, "200 OK", j.c_str());
}

// POST /api/alarms/ack id=<id>|0 (0 = all): acknowledged on this node (shown to every client of it)
static esp_err_t h_alarm_ack(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    int id;
    if (!int_field(r, "id", 0, 65535, &id)) return send_json(r, "400 Bad Request", "{\"error\":\"id\"}");
    mesh_alarm_ack(id);
    s_push_force = true;
    return send_json(r, "200 OK", "{\"ok\":1}");
}

// GET /api/bb?node=<n>&from=<seq>: black box records (this node: read here; another node: over the mesh,
// answers {"pending":1} until the page arrived: ask again). JSON; the UI merges all nodes into one timeline.
static esp_err_t h_bb(httpd_req_t *r)
{
    if (!need_session(r)) return ESP_OK;
    char q[64] = "", v[16];
    int node = 0;
    uint32_t from = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "node", v, sizeof(v)) == ESP_OK) node = atoi(v);
        if (httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK) from = strtoul(v, nullptr, 10);
    }
    int self = id_fleet() ? id_fleet()->node_num : 0;
    String j;
    if (!node || node == self) {
        ReqBuf rb(2400);
        if (!rb.p) return send_json(r, "503 Service Unavailable", "{\"error\":\"memory\"}");
        uint32_t next = 0;
        size_t n = bb_read(from, rb.p, rb.n, &next);
        j.reserve(n * 2 + 400);
        j = "{\"node\":" + String(self) + ",\"from\":" + String((unsigned long)from) + ",\"next\":" +
            String((unsigned long)next) + ",\"last\":" + String((unsigned long)bb_last_seq()) + ",";
        bb_json_info(j);
        j += ",\"recs\":[";
        size_t off = 0;
        bool first = true;
        while (off + sizeof(BbHdr) <= n && bb_valid(rb.p + off, n - off)) {
            if (!first) j += ',';
            first = false;
            bb_rec_json(j, rb.p + off);
            off += rb.p[off];
        }
        j += "]}";
        return send_json(r, "200 OK", j.c_str());
    }
    int st = mesh_bb_fetch(node, from, j);
    if (st == 0) return send_json(r, "200 OK", j.c_str());
    if (st == 1) return send_json(r, "202 Accepted", "{\"pending\":1}");  // the UI asks again
    if (st == 2) return send_json(r, "409 Conflict", "{\"error\":\"busy\"}");
    return send_json(r, "504 Gateway Timeout", st == -2 ? "{\"error\":\"no answer\"}" : "{\"error\":\"mesh\"}");
}

// POST /api/cmd node=<1-99|all>&cmd=<command>[&cues=<text>]: a command for another node (or all present nodes)
// through the master; the target runs it as "@web <command>". cmd=seqload + cues: a cue list (<= 30 cues).
// Answers {rid}; GET /api/cmd lists the results (ACK per node, then the events the command produced).
// body: the form fields (<= 1200 bytes)
static int cmd_core(const char *body, String &out)
{
    ReqBuf rb(900 + sizeof(Cue) * 32);
    if (!rb.p) return out = "{\"error\":\"memory\"}", 503;
    char *text = (char *)rb.p;
    Cue *cues = (Cue *)(rb.p + 900);
    char cmd[64], nd[8];
    if (!form_field(body, "node", nd, sizeof(nd)) || !form_field(body, "cmd", cmd, sizeof(cmd))) return out = "{\"error\":\"body\"}", 400;
    int node = 0;
    if (strcmp(nd, "all")) {
        char *e = nullptr;
        long x = strtol(nd, &e, 10);
        if (!nd[0] || !e || *e || x < 1 || x > 99) return out = "{\"error\":\"node\"}", 400;
        node = (int)x;
    }
    uint32_t rid = 0;
    char err[48] = "";
    bool ok;
    if (!strcmp(cmd, "seqload")) {
        int n = 0;
        if (!form_field(body, "cues", text, 900)) return out = "{\"error\":\"cues\"}", 400;
        ok = cues_parse(text, cues, 30, &n, err, sizeof(err)) && mesh_cmd(node, nullptr, cues, n, &rid, err, sizeof(err));
    } else {
        ok = mesh_cmd(node, cmd, nullptr, 0, &rid, err, sizeof(err));
    }
    if (!ok) {
        out = "{\"error\":";
        String e;
        json_str(e, err);
        out += e + "}";
        return 409;
    }
    char o[64];
    snprintf(o, sizeof(o), "{\"ok\":1,\"rid\":\"%08lx\"}", (unsigned long)rid);
    out = o;
    model_event("web: command \"%.24s\" for %s", cmd, node ? nd : "all nodes");
    return 202;
}
static esp_err_t h_cmd(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    ReqBuf rb(1200);
    if (!rb.p) return send_json(r, "503 Service Unavailable", "{\"error\":\"memory\"}");
    char *body = (char *)rb.p;
    if (read_body(r, body, 1200) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body\"}");
    String o;
    int st = cmd_core(body, o);
    return send_st(r, st, o);
}

static esp_err_t h_cmd_get(httpd_req_t *r)
{
    if (!need_session(r)) return ESP_OK;
    String j;
    j.reserve(1200);
    mesh_json_cmd(j);
    return send_json(r, "200 OK", j.c_str());
}

// POST /api/rekey: rotate the fleet key now (master only; also done automatically after a removal)
// POST /api/rekey pw=<admin password>[&access=1][&claim=..][&newpw=..][&t=<ms>] (master only)
static esp_err_t h_rekey(httpd_req_t *r)
{
    if (!guard_post(r)) return ESP_OK;
    char body[640], v[4];
    if (read_body(r, body, sizeof(body)) < 0) return send_json(r, "400 Bad Request", "{\"error\":\"body too long\"}");
    bool access = form_field(body, "access", v, sizeof(v)) && v[0] == '1';
    bool claimed;
    const char *e = rot_prepare(body, &claimed);
    uint32_t es = req_epoch_s(body);
    memset(body, 0, sizeof(body));
    if (e) return send_err(r, !strcmp(e, "wrong admin password") ? "401 Unauthorized" : "409 Conflict", e);
    char err[48];
    if (!mesh_rekey2(access, es, err, sizeof(err))) return send_err(r, "409 Conflict", err);
    model_event("web: fleet key rotation requested%s", access ? " (with WiFi password + TLS key)" : "");
    return send_json(r, "202 Accepted", claimed ? "{\"ok\":1,\"claim\":1}" : "{\"ok\":1}");
}

// phase 6a: the requests the page sends over its WebSocket (the same cores as the HTTP handlers)
static int rpc_do(const char *m, const char *path, char *body, String &out)
{
    bool post = !strcmp(m, "POST");
    if (post && !strcmp(path, "/api/cmd")) return cmd_core(body, out);
    if (!post && !strcmp(path, "/api/cmd")) {
        out.reserve(1200);
        mesh_json_cmd(out);
        return 200;
    }
    if (post && !strcmp(path, "/api/alarms/ack")) {
        int id;
        if (!body_int(body, "id", 0, 65535, &id)) return out = "{\"error\":\"id\"}", 400;
        mesh_alarm_ack(id);
        s_push_force = true;
        return out = "{\"ok\":1}", 200;
    }
    // 12i: the "This node" page over its socket: the compact status every second, the full one when its rev changes
    if (!post && !strcmp(path, "/api/nstat")) {
        if (esp_get_free_heap_size() < NSTAT_HEAP) return out = "{\"error\":\"busy, retry\"}", 503;
        build_nstat(out);
        return 200;
    }
    if (!post && !strcmp(path, "/api/status")) {
        if (esp_get_free_heap_size() < STATUS_HEAP) return out = "{\"error\":\"busy, retry\"}", 503;  // (as h_status)
        build_status(out, nullptr);
        return 200;
    }
    if (post && !strcmp(path, "/api/fire")) return fire_core(body, out);
    if (post && !strcmp(path, "/api/override")) return override_core(body, out);
    static const char *const S[][2] = {{"/api/arm", "arm"},           {"/api/scan", "scan"}, {"/api/selftest", "selftest"},
                                       {"/api/seqstart", "seq start"}, {"/api/seqclear", "seq clear"}, {"/api/batt", "batt"}};
    if (post)
        for (auto &x : S)
            if (!strcmp(path, x[0])) return post_core(x[1], out);
    return out = "{\"error\":\"uri\"}", 404;
}

// Every handler runs through this: the request's socket counts as active now (idle request connections are
// closed after IDLE_CLOSE_MS, they hold a TLS session each; see ws_reap).
static esp_err_t h_any(httpd_req_t *r)
{
    act_mark(httpd_req_to_sockfd(r));
    tlsdyn_lm_begin();
    esp_err_t e = ((esp_err_t(*)(httpd_req_t *))r->user_ctx)(r);
    tlsdyn_lm_end(TLM_REQ);
    return e;
}

static void reg(const char *u, httpd_method_t m, esp_err_t (*h)(httpd_req_t *))
{
    httpd_uri_t x = {};
    x.uri = u;
    x.method = m;
    x.handler = h_any;
    x.user_ctx = (void *)h;
    httpd_register_uri_handler(s_httpd, &x);
}

// ---------------------------------------------------------------------------------------------
// setup mode (unconfigured node): setup page, POST /api/setup, captive portal
// ---------------------------------------------------------------------------------------------
static const uint32_t SETUP_RESTART_MS = 3000;

static esp_err_t send_page(httpd_req_t *r, const char *tpl)
{
    uint8_t nb[9];
    id_random_bytes(nb, 9);
    char nonce[19];
    id_to_hex(nb, 9, nonce);
    sec_headers(r, nonce);
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    String h(tpl);
    h.replace("%N%", nonce);
    h.replace("%D%", id_node_name());
    char code[12];
    mesh_join_code(code, sizeof(code));
    h.replace("%K%", code);
    return httpd_resp_send(r, h.c_str(), h.length());
}

static esp_err_t h_setup_root(httpd_req_t *r) { return send_page(r, SETUP_HTML); }

static void qr_esc(String &o, const char *s)  // WIFI: QR payload escaping (\ ; , : ")
{
    for (; *s; ++s) {
        if (strchr("\\;,:\"", *s)) o += '\\';
        o += *s;
    }
}

// Setup without a session: the node is open for takeover until this succeeded (design section 4,
// accepted by the owner). Only once: afterwards the endpoint answers 409 and is gone after the reboot.
static esp_err_t h_setup(httpd_req_t *r)
{
    if (!s_setup_mode || id_configured()) return send_json(r, "409 Conflict", "{\"error\":\"configured\"}");
    // Custom header: a cross-origin page cannot send it without a CORS preflight (which is never answered).
    char xh[4];
    if (httpd_req_get_hdr_value_str(r, "X-Setup", xh, sizeof(xh)) != ESP_OK || strcmp(xh, "1"))
        return send_json(r, "403 Forbidden", "{\"error\":\"csrf\"}");
    ReqBuf rb(1024);
    if (!rb.p) return send_json(r, "503 Service Unavailable", "{\"error\":\"memory\"}");
    char *body = (char *)rb.p;
    static char pw[80], pw2[80], hs[40], hp[72];
    bool ok = read_body(r, body, 1024) >= 0 && form_field(body, "password", pw, sizeof(pw)) &&
              form_field(body, "password2", pw2, sizeof(pw2));
    const char *err = ok ? nullptr : "body";
    if (ok) {
        if (!form_field(body, "hsSsid", hs, sizeof(hs))) hs[0] = 0;
        if (!form_field(body, "hsPass", hp, sizeof(hp))) hp[0] = 0;
        if (strcmp(pw, pw2)) {
            err = "mismatch";
        } else if (strlen(pw) > 64) {
            err = "password";
        } else if (!safety_nvs_begin()) {  // NVS write: never while armed or arming
            err = "armed";
        } else {
            bool done = id_setup(pw, hs, hp);
            if (done && wm_channel()) id_chan_put(wm_channel());  // phase 6b: the fleet starts on this channel
            safety_nvs_end();
            if (!done) err = "invalid";
        }
    }
    memset(body, 0, 1024);
    memset(pw, 0, sizeof(pw));
    memset(pw2, 0, sizeof(pw2));
    memset(hp, 0, sizeof(hp));
    if (err) {
        char out[48];
        snprintf(out, sizeof(out), "{\"error\":\"%s\"}", err);
        return send_json(r, !strcmp(err, "armed") ? "409 Conflict" : "400 Bad Request", out);
    }
    const FleetIdentity *f = id_fleet();
    String qr = "WIFI:T:WPA;S:";
    qr_esc(qr, f->ap_ssid);
    qr += ";P:";
    qr_esc(qr, f->ap_pass);
    qr += ";;";
    String j = "{\"ok\":1,";
    add_s(j, "ssid", f->ap_ssid);
    add_s(j, "pass", f->ap_pass);
    add_s(j, "qr", qr.c_str());
    add_u(j, "nodeNum", f->node_num);
    j += "\"restartS\":";
    j += String((unsigned long)(SETUP_RESTART_MS / 1000));
    j += '}';
    model_event("setup done: fleet %s created, this node is #%u; network restarts in %lu s", f->ap_ssid,
                (unsigned)f->node_num, (unsigned long)(SETUP_RESTART_MS / 1000));
    safety_request_reboot(SETUP_RESTART_MS, "setup done");
    esp_err_t e = send_json(r, "200 OK", j.c_str());
    j.clear();
    qr.clear();
    return e;
}

// Firmware update: body = signed image (firmware/sign_fw.py), Content-Type application/octet-stream.
// The ECDSA-P256 signature is the protection, so it is accepted in setup mode too (header X-OTA: 1, so a
// foreign web page cannot post it) and with an admin session + CSRF token when configured. Never while
// armed or arming (flash writes; safety_nvs_begin), and arming is blocked during the upload. The image goes
// into the inactive slot; the boot slot only changes after length, signature and image check passed;
// then the node reboots (RTC reset). The new image confirms itself once its network is up (rollback).
static esp_err_t h_ota(httpd_req_t *r)
{
    if (s_setup_mode) {
        char xh[4];
        if (httpd_req_get_hdr_value_str(r, "X-OTA", xh, sizeof(xh)) != ESP_OK || strcmp(xh, "1"))
            return send_json(r, "403 Forbidden", "{\"error\":\"csrf\"}");
    } else if (!guard_post(r)) {
        return ESP_OK;
    }
    if (r->content_len <= (int)OTA_HDR_LEN) return send_json(r, "400 Bad Request", "{\"error\":\"length\"}");
    // X-Fleet: 1 (configured): stage the image here, then the mesh sends it to every member (fleet update)
    bool fleet = false;
    int ftarget = 0, fvia = 0;
    {
        char xf[8];
        fleet = !s_setup_mode && httpd_req_get_hdr_value_str(r, "X-Fleet", xf, sizeof(xf)) == ESP_OK && !strcmp(xf, "1");
        // phase 5: X-Fleet-Target: n (only that node), X-Fleet-Via: m (through relay m)
        if (fleet && httpd_req_get_hdr_value_str(r, "X-Fleet-Target", xf, sizeof(xf)) == ESP_OK) ftarget = atoi(xf);
        if (fleet && httpd_req_get_hdr_value_str(r, "X-Fleet-Via", xf, sizeof(xf)) == ESP_OK) fvia = atoi(xf);
        if (ftarget < 0 || ftarget > 99 || fvia < 0 || fvia > 99 || (fvia && !ftarget))
            return send_json(r, "400 Bad Request", "{\"error\":\"target\"}");
    }
    if (mesh_fota_busy()) return send_json(r, "409 Conflict", "{\"error\":\"fleet update running\"}");
    if (!safety_nvs_begin()) return send_json(r, "409 Conflict", "{\"error\":\"armed\"}");
    ReqBuf rb(4096);
    if (!rb.p) {
        safety_nvs_end();
        return send_json(r, "503 Service Unavailable", "{\"error\":\"memory\"}");
    }
    uint8_t *buf = rb.p;
    char err[48] = "";
    size_t total = r->content_len, got = 0, hdr_got = 0;
    int timeouts = 0;
    bool ok = true;
    model_event("firmware update: receiving %u bytes", (unsigned)total);
    while (ok && got < total) {
        size_t want = total - got;
        if (hdr_got < OTA_HDR_LEN && want > OTA_HDR_LEN - hdr_got) want = OTA_HDR_LEN - hdr_got;
        if (want > rb.n) want = rb.n;
        int k = httpd_req_recv(r, (char *)buf + (hdr_got < OTA_HDR_LEN ? hdr_got : 0), want);
        if (k == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) continue;  // a stalled client ends after ~20 s
        if (k <= 0) {
            snprintf(err, sizeof(err), "receive");
            ok = false;
            break;
        }
        got += k;
        if (hdr_got < OTA_HDR_LEN) {
            hdr_got += k;
            if (hdr_got == OTA_HDR_LEN) ok = ota_begin(buf, total, err, sizeof(err));
        } else {
            ok = ota_write(buf, k, err, sizeof(err));
        }
    }
    if (ok) ok = ota_finish_ex(err, sizeof(err), !fleet);
    if (!ok) ota_abort();
    safety_nvs_end();
    if (!ok) {
        model_event("firmware update REFUSED: %s", err);
        char out[80];
        snprintf(out, sizeof(out), "{\"error\":\"%s\"}", err);
        return send_json(r, "400 Bad Request", out);
    }
    if (fleet) {
        char fe[40];
        if (!mesh_fota_start2(ftarget, fvia, fe, sizeof(fe))) {
            model_event("fleet update NOT started: %s (image staged here only)", fe);
            String jj = "{";
            add_s(jj, "error", fe);
            jj.remove(jj.length() - 1);
            jj += '}';
            return send_json(r, "409 Conflict", jj.c_str());
        }
        model_event("firmware staged (signature verified): fleet update starts");
        return send_json(r, "202 Accepted", "{\"ok\":1,\"fleet\":1,\"status\":\"/api/ota/status\"}");
    }
    const esp_partition_t *b = esp_ota_get_boot_partition();
    model_event("firmware update ok (signature verified): booting slot %s in 2 s", b ? b->label : "?");
    safety_request_reboot(2000, "firmware update");
    char out[80];
    snprintf(out, sizeof(out), "{\"ok\":1,\"slot\":\"%s\",\"restartS\":2}", b ? b->label : "?");
    return send_json(r, "200 OK", out);
}

// Captive portal, plain HTTP, every path and method: one static page without data.
static esp_err_t h_captive(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(r, "Content-Security-Policy",
                       "default-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    // Redirect: a typed address goes straight to the HTTPS page; captive-portal checks of phones see a redirect
    // and offer "sign in". The page body is the fallback link for clients that do not follow it.
    // Target = the address this request reached us on: 192.168.4.1 on the fleet AP, the station address on the
    // hotspot / external WiFi (field test 2026-12-07: http://<station address> was sent to 192.168.4.1)
    static char loc[64];  // (the header value must live until the response is sent; one server task)
    strcpy(loc, "https://192.168.4.1/");
    struct sockaddr_storage la = {};
    socklen_t ll = sizeof(la);
    int fd = httpd_req_to_sockfd(r);
    if (fd >= 0 && getsockname(fd, (struct sockaddr *)&la, &ll) == 0) {
        char ip[INET6_ADDRSTRLEN] = "";
        if (la.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)&la)->sin_addr, ip, sizeof(ip));
        } else if (la.ss_family == AF_INET6) {  // lwIP reports IPv4 clients as v4-mapped v6 on a dual-stack socket
            const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)&la;
            const uint8_t *b = (const uint8_t *)&a6->sin6_addr;
            static const uint8_t V4M[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
            if (!memcmp(b, V4M, 12)) snprintf(ip, sizeof(ip), "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
        }
        if (ip[0] && strcmp(ip, "0.0.0.0")) snprintf(loc, sizeof(loc), "https://%s/", ip);
    }
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", loc);
    if (r->method == HTTP_HEAD) return httpd_resp_send(r, nullptr, 0);
    return httpd_resp_send(r, CAPTIVE_HTML, HTTPD_RESP_USE_STRLEN);
}

static bool captive_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.server_port = 80;
    c.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT;  // the HTTPS server uses ESP_HTTPD_DEF_CTRL_PORT + 1
    c.max_uri_handlers = 4;
    c.max_open_sockets = 3;
    c.stack_size = 4096;
    c.lru_purge_enable = true;
    c.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&s_http80, &c) != ESP_OK) {
        s_http80 = nullptr;
        return false;
    }
    const httpd_method_t M[] = {HTTP_GET, HTTP_HEAD, HTTP_POST};
    for (httpd_method_t m : M) {
        httpd_uri_t x = {};
        x.uri = "/*";
        x.method = m;
        x.handler = h_captive;
        httpd_register_uri_handler(s_http80, &x);
    }
    s_dns = new DNSServer();
    s_dns->setTTL(10);
    if (!s_dns->start(53, "*", WiFi.softAPIP())) return false;
    return true;
}

// ---------------------------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------------------------
void net_print_credentials(void)
{
    if (!s_up) {
        olog("WiFi: not running\n");
    } else if (s_setup_mode) {
        olog("WiFi: SETUP mode -- open AP %s (channel %u). Join it with a phone, the setup page opens (or open "
             "https://192.168.4.1/).\n",
             id_ap_ssid(), wm_channel());
    } else {
        const FleetIdentity *f = id_fleet();
        olog("WiFi: fleet AP %s (visible, WPA2, channel %u)  password %s  ->  https://192.168.4.1/  "
             "(https://%s.local/)  node #%u, fleet %08lX\n",
             id_ap_ssid(), wm_channel(), id_ap_pass(), id_node_name(), (unsigned)f->node_num, (unsigned long)f->fleet_id);
        olog("WiFi QR payload: WIFI:T:WPA;S:%s;P:%s;;\n", id_ap_ssid(), id_ap_pass());
        if (f->hs_ssid[0]) olog("hotspot / external WiFi stored: %s (the master joins it)\n", f->hs_ssid);
    }
}

void net_revoke_sessions(void)
{
    s_revoke_gen = s_revoke_gen + 1;
    s_revoke = true;
}

void net_start(void)
{
    s_setup_mode = !id_configured();
    if (!s_setup_mode) access_apply_boot();  // phase 6a: a rotated WiFi password / TLS key takes effect now
    // phase 6b: the fleet channel. Stored (NVS "fchan", default 1); after a power-on / crash the node first looks
    // where its fleet's APs are (a switch may have happened meanwhile); an unconfigured node looks for any fleet
    // ("nodes-*") so its setup AP and join beacons are on the fleet's channel. A planned restart (fleet update,
    // rotation) brings the whole fleet up together on the stored channel: no scan.
    WiFi.persistent(false);  // never let the WiFi driver write credentials / settings to flash
    uint8_t stored = s_setup_mode ? 0 : id_chan_get();
    uint8_t ch = stored ? stored : 1;
    int found = 0;
    bool planned = wm_take_planned();
    if (!planned || s_setup_mode)
        ch = wm_boot_channel(ch, s_setup_mode ? nullptr : id_ap_ssid(), s_setup_mode ? "nodes-" : nullptr, &found);
    if (!s_setup_mode) {
        mesh_chan_boot(ch != (stored ? stored : 1));
        if (ch != stored && safety_nvs_begin()) {
            id_chan_put(ch);
            safety_nvs_end();
        }
    }
    if (planned && !s_setup_mode) {
        model_event("WiFi boot scan: skipped (planned restart of the fleet)");
    } else {
        model_event("WiFi boot scan: stored channel %d AP(s) in %lu ms, other channels %d AP(s) in %lu ms", wm_boot_n[0],
                    (unsigned long)wm_boot_ms[0], wm_boot_n[1], (unsigned long)wm_boot_ms[1]);
    }
    model_event("WiFi: channel %u (%s, %d fleet AP(s) seen)", ch, ch != (stored ? stored : 1) ? "moved by the boot scan" : "stored", found);
    WiFi.setHostname(id_node_name());  // (the name the hotspot's DHCP server sees)
    WiFi.mode(WIFI_AP_STA);  // the station interface scans (channel choice) and joins the hotspot (master)
    WiFi.setSleep(false);
    boot_heap_mark(BH_WIFI);
    // Neutral, English SSIDs, both visible: "node-XXXX-setup" (open) or the fleet SSID "nodes-XXXX" (WPA2).
    bool ap = s_setup_mode ? WiFi.softAP(id_ap_ssid(), nullptr, ch, 0, 4)
                           : WiFi.softAP(id_ap_ssid(), id_ap_pass(), ch, 0, 4);
    if (!ap) {
        model_event("network NOT started: SoftAP failed");
        ota_boot_failed("SoftAP");
        return;
    }
    boot_heap_mark(BH_AP);
    if (!s_setup_mode) {
        // Protected management frames where the phone supports them (review 2 #14; not required, so
        // older phones still connect). SW1 stays the hard stop if the link is jammed.
        wifi_config_t wc = {};
        if (esp_wifi_get_config(WIFI_IF_AP, &wc) == ESP_OK) {
            wc.ap.pmf_cfg.capable = true;
            wc.ap.pmf_cfg.required = false;
            esp_wifi_set_config(WIFI_IF_AP, &wc);
        }
    }
    // TLS key generated after the radio is on (RF entropy, review 2 #10).
    if (!tls_load()) {
        model_event("network NOT started: no TLS certificate");
        WiFi.softAPdisconnect(true);
        ota_boot_failed("TLS");
        return;
    }
    boot_heap_mark(BH_TLS);
    esp_wifi_set_max_tx_power(60);
    httpd_ssl_config_t cfg = HTTPD_SSL_CONFIG_DEFAULT();
    cfg.servercert = (const uint8_t *)s_cert;
    cfg.servercert_len = s_cert_len + 1;
    cfg.prvtkey_pem = (const uint8_t *)s_key;
    cfg.prvtkey_len = s_key_len + 1;
    cfg.port_secure = 443;
    cfg.httpd.max_uri_handlers = 44;  // 41 paths + the WebSocket (12i: + /api/nstat), 2 spare
    // 8 kB (was 10): the server task used at most 4.5 kB (diag "tasks": TLS handshakes, pushes, status, a full signed
    // upload with its signature check, logins) -- FLEET_DESIGN 12h
    cfg.httpd.stack_size = 8192;
    cfg.httpd.lru_purge_enable = true;
    cfg.httpd.close_fn = sess_closed;  // (it closes the socket itself)
    // phase 5: TLS record buffers on demand (tlsdyn.cpp) make an idle session ~6 kB instead of ~45 kB: up
    // to 4 phones/PCs on this node's AP, each with the WebSocket and a request connection (design section 9)
    cfg.httpd.max_open_sockets = 8;
    // A client that vanished mid-session (phone walked away, roamed to another node) would keep its TLS
    // context (~50 kB of heap) until the LRU purge; then the next handshake fails for lack of heap. TCP
    // keep-alive closes such sockets after ~15 s.
    cfg.httpd.keep_alive_enable = true;
    cfg.httpd.keep_alive_idle = 5;
    cfg.httpd.keep_alive_interval = 3;
    cfg.httpd.keep_alive_count = 3;
    tlsdyn_cert_len(s_cert_len);
    if (httpd_ssl_start(&s_httpd, &cfg) != ESP_OK) {
        model_event("network NOT started: HTTPS server failed");
        WiFi.softAPdisconnect(true);
        ota_boot_failed("HTTPS");
        return;
    }
    boot_heap_mark(BH_HTTPD);
    reg("/cert.pem", HTTP_GET, h_cert);
    reg("/api/stop", HTTP_POST, h_stop);
    reg("/api/ota", HTTP_POST, h_ota);
    reg("/api/diag", HTTP_GET, h_diag);
    if (s_setup_mode) {
        reg("/", HTTP_GET, h_setup_root);
        reg("/api/setup", HTTP_POST, h_setup);
        if (!captive_start()) model_event("captive portal NOT started (open https://192.168.4.1/ by hand)");
        s_up = true;
        model_event("network up: SETUP mode, open AP %s, captive portal, HTTPS", id_ap_ssid());
        // With the mesh running, the mesh task confirms a new firmware after 30 s (a mesh crash before that
        // rolls back); without it the network alone confirms it.
        if (!mesh_start()) ota_mark_valid();
        net_print_credentials();
        return;
    }
    reg("/", HTTP_GET, h_root);
    reg("/api/status", HTTP_GET, h_status);
    reg("/api/nstat", HTTP_GET, h_nstat);
    reg("/api/login", HTTP_POST, h_login);
    reg("/api/logout", HTTP_POST, h_logout);
    reg("/api/passwd", HTTP_POST, h_passwd);
    reg("/api/arm", HTTP_POST, h_simple);
    reg("/api/scan", HTTP_POST, h_simple);
    reg("/api/selftest", HTTP_POST, h_simple);
    reg("/api/seqstart", HTTP_POST, h_simple);
    reg("/api/seqclear", HTTP_POST, h_simple);
    reg("/api/batt", HTTP_POST, h_simple);
    reg("/api/fire", HTTP_POST, h_fire);
    reg("/api/override", HTTP_POST, h_override);
    reg("/api/pulse", HTTP_POST, h_pulse);
    reg("/api/name", HTTP_POST, h_name);
    reg("/api/birthtime", HTTP_POST, h_birth);
    reg("/api/seq", HTTP_POST, h_seq);
    reg("/api/mesh", HTTP_GET, h_mesh);
    reg("/api/candidates", HTTP_GET, h_candidates);
    reg("/api/ota/status", HTTP_GET, h_ota_status);
    reg("/api/join", HTTP_POST, h_join);
    reg("/api/remove", HTTP_POST, h_remove);
    reg("/api/meshctl", HTTP_POST, h_meshctl);
    reg("/api/fleet", HTTP_GET, h_fleet);
    reg("/api/cmd", HTTP_POST, h_cmd);
    reg("/api/cmd", HTTP_GET, h_cmd_get);
    reg("/api/rekey", HTTP_POST, h_rekey);
    reg("/api/rotation", HTTP_POST, h_rotation);
    reg("/api/session", HTTP_GET, h_session);
    reg("/api/alarms/ack", HTTP_POST, h_alarm_ack);
    reg("/api/bb", HTTP_GET, h_bb);
    reg("/api/wsticket", HTTP_GET, h_wsticket);
    reg("/api/hotspot", HTTP_POST, h_hotspot);  // phase 6b
    reg("/api/channel", HTTP_POST, h_channel);
    heap_caps_register_failed_alloc_callback(alloc_failed);
    {
        httpd_uri_t ws = {};
        ws.uri = "/ws";
        ws.method = HTTP_GET;
        ws.handler = h_ws;
        ws.is_websocket = true;
        ws.handle_ws_control_frames = false;  // ping / pong / close answered by the server
        httpd_register_uri_handler(s_httpd, &ws);
        esp_timer_create_args_t ta = {};
        ta.callback = push_tick;
        ta.name = "wspush";
        if (esp_timer_create(&ta, &s_push_timer) == ESP_OK) esp_timer_start_periodic(s_push_timer, 250000);
    }
    {
        uint8_t k[32];
        ktok(k);  // K_tok + the TLS session ticket key before the first client
        memset(k, 0, sizeof(k));
    }
    MDNS.begin(id_node_name());
    MDNS.addService("https", "tcp", 443);
    boot_heap_mark(BH_MDNS);
    // Same entry help as in setup mode (field test 2026-12-07: "http://192.168.4.1" was refused, nobody remembers to
    // type https://): DNS on the fleet AP answers every name with 192.168.4.1, and plain HTTP on port 80 answers
    // every path with a redirect to https://192.168.4.1/ (no data, no session). Phones joining the fleet WiFi
    // then open the page by themselves; any address typed into the browser leads to it.
    bool cap = captive_start();
    s_up = true;
    model_event("network up: fleet AP %s (node #%u), HTTPS%s", id_ap_ssid(), (unsigned)id_fleet()->node_num,
                cap ? ", any address -> https://192.168.4.1/" : " (port 80 / DNS help NOT started)");
    if (!mesh_start()) ota_mark_valid();
    boot_heap_mark(BH_MESH);
    olog("WiFi: fleet AP %s (visible, WPA2) -> https://192.168.4.1/   (USB \"wifi\" prints the password)\n",
         id_ap_ssid());
}

#if OFW_BENCH
// bench: stack depth of the certificate work in the console task (it runs in setup() there: a first boot generates the
// node's key + certificate, a fleet access rotation derives the fleet certificate). Nothing is stored.
void net_bench_tls_stack(void)
{
    String c, k;
    unsigned h0 = (unsigned)uxTaskGetStackHighWaterMark(nullptr);
    bool g = tls_generate("node-test", "node-test.local", "nodes.local", c, k);
    unsigned h1 = (unsigned)uxTaskGetStackHighWaterMark(nullptr);
    // the fleet certificate again from the stored access record: must be byte-identical to the one in use (the PEM
    // writer changed in 12h; every member derives the same certificate)
    FleetAccess a;
    bool dv = false;
    int same = -1;
    if (id_configured() && id_access_get(&a) && a.aid) {
        dv = tls_derive(a.seed, a.day, id_ap_ssid(), c, k);
        same = dv && s_cert && c == String(s_cert) && s_key && k == String(s_key);
    }
    memset(&a, 0, sizeof(a));
    if (k.length()) memset((void *)k.c_str(), 0, k.length());
    unsigned h2 = (unsigned)uxTaskGetStackHighWaterMark(nullptr);
    olog("tlstest: generate %s, derive %s, derived = certificate + key in use: %s; this task's stack never used: before %u, "
         "after generate %u, after derive %u bytes (of %u)\n",
         g ? "ok" : "FAILED", dv ? "ok" : "FAILED", same < 0 ? "no access record" : same ? "yes" : "NO", h0, h1, h2,
         (unsigned)getArduinoLoopTaskStackSize());
}
#endif

void net_armed_txpower(bool armed)
{
    if (!s_up) return;
    // 8 = 2 dBm (minimum) while armed (rule 6/firing 4); 60 = 15 dBm otherwise.
    esp_wifi_set_max_tx_power(armed ? 8 : 60);
}

bool net_has_session(void)  // any task; a racy read is fine (display only): a valid session used in the last 5 min
{
    uint32_t t = s_last_auth_ms;
    return t && millis() - t < 300000;
}

void net_keys_changed(void) { s_ktok_ok = false; }

int net_tls_health(void)
{
    TlsDynStats t;
    tlsdyn_stats(&t);
    if (t.hs_ok) return 1;
    return t.hs_fail >= 3 ? -1 : 0;
}

int net_clients(void)
{
    wifi_sta_list_t sl = {};
    return esp_wifi_ap_get_sta_list(&sl) == ESP_OK ? sl.num : 0;
}
#endif  // OFW_SHOW
