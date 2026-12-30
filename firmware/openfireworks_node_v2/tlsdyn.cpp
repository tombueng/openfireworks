// TLS record buffers on demand (show/bench builds). The mbedtls of the Arduino core allocates two 16.7 kB
// record buffers per TLS session for the whole life of the session (CONFIG_MBEDTLS_DYNAMIC_BUFFER is off in
// the precompiled libraries and cannot be turned on). With ~85 kB free heap that allowed one HTTPS session,
// not the four phones/PCs of design section 9. These linker wraps (build.sh: -Wl,--wrap=mbedtls_ssl_*) free
// both buffers of an idle session and allocate them again for each read / write, the same idea as the IDF
// option (docs/FLEET_DESIGN.md section 12c):
// - handshake: input 6 kB (a browser ClientHello is ~0.5-2 kB, the client's other handshake records are
//   small), output 4.5 kB (the server only writes its own small messages: hello, certificate < 1 kB, key
//   exchange, finished);
// - after the handshake and after every read / write without pending data: both buffers freed; the 8-byte
//   incoming record counter, which mbedtls keeps inside the input buffer, is saved and restored;
// - read: the next record's header is peeked on the socket (MSG_PEEK): an application-data record gets a
//   buffer of exactly its size, anything else (or no complete header yet) a full one; + a small output
//   buffer (alerts);
// - write: an output buffer sized for this record (record + 340 B expansion).
// The library checks record lengths only against its compile-time buffer size, so every socket read goes
// through a guard (mbedtls_ssl_set_bio is wrapped): a read that would end behind the buffer we allocated is
// refused (the connection then fails) -- a client can never write past a smaller buffer.
// Everything runs in the httpd task (one call at a time), so at most one full buffer exists at a time.
// mbedtls_ssl_free / session_reset assume full-size buffers (they wipe the fixed length): wrapped too.
#include "board.h"
#if OFW_SHOW
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include <Arduino.h>
#include <string.h>
#include "mbedtls/ssl.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl_ticket.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "tlsdyn.h"

extern "C" {
int __real_mbedtls_ssl_setup(mbedtls_ssl_context *ssl, const mbedtls_ssl_config *conf);
int __real_mbedtls_ssl_handshake(mbedtls_ssl_context *ssl);
int __real_mbedtls_ssl_read(mbedtls_ssl_context *ssl, unsigned char *buf, size_t len);
int __real_mbedtls_ssl_write(mbedtls_ssl_context *ssl, const unsigned char *buf, size_t len);
void __real_mbedtls_ssl_free(mbedtls_ssl_context *ssl);
int __real_mbedtls_ssl_session_reset(mbedtls_ssl_context *ssl);
int __real_mbedtls_ssl_close_notify(mbedtls_ssl_context *ssl);
int __real_mbedtls_ssl_send_alert_message(mbedtls_ssl_context *ssl, unsigned char level, unsigned char message);
void __real_mbedtls_ssl_set_bio(mbedtls_ssl_context *ssl, void *p_bio, mbedtls_ssl_send_t *f_send, mbedtls_ssl_recv_t *f_recv,
                                mbedtls_ssl_recv_timeout_t *f_recv_timeout);
void __wrap_mbedtls_ssl_set_bio(mbedtls_ssl_context *ssl, void *p_bio, mbedtls_ssl_send_t *f_send, mbedtls_ssl_recv_t *f_recv,
                                mbedtls_ssl_recv_timeout_t *f_recv_timeout);
void mbedtls_ssl_reset_in_pointers(mbedtls_ssl_context *ssl);
// internal mbedtls functions (ssl_misc.h, exported by the library)
void mbedtls_ssl_reset_out_pointers(mbedtls_ssl_context *ssl);
void mbedtls_ssl_update_out_pointers(mbedtls_ssl_context *ssl, mbedtls_ssl_transform *transform);
void mbedtls_ssl_update_in_pointers(mbedtls_ssl_context *ssl);

int __wrap_mbedtls_ssl_setup(mbedtls_ssl_context *ssl, const mbedtls_ssl_config *conf);
int __wrap_mbedtls_ssl_handshake(mbedtls_ssl_context *ssl);
int __wrap_mbedtls_ssl_read(mbedtls_ssl_context *ssl, unsigned char *buf, size_t len);
int __wrap_mbedtls_ssl_write(mbedtls_ssl_context *ssl, const unsigned char *buf, size_t len);
void __wrap_mbedtls_ssl_free(mbedtls_ssl_context *ssl);
int __wrap_mbedtls_ssl_session_reset(mbedtls_ssl_context *ssl);
int __wrap_mbedtls_ssl_close_notify(mbedtls_ssl_context *ssl);
int __wrap_mbedtls_ssl_send_alert_message(mbedtls_ssl_context *ssl, unsigned char level, unsigned char message);
}

// MBEDTLS_SSL_IN_BUFFER_LEN / OUT_BUFFER_LEN of the library (checked in the disassembly of mbedtls_ssl_setup:
// calloc(1, 0x414d) for both). The library checks record sizes against these constants.
static const size_t FULL_LEN = 16717;
// phase 6a: smaller handshake buffers (-4.5 kB per handshake: the heap of a 5th client while 4 WebSockets are open).
// mbedtls flushes every handshake message before it writes the next one (mbedtls_ssl_flush_output at the start
// of each server step), so the output buffer holds one message: the largest is our certificate (DER ~3/4 of the
// PEM) -> sized from it (tlsdyn_cert_len), 2 kB at least. Input: a browser's ClientHello is ~0.5-2 kB (with a
// post-quantum key share ~1.9 kB); 4 kB keeps a 2x margin (a bigger record is refused by the read guard).
static const size_t HS_OUT_MAX = 4608;
static size_t s_hs_out_len = HS_OUT_MAX;  // set by tlsdyn_cert_len()
#define HS_OUT_LEN s_hs_out_len
static const size_t HS_IN_LEN = 4096;
static const size_t SMALL_OUT_LEN = 512; // alerts during a read (2-byte record + expansion)
static const size_t OUT_EXP = 340;
static const size_t HDR_LEN = 16;
// an application-data record this short may be empty (GCM: 8-byte IV + 16-byte tag): mbedtls then reads the
// next record in the same call, so it gets a full buffer
static const size_t EMPTY_MAX = 24;        // counter 8 + record header 5 (+3)       // ctr 8 + header 5 + explicit IV 16 + MAC 48 + padding 256 + slack
static const int MAXT = 12;              // contexts tracked (httpd max_open_sockets + margin)

struct Dyn {
    mbedtls_ssl_context *ssl;
    size_t out_len;      // size of our output buffer (0 = none)
    size_t in_len;       // size of our input buffer (0 = none)
    void *bio;           // the transport's context and callbacks (we sit in between: read guard)
    mbedtls_ssl_send_t *f_send;
    mbedtls_ssl_recv_t *f_recv;
    int fd;              // socket (to peek the next record header), -1 = unknown
    uint8_t ctr[8];      // saved incoming record counter while the input buffer is freed
    bool ctr_saved;
    uint32_t hs_free0;   // phase 6a: free heap when the session was set up (handshake heap use)
    uint32_t hs_min0;    // lowest free heap since boot at that moment
    uint32_t hs_t0;      // handshake start (ms)
    int32_t hs_net;      // 2026-12-29: bytes mbedtls holds for this handshake now (its own allocations only)
    int32_t hs_net_peak; // ... the most of it (the setup's buffers included): the heap this handshake needs
};
static Dyn s_t[MAXT];
// phase 6a: which activity the lowest free heap since boot happened in (diagnostics of the heap churn):
// the monotonic minimum is read before and after each activity of the httpd task; a new low is put on it
static uint32_t s_lm_last = 0, s_lm[TLM_N];
void tlsdyn_lm_begin(void)
{
    uint32_t m = esp_get_minimum_free_heap_size();
    if (s_lm_last && m < s_lm_last) s_lm[TLM_OTHER] = m;
    s_lm_last = m;
}
void tlsdyn_lm_end(int cat)
{
    uint32_t m = esp_get_minimum_free_heap_size();
    if (s_lm_last && m < s_lm_last && cat >= 0 && cat < TLM_N) s_lm[cat] = m;
    s_lm_last = m;
}
void tlsdyn_lm(uint32_t out[TLM_N]) { memcpy(out, s_lm, sizeof(s_lm)); }
static int s_depth = 0;  // inside a wrapped call (mbedtls calls handshake / alert internally)
static TlsDynStats s_st;

static Dyn *dyn_of(mbedtls_ssl_context *ssl, bool create)
{
    for (auto &d : s_t)
        if (d.ssl == ssl) return &d;
    if (!create) return nullptr;
    for (auto &d : s_t)
        if (!d.ssl) {
            memset(&d, 0, sizeof(d));
            d.ssl = ssl;
            return &d;
        }
    s_st.table_full++;
    return nullptr;
}

static bool reneg_on(mbedtls_ssl_context *ssl) { return ssl->conf && ssl->conf->disable_renegotiation != MBEDTLS_SSL_RENEGOTIATION_DISABLED; }

static void note_heap(void)
{
    uint32_t f = ESP.getFreeHeap();
    if (!s_st.heap_min_op || f < s_st.heap_min_op) s_st.heap_min_op = f;
}

// output buffer of at least n bytes (no pending output may be lost: only called with out_left == 0)
static bool out_ensure(mbedtls_ssl_context *ssl, Dyn *d, size_t n)
{
    if (ssl->out_buf && d->out_len >= n) return true;
    if (ssl->out_buf && ssl->out_left) return true;  // pending data: mbedtls only flushes, copies nothing
    if (n > FULL_LEN) n = FULL_LEN;
    uint8_t *p = (uint8_t *)calloc(1, n);
    if (!p) {
        s_st.alloc_fail++;
        return false;
    }
    if (ssl->out_buf) {
        mbedtls_platform_zeroize(ssl->out_buf, d->out_len);
        free(ssl->out_buf);
    }
    ssl->out_buf = p;
    d->out_len = n;
    mbedtls_ssl_reset_out_pointers(ssl);  // ctr = buf, hdr = buf + 8, len/iv/msg without explicit IV
    mbedtls_ssl_update_out_pointers(ssl, ssl->transform_out);  // + explicit IV of the current transform
    note_heap();
    return true;
}

static void out_release(mbedtls_ssl_context *ssl, Dyn *d)
{
    if (!ssl->out_buf || ssl->out_left) return;
    mbedtls_platform_zeroize(ssl->out_buf, d->out_len);
    free(ssl->out_buf);
    ssl->out_buf = nullptr;
    ssl->out_ctr = ssl->out_hdr = ssl->out_len = ssl->out_iv = ssl->out_msg = nullptr;
    d->out_len = 0;
}

// size of the input buffer for the next record: an application-data record exactly (peeked header), else full
static size_t in_size_next(Dyn *d)
{
    if (d->fd < 0) return FULL_LEN;
    uint8_t h[5];
    // One look (never waiting in the server task): the whole header there -> exactly that record; the end of
    // the stream -> a header-only buffer (mbedtls reads the end); a partial header or nothing yet -> full.
    int n = lwip_recv(d->fd, h, 5, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) {
        s_st.hdr_only++;
        s_st.hdr_eof++;
        return HDR_LEN;
    }
    if (n != 5) {
        s_st.hdr_none++;
        return FULL_LEN;
    }
    size_t l = ((size_t)h[3] << 8) | h[4];
    // only application data with a payload: after it mbedtls_ssl_read returns (an alert, handshake or empty
    // record makes it read the next record in the same call; the read guard would end the session there)
    if (h[0] != MBEDTLS_SSL_MSG_APPLICATION_DATA || l <= EMPTY_MAX || 13 + l > FULL_LEN) return FULL_LEN;
    s_st.sized_reads++;
    return 13 + l;  // 8-byte counter + 5-byte header + record
}

// A header-only buffer holding part of a record header (in_left 1..4): once the rest of the header is in the
// socket, a buffer of the record's size with the bytes read so far.
static bool in_grow(mbedtls_ssl_context *ssl, Dyn *d)
{
    size_t have = ssl->in_left;
    if (!ssl->in_buf || d->in_len != HDR_LEN || !have || have > 5) return true;
    uint8_t h[5];
    memcpy(h, ssl->in_hdr, have);
    if (have < 5) {
        int n = d->fd < 0 ? -1 : lwip_recv(d->fd, h + have, 5 - have, MSG_PEEK | MSG_DONTWAIT);
        if (n != (int)(5 - have)) return true;  // still incomplete: the header bytes still fit
    }
    size_t l = ((size_t)h[3] << 8) | h[4], need = 13 + l;
    if (h[0] != MBEDTLS_SSL_MSG_APPLICATION_DATA || l <= EMPTY_MAX || need > FULL_LEN) need = FULL_LEN;
    uint8_t *p = (uint8_t *)calloc(1, need);
    if (!p) {
        s_st.alloc_fail++;
        return false;
    }
    memcpy(p, ssl->in_buf, 8 + have);  // counter + the header bytes read
    mbedtls_platform_zeroize(ssl->in_buf, d->in_len);
    free(ssl->in_buf);
    ssl->in_buf = p;
    ssl->in_hdr = p + 8;
    mbedtls_ssl_update_in_pointers(ssl);
    d->in_len = need;
    s_st.grown++;
    return true;
}

static bool in_ensure(mbedtls_ssl_context *ssl, Dyn *d, size_t n)
{
    if (ssl->in_buf && (d->in_len >= n || ssl->in_left || mbedtls_ssl_check_pending(ssl))) return true;
    if (ssl->in_buf) {  // too small, nothing pending in it: a bigger one (the counter moves along)
        memcpy(d->ctr, ssl->in_ctr, 8);
        d->ctr_saved = true;
        mbedtls_platform_zeroize(ssl->in_buf, d->in_len);
        free(ssl->in_buf);
        ssl->in_buf = nullptr;
    }
    uint8_t *p = (uint8_t *)calloc(1, n);
    if (!p) {
        s_st.alloc_fail++;
        return false;
    }
    d->in_len = n;
    ssl->in_buf = p;
    ssl->in_hdr = p + 8;  // TLS (stream): 8-byte counter, then the record header
    mbedtls_ssl_update_in_pointers(ssl);  // in_ctr = buf, len, iv, msg
    if (d->ctr_saved) memcpy(ssl->in_ctr, d->ctr, 8);
    d->ctr_saved = false;
    note_heap();
    return true;
}

static void in_release(mbedtls_ssl_context *ssl, Dyn *d)
{
    // only at a record boundary with nothing left to read in the buffer
    if (!ssl->in_buf || ssl->in_left || mbedtls_ssl_check_pending(ssl)) return;
    memcpy(d->ctr, ssl->in_ctr, 8);
    d->ctr_saved = true;
    mbedtls_platform_zeroize(ssl->in_buf, d->in_len);
    free(ssl->in_buf);
    ssl->in_buf = nullptr;
    ssl->in_ctr = ssl->in_hdr = ssl->in_len = ssl->in_iv = ssl->in_msg = nullptr;
    d->in_len = 0;
}

// transport between mbedtls and the socket: every read must stay inside our input buffer
static int shim_recv(void *ctx, unsigned char *buf, size_t len)
{
    Dyn *d = (Dyn *)ctx;
    mbedtls_ssl_context *ssl = d->ssl;
    if (!ssl || !ssl->in_buf || buf < ssl->in_buf || buf + len > ssl->in_buf + d->in_len) {
        s_st.guard++;
        return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    }
    return d->f_recv(d->bio, buf, len);
}

static int shim_send(void *ctx, const unsigned char *buf, size_t len)
{
    Dyn *d = (Dyn *)ctx;
    return d->f_send(d->bio, buf, len);
}

void __wrap_mbedtls_ssl_set_bio(mbedtls_ssl_context *ssl, void *p_bio, mbedtls_ssl_send_t *f_send, mbedtls_ssl_recv_t *f_recv,
                                mbedtls_ssl_recv_timeout_t *f_recv_timeout)
{
    Dyn *d = dyn_of(ssl, false);
    if (!d || !f_send || !f_recv || f_recv_timeout) {  // untracked (full library buffers): as it was
        if (d) d->fd = -1;
        __real_mbedtls_ssl_set_bio(ssl, p_bio, f_send, f_recv, f_recv_timeout);
        return;
    }
    d->bio = p_bio;
    d->f_send = f_send;
    d->f_recv = f_recv;
    // the socket number for the header peek: only when the transport is mbedtls' own (its context = the fd)
    d->fd = f_recv == mbedtls_net_recv ? ((mbedtls_net_context *)p_bio)->fd : -1;
    __real_mbedtls_ssl_set_bio(ssl, d, shim_send, shim_recv, nullptr);
}

// phase 6a: after the handshake a TLS 1.2 server (renegotiation off) never uses its own certificate and key again,
// yet esp_tls keeps a parsed copy of both per connection (~2 kB): freed here (esp_tls frees them again at the
// end, which is a no-op on the emptied structures)
// (layout of the library's internal ssl_misc.h, mbedtls 3.6)
struct mbedtls_ssl_key_cert {
    mbedtls_x509_crt *cert;
    mbedtls_pk_context *key;
    mbedtls_ssl_key_cert *next;
};
static void own_cert_release(mbedtls_ssl_context *ssl)
{
    if (!ssl->conf || reneg_on(ssl)) return;
    mbedtls_ssl_key_cert *kc = ssl->conf->key_cert;
    if (!kc || kc->next || !kc->cert || !kc->key || !kc->cert->raw.p) return;
    uint32_t f0 = ESP.getFreeHeap();
    mbedtls_x509_crt_free(kc->cert);
    mbedtls_x509_crt_init(kc->cert);
    mbedtls_pk_free(kc->key);
    mbedtls_pk_init(kc->key);
    s_st.own_freed++;
    s_st.own_freed_bytes = ESP.getFreeHeap() - f0;
}

static void idle_release(mbedtls_ssl_context *ssl, Dyn *d)
{
    if (!mbedtls_ssl_is_handshake_over(ssl)) return;
    in_release(ssl, d);
    out_release(ssl, d);
}

// A new TLS session needs ~30 kB during its handshake (buffers 10.5 kB, ECDHE + ECDSA temporaries ~15 kB). Below this much free heap a
// new connection is refused at once (the client retries; the open sessions, the mesh and the safety task keep
// their memory) instead of failing somewhere in the middle.
// phase 6a: the limit is the handshake peak (the most heap one full handshake took from its setup on: learned,
// starting at 18 kB -- measured 13-19 kB with the smaller handshake buffers, 22 kB with the old ones -- capped at
// 26 kB so one outlier caused by another task cannot lock clients out) + a reserve of 27 kB (25 kB + WiFi RX of the
// other clients meanwhile) that the mesh, the
// safety task and the WebSocket pushes keep; and at most MAX_SESS sessions at once (each idle one ~4.5 kB). A
// resumed session (ticket) needs far less: no ECDHE / ECDSA.
static const uint32_t ADMIT_RESERVE = 27000, HS_PEAK_START = 18000;
static const int MAX_SESS = 8;
static const uint32_t HS_PEAK_MAX = 26000;
static uint32_t s_hs_peak = HS_PEAK_START;  // learned: never lower than the start value
// The peak is the largest of the last 8 handshakes (hardening 2026-11-29: it was the largest since boot, so ONE outlier --
// another task allocating during a handshake -- raised the admission to the 26 kB cap + 27 kB = 53 kB for good; on the
// master, whose free heap with one session is ~53 kB, that refused almost every new client: soak test, 3 WebSocket
// clients + a poller got 4-10 % of their connections). An outlier now ages out after 8 handshakes.
static uint32_t s_hs_hist[8];
static uint8_t s_hs_hist_i = 0;
static void hs_peak_note(uint32_t use)
{
    s_hs_hist[s_hs_hist_i] = use < HS_PEAK_MAX ? use : HS_PEAK_MAX;
    s_hs_hist_i = (s_hs_hist_i + 1) % 8;
    uint32_t m = HS_PEAK_START;
    for (uint32_t u : s_hs_hist)
        if (u > m) m = u;
    s_hs_peak = m;
}
// TLS session tickets (RFC 5077): a browser that reconnects to this node resumes without the key exchange and the
// signature (the ticket key is random per node and new at every fleet key rotation, tlsdyn_ticket_key)
static mbedtls_ssl_ticket_context s_tkt;
static bool s_tkt_init = false, s_tkt_ok = false;
static int tkt_write(void *p, const mbedtls_ssl_session *session, unsigned char *start, const unsigned char *end, size_t *tlen,
                     uint32_t *lifetime)
{
    int r = mbedtls_ssl_ticket_write(p, session, start, end, tlen, lifetime);
    if (!r) s_st.tickets++;
    return r;
}
static int tkt_parse(void *p, mbedtls_ssl_session *session, unsigned char *buf, size_t len)
{
    int r = mbedtls_ssl_ticket_parse(p, session, buf, len);
    if (!r) s_st.resumed++;
    else s_st.ticket_bad++;
    return r;
}
static bool s_in_setup = false;
static bool s_cert_ok = false;  // tlsdyn_cert_len(): the server certificate is small enough for HS_OUT_LEN
static int s_setup_k = 0, s_setup_small = 0;

extern "C" void *__real_mbedtls_calloc(size_t n, size_t size);
extern "C" void *__wrap_mbedtls_calloc(size_t n, size_t size);
static volatile bool s_in_hs = false;   // inside a wrapped handshake call (httpd task)
static uint32_t s_hs_low = 0;           // lowest free heap after an mbedtls allocation during it
static Dyn *s_hs_d = nullptr;           // the session whose handshake runs (its allocations are counted)
// The heap a handshake needs = the most mbedtls itself held for it at once (2026-12-29). It was "free heap at
// the setup - the lowest free heap during it", which also counted every other task's allocations meanwhile:
// with DMX frames arriving (WiFi RX + AsyncUDP buffers) it read the 26 kB cap, the admission rose to 53 kB and
// more than half of the new connections were refused at 64 kB free.
static void hs_count(void *p, bool alloc)
{
    if (!p || !s_hs_d) return;
    int32_t sz = (int32_t)heap_caps_get_allocated_size(p);
    s_hs_d->hs_net += alloc ? sz : -sz;
    if (s_hs_d->hs_net < 0) s_hs_d->hs_net = 0;  // (freed what an earlier step of another session took)
    if (s_hs_d->hs_net > s_hs_d->hs_net_peak) s_hs_d->hs_net_peak = s_hs_d->hs_net;
}
extern "C" void __real_mbedtls_free(void *p);
extern "C" void __wrap_mbedtls_free(void *p);
void __wrap_mbedtls_free(void *p)
{
    if (s_in_hs) hs_count(p, false);
    __real_mbedtls_free(p);
}
void *__wrap_mbedtls_calloc(size_t n, size_t size)
{
    if (s_in_hs) {
        void *p = __real_mbedtls_calloc(n, size);
        hs_count(p, true);
        uint32_t f = esp_get_free_heap_size();
        if (!s_hs_low || f < s_hs_low) s_hs_low = f;
        return p;
    }
    // inside our mbedtls_ssl_setup: the 1st full-size calloc is the input buffer, the 2nd the output buffer
    if (s_in_setup && n == 1 && size == FULL_LEN && s_setup_k < 2) {
        size = s_setup_k++ == 0 ? HS_IN_LEN : HS_OUT_LEN;
        void *p = __real_mbedtls_calloc(1, size);
        if (p) s_setup_small++;
        return p;
    }
    return __real_mbedtls_calloc(n, size);
}

int __wrap_mbedtls_ssl_setup(mbedtls_ssl_context *ssl, const mbedtls_ssl_config *conf)
{
    if (conf && conf->endpoint == MBEDTLS_SSL_IS_SERVER) {
        tlsdyn_lm_end(TLM_PRE);  // accept + certificate / key parse of this connection (esp_tls)
        int open = 0;
        for (auto &d : s_t) open += d.ssl != nullptr;
        uint32_t f = ESP.getFreeHeap();
        if (f < s_hs_peak + ADMIT_RESERVE || open >= MAX_SESS) {
            s_st.refused++;
            if (open >= MAX_SESS) s_st.refused_count++;
            return MBEDTLS_ERR_SSL_ALLOC_FAILED;
        }
        // phase 6a: session tickets on this session's configuration (esp_tls makes one per connection)
        if (s_tkt_ok && conf->max_tls_version == MBEDTLS_SSL_VERSION_TLS1_2)
            mbedtls_ssl_conf_session_tickets_cb((mbedtls_ssl_config *)conf, tkt_write, tkt_parse, &s_tkt);
    }
    // the library allocates two full record buffers here (33 kB at once): __wrap_mbedtls_calloc hands it the
    // handshake sizes instead
    // (only for a context we track: an untracked one keeps the library's full buffers, it has no read guard).
    // The small handshake buffers rely on: TLS 1.2 only, renegotiation off, our own certificate small (its
    // message must fit HS_OUT_LEN; the library checks it only against 16 kB) -- else full library buffers.
    bool track = conf && conf->endpoint == MBEDTLS_SSL_IS_SERVER && conf->transport == MBEDTLS_SSL_TRANSPORT_STREAM &&
                 conf->max_tls_version == MBEDTLS_SSL_VERSION_TLS1_2 &&
                 conf->disable_renegotiation == MBEDTLS_SSL_RENEGOTIATION_DISABLED && s_cert_ok;
    if (!track) s_st.untracked++;
    Dyn *d = track ? dyn_of(ssl, true) : nullptr;
    s_setup_k = 0;
    s_setup_small = 0;
    uint32_t free0 = ESP.getFreeHeap();
    s_in_setup = d != nullptr;
    int r = __real_mbedtls_ssl_setup(ssl, conf);
    s_in_setup = false;
    if (!d) return r;
    if (r) {
        memset(d, 0, sizeof(*d));
        return r;
    }
    d->fd = -1;
    d->hs_free0 = free0;
    {
        uint32_t f1 = ESP.getFreeHeap();  // the setup's own buffers + context (short: little else runs meanwhile)
        d->hs_net = d->hs_net_peak = free0 > f1 ? (int32_t)(free0 - f1) : 0;
    }
    d->hs_min0 = esp_get_minimum_free_heap_size();
    d->hs_t0 = millis();
    d->in_len = s_setup_small > 0 ? HS_IN_LEN : FULL_LEN;   // made small by __wrap_mbedtls_calloc
    d->out_len = s_setup_small > 1 ? HS_OUT_LEN : FULL_LEN;
    s_st.sessions++;
    return r;
}

int __wrap_mbedtls_ssl_handshake(mbedtls_ssl_context *ssl)
{
    Dyn *d = s_depth ? nullptr : dyn_of(ssl, false);
    if (d && mbedtls_ssl_is_handshake_over(ssl)) {  // a handshake after the first one (renegotiation): full
        if (!in_ensure(ssl, d, FULL_LEN) || !out_ensure(ssl, d, FULL_LEN)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    }
    s_depth++;
    bool outer = d && !s_in_hs;
    if (outer) {
        s_hs_d = d;
        s_in_hs = true;
        tlsdyn_lm_begin();
    }
    int r = __real_mbedtls_ssl_handshake(ssl);
    if (outer) {
        s_in_hs = false;
        s_hs_d = nullptr;
        tlsdyn_lm_end(TLM_HS);
    }
    s_depth--;
    if (d) {
        note_heap();
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            // what this handshake took: free heap at the setup - the lowest free heap after any mbedtls allocation
            // during it (the setup's own buffers included: hs_free0 is taken before them)
            if (d->hs_net_peak > 0) {
                uint32_t use = (uint32_t)d->hs_net_peak;
                if (use > s_st.hs_use_max) s_st.hs_use_max = use;
                s_st.hs_use_last = use;
                hs_peak_note(use);
            }
            if (s_hs_low && (s_hs_low < s_st.hs_low_min || !s_st.hs_low_min)) s_st.hs_low_min = s_hs_low;
            s_hs_low = 0;
            uint32_t ms = millis() - d->hs_t0;
            if (ms > s_st.hs_ms_max) s_st.hs_ms_max = ms;
        }
        if (r == 0) {
            s_st.hs_ok++;
            own_cert_release(ssl);
            idle_release(ssl, d);
        } else if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            s_st.hs_fail++;
        }
    }
    return r;
}

int __wrap_mbedtls_ssl_read(mbedtls_ssl_context *ssl, unsigned char *buf, size_t len)
{
    Dyn *d = s_depth ? nullptr : dyn_of(ssl, false);
    if (d) {
        // a new buffer only at a record boundary: with unread data in it (pending application data, a
        // partly received record) the existing one is used, and the socket is not looked at
        bool fresh = !ssl->in_buf || (!ssl->in_left && !mbedtls_ssl_check_pending(ssl));
        if (!in_grow(ssl, d) || (fresh && !in_ensure(ssl, d, reneg_on(ssl) ? FULL_LEN : in_size_next(d))))
            return MBEDTLS_ERR_SSL_ALLOC_FAILED;
        // a renegotiation could write a whole handshake from inside a read: then full size
        if (!out_ensure(ssl, d, reneg_on(ssl) ? FULL_LEN : SMALL_OUT_LEN)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    }
    s_depth++;
    int r = __real_mbedtls_ssl_read(ssl, buf, len);
    s_depth--;
    if (d) {
        s_st.reads++;
        idle_release(ssl, d);
    }
    return r;
}

int __wrap_mbedtls_ssl_write(mbedtls_ssl_context *ssl, const unsigned char *buf, size_t len)
{
    Dyn *d = s_depth ? nullptr : dyn_of(ssl, false);
    if (d) {
        size_t rec = len > 16384 ? 16384 : len;
        if (!out_ensure(ssl, d, reneg_on(ssl) ? FULL_LEN : rec + OUT_EXP)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
        // with renegotiation enabled mbedtls_ssl_write reads the incoming counter (renegotiation period)
        if (reneg_on(ssl) && !in_ensure(ssl, d, FULL_LEN)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    }
    s_depth++;
    int r = __real_mbedtls_ssl_write(ssl, buf, len);
    s_depth--;
    if (d) {
        s_st.writes++;
        idle_release(ssl, d);
    }
    return r;
}

int __wrap_mbedtls_ssl_send_alert_message(mbedtls_ssl_context *ssl, unsigned char level, unsigned char message)
{
    Dyn *d = s_depth ? nullptr : dyn_of(ssl, false);
    if (d && !out_ensure(ssl, d, SMALL_OUT_LEN)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    s_depth++;
    int r = __real_mbedtls_ssl_send_alert_message(ssl, level, message);
    s_depth--;
    if (d) idle_release(ssl, d);
    return r;
}

int __wrap_mbedtls_ssl_close_notify(mbedtls_ssl_context *ssl)
{
    Dyn *d = s_depth ? nullptr : dyn_of(ssl, false);
    if (d && !out_ensure(ssl, d, SMALL_OUT_LEN)) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    s_depth++;
    int r = __real_mbedtls_ssl_close_notify(ssl);
    s_depth--;
    if (d) idle_release(ssl, d);
    return r;
}

int __wrap_mbedtls_ssl_session_reset(mbedtls_ssl_context *ssl)
{
    // the reset wipes both buffers with the full length: give it full buffers
    Dyn *d = dyn_of(ssl, false);
    if (d) {
        if (d->in_len < FULL_LEN || !ssl->in_buf) {  // the reset wipes FULL_LEN: always a full buffer here
            uint8_t *q = (uint8_t *)calloc(1, FULL_LEN);
            if (!q) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
            if (ssl->in_buf) {
                mbedtls_platform_zeroize(ssl->in_buf, d->in_len);
                free(ssl->in_buf);
            }
            ssl->in_buf = q;
            d->in_len = FULL_LEN;
            mbedtls_ssl_reset_in_pointers(ssl);
        }
        if (d->out_len < FULL_LEN) {
            uint8_t *p = (uint8_t *)calloc(1, FULL_LEN);
            if (!p) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
            if (ssl->out_buf) {
                mbedtls_platform_zeroize(ssl->out_buf, d->out_len);
                free(ssl->out_buf);
            }
            ssl->out_buf = p;
            d->out_len = FULL_LEN;
            mbedtls_ssl_reset_out_pointers(ssl);
        }
        d->ctr_saved = false;
    }
    return __real_mbedtls_ssl_session_reset(ssl);
}

void __wrap_mbedtls_ssl_free(mbedtls_ssl_context *ssl)
{
    Dyn *d = dyn_of(ssl, false);
    if (d) {
        // our buffers may be smaller than the length the library wipes: free them here
        if (ssl->out_buf) {
            mbedtls_platform_zeroize(ssl->out_buf, d->out_len);
            free(ssl->out_buf);
            ssl->out_buf = nullptr;
        }
        if (ssl->in_buf) {
            mbedtls_platform_zeroize(ssl->in_buf, d->in_len);
            free(ssl->in_buf);
            ssl->in_buf = nullptr;
        }
        memset(d, 0, sizeof(*d));
        s_st.freed++;
    }
    __real_mbedtls_ssl_free(ssl);
}

void tlsdyn_stats(TlsDynStats *out)
{
    *out = s_st;
    out->open = 0;
    for (auto &d : s_t) out->open += d.ssl != nullptr;
}

void tlsdyn_reset_min(void) { s_st.heap_min_op = 0; }
void tlsdyn_low_reset(void)
{
    s_st.hs_low_min = 0;
    s_st.hs_use_max = 0;
    s_st.heap_min_op = 0;
}

uint32_t tlsdyn_admit_free(void) { return s_hs_peak + ADMIT_RESERVE; }

void tlsdyn_ticket_key(const uint8_t key[36])  // httpd task (the only user of the ticket context)
{
    if (!s_tkt_init) {
        mbedtls_ssl_ticket_init(&s_tkt);
        static auto rngf = [](void *, unsigned char *b, size_t n) -> int {
            esp_fill_random(b, n);
            return 0;
        };
        if (mbedtls_ssl_ticket_setup(&s_tkt, rngf, nullptr, MBEDTLS_CIPHER_AES_256_GCM, 4 * 3600)) return;
        s_tkt_init = true;
    }
    // the same ticket key on every node (derived from the fleet key): a phone that roams resumes its session
    // name (4 bytes) + AES-256 key (32 bytes)
    s_tkt_ok = !mbedtls_ssl_ticket_rotate(&s_tkt, key, 4, key + 4, 32, 4 * 3600);
}

void tlsdyn_cert_len(size_t pem_len)
{
    s_cert_ok = pem_len > 0 && pem_len <= 2800;
    size_t o = pem_len * 3 / 4 + 768;  // DER + handshake header + record expansion + slack
    s_hs_out_len = o < 2048 ? 2048 : o > HS_OUT_MAX ? HS_OUT_MAX : o;
}
#endif  // OFW_SHOW
