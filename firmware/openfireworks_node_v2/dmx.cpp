// DMX / RDM over the network for the fleet master: Art-Net 4 + sACN (E1.31) receive (unicast only), the
// safety-channel rules, fleet-wide fire commands, and an RDM-over-Art-Net responder that answers for every fleet
// node. Contract: docs/DMX_RDM_INTERFACE.md (v0.2). Off by default (USB / fleet command "dmx on").
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <AsyncUDP.h>
#include <string.h>
#include <ctype.h>
#include "board.h"
#include "build_info.h"
#include "model.h"
#include "olog.h"
#include "safety.h"
#include "identity.h"
#include "mesh.h"
#include "dmx.h"
#if OFW_SHOW
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"

// ---------------- settings (NVS "ofwdmx"/"cfg"; every node keeps its own, the master uses its own) ----------------
struct DmxCfg {
    uint8_t ver, on;
    uint16_t art_uni;   // Art-Net 15-bit port address (0..32767)
    uint16_t sacn_uni;  // sACN universe (1..63999)
    uint16_t addr;      // this node's start address, 0 = default 1 + (number - 1) x 26
};
static const uint8_t CFG_VER = 2;
static DmxCfg s_cfg = {CFG_VER, 0, 100, 101, 0};
static uint32_t s_cfg_gen = 1;
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;

static DmxCfg cfg_get(uint32_t *gen)
{
    portENTER_CRITICAL(&s_cfg_mux);
    DmxCfg c = s_cfg;
    if (gen) *gen = s_cfg_gen;
    portEXIT_CRITICAL(&s_cfg_mux);
    return c;
}

static void cfg_set(const DmxCfg &c)
{
    portENTER_CRITICAL(&s_cfg_mux);
    s_cfg = c;
    s_cfg_gen++;
    portEXIT_CRITICAL(&s_cfg_mux);
    Preferences p;
    if (p.begin("ofwdmx", false)) {
        p.putBytes("cfg", &c, sizeof(c));
        p.end();
    }
}

uint16_t dmx_start_address(void)
{
    DmxCfg c = cfg_get(nullptr);
    if (c.addr) return c.addr;
    const FleetIdentity *f = id_fleet();
    return f ? dmx_default_address(f->node_num) : 0;
}

// ---------------- command texts (checked on the master by mesh_cmd_valid and again on every node) ----------------
bool dmx_fire_token(const char *tok, uint8_t *node, uint32_t *mask)
{
    char *e;
    long n = strtol(tok, &e, 10);
    if (e == tok || *e != ':' || n < 1 || n > DMX_NODE_MAX) return false;
    const char *h = e + 1;
    if (!isxdigit((unsigned char)*h)) return false;
    unsigned long m = strtoul(h, &e, 16);
    if (*e || e - h > 6 || m == 0 || m > 0xFFFFFFUL) return false;
    *node = (uint8_t)n;
    *mask = (uint32_t)m;
    return true;
}

bool dmx_fire_text_valid(const char *t)
{
    size_t l = strlen(t);
    if (l < 3 || l > 52) return false;
    char b[56];
    memcpy(b, t, l + 1);
    int k = 0;
    char *sv = nullptr;
    for (char *s = strtok_r(b, " ", &sv); s; s = strtok_r(nullptr, " ", &sv)) {
        uint8_t n;
        uint32_t m;
        if (!dmx_fire_token(s, &n, &m)) return false;
        k++;
    }
    return k > 0 && k <= 5;  // the node's command parser reads 5 tokens after the keyword
}

static bool parse_cfg(const char *t, DmxCfg *c)
{
    if (!strcmp(t, "on")) {
        c->on = 1;
        return true;
    }
    if (!strcmp(t, "off")) {
        c->on = 0;
        return true;
    }
    long a = -1, s = -1;
    int n = 0;
    if (sscanf(t, "universe %ld %ld%n", &a, &s, &n) == 2 && !t[n] && a >= 0 && a <= 32767 && s >= 1 && s <= 63999) {
        c->art_uni = (uint16_t)a;
        c->sacn_uni = (uint16_t)s;
        return true;
    }
    if (sscanf(t, "addr %ld%n", &a, &n) == 1 && !t[n] && a >= 0 && a <= DMX_ADDR_MAX) {
        c->addr = (uint16_t)a;
        return true;
    }
    return false;
}

bool dmx_cfg_text_valid(const char *t)
{
    DmxCfg c = cfg_get(nullptr);
    return parse_cfg(t, &c);
}

static void dmx_start_task(void);
bool dmx_cfg_apply(const char *t, char *msg, size_t n)
{
    DmxCfg c = cfg_get(nullptr);
    if (!parse_cfg(t, &c)) {
        snprintf(msg, n, "usage: dmx on|off | dmx universe <artnet 0..32767> <sacn 1..63999> | dmx addr <1..%d, 0 = default>",
                 DMX_ADDR_MAX);
        return false;
    }
    cfg_set(c);
    if (c.on) dmx_start_task();
    snprintf(msg, n, "DMX %s, Art-Net universe %u, sACN universe %u, start address %u", c.on ? "ON" : "off", c.art_uni,
             c.sacn_uni, dmx_start_address());
    return true;
}

// time stamps: 0 = "not set"; age() never wraps when a stamp is a millisecond newer than the `now` it is compared with
static inline uint32_t stamp(uint32_t now) { return now ? now : 1; }
static inline uint32_t age(uint32_t now, uint32_t t)
{
    int32_t d = (int32_t)(now - t);
    return d < 0 ? 0 : (uint32_t)d;
}

// ---------------- receiver state (dmx task only) ----------------
static const uint32_t STREAM_TIMEOUT_MS = 2000;
static const uint32_t SAFETY_HOLD_MS = 1000, SHORT_GAP_MS = 10000, SHORT_GAP_HOLD_MS = 100;
static const int SHORT_GAP_FRAMES = 3;
static const uint8_t SAFE_LO = 153, SAFE_HI = 204, SAFE_KEY = 90, FIRE_LOW = 26, FIRE_HIGH = 128;
static const int NSRC = 4;

struct Src {
    uint32_t ip;    // network order
    uint16_t port;  // sender's UDP port
    uint32_t cid;   // sACN: hash of the source CID (0 for Art-Net)
    uint8_t proto;  // 1 Art-Net, 2 sACN
    uint8_t prio;
    uint32_t last_ms;  // 0 = slot free
    uint16_t len;  // slots in the last frame (channels past it are unknown, not low)
    uint8_t frame[512];
    uint32_t ready[DMX_NODE_MAX + 1];  // bit per jack: was < 10 % (since this source's last edge on it)
};
static Src s_src[NSRC];
static bool s_alive = false;
static uint32_t s_frame_ms = 0, s_frames = 0, s_ign_cast = 0;
static uint32_t s_n_timeout = 0, s_n_relisten = 0, s_n_stop = 0, s_dbg_gap = 0;
struct NodeRule {
    uint32_t first_valid_ms;  // start of the current valid streak (0 = not valid)
    uint16_t valid_frames;    // consecutive valid frames in it
    uint32_t last_ok_ms;      // last time the safety was valid (short-gap rule)
    bool recent;              // the streak started < 10 s after the safety was last valid
    bool ok;
    uint16_t addr;            // the address the state belongs to (a change resets it)
};
static NodeRule s_rule[DMX_NODE_MAX + 1];
static uint32_t s_pend[DMX_NODE_MAX + 1];  // fire bits not yet sent
static uint32_t s_pend_ms[DMX_NODE_MAX + 1];
static uint32_t s_last_send_ms = 0;
static uint32_t s_fired_total = 0, s_dropped_total = 0;
static uint32_t s_anom_ms[5];
static uint8_t s_ident[DMX_NODE_MAX + 1];
static MeshNodeInfo s_nodes[24];
static int s_nn = 0;
static uint32_t s_nodes_ms = 0;
static bool s_overlap[DMX_NODE_MAX + 1];  // the node's range overlaps another node's: not used (one cue would fire both)

// packets from the AsyncUDP task to the dmx task
struct Pkt {
    uint16_t len;
    uint8_t proto;  // 1 Art-Net, 2 sACN
    uint8_t cast;   // 1 = broadcast / multicast
    uint32_t from, local, t_ms;
    uint16_t from_port;
    uint8_t d[640];
};
static uint32_t s_ip_sta = 0, s_ip_ap = 0, s_ip_ms = 0;  // own interface addresses (network order)
static QueueHandle_t s_pq = nullptr;
static AsyncUDP s_uart, s_usacn;
static bool s_listening = false;
static volatile uint32_t s_q_drops = 0;

static void anomaly(int k, uint32_t now, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void anomaly(int k, uint32_t now, const char *fmt, ...)
{
    if (s_anom_ms[k] && age(now, s_anom_ms[k]) < 30000) return;
    s_anom_ms[k] = stamp(now);
    char m[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    model_event("ANOMALY: DMX %s", m);
}

static uint16_t node_addr(const MeshNodeInfo &x);
static void refresh_nodes(uint32_t now, bool force)
{
    if (!force && s_nodes_ms && age(now, s_nodes_ms) < 1000) return;
    s_nodes_ms = stamp(now);
    s_nn = mesh_node_infos(s_nodes, 24);
    memset(s_overlap, 0, sizeof(s_overlap));
    for (int i = 0; i < s_nn; ++i)
        for (int j = i + 1; j < s_nn; ++j) {
            const MeshNodeInfo &a = s_nodes[i], &b = s_nodes[j];
            if (!a.status_ok || !b.status_ok || a.num > DMX_NODE_MAX || b.num > DMX_NODE_MAX) continue;
            int aa = node_addr(a), ba = node_addr(b);
            if (aa && ba && aa < ba + DMX_FOOTPRINT && ba < aa + DMX_FOOTPRINT) {
                s_overlap[a.num] = s_overlap[b.num] = true;
                anomaly(3, now, "#%d (address %d) and #%d (address %d) overlap: both ignored", a.num, aa, b.num, ba);
            }
        }
}

static uint16_t node_addr(const MeshNodeInfo &x)
{
    uint16_t a = x.dmx_addr ? x.dmx_addr : dmx_default_address(x.num);
    return a >= 1 && a <= DMX_ADDR_MAX ? a : 0;
}

static uint32_t node_devid(const MeshNodeInfo &x)
{
    uint32_t d = (uint32_t)x.chipid[2] << 24 | (uint32_t)x.chipid[3] << 16 | (uint32_t)x.chipid[4] << 8 | x.chipid[5];
    if (!d || d == 0xFFFFFFFFUL) d = 0x0F000000UL | x.num;  // serial unknown: stable per node number
    return d;
}

// ---------------- the DMX rules ----------------
static void reset_all(void)
{
    for (auto &r : s_rule) {
        r.first_valid_ms = 0;
        r.valid_frames = 0;
        r.ok = false;  // last_ok_ms stays: the short-gap rule
    }
    memset(s_pend, 0, sizeof(s_pend));
}

static uint8_t top_prio(uint32_t now)
{
    uint8_t p = 0;
    for (auto &s : s_src)
        if (s.last_ms && age(now, s.last_ms) <= STREAM_TIMEOUT_MS && s.prio > p) p = s.prio;
    return p;
}

// One frame from source `si` arrived: the safety (every active top-priority source must send it) and this
// source's fire edges, for every known node. Ready bits are kept for every sender (a backup that becomes the top
// sender must show its own edge); only a top-priority sender's edges fire.
static void evaluate(int si, uint32_t now)
{
    uint8_t tp = top_prio(now);
    Src &me = s_src[si];
    bool use_me = me.prio == tp;
    for (int i = 0; i < s_nn; ++i) {
        const MeshNodeInfo &x = s_nodes[i];
        uint16_t a = node_addr(x);
        if (!a || x.num < 1 || x.num > DMX_NODE_MAX || !x.status_ok || s_overlap[x.num]) continue;
        NodeRule &r = s_rule[x.num];
        if (r.addr != a) {  // the node moved: nothing earned at the old address counts
            r.addr = a;
            r.first_valid_ms = 0;
            r.valid_frames = 0;
            r.ok = false;
            r.last_ok_ms = 0;
            for (auto &s : s_src) s.ready[x.num] = 0;
            s_pend[x.num] = 0;
        }
        int o = a - 1;
        bool valid = true;
        int nsrc = 0;
        for (auto &s : s_src) {
            if (!s.last_ms || age(now, s.last_ms) > STREAM_TIMEOUT_MS || s.prio != tp) continue;
            nsrc++;
            if (s.len < o + 2 || !(s.frame[o] >= SAFE_LO && s.frame[o] <= SAFE_HI && s.frame[o + 1] == SAFE_KEY)) valid = false;
        }
        if (!valid || !nsrc) {
            r.first_valid_ms = 0;
            r.valid_frames = 0;
            r.ok = false;
        } else {
            if (!r.first_valid_ms) {
                r.first_valid_ms = stamp(now);
                r.valid_frames = 0;
                r.recent = r.last_ok_ms && age(now, r.last_ok_ms) < SHORT_GAP_MS;  // decided once per streak
            }
            if (r.valid_frames < 1000) r.valid_frames++;
            uint32_t held = age(now, r.first_valid_ms);
            r.ok = held >= SAFETY_HOLD_MS || (r.recent && r.valid_frames >= SHORT_GAP_FRAMES && held >= SHORT_GAP_HOLD_MS);
            if (r.ok) r.last_ok_ms = stamp(now);
        }
        for (int j = 0; j < NCH; ++j) {
            int slot = o + 2 + j;
            if (slot >= me.len) break;  // not in this frame: unknown, neither low nor high
            uint8_t v = me.frame[slot];
            uint32_t bit = 1UL << j;
            if (v < FIRE_LOW) {
                me.ready[x.num] |= bit;
            } else if (v >= FIRE_HIGH) {
                if ((me.ready[x.num] & bit) && r.ok && use_me) {
                    if (!s_pend[x.num]) s_pend_ms[x.num] = stamp(now);
                    s_pend[x.num] |= bit;
                }
                me.ready[x.num] &= ~bit;  // high while the safety was not valid: ignored until it was low once
            }
        }
    }
}

static void flush_fire(uint32_t now)
{
    if (age(now, s_last_send_ms) < 40) return;
    // the master keeps two command bodies; a third evicts the oldest one's undelivered targets: wait while both
    // still have targets to reach (an unreachable node: the cue waits up to 1 s, then it is dropped with an event)
    int bodies = 0, dfree = 0;
    mesh_cmd_load(&bodies, &dfree);
    if (bodies >= 2) return;
    char t[64] = "dmxfire";
    size_t l = strlen(t);
    uint32_t sent[DMX_NODE_MAX + 1] = {};
    int ntok = 0, only = 0;
    for (int n = 1; n <= DMX_NODE_MAX; ++n) {
        if (!s_pend[n]) continue;
        if (age(now, s_pend_ms[n]) > 1000) {  // could not be sent for 1 s (command queue full)
            s_dropped_total++;
            anomaly(2, now, "fire for #%d (mask %06lx) dropped: not sent within 1 s", n, (unsigned long)s_pend[n]);
            s_pend[n] = 0;
            continue;
        }
        char tok[16];
        int k = snprintf(tok, sizeof(tok), " %d:%lx", n, (unsigned long)s_pend[n]);
        if (l + k > 60 || ntok >= 5) break;  // the rest goes with the next command (the node reads 5 tokens)
        memcpy(t + l, tok, k + 1);
        l += k;
        sent[n] = s_pend[n];
        ntok++;
        only = n;
    }
    if (l == 7) return;
    uint32_t rid = 0;
    char err[48] = "";
    // one node: address only it (one dispatch slot); several: fleet-wide, every node picks its own bits (needs a
    // dispatch slot per alive node)
    int alive = 0;
    for (int i = 0; i < s_nn; ++i)
        if (s_nodes[i].present) alive++;
    if (dfree < (ntok == 1 ? 1 : alive + 1)) return;  // retried on the next pass
    if (!mesh_cmd(ntok == 1 ? only : 0, t, nullptr, 0, &rid, err, sizeof(err))) return;  // retried on the next pass
    s_last_send_ms = now;
    for (int n = 1; n <= DMX_NODE_MAX; ++n)
        if (sent[n]) {
            s_pend[n] &= ~sent[n];
            s_fired_total += __builtin_popcount(sent[n]);
        }
    olog("DMX: %s\n", t);
}

// ---------------- sources ----------------
static void take_frame(uint32_t ip, uint16_t port, uint32_t cid, uint8_t proto, uint8_t prio, const uint8_t *d, int len,
                       uint32_t now)
{
    int si = -1, fr = -1, active = 0;
    for (int i = 0; i < NSRC; ++i) {
        Src &s = s_src[i];
        if (s.last_ms && age(now, s.last_ms) > STREAM_TIMEOUT_MS) s.last_ms = 0;
        if (s.last_ms && s.ip == ip && s.port == port && s.cid == cid && s.proto == proto) si = i;
        else if (!s.last_ms && fr < 0) fr = i;
        if (s.last_ms) active++;
    }
    if (si < 0) {
        if (fr < 0) {
            anomaly(3, now, "more than %d senders: one ignored", NSRC);
            return;
        }
        si = fr;
        memset(&s_src[si], 0, sizeof(Src));  // new sender: no ready bits, nothing fires until its channels were low
        s_src[si].ip = ip;
        s_src[si].port = port;
        s_src[si].cid = cid;
        s_src[si].proto = proto;
        active++;
    }
    Src &s = s_src[si];
    s.prio = prio;
    s.last_ms = stamp(now);
    s.len = (uint16_t)(len > 512 ? 512 : len);
    memcpy(s.frame, d, s.len);
    if (active > 1) anomaly(1, now, "%d senders on the universe (safety needs all of them)", active);
    s_frame_ms = stamp(now);
    s_frames++;
    s_alive = true;
    evaluate(si, now);
}

static void check_timeout(uint32_t now)
{
    if (s_alive && age(now, s_frame_ms) > STREAM_TIMEOUT_MS) {
        s_n_timeout++;
        s_dbg_gap = age(now, s_frame_ms);
        s_alive = false;
        for (auto &s : s_src) s.last_ms = 0;
        reset_all();
        anomaly(0, now, "no frames for %lu s: DMX fire not accepted until they return", (unsigned long)(STREAM_TIMEOUT_MS / 1000));
    }
}

// ---------------- Art-Net ----------------
static const uint8_t ART_ID[8] = {'A', 'r', 't', '-', 'N', 'e', 't', 0};

static void art_send(uint32_t ip, const uint8_t *b, size_t n) { s_uart.writeTo(b, n, IPAddress(ip), 6454); }

static void refresh_ips(uint32_t now)
{
    if (s_ip_ms && age(now, s_ip_ms) < 1000) return;
    s_ip_ms = stamp(now);
    s_ip_sta = (uint32_t)WiFi.localIP();
    s_ip_ap = (uint32_t)WiFi.softAPIP();
}

// unicast = sent to one of our own interface addresses (the core's isBroadcast() only knows x.x.x.255)
static bool to_me(const Pkt &k) { return !k.cast && k.local && (k.local == s_ip_sta || k.local == s_ip_ap); }

static uint32_t reply_ip(const Pkt &k)
{
    if (k.local && (k.local == s_ip_sta || k.local == s_ip_ap)) return k.local;
    uint32_t msk = (uint32_t)WiFi.subnetMask();
    if (s_ip_sta && msk && (s_ip_sta & msk) == (k.from & msk)) return s_ip_sta;
    return s_ip_ap ? s_ip_ap : s_ip_sta;
}

static void art_poll_reply(uint32_t to, uint32_t me, const DmxCfg &c)
{
    uint8_t r[239] = {};
    memcpy(r, ART_ID, 8);
    r[8] = 0x00, r[9] = 0x21;
    memcpy(r + 10, &me, 4);
    r[14] = 0x36, r[15] = 0x19;  // 6454 little endian
    r[16] = 0, r[17] = 2;        // firmware (interface) version
    r[18] = (c.art_uni >> 8) & 0x7F;
    r[19] = (c.art_uni >> 4) & 0x0F;
    r[20] = 0x00, r[21] = 0xFF;  // OEM unknown
    r[23] = 0x02;                // Status1: RDM capable
    r[24] = RDM_MFR_ID & 0xFF, r[25] = RDM_MFR_ID >> 8;
    strncpy((char *)r + 26, "OpenFireworks", 17);
    snprintf((char *)r + 44, 64, "OpenFireworks fleet master #%d (%d nodes)", id_fleet() ? id_fleet()->node_num : 0, s_nn);
    snprintf((char *)r + 108, 64, "#0001 [%04lu] DMX fire + RDM status", (unsigned long)(s_frames % 10000));
    r[172] = 0, r[173] = 1;          // one port
    r[174] = 0x80;                   // output, DMX512
    r[182] = s_alive ? 0x80 : 0x00;  // GoodOutputA: data
    r[190] = c.art_uni & 0x0F;       // SwOut
    uint8_t mac[6];
    WiFi.macAddress(mac);
    memcpy(r + 201, mac, 6);
    memcpy(r + 207, &me, 4);
    r[211] = 1;     // BindIndex
    r[212] = 0x08;  // Status2: 15-bit port address
    art_send(to, r, sizeof(r));
}

static bool art_port_match(uint8_t net, uint8_t addr, const DmxCfg &c)
{
    return net == ((c.art_uni >> 8) & 0x7F) && addr == (c.art_uni & 0xFF);
}

static void art_tod_data(uint32_t to, const DmxCfg &c)
{
    uint8_t r[28 + 6 * 24] = {};
    memcpy(r, ART_ID, 8);
    r[8] = 0x00, r[9] = 0x81;
    r[11] = 14;
    r[12] = 0x01;  // RDM version E1.20
    r[13] = 1;     // port
    r[20] = 1;     // bind index
    r[21] = (c.art_uni >> 8) & 0x7F;
    r[22] = 0x00;  // TodFull
    r[23] = c.art_uni & 0xFF;
    int k = 0;
    for (int i = 0; i < s_nn; ++i) {
        if (!s_nodes[i].present || s_nodes[i].num > DMX_NODE_MAX) continue;
        uint8_t *u = r + 28 + 6 * k++;
        uint32_t d = node_devid(s_nodes[i]);
        u[0] = RDM_MFR_ID >> 8, u[1] = RDM_MFR_ID & 0xFF;
        u[2] = d >> 24, u[3] = d >> 16, u[4] = d >> 8, u[5] = d;
    }
    r[24] = 0, r[25] = (uint8_t)k;  // UidTotal
    r[26] = 0;                      // block 0
    r[27] = (uint8_t)k;
    art_send(to, r, 28 + 6 * k);
}

// ---------------- RDM responder ----------------
enum : uint16_t {
    PID_QUEUED_MESSAGE = 0x0020, PID_STATUS_MESSAGES = 0x0030, PID_SUPPORTED_PARAMETERS = 0x0050,
    PID_PARAMETER_DESCRIPTION = 0x0051, PID_DEVICE_INFO = 0x0060, PID_DEVICE_MODEL_DESCRIPTION = 0x0080, PID_MANUFACTURER_LABEL = 0x0081,
    PID_DEVICE_LABEL = 0x0082, PID_SOFTWARE_VERSION_LABEL = 0x00C0, PID_DMX_START_ADDRESS = 0x00F0,
    PID_SENSOR_DEFINITION = 0x0200, PID_SENSOR_VALUE = 0x0201, PID_IDENTIFY_DEVICE = 0x1000,
    PID_PYRO_STATUS = 0x8001,
};
// E1.20 table A-17
enum : uint16_t { NR_UNKNOWN_PID = 0, NR_FORMAT_ERROR = 1, NR_WRITE_PROTECT = 4, NR_UNSUPPORTED_CC = 5,
                  NR_DATA_OUT_OF_RANGE = 6, NR_SUB_DEVICE_OUT_OF_RANGE = 9 };
static const int N_SENSORS = 4 + NCH;
static const uint16_t PRODUCT_CATEGORY_ATMOSPHERIC_PYRO = 0x0402;

static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8, p[1] = v & 0xFF; }

static uint8_t state_code(const MeshNodeInfo &x)
{
    return x.state == 3 ? 2 : (x.flags & LIVE_SEQ_RUN) ? 3 : x.state == 2 ? 1 : 0;
}

static int16_t sensor_value(const MeshNodeInfo &x, int s)
{
    switch (s) {
        case 0: return (int16_t)(x.vsys_mv > 32767 ? 32767 : x.vsys_mv);
        case 1: return (int16_t)(x.vfire_mv > 32767 ? 32767 : x.vfire_mv);
        case 2: return x.temp;
        case 3: return state_code(x);
        default: return x.jcode[s - 4];
    }
}

static int sensor_def(int s, uint8_t *pd)
{
    // num, type, unit, prefix, range min/max, normal min/max, recorded support, description
    struct D { uint8_t type, unit, prefix; int16_t rmin, rmax, nmin, nmax; const char *d; };
    static const D defs[4] = {
        {0x01, 0x02, 0x03, 0, 12000, 4000, 9000, "VSYS battery"},
        {0x01, 0x02, 0x03, 0, 12000, 0, 9000, "VFIRE firing rail"},
        {0x00, 0x01, 0x00, -40, 125, -10, 80, "Chip temperature"},
        {0x7F, 0x00, 0x00, 0, 3, 0, 1, "State 0safe 1armed 2fault 3seq"},
    };
    D d = s < 4 ? defs[s] : D{0x7F, 0x00, 0x00, 0, 5, 0, 4, nullptr};
    pd[0] = (uint8_t)s, pd[1] = d.type, pd[2] = d.unit, pd[3] = d.prefix;
    put16(pd + 4, (uint16_t)d.rmin), put16(pd + 6, (uint16_t)d.rmax);
    put16(pd + 8, (uint16_t)d.nmin), put16(pd + 10, (uint16_t)d.nmax);
    pd[12] = 0;
    char desc[33];
    if (d.d) snprintf(desc, sizeof(desc), "%s", d.d);
    else snprintf(desc, sizeof(desc), "J%d none/ok/open/short/fired", s - 3);
    size_t l = strlen(desc);
    memcpy(pd + 13, desc, l);
    return 13 + (int)l;
}

// q: RDM message starting with the START code 0xCC (checksum verified), qn = message length. Returns the
// response length (0 = no response).
static int rdm_handle(const uint8_t *q, int qn, uint8_t *r)
{
    uint8_t pdl = q[23];
    if (qn < 24 + pdl) return 0;
    uint32_t dev = (uint32_t)q[5] << 24 | (uint32_t)q[6] << 16 | (uint32_t)q[7] << 8 | q[8];
    uint16_t mfr = (uint16_t)(q[3] << 8 | q[4]);
    if (mfr != RDM_MFR_ID) return 0;  // broadcasts and other manufacturers: no reply
    const MeshNodeInfo *x = nullptr;
    for (int i = 0; i < s_nn; ++i)
        if (s_nodes[i].present && node_devid(s_nodes[i]) == dev) x = &s_nodes[i];
    if (!x) return 0;
    uint8_t cc = q[20];
    uint16_t pid = (uint16_t)(q[21] << 8 | q[22]);
    uint16_t sub = (uint16_t)(q[18] << 8 | q[19]);
    const uint8_t *pd = q + 24;
    bool get = cc == 0x20, set = cc == 0x30;
    if (!get && !set) return 0;
    bool armed = x->state == 2;
    uint8_t o[231];
    int on = 0;
    uint16_t nack = 0xFFFF;
    uint16_t rpid = pid;
    uint32_t rid;
    char err[40];
    if (sub != 0) nack = NR_SUB_DEVICE_OUT_OF_RANGE;
    else switch (pid) {
        case PID_QUEUED_MESSAGE:
        case PID_STATUS_MESSAGES:
            if (!get) nack = NR_UNSUPPORTED_CC;
            else rpid = PID_STATUS_MESSAGES;  // none queued (anomalies: count in PYRO_STATUS, text in the node's log)
            break;
        case PID_SUPPORTED_PARAMETERS: {
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            static const uint16_t pids[] = {PID_STATUS_MESSAGES, PID_DEVICE_MODEL_DESCRIPTION, PID_MANUFACTURER_LABEL,
                                            PID_DEVICE_LABEL, PID_SENSOR_DEFINITION, PID_SENSOR_VALUE, PID_PYRO_STATUS,
                                            PID_PARAMETER_DESCRIPTION};
            for (uint16_t p : pids) put16(o + on, p), on += 2;
            break;
        }
        case PID_DEVICE_INFO: {
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            put16(o, 0x0100);
            put16(o + 2, RDM_MODEL_ID);
            put16(o + 4, PRODUCT_CATEGORY_ATMOSPHERIC_PYRO);
            uint32_t sw = strtoul(x->build, nullptr, 16);
            o[6] = sw >> 24, o[7] = sw >> 16, o[8] = sw >> 8, o[9] = sw;
            put16(o + 10, DMX_FOOTPRINT);
            o[12] = 1, o[13] = 1;
            put16(o + 14, node_addr(*x) ? node_addr(*x) : 0xFFFF);
            put16(o + 16, 0);
            o[18] = N_SENSORS;
            on = 19;
            break;
        }
        case PID_DEVICE_MODEL_DESCRIPTION:
        case PID_MANUFACTURER_LABEL:
        case PID_SOFTWARE_VERSION_LABEL: {
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            char t[33];
            if (pid == PID_DEVICE_MODEL_DESCRIPTION) snprintf(t, sizeof(t), "OpenFireworks node v2 (24 ch)");
            else if (pid == PID_MANUFACTURER_LABEL) snprintf(t, sizeof(t), "OpenFireworks");
            else snprintf(t, sizeof(t), "%s %s", OFW_FW_VERSION, x->build);
            on = (int)strlen(t);
            memcpy(o, t, on);
            break;
        }
        case PID_DEVICE_LABEL:
            if (get) {
                char t[24];
                if (x->name[0]) snprintf(t, sizeof(t), "%s", x->name);
                else snprintf(t, sizeof(t), "node #%d", x->num);
                on = (int)strlen(t);
                memcpy(o, t, on);
            } else if (armed) {
                nack = NR_WRITE_PROTECT;
            } else if (pdl < 1 || pdl > 23) {
                nack = NR_DATA_OUT_OF_RANGE;
            } else {
                char c[32] = "name ";
                memcpy(c + 5, pd, pdl);
                c[5 + pdl] = 0;
                if (!mesh_cmd_valid(c)) nack = NR_DATA_OUT_OF_RANGE;  // letters, digits, - and _ only
                else if (!mesh_cmd(x->num, c, nullptr, 0, &rid, err, sizeof(err))) nack = NR_WRITE_PROTECT;
            }
            break;
        case PID_DMX_START_ADDRESS:
            if (get) {
                put16(o, node_addr(*x) ? node_addr(*x) : 0xFFFF);
                on = 2;
            } else if (armed) {
                nack = NR_WRITE_PROTECT;
            } else if (pdl != 2) {
                nack = NR_FORMAT_ERROR;
            } else {
                int a = pd[0] << 8 | pd[1];
                char c[24];
                snprintf(c, sizeof(c), "dmx addr %d", a);
                if (a < 1 || a > DMX_ADDR_MAX) nack = NR_DATA_OUT_OF_RANGE;
                else if (!mesh_cmd(x->num, c, nullptr, 0, &rid, err, sizeof(err))) nack = NR_WRITE_PROTECT;
            }
            break;
        case PID_IDENTIFY_DEVICE:
            if (get) {
                o[0] = s_ident[x->num];
                on = 1;
            } else if (pdl != 1 || pd[0] > 1) {
                nack = NR_FORMAT_ERROR;
            } else {
                s_ident[x->num] = pd[0];
                if (pd[0]) mesh_cmd(x->num, "identify", nullptr, 0, &rid, err, sizeof(err));
            }
            break;
        case PID_SENSOR_DEFINITION:
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            if (pdl != 1 || pd[0] >= N_SENSORS) { nack = NR_DATA_OUT_OF_RANGE; break; }
            on = sensor_def(pd[0], o);
            break;
        case PID_SENSOR_VALUE: {
            if (pdl != 1 || (pd[0] >= N_SENSORS && !(set && pd[0] == 0xFF))) { nack = NR_DATA_OUT_OF_RANGE; break; }
            int s = pd[0] == 0xFF ? 0 : pd[0];
            int16_t v = sensor_value(*x, s);
            o[0] = (uint8_t)s;
            put16(o + 1, (uint16_t)v), put16(o + 3, (uint16_t)v), put16(o + 5, (uint16_t)v), put16(o + 7, 0);
            on = 9;
            break;
        }
        case PID_PARAMETER_DESCRIPTION:  // for the manufacturer PID (E1.20 10.3.2)
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            if (pdl != 2 || (pd[0] << 8 | pd[1]) != PID_PYRO_STATUS) { nack = NR_DATA_OUT_OF_RANGE; break; }
            memset(o, 0, 20);
            put16(o, PID_PYRO_STATUS);
            o[2] = 32;    // PDL size
            o[3] = 0x00;  // data type: not defined (structure, see docs/DMX_RDM_INTERFACE.md)
            o[4] = 0x01;  // command class: GET
            memcpy(o + 20, "PYRO_STATUS", 11);
            on = 31;
            break;
        case PID_PYRO_STATUS:
            if (!get) { nack = NR_UNSUPPORTED_CC; break; }
            o[0] = state_code(*x);
            put16(o + 1, x->vsys_mv);
            put16(o + 3, x->vfire_mv);
            o[5] = (uint8_t)x->temp;
            for (int j = 0; j < NCH; ++j) o[6 + j] = x->jcode[j];
            o[30] = s_rule[x->num].ok && s_alive && age(millis(), s_frame_ms) < 500 ? 1 : 0;
            o[31] = x->anom_n;
            on = 32;
            break;
        default:
            nack = NR_UNKNOWN_PID;
    }
    uint8_t rtype = 0x00;  // ACK
    if (nack != 0xFFFF) {
        rtype = 0x02;
        put16(o, nack);
        on = 2;
    }
    r[0] = 0xCC, r[1] = 0x01;
    r[2] = (uint8_t)(24 + on);
    memcpy(r + 3, q + 9, 6);  // to the controller
    r[9] = RDM_MFR_ID >> 8, r[10] = RDM_MFR_ID & 0xFF;
    r[11] = dev >> 24, r[12] = dev >> 16, r[13] = dev >> 8, r[14] = dev;
    r[15] = q[15];  // transaction number
    r[16] = rtype;
    r[17] = 0;      // message count
    r[18] = q[18], r[19] = q[19];
    r[20] = cc + 1;
    put16(r + 21, rpid);
    r[23] = (uint8_t)on;
    memcpy(r + 24, o, on);
    uint16_t sum = 0;
    for (int i = 0; i < 24 + on; ++i) sum += r[i];
    put16(r + 24 + on, sum);
    return 26 + on;
}

static void art_rdm(uint32_t from, const uint8_t *b, int n, const DmxCfg &c)
{
    if (n < 24 + 24 || b[22] != 0 || !art_port_match(b[21], b[23], c)) return;
    static uint8_t q[260], r[260], a[24 + 260];
    const uint8_t *p = b + 24;
    int pn = n - 24;
    if (p[0] == 0xCC) p++, pn--;  // some controllers include the START code
    if (pn < 25 || pn > 255) return;
    q[0] = 0xCC;
    memcpy(q + 1, p, pn);
    int len = q[2];  // message length (START code .. last PD byte)
    if (len < 24 || len + 2 > pn + 1) return;
    uint16_t sum = 0;
    for (int i = 0; i < len; ++i) sum += q[i];
    if (sum != (uint16_t)(q[len] << 8 | q[len + 1])) return;
    int rn = rdm_handle(q, len, r);
    if (!rn) return;
    memset(a, 0, 24);
    memcpy(a, ART_ID, 8);
    a[8] = 0x00, a[9] = 0x83;
    a[11] = 14;
    a[12] = 0x01;
    a[21] = b[21];
    a[22] = 0x00;
    a[23] = b[23];
    memcpy(a + 24, r + 1, rn - 1);  // without the START code
    art_send(from, a, 24 + rn - 1);
}

static void handle_artnet(const Pkt &k, const DmxCfg &c, uint32_t now)
{
    const uint8_t *b = k.d;
    int n = k.len;
    if (n < 12 || memcmp(b, ART_ID, 8)) return;
    uint16_t op = (uint16_t)(b[8] | b[9] << 8);
    switch (op) {
        case 0x2000:  // ArtPoll (broadcast fine)
            art_poll_reply(k.from, reply_ip(k), c);
            break;
        case 0x5000: {  // ArtDmx: unicast only
            if (n < 20) return;
            uint16_t port = (uint16_t)((b[15] & 0x7F) << 8 | b[14]);
            int len = b[16] << 8 | b[17];
            if (port != c.art_uni || len < 2 || len > 512 || 18 + len > n) return;
            if (!to_me(k)) {
                s_ign_cast++;
                anomaly(4, now, "broadcast frames on our universe ignored (send unicast)");
                return;
            }
            take_frame(k.from, k.from_port, 0, 1, 100, b + 18, len, now);
            break;
        }
        case 0x8000:  // ArtTodRequest
            if (n >= 24 && b[21] == ((c.art_uni >> 8) & 0x7F))
                for (int i = 0; i < b[23] && i < 32 && 24 + i < n; ++i)
                    if (b[24 + i] == (c.art_uni & 0xFF)) {
                        refresh_nodes(now, true);
                        art_tod_data(k.from, c);
                        break;
                    }
            break;
        case 0x8200:  // ArtTodControl
            if (n >= 24 && art_port_match(b[21], b[23], c)) {
                refresh_nodes(now, true);
                art_tod_data(k.from, c);
            }
            break;
        case 0x8300:  // ArtRdm
            art_rdm(k.from, b, n, c);
            break;
        default:
            break;
    }
}

// ---------------- sACN (E1.31), unicast only (no multicast group is joined) ----------------
static void handle_sacn(const Pkt &k, const DmxCfg &c, uint32_t now)
{
    static const uint8_t acn[12] = {'A', 'S', 'C', '-', 'E', '1', '.', '1', '7', 0, 0, 0};
    const uint8_t *b = k.d;
    int n = k.len;
    if (n < 126 || memcmp(b + 4, acn, 12)) return;
    if (b[18] || b[19] || b[20] || b[21] != 0x04) return;  // root vector: E1.31 data
    if (b[40] || b[41] || b[42] || b[43] != 0x02) return;  // framing vector: DMP
    uint8_t prio = b[108], opt = b[112];
    uint16_t uni = (uint16_t)(b[113] << 8 | b[114]);
    if (uni != c.sacn_uni || (opt & 0x80)) return;  // other universe / preview data
    if (b[117] != 0x02 || b[118] != 0xA1) return;
    int cnt = b[123] << 8 | b[124];
    if (cnt < 1 || 125 + cnt > n || b[125] != 0) return;  // START code 0 only
    if (!to_me(k)) {
        s_ign_cast++;
        anomaly(4, now, "multicast frames on our universe ignored (send unicast)");
        return;
    }
    uint32_t cid = 2166136261UL;  // FNV-1a of the 16-byte source CID
    for (int i = 22; i < 38; ++i) cid = (cid ^ b[i]) * 16777619UL;
    if (opt & 0x40) {  // stream terminated: this source is gone
        for (auto &s : s_src)
            if (s.ip == k.from && s.cid == cid && s.proto == 2) s.last_ms = 0;
        return;
    }
    take_frame(k.from, k.from_port, cid, 2, prio > 200 ? 200 : prio, b + 126, cnt - 1, now);
}

// ---------------- UDP (AsyncUDP task -> queue -> dmx task) ----------------
static void on_packet(void *arg, AsyncUDPPacket &p)
{
    if (!s_pq || p.length() == 0) return;
    static Pkt k;  // AsyncUDP runs its callbacks one at a time in its own task
    k.proto = (uint8_t)(uintptr_t)arg;
    k.cast = p.isBroadcast() || p.isMulticast();
    k.from = (uint32_t)p.remoteIP();
    k.from_port = p.remotePort();
    k.local = (uint32_t)p.localIP();
    k.t_ms = millis();
    k.len = (uint16_t)(p.length() > sizeof(k.d) ? sizeof(k.d) : p.length());
    memcpy(k.d, p.data(), k.len);
    if (xQueueSend(s_pq, &k, 0) != pdTRUE) s_q_drops = s_q_drops + 1;
}

static void stop_listen(void)
{
    if (!s_listening) return;
    s_uart.close();
    s_usacn.close();
    s_listening = false;
}

static bool start_listen(const DmxCfg &c)
{
    stop_listen();
    bool a = s_uart.listen(6454), s = s_usacn.listen(5568);
    if (a) s_uart.onPacket(on_packet, (void *)(uintptr_t)1);
    if (s) s_usacn.onPacket(on_packet, (void *)(uintptr_t)2);
    s_listening = a || s;
    olog("DMX: listening, unicast only (Art-Net %s universe %u, sACN %s universe %u)\n", a ? "ok" : "FAILED", c.art_uni,
         s ? "ok" : "FAILED", c.sacn_uni);
    return a;
}

static void dmx_task(void *)
{
    static Pkt k;
    uint32_t sock_gen = 0;
    for (;;) {
        uint32_t gen;
        DmxCfg c = cfg_get(&gen);
        uint32_t now = millis();
        if (!c.on || !mesh_is_master()) {
            if (s_listening) {
                s_n_stop++;
                stop_listen();
                xQueueReset(s_pq);
                s_alive = false;
                for (auto &s : s_src) s.last_ms = 0;
                reset_all();
                olog("DMX: stopped (%s)\n", c.on ? "not the fleet master" : "off");
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        if (!s_listening || gen != sock_gen) {
            s_n_relisten++;
            sock_gen = gen;
            for (auto &s : s_src) s.last_ms = 0;
            s_alive = false;
            reset_all();
            if (!start_listen(c)) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }
        refresh_nodes(now, false);
        if (xQueueReceive(s_pq, &k, pdMS_TO_TICKS(20)) == pdTRUE) {
            do {
                now = millis();
                refresh_ips(now);
                if (age(now, k.t_ms) > 200) {  // waited too long (task held up): an old frame must not act now
                    s_q_drops = s_q_drops + 1;
                    continue;
                }
                if (k.proto == 2) handle_sacn(k, c, now);
                else handle_artnet(k, c, now);
            } while (xQueueReceive(s_pq, &k, 0) == pdTRUE);
        }
        now = millis();
        check_timeout(now);
        flush_fire(now);
    }
}

// the receiver task + queue (~8 KB heap) exist only once DMX was switched on (heap is tight for TLS)
static void dmx_start_task(void)
{
    static bool started = false;
    if (started) return;
    s_pq = xQueueCreate(4, sizeof(Pkt));
    if (!s_pq) return;
    if (xTaskCreate(dmx_task, "dmx", 4096, nullptr, 3, nullptr) != pdPASS) {
        vQueueDelete(s_pq);
        s_pq = nullptr;
        return;
    }
    started = true;
}

void dmx_status(char *out, size_t n)
{
    DmxCfg c = cfg_get(nullptr);
    snprintf(out, n,
             "DMX %s | Art-Net %u, sACN %u, address %u | %s | frames %lu, ignored bcast %lu, queue drops %lu | fired %lu, "
             "dropped %lu",
             c.on ? "ON" : "off", c.art_uni, c.sacn_uni, dmx_start_address(),
             !c.on ? "-" : !mesh_is_master() ? "not the master (only the master receives)" : s_alive ? "receiving" : "no frames",
             (unsigned long)s_frames, (unsigned long)s_ign_cast, (unsigned long)s_q_drops, (unsigned long)s_fired_total,
             (unsigned long)s_dropped_total);
    {
        size_t l = strlen(out);
        snprintf(out + l, n - l, "\n  resets: timeout %lu (last gap %lu ms), relisten %lu, stop %lu | heap %lu, largest %lu",
                 (unsigned long)s_n_timeout, (unsigned long)s_dbg_gap, (unsigned long)s_n_relisten, (unsigned long)s_n_stop,
                 (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    // per node (diagnostic read of the dmx task's state)
    for (int i = 0; i < s_nn && i < 24; ++i) {
        const MeshNodeInfo &x = s_nodes[i];
        size_t l = strlen(out);
        if (l + 60 >= n) break;
        const NodeRule *r = x.num <= DMX_NODE_MAX ? &s_rule[x.num] : nullptr;
        snprintf(out + l, n - l, "\n  #%d addr %u%s%s%s safety %s", x.num, node_addr(x), x.present ? "" : " absent",
                 x.status_ok ? "" : " no-STATUS", x.num <= DMX_NODE_MAX && s_overlap[x.num] ? " OVERLAP" : "",
                 !r ? "-" : r->ok ? "VALID" : r->first_valid_ms ? "holding" : "not valid");
    }
}

void dmx_init(void)
{
    Preferences p;
    if (p.begin("ofwdmx", true)) {
        DmxCfg c;
        if (p.getBytesLength("cfg") == sizeof(c) && p.getBytes("cfg", &c, sizeof(c)) == sizeof(c) && c.ver == CFG_VER &&
            c.art_uni <= 32767 && c.sacn_uni >= 1 && c.sacn_uni <= 63999 && c.addr <= DMX_ADDR_MAX) {
            portENTER_CRITICAL(&s_cfg_mux);
            s_cfg = c;
            portEXIT_CRITICAL(&s_cfg_mux);
        }
        p.end();
    }
    if (cfg_get(nullptr).on) dmx_start_task();
}
#else
void dmx_init(void) {}
uint16_t dmx_start_address(void) { return 0; }
#endif  // OFW_SHOW
