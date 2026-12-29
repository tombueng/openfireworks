// Fleet mesh over ESP-NOW (see mesh.h, docs/FLEET_DESIGN.md sections 3-5).
//
// Frame = 20-byte header (plain, authenticated) + payload. Fleet frames (type < 0x40): payload sealed with
// AES-128-GCM under K_mesh = HKDF-SHA256(fleet secret, info "ofw-mesh-v1"), 16-byte tag, nonce =
// src_num | low 3 bytes of the sender's AP MAC | seq (64 bit LE). seq = boot epoch (NVS, +1 every boot) << 32 | frame counter, so a
// nonce never repeats for one key; a per-source sliding window (64) rejects replays. Every hop seals anew
// (relays are new frames with their own seq). JOIN frames (type >= 0x40) are plain: they carry serials and
// X25519 public keys; the bundle chunks and the joining node's acks are sealed with K_join (HKDF of the
// X25519 secret).
//
// Everything is broadcast on the fleet channel (the AP channel: chosen by the fleet, phase 6b, docs/FLEET_DESIGN.md
// section 12e); dst_num in the header addresses one node (0 = all).
// The ESP-NOW callbacks only queue; the mesh task (priority MESH_PRIO = 6) does all work. Table snapshots for the web
// API are copied under s_mtx. NVS writes only through safety_nvs_begin().
#include "board.h"
#if OFW_SHOW
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_rom_crc.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include "driver/gpio.h"
#include "mbedtls/gcm.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/sha256.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "mesh.h"
#include "dmx.h"
#include "identity.h"
#include "model.h"
#include "safety.h"
#include "olog.h"
#include "ota.h"
#include "net.h"
#include "build_info.h"
#include "bb.h"
#include "wifiman.h"
#include "leds.h"
#include "ledpat.h"

#ifndef OFW_MESH_LR_RX
#define OFW_MESH_LR_RX 0  // LR protocol bit on the AP interface (receive LR frames), see README "Mesh"
#endif
#ifndef OFW_MESH_LR_TX
#define OFW_MESH_LR_TX 0  // ESP-NOW TX rate: 1 = LR 250 kbit/s, 0 = 802.11b 1 Mbit/s
#endif

// ---------------------------------------------------------------------------------------------
// protocol
// ---------------------------------------------------------------------------------------------
static const uint16_t MAGIC = 0x464F;  // "OF"
static const uint8_t PROTO = 1;
enum : uint8_t {
    T_HELLO = 0x01, T_LSA = 0x02, T_CTL = 0x03,
    // phase 4: routed unicast (CMD/ACK/RESULT/STATUS/PING), floods (STOP, HANDOVER, PRESS, FLEET, keys)
    T_ROUTE = 0x05, T_STOP = 0x06, T_HANDOVER = 0x07, T_PRESS = 0x08, T_FLEET = 0x09, T_FLEETTXT = 0x0A,
    T_NODEKEY = 0x0B, T_REKEY = 0x0C,
    // phase 6b: fleet channel record (master flood) and channel scan request
    T_CHAN = 0x0D, T_CHSCAN = 0x0E,
    T_CFG_REQ = 0x21, T_CFG_DATA = 0x22, T_JOIN_CMD = 0x23, T_REMOVE_CMD = 0x24,
    T_FOTA_BEGIN = 0x30, T_FOTA_DATA = 0x31, T_FOTA_QUERY = 0x32, T_FOTA_STATE = 0x33, T_FOTA_COMMIT = 0x34,
    T_FOTA_RELAY = 0x35,  // phase 5: an updated node sends its staged image on to another node
    T_JOIN_REQ = 0x40, T_JOIN_OFFER = 0x41, T_JOIN_CHUNK = 0x42, T_JOIN_ACK = 0x43,
    // phase 6a: key catch-up (plain: independent of any fleet key version; authenticated with the node keys)
    T_KEY_REQ = 0x44, T_KEY_RESP = 0x45,
};
static const int NTYPES = 30;
static const uint8_t TYPE_LIST[NTYPES] = {T_HELLO, T_LSA, T_CTL, T_CFG_REQ, T_CFG_DATA, T_JOIN_CMD, T_REMOVE_CMD,
                                          T_JOIN_REQ, T_JOIN_OFFER, T_JOIN_CHUNK, T_JOIN_ACK, T_FOTA_BEGIN, T_FOTA_DATA,
                                          T_FOTA_QUERY, T_FOTA_STATE, T_FOTA_COMMIT, T_ROUTE, T_STOP, T_HANDOVER,
                                          T_PRESS, T_FLEET, T_FLEETTXT, T_NODEKEY, T_REKEY, T_FOTA_RELAY, T_KEY_REQ,
                                          T_KEY_RESP, T_CHAN, T_CHSCAN, 0};
static const char *const TYPE_NAME[NTYPES] = {"hello", "lsa", "ctl", "cfgReq", "cfgData", "joinCmd", "removeCmd",
                                              "joinReq", "joinOffer", "joinChunk", "joinAck", "otaBegin", "otaData",
                                              "otaQuery", "otaState", "otaCommit", "route", "stop", "handover",
                                              "press", "fleet", "fleetTxt", "nodeKey", "rekey", "otaRelay", "keyReq",
                                              "keyResp", "chan", "chanScan", "-"};

struct Hdr {
    uint16_t magic;
    uint8_t ver;
    uint8_t type;
    uint32_t fleet_id;  // 0 in JOIN_REQ
    uint8_t src;        // sender number (0 = unconfigured)
    uint8_t dst;        // 0 = all
    uint8_t ttl;
    uint8_t flags;      // fleet frames: key version (phase 4 key rotation; 0 = the founding key)
    uint64_t seq;
} __attribute__((packed));
static_assert(sizeof(Hdr) == 20, "header");
static const size_t TAG = 16;
static const size_t MAXF = 250;  // ESP-NOW v1 payload limit (all frames but the fleet-update data fit)
static const size_t FOTA_CH = 1024;  // fleet update chunk (ESP-NOW v2 frame, 4 per flash sector)
static const size_t MAXF_BIG = 20 + 8 + FOTA_CH + 16;
static const int MAXS = 16;      // nodes tracked (design: <= 16 nodes)

struct Link {
    uint8_t num;
    int8_t rssi;  // dBm (EWMA)
    uint8_t dr;   // delivery ratio 0..255
} __attribute__((packed));

// node flags (HELLO, LSA, STATUS): bits 0-4 = safety live flags (LIVE_*), bit 5 = battery low
static const uint8_t NF_LIVE = 0x1F, NF_BATT_LOW = 0x20;

struct HelloP {
    uint16_t hseq;
    uint8_t role;    // bit0 = claims to be the master, bit1 = a phone/PC is on its AP or has a web session
    uint8_t state;   // safety state 0 BOOT 1 SAFE 2 ARMED 3 FAULT
    uint32_t up_ms;
    uint32_t cfg_ver;
    uint32_t cfg_crc;
    uint8_t master;  // number it considers master (0 = none)
    uint16_t sync_hseq;  // fleet time base: hseq of an earlier HELLO of this sender ...
    int64_t sync_us;     // ... and its fleet time (esp_timer + offset) when that frame had left the radio (send callback)
    uint32_t m_epoch;    // election (design section 6): the master claim it follows: epoch,
    uint16_t m_score;    // the claim's score (worst-case path ETX x 100, with penalties),
    uint16_t m_age;      // age of its freshest evidence that this master is alive (ms, 0xFFFF = none)
    uint16_t score;      // its own current score (display)
    uint8_t flags;       // NF_*
    uint8_t n;
    Link l[MAXS];
} __attribute__((packed));

struct LsaP {
    uint8_t origin;
    uint16_t lseq;
    uint32_t boot;   // origin's boot epoch (command freshness, replay after reboot)
    uint8_t state;   // origin's safety state (election penalty)
    uint8_t flags;   // NF_* (live lock)
    uint8_t n;
    Link l[MAXS];
} __attribute__((packed));

struct CtlP {
    int8_t lr_rx, lr_tx, hello;
    uint32_t revert_s;
    int8_t rxdrop;    // receive drop test: percent of received fleet frames discarded (-1 = unchanged)
    uint32_t rxmask;  // ... only from these sender numbers (bit n = #n, 0 = all)
} __attribute__((packed));

struct CfgReqP {
    uint32_t ver, crc;
} __attribute__((packed));

static const size_t CFG_CH = 180;
struct CfgDataP {
    uint32_t ver, crc;
    uint16_t total, off;
    uint8_t len;
    uint8_t d[CFG_CH];
} __attribute__((packed));

struct JoinCmdP {
    DeviceSerial sn;
    uint8_t keyfp[8];
    uint32_t epoch_s;
} __attribute__((packed));

struct RemoveCmdP {
    uint8_t num;
    uint16_t day;  // phase 6a: UTC day of the request (validity start of the rotated fleet certificate)
} __attribute__((packed));

struct JoinReqP {
    uint8_t pver;
    DeviceSerial sn;
    uint8_t pub[32];
} __attribute__((packed));

struct JoinOfferP {
    DeviceSerial target;
    uint8_t keyfp[8];  // fingerprint of the target's public key (the one the admin chose)
    uint8_t mpub[32];
    uint32_t join_id;
    uint8_t num;
    uint8_t nch;
    uint16_t total;
} __attribute__((packed));

static const size_t JCH = 180;
struct JoinChunkP {
    uint32_t join_id;
    uint8_t idx, nch, len;
    uint8_t ct[JCH + TAG];
} __attribute__((packed));

enum : uint8_t { JA_COLLECT = 1, JA_DONE = 2, JA_ERROR = 3 };
struct JoinAckP {
    uint32_t join_id;
    uint8_t status;
    uint32_t bits;
    uint8_t tag[TAG];
} __attribute__((packed));

// Fleet bundle (join): header + CfgBlob (cfg_len) + TLS certificate PEM + key PEM [+ FleetAccess (ver 2)].
struct BundleHdr {
    uint8_t ver;
    uint8_t rsv;
    uint16_t cfg_len, cert_len, key_len;
    FleetIdentity fleet;
    Settings set;
} __attribute__((packed));
static const size_t MAXB = 24 * JCH;  // 4320 B (a bundle is ~1.3 kB + 26 B per roster entry)

// ---------------------------------------------------------------------------------------------
// timing
// ---------------------------------------------------------------------------------------------
static const uint32_t HELLO_MS = 250, LSA_MS = 1000, JOINREQ_MS = 1000;
static const uint32_t PRESENT_MS = 3000;   // missing after 3 s without a HELLO (design section 8)
static const uint32_t ROW_MS = 8000;       // a link without a HELLO for 8 s is dropped from the rows
static const int DR_WIN = 32;              // 32 HELLO slots = 8 s
static const uint32_t CAND_MS = 30000;
static const uint32_t MESH_VALID_MS = 30000;  // a new firmware is confirmed after 30 s of mesh operation
static const uint32_t JOIN_TIMEOUT_MS = 25000;
// Above the web server (5: a TLS handshake or a PBKDF2 login takes 0.3-1 s of CPU and delayed the HELLOs
// by > 1 s at priority 4, measured), below the WiFi task (23) and the safety task (24). The mesh work per
// frame is tens of microseconds; the X25519 of a join (~150 ms) is the longest step.
static const UBaseType_t MESH_PRIO = 6;

// ---------------------------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------------------------
struct Node {
    bool used;
    uint8_t num;
    uint8_t mac[6];
    // direct HELLO reception
    bool heard;
    uint32_t first_ms, last_ms;
    uint16_t hhi;
    uint32_t hbits;
    uint32_t hrx, hmiss, boots;
    uint32_t epoch;  // sender's boot epoch (seq >> 32) of its last HELLO
    // phase 4
    uint32_t boot;            // its boot epoch (HELLO header or LSA), for command freshness
    uint32_t lsa_ms;          // last LSA of this origin (any path): alive for the election
    uint8_t lstate, lflags;   // safety state + NF_* flags (HELLO or LSA, the newer)
    uint32_t c_epoch;         // its master view (HELLO): epoch, claim score, evidence age
    uint16_t c_score, c_age, score_rep;
    bool peer;                // ESP-NOW unicast peer added (routed frames get MAC acks + retries)
    uint32_t key_fp;          // fingerprint of its node key as pinned here (0 = not yet)
    uint8_t kv;               // key version of its last frame
    uint16_t rx_hseq[4];  // receive times of its last HELLOs (fleet time base; the follow-up names the previous one)
    int64_t rx_us[4];
    uint8_t rx_i;
    uint32_t gap_max_ms, gaps_1s;  // HELLO reception gaps (max, count > 1 s)
    float rssi;
    bool present;
    // its last HELLO
    uint8_t role, state, master;
    uint32_t up_ms, cfg_ver, cfg_crc;
    // its rx row (from HELLO or LSA)
    uint8_t nrow;
    Link row[MAXS];
    uint32_t row_ms;
    bool lseq_ok;
    uint16_t lseq;
    // replay window
    bool rp_ok;
    uint64_t rp_hi, rp_win;
};

struct Cand {
    bool used;
    DeviceSerial sn;
    uint8_t pub[32];
    uint8_t mac[6];
    int8_t rssi;
    uint32_t first_ms, last_ms;
};

struct Heard {  // fleets heard (diagnostics, also in setup mode)
    bool used;
    uint32_t fleet_id;
    uint8_t src;
    int8_t rssi;
    uint32_t last_ms, frames;
};

struct Counters {
    uint32_t tx, tx_err, tx_cb_ok, tx_cb_fail, tx_bytes;
    uint32_t rx_qmax;  // 12h: most frames waiting in the receive queue
    uint32_t rx, rx_qdrop, rx_short, rx_magic, rx_fleet, rx_auth, rx_replay, rx_removed, rx_self, rx_bytes;
    uint32_t rx_type[NTYPES], tx_type[NTYPES];
    uint32_t lsa_relay, cfg_applied, cfg_req_tx;
    uint32_t air_us;              // estimated own airtime (sum)
    uint32_t busy_us;             // mesh task CPU time (sum)
    uint32_t loop_max_us;
    uint32_t hello_gap_max_ms, hello_gaps_500;   // own HELLO send interval: max, count > 500 ms
    uint32_t sched_gap_max_ms;                   // mesh task loop-to-loop gap (scheduling stalls)
    int last_tx_err;
    // phase 4
    uint32_t rx_kv, rx_oldboot, rx_lag, rx_testdrop, rx_stale;  // unknown key version, older sender boot,
                                                                // old key after the grace, drop test, stale cmd
    uint32_t rt_tx, rt_relay, rt_noroute, rt_drop, rt_ucast_fail;
    uint32_t flood_relay, join_limited, key_conflict, master_changes;
    // phase 6a: key catch-up
    uint32_t kreq_tx, kreq_rx, kreq_bad, kreq_removed, kreq_limited, kreq_nopin, kresp_tx, kresp_rx, kresp_bad;
};

struct RxQ {        // receive queue item (callback -> mesh task)
    int64_t t_us;  // esp_timer at the receive callback (fleet time base)
    uint8_t mac[6];
    int8_t rssi;
    uint16_t len;
    uint8_t d[MAXF];
};
struct RxQB {       // fleet-update data frames (own small queue)
    int64_t t_us;
    uint8_t mac[6];
    int8_t rssi;
    uint16_t len;
    uint8_t d[MAXF_BIG];
};
struct Rx {         // view on either
    int64_t t_us;
    uint8_t mac[6];
    int8_t rssi;
    uint16_t len;
    const uint8_t *d;
};

static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static QueueHandle_t s_q = nullptr;
static SemaphoreHandle_t s_json_mtx = nullptr;  // JSON builders (see Snap)
// Fleet-update buffers (~9 kB with the queue): allocated at the first fleet update and kept until the reboot
// that ends it (never freed: the receive callback may be using them), so normal operation keeps the heap
// for the TLS sessions.
struct FotaBufs {
    RxQB cb;                 // receive callback staging
    RxQB loop;               // mesh task copy
    uint8_t pt[MAXF_BIG];    // decrypted
    uint8_t tx[MAXF_BIG];    // sealed for sending
    uint8_t data[MAXF_BIG];  // FotaDataP being sent
};
static FotaBufs *volatile s_fb = nullptr;
static QueueHandle_t volatile s_qb = nullptr;
static bool fota_bufs(bool rx)  // mesh task; the receive queue only on receivers (the origin sends only)
{
    if (!s_fb) {
        FotaBufs *b = (FotaBufs *)calloc(1, sizeof(FotaBufs));
        if (!b) return false;
        s_fb = b;
    }
    if (rx && !s_qb) s_qb = xQueueCreate(3, sizeof(RxQB));
    return !rx || s_qb != nullptr;
}
static SemaphoreHandle_t s_mtx = nullptr;
static QueueHandle_t s_cmdq = nullptr;
static Node s_nodes[MAXS];
static Cand s_cand[8];
static Heard s_heard[8];
static Counters s_c;
static volatile bool s_started = false;
static TaskHandle_t s_task = nullptr;
static const char *s_disabled = "";
static bool s_cfgd = false;         // configured (member) at start
static uint8_t s_self = 0;          // own number
static uint32_t s_fleet_id = 0;
static uint32_t s_epoch = 0, s_ctr = 0;
static uint8_t s_mac3[3];           // low 3 bytes of the own AP MAC (in the nonce: two devices never share it)
static uint16_t s_hseq = 0, s_lseq = 0;
static uint8_t s_master = 0;        // current master (0 = none known); == s_self while this node claims it
// ---- master election (design section 6, phase 4) ----
// A claim = (epoch, score, number); the better claim has the higher epoch, then the lower score (worst-case
// path ETX x 100 incl. penalties, fixed when claimed), then the lower number. Every node follows the best
// claim whose master is alive (evidence: its own HELLO, or a neighbour's HELLO that follows the same claim
// and reports the age of its evidence: liveness spreads over the mesh like a time stamp, it never gets
// fresher on the way). No evidence for LOST_MS: lost -> re-election.
static const uint32_t LOST_MS = 1500, LISTEN_MS = 2000, CLAIM_STEP_MS = 500;
static const uint32_t TAKEOVER_MS = 20000, SETTLE_MS = 10000;
static uint32_t s_mepoch = 0;       // epoch of the claim followed
static uint16_t s_mscore = 0xFFFF;  // its score
static bool s_claim = false;        // this node is the master
static uint32_t s_mev_ms = 0;       // freshest evidence that the master is alive (local ms)
static uint32_t s_m_since = 0;      // when the current claim was adopted / made
static uint32_t s_epoch_max = 0;    // highest claim epoch seen
static uint32_t s_lost_ms = 0;      // master lost at (0 = not in an election)
static uint8_t s_lost_num = 0;
static uint32_t s_listen_until = 0;  // after boot: listen for claims before electing
static bool s_listening = true;      // (cleared once over: millis() wraps after 49 days)
static uint8_t s_chal = 0;          // takeover challenger (master only) and since when it is >= 25 % better
static uint32_t s_chal_since = 0;
static uint16_t s_score_self = 0xFFFF;
static uint32_t s_mchange_ms = 0;   // last master change (alarm "master changed")
static char s_mwhy[72] = "";        // why the current master is master (event text)
static bool s_live_defer_logged = false;
static bool s_unreach_logged = false;

// ---- keys (phase 4 rotation): current (TX), previous (RX: grace, then only to help a lagging member),
// pending new (received in a REKEY, TX switches at the announced fleet time). Heap: one GCM context each.
struct MKey {
    uint8_t kv;
    mbedtls_gcm_context g;
};
static MKey *s_kc = nullptr, *s_ko = nullptr, *s_kn = nullptr;
static uint32_t s_ko_until = 0;     // old key: STOP/REKEY grace until then (local ms) ...
static bool s_ko_grace = false;     // ... while this is set (cleared once over: millis() wrap)
static int64_t s_kn_switch_us = 0;     // pending key: TX switch at this local time (esp_timer)
static uint8_t s_kn_secret[32];        // pending key not stored yet (armed when it came): stored when possible
static bool s_kn_unstored = false;
// ---- phase 6a: fleet access record (WiFi password + TLS key seed), coordinated restart, pending password
static FleetAccess s_acc;               // own record (aid 0 = never rotated)
static KeyEnt s_ent, s_kn_ent;          // entitlement of the current / the pending key (kv 0xFF.. = none)
static bool s_ent_ok = false, s_kn_ent_ok = false, s_ent_unstored = false;
static FleetAccess s_acc_unst;          // a newer record received while armed: stored when possible
static bool s_acc_unstored = false;
static int64_t s_acc_reboot_us = 0;     // restart with the new WiFi password + certificate at this local time
// ---- receive drop test (meshctl rxdrop / rxmask): RAM only, reverts
static uint8_t s_rxdrop = 0;
static uint32_t s_rxmask = 0;
static int s_lr_rx = OFW_MESH_LR_RX, s_lr_tx = OFW_MESH_LR_TX, s_hello_on = 1;
static uint32_t s_revert_at = 0;
static int s_radio_err = 0;
static uint32_t s_t0_ms = 0;
static bool s_valid_marked = false;
static uint32_t s_cfg_ver = 0, s_cfg_crc = 0;   // own replicated config (recomputed every second)
static uint8_t s_upriv[32], s_upub[32];         // unconfigured: join key pair (this boot)
static char s_code[12] = "-";
static uint32_t s_rtc_crashes_seen = 0;

// ---- fleet time base (design section 7, first step) ----
// fleet time = the master's esp_timer. The master puts into every HELLO the hseq of an earlier HELLO and the
// time its send callback reported that frame as sent (a follow-up, so the queueing before the air does not
// count); a member pairs it with its own receive-callback time of the same HELLO: sample = master - local.
// Offset = median of the last 8 samples (2 s). Both stamps are taken at "frame over the air" (+ callback
// latency), so no propagation constant is needed. The 2-way method of section 7 comes with phase 4.
static portMUX_TYPE s_txmux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_txq_tags[16];        // per esp_now_send in order: 0 = other, 0x10000 | hseq = own HELLO
static uint32_t s_txq_w = 0, s_txq_r = 0;
static uint16_t s_hdone_hseq = 0;      // last own HELLO that left the radio, and when
static int64_t s_hdone_us = 0;
static bool s_hdone_ok = false;
static int64_t s_off_s[8];
static int s_off_n = 0, s_off_i = 0;
static int64_t s_offset_us = 0;        // fleet = local + offset (the one used: 2-way when valid, else 1-way)
static int64_t s_off1_us = 0;          // one-way (HELLO follow-up) median
static int64_t s_off_spread = 0;
// 2-way ping to the master (design section 7): every 2 s, median of 8
static int64_t s_off2_s[8], s_rtt_s[8], s_res_s[8];
static int s_off2_n = 0, s_off2_i = 0;
static int64_t s_off2_us = 0, s_rtt_us = 0, s_resid_us = 0;  // medians: offset, round trip, residual
static uint32_t s_off2_ms = 0, s_off2_samples = 0, s_ping_tx = 0;
static struct {
    uint16_t pid;
    int64_t t1, t2, t4;
    uint8_t master;
} s_pg;
struct TDone {  // send-callback times of tagged frames (PING t1 on members, PONG t3 on the master)
    uint32_t tag;
    int64_t t;
};
static TDone s_tdone[8];
static uint32_t s_tdone_w = 0;
static uint8_t s_sync_master = 0;
static uint32_t s_sync_ms = 0;
static uint32_t s_sync_samples = 0;
struct SyncRec {  // probe log: fleet time of the reception of other nodes' HELLOs (to compare nodes)
    uint8_t src;
    uint16_t hseq;
    int64_t fleet_us;
};
static SyncRec s_slog[32];
static int s_slog_i = 0;
// ---- module LED (GPIO8, active low) ----
static int s_led_boot_level = -1;      // GPIO8 input level before it was configured (diagnostics)
static bool s_led_ok = false, s_led_on = false;
static int64_t s_led_off_us = 0;       // local time to switch off
static int64_t s_led_next_us = 0;      // local time of the next flash
static uint32_t s_led_flashes = 0;
static volatile bool s_client = false;  // phone/PC on the AP or a web session (refreshed every 250 ms)
static int32_t s_led_late_max_us = 0;  // how late the flash edge came vs its target (local timer accuracy)

static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_crashes;
static const uint32_t RTC_MAGIC = 0x4D455348;  // "MESH"

struct Lock {
    Lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mtx); }
};

// commands from the web server to the mesh task
enum : uint8_t { MC_JOIN = 1, MC_REMOVE, MC_CTL, MC_CFG, MC_FOTA, MC_CMD, MC_REKEY, MC_BB, MC_CHEVAL };
struct MCmd {
    uint8_t type;
    DeviceSerial sn;
    uint8_t keyfp[8];
    uint32_t epoch_s;
    uint8_t num;     // MC_REMOVE: number; MC_CTL: target node (0 = every node); MC_CMD: target (0 = all)
    CtlP ctl;
    bool fleet;
    uint32_t rid;    // MC_CMD
    uint8_t kind, len;
    uint8_t d[150];  // MC_CMD: text, or binary cues
};

// join: master side
struct JoinM {
    bool active, commit_pending, got_ack;
    uint32_t id;
    DeviceSerial sn;
    uint8_t upub[32];
    uint8_t keyfp[8];
    uint8_t num;
    uint8_t mpub[32];
    uint8_t key[16];
    uint16_t total;
    uint8_t nch;
    uint32_t bits;
    uint32_t t_start, t_offer, t_burst;
    CfgBlob cfg2;
    uint8_t *buf;  // MAXB, allocated while a join runs
};
// join: new node side
struct JoinU {
    bool active, stored;
    uint32_t id;
    uint8_t num, nch;
    uint16_t total;
    uint32_t bits, fleet_id;
    uint8_t key[16];
    uint32_t t_start, t_ack, t_rx;
    uint8_t done_sent;
    uint8_t *buf;  // MAXB, allocated while an offer is being received
};
static JoinM *s_jm = nullptr;  // allocated for members
static JoinU *s_ju = nullptr;  // allocated for unconfigured nodes
static char s_join_msg[72] = "";

// cfg replication receive state
static struct {
    bool active;
    uint32_t ver, crc;
    uint16_t total;
    uint32_t bits;
    uint32_t t_ms;
    uint8_t buf[sizeof(CfgBlob)];
} s_crx;
static uint32_t s_cfg_req_ms = 0, s_cfg_send_ms = 0;
static bool s_cfg_apply_pending = false;
static CfgBlob s_cfg_pend;  // verified (CRC) received config waiting for cfg_step (NVS rules)
static bool s_removed_reset = false;
static uint8_t s_chan_boot_why = 0;  // phase 6b: CW_BOOT when the boot scan moved this node to the fleet
static uint32_t s_ev_join_ms = 0;  // phase 6b: master evaluates the fleet channel after a join (jm_commit)

// flood relay queue (LSA, STOP, HANDOVER, PRESS, FLEET, keys): a copy of the payload, sent again later
static const size_t MAXP = MAXF - sizeof(Hdr) - TAG;  // 214: largest fleet payload in a v1 frame
struct Relay {
    bool used;
    uint32_t due;
    uint8_t type, ttl, copies;
    uint8_t len;
    uint8_t d[MAXP];
};
static Relay s_relay[6];

// ---------------------------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------------------------
static inline uint32_t now_ms(void) { return millis(); }
static int type_idx(uint8_t t)
{
    for (int i = 0; i < NTYPES - 1; ++i)
        if (TYPE_LIST[i] == t) return i;
    return NTYPES - 1;
}
static int rng(void *, unsigned char *b, size_t n)
{
    esp_fill_random(b, n);
    return 0;
}

static bool hkdf16(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt, size_t salt_len, const char *info,
                   uint8_t out[16])
{
    return mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), salt, salt_len, ikm, ikm_len,
                        (const unsigned char *)info, strlen(info), out, 16) == 0;
}

static void keyfp(const uint8_t pub[32], uint8_t fp[8])
{
    uint8_t h[32];
    mbedtls_sha256(pub, 32, h, 0);
    memcpy(fp, h, 8);  // selection + offer use 64 bits; the join code shows the first 32
}

static void code_of(const uint8_t pub[32], char *out, size_t n)
{
    uint8_t fp[8];
    keyfp(pub, fp);
    snprintf(out, n, "%02x%02x-%02x%02x", fp[0], fp[1], fp[2], fp[3]);
}

// X25519 (RFC 7748 byte order, little endian) with mbedtls
static bool x25519_keygen(uint8_t priv[32], uint8_t pub[32])
{
    mbedtls_ecp_group g;
    mbedtls_mpi d;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&g);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&q);
    size_t ol = 0;
    bool ok = !mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_CURVE25519) && !mbedtls_ecp_gen_keypair(&g, &d, &q, rng, nullptr) &&
              !mbedtls_mpi_write_binary_le(&d, priv, 32) &&
              !mbedtls_ecp_point_write_binary(&g, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &ol, pub, 32) && ol == 32;
    mbedtls_ecp_point_free(&q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&g);
    return ok;
}

static bool x25519_shared(const uint8_t priv[32], const uint8_t peer[32], uint8_t out[32])
{
    mbedtls_ecp_group g;
    mbedtls_mpi d, z;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&g);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&q);
    bool ok = !mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_CURVE25519) && !mbedtls_mpi_read_binary_le(&d, priv, 32) &&
              !mbedtls_ecp_point_read_binary(&g, &q, peer, 32) && !mbedtls_ecdh_compute_shared(&g, &z, &q, &d, rng, nullptr) &&
              !mbedtls_mpi_write_binary_le(&z, out, 32);
    mbedtls_ecp_point_free(&q);
    mbedtls_mpi_free(&z);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&g);
    uint8_t acc = 0;
    for (int i = 0; i < 32; ++i) acc |= out[i];
    return ok && acc;  // all-zero = low-order point
}

// K_join = HKDF(X25519 secret, salt = new node pub || master pub)
static bool join_key(const uint8_t shared[32], const uint8_t upub[32], const uint8_t mpub[32], uint8_t key[16])
{
    uint8_t salt[64];
    memcpy(salt, upub, 32);
    memcpy(salt + 32, mpub, 32);
    return hkdf16(shared, 32, salt, 64, "ofw-join-v1", key);
}

static bool gcm_once(bool enc, const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
                     const uint8_t *in, size_t n, uint8_t *out, uint8_t *tag)
{
    uint8_t dummy[4] = {};  // tag-only use (n == 0): the hardware GCM port wants real buffers
    if (!n) {
        in = dummy;
        out = dummy;
    }
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    bool ok = !mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 128);
    if (ok) {
        ok = enc ? !mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, nonce, 12, aad, aad_len, in, out, TAG, tag)
                 : !mbedtls_gcm_auth_decrypt(&g, n, nonce, 12, aad, aad_len, tag, TAG, in, out);
    }
    mbedtls_gcm_free(&g);
    return ok;
}

static uint64_t next_seq(void) { return ((uint64_t)s_epoch << 32) | (uint64_t)(++s_ctr); }

static void hdr_fill(Hdr *h, uint8_t type, uint8_t dst, uint8_t ttl, uint32_t fleet)
{
    h->magic = MAGIC;
    h->ver = PROTO;
    h->type = type;
    h->fleet_id = fleet;
    h->src = s_self;
    h->dst = dst;
    h->ttl = ttl;
    h->flags = 0;
    h->seq = next_seq();
}

// Send-callback tags: class << 24 | number << 16 | 16-bit sequence. Class 1 = own HELLO (fleet time base),
// 2 = PING (2-way time, t1), 3 = PONG to member <number> (t3).
static const uint32_t TG_HELLO = 1u << 24, TG_PING = 2u << 24, TG_PONG = 3u << 24;
static void tx_raw(const uint8_t *buf, size_t n, uint8_t type, uint32_t tag = 0, const uint8_t *mac = nullptr)
{
    portENTER_CRITICAL(&s_txmux);
    uint32_t w = s_txq_w;
    s_txq_tags[w % 16] = tag;
    s_txq_w = w + 1;
    portEXIT_CRITICAL(&s_txmux);
    esp_err_t e = esp_now_send(mac ? mac : BCAST, buf, n);
    if (e != ESP_OK) {  // no callback will come for it
        portENTER_CRITICAL(&s_txmux);
        if (s_txq_w == w + 1) s_txq_w = w;
        portEXIT_CRITICAL(&s_txmux);
    }
    if (e == ESP_OK) {
        s_c.tx++;
        s_c.tx_bytes += n;
        s_c.tx_type[type_idx(type)]++;
        // airtime estimate: preamble + (payload + ~43 B MAC/vendor-IE/FCS overhead) at the TX rate
        s_c.air_us += s_lr_tx ? 1500 + (uint32_t)(n + 43) * 32 : 192 + (uint32_t)(n + 43) * 8;
    } else {
        s_c.tx_err++;
        s_c.last_tx_err = e;
    }
}

// Seal a fleet frame (K_mesh of key `k`, default: the current TX key) and send it (broadcast, or unicast to
// `mac`: ESP-NOW then acks and retries on the MAC layer).
static void tx_fleet(uint8_t type, uint8_t dst, uint8_t ttl, const void *pl, size_t n, uint32_t tag = 0,
                     const uint8_t *mac = nullptr, MKey *k = nullptr)
{
    bool big = type == T_FOTA_DATA;
    if (!k) k = s_kc;
    if (!s_cfgd || !k || n + sizeof(Hdr) + TAG > (big ? MAXF_BIG : MAXF) || (big && !s_fb)) return;
    static uint8_t sbuf[MAXF];  // mesh task only
    uint8_t *buf = big ? s_fb->tx : sbuf;
    Hdr *h = (Hdr *)buf;
    hdr_fill(h, type, dst, ttl, s_fleet_id);
    h->flags = k->kv;
    uint8_t nonce[12] = {s_self, s_mac3[0], s_mac3[1], s_mac3[2]};
    uint64_t sq = h->seq;
    memcpy(nonce + 4, &sq, 8);
    if (mbedtls_gcm_crypt_and_tag(&k->g, MBEDTLS_GCM_ENCRYPT, n, nonce, 12, buf, sizeof(Hdr), (const uint8_t *)pl,
                                  buf + sizeof(Hdr), TAG, buf + sizeof(Hdr) + n))
        return;
    tx_raw(buf, sizeof(Hdr) + n + TAG, type, tag, mac);
}

static void tx_plain(uint8_t type, uint32_t fleet, const void *pl, size_t n)
{
    uint8_t buf[MAXF];
    if (n + sizeof(Hdr) > MAXF) return;
    hdr_fill((Hdr *)buf, type, 0, 0, fleet);
    memcpy(buf + sizeof(Hdr), pl, n);
    tx_raw(buf, sizeof(Hdr) + n, type);
}

// ---- node table (caller holds s_mtx) ----
static Node *node_find(uint8_t num)
{
    for (auto &n : s_nodes)
        if (n.used && n.num == num) return &n;
    return nullptr;
}

static Node *node_get(uint8_t num)
{
    Node *n = node_find(num);
    if (n) return n;
    Node *victim = nullptr;
    for (auto &x : s_nodes)
        if (!x.used) {
            victim = &x;
            break;
        }
    if (!victim) {  // evict the longest-silent node that is not present
        for (auto &x : s_nodes)
            if (!x.present && (!victim || (int32_t)(x.last_ms - victim->last_ms) < 0)) victim = &x;
    }
    if (!victim) return nullptr;
    memset(victim, 0, sizeof(*victim));
    victim->used = true;
    victim->num = num;
    return victim;
}

static bool replay_check(const Node *n, uint64_t s)
{
    if (!n->rp_ok || s > n->rp_hi) return true;
    uint64_t back = n->rp_hi - s;
    return back < 64 && !(n->rp_win & (1ULL << back));
}

static void replay_commit(Node *n, uint64_t s)
{
    if (!n->rp_ok) {
        n->rp_ok = true;
        n->rp_hi = s;
        n->rp_win = 1;
    } else if (s > n->rp_hi) {
        uint64_t d = s - n->rp_hi;
        n->rp_win = d >= 64 ? 1 : (n->rp_win << d) | 1;
        n->rp_hi = s;
    } else {
        n->rp_win |= 1ULL << (n->rp_hi - s);
    }
}

// Delivery ratio of a neighbour's HELLOs over the last 8 s (0..1), from the sequence bitmap; slots after
// the last reception count as missed once 1.5 periods passed.
static float dr_of(const Node &n, uint32_t now)
{
    if (!n.heard) return 0;
    uint32_t since = now - n.last_ms;
    uint32_t k = since > HELLO_MS * 3 / 2 ? (since - HELLO_MS / 2) / HELLO_MS : 0;
    if (k >= (uint32_t)DR_WIN) return 0;
    uint32_t bits = n.hbits << k;
    uint32_t span = (now - n.first_ms) / HELLO_MS + 1;
    if (span > (uint32_t)DR_WIN) span = DR_WIN;
    uint32_t mask = span >= 32 ? 0xFFFFFFFFu : ((1u << span) - 1);
    float r = (float)__builtin_popcount(bits & mask) / (float)span;
    return r > 1 ? 1 : r;
}

static int own_row(Link *l, uint32_t now)  // caller holds s_mtx
{
    int n = 0;
    for (auto &x : s_nodes) {
        if (!x.used || !x.heard || now - x.last_ms > ROW_MS || n >= MAXS) continue;
        l[n].num = x.num;
        l[n].rssi = (int8_t)lroundf(x.rssi);
        l[n].dr = (uint8_t)lroundf(dr_of(x, now) * 255.0f);
        n++;
    }
    return n;
}

static bool num_removed(uint8_t num, const CfgBlob *c)
{
    for (int i = 0; i < c->n; ++i)
        if (c->e[i].num == num) return c->e[i].flags & ROSTER_REMOVED;
    return false;
}

static CfgBlob s_cfg;  // own config copy (mesh task), refreshed every second

static uint32_t cfg_crc_of(const CfgBlob *c) { return esp_rom_crc32_le(0, (const uint8_t *)c, cfg_wire_len(c)); }

static void cfg_refresh(void)
{
    if (!s_cfgd) return;
    CfgBlob c;
    if (!id_cfg_get(&c)) return;
    uint32_t crc = cfg_crc_of(&c);
    Lock lk;
    s_cfg = c;
    s_cfg_ver = c.cfg_ver;
    s_cfg_crc = crc;
}

static bool cfg_better(uint32_t ver, uint32_t crc) { return ver > s_cfg_ver || (ver == s_cfg_ver && crc > s_cfg_crc); }

// phase 4 (defined in the "election, routing, fleet" section below)
static bool rk_busy(void);  // a fleet key rotation runs or waits for its switch
static void consider_claim(uint8_t num, uint32_t ep, uint16_t sc, uint32_t ev_ms, uint32_t now);
static bool relay_add(uint8_t type, uint8_t ttl, const void *pl, size_t len, uint32_t due, uint8_t copies);
static uint8_t own_flags(void);

// ---------------------------------------------------------------------------------------------
// radio
// ---------------------------------------------------------------------------------------------
static void radio_apply(void)
{
    uint8_t proto = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | (s_lr_rx ? WIFI_PROTOCOL_LR : 0);
    uint8_t cur = 0;
    if (esp_wifi_get_protocol(WIFI_IF_AP, &cur) != ESP_OK || cur != proto) {
        esp_err_t e = esp_wifi_set_protocol(WIFI_IF_AP, proto);
        if (e != ESP_OK) s_radio_err = e;
    }
    esp_now_rate_config_t rc = {};
    rc.phymode = s_lr_tx ? WIFI_PHY_MODE_LR : WIFI_PHY_MODE_11B;
    rc.rate = s_lr_tx ? WIFI_PHY_RATE_LORA_250K : WIFI_PHY_RATE_1M_L;
    esp_err_t e = esp_now_set_peer_rate_config(BCAST, &rc);
    if (e != ESP_OK) s_radio_err = e;
    model_event("mesh radio: LR receive %s, TX %s%s", s_lr_rx ? "on" : "off", s_lr_tx ? "LR 250 kbit/s" : "11b 1 Mbit/s",
                s_radio_err ? " (error)" : "");
}

// ---------------------------------------------------------------------------------------------
// ESP-NOW callbacks: queue only
// ---------------------------------------------------------------------------------------------
static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (len < (int)sizeof(Hdr) || len > (int)MAXF_BIG || (len > (int)MAXF && data[3] != T_FOTA_DATA)) {
        s_c.rx_short++;
        return;
    }
    if (((const Hdr *)data)->magic != MAGIC || data[2] != PROTO) {
        s_c.rx_magic++;
        return;
    }
    if (data[3] == T_FOTA_DATA) {
        if (!s_fb || !s_qb) return;  // no fleet update running here
        RxQB &b = s_fb->cb;  // the WiFi task calls this callback, one frame at a time
        b.t_us = esp_timer_get_time();
        memcpy(b.mac, info->src_addr, 6);
        b.rssi = info->rx_ctrl ? (int8_t)info->rx_ctrl->rssi : 0;
        b.len = (uint16_t)len;
        memcpy(b.d, data, len);
        if (xQueueSend(s_qb, &b, 0) != pdTRUE) s_c.rx_qdrop++;
        return;
    }
    static RxQ r;
    r.t_us = esp_timer_get_time();
    memcpy(r.mac, info->src_addr, 6);
    r.rssi = info->rx_ctrl ? (int8_t)info->rx_ctrl->rssi : 0;
    r.len = (uint16_t)len;
    memcpy(r.d, data, len);
    // A STOP goes to the front of the queue (review 2026-11-29: a burst of other frames must not hold it back); on a full
    // queue the oldest frame makes room for it.
    if (data[3] == T_STOP) {
        if (xQueueSendToFront(s_q, &r, 0) != pdTRUE) {
            static RxQ junk;
            xQueueReceive(s_q, &junk, 0);
            s_c.rx_qdrop++;
            if (xQueueSendToFront(s_q, &r, 0) != pdTRUE) s_c.rx_qdrop++;
        }
    } else if (xQueueSend(s_q, &r, 0) != pdTRUE) {
        s_c.rx_qdrop++;
    }
    UBaseType_t qw = uxQueueMessagesWaiting(s_q);  // 12h: deepest the receive queue got (sizing; STOP frames included)
    if (qw > s_c.rx_qmax) s_c.rx_qmax = qw;
}

static void on_sent(const esp_now_send_info_t *, esp_now_send_status_t st)
{
    int64_t t = esp_timer_get_time();
    portENTER_CRITICAL(&s_txmux);
    if (s_txq_r != s_txq_w) {
        uint32_t tag = s_txq_tags[s_txq_r % 16];
        s_txq_r++;
        if ((tag >> 24) == 1 && st == ESP_NOW_SEND_SUCCESS) {
            s_hdone_hseq = (uint16_t)tag;
            s_hdone_us = t;
            s_hdone_ok = true;
        } else if ((tag >> 24) >= 2 && st == ESP_NOW_SEND_SUCCESS) {
            TDone &d = s_tdone[s_tdone_w % 8];
            d.tag = tag;
            d.t = t;
            s_tdone_w++;
        }
    }
    portEXIT_CRITICAL(&s_txmux);
    if (st == ESP_NOW_SEND_SUCCESS) {
        s_c.tx_cb_ok++;
    } else {
        s_c.tx_cb_fail++;
    }
}

// ---------------------------------------------------------------------------------------------
// HELLO / LSA
// ---------------------------------------------------------------------------------------------
static bool s_batt_low = false;  // resting VSYS 2.0 .. 4.6 V (a node without VSYS is not "low")
static uint8_t own_flags(void) { return (safety_live_flags() & NF_LIVE) | (s_batt_low ? NF_BATT_LOW : 0); }

static void send_hello(uint32_t now)
{
    static uint32_t last = 0;
    if (last) {
        uint32_t g = now - last;
        if (g > s_c.hello_gap_max_ms) s_c.hello_gap_max_ms = g;
        if (g > 500) s_c.hello_gaps_500++;
    }
    last = now;
    HelloP p = {};
    uint8_t st = safety_state_now();
    {
        Lock lk;
        p.n = own_row(p.l, now);
        p.master = s_master;
    }
    p.hseq = ++s_hseq;
    portENTER_CRITICAL(&s_txmux);
    if (s_hdone_ok) {
        // in fleet time (= local on the first master): a new master continues the old fleet time base
        p.sync_hseq = s_hdone_hseq;
        p.sync_us = s_hdone_us + s_offset_us;
    }
    portEXIT_CRITICAL(&s_txmux);
    p.role = (s_claim ? 1 : 0) | (s_client ? 2 : 0);
    p.state = st;
    p.up_ms = now;
    p.cfg_ver = s_cfg_ver;
    p.cfg_crc = s_cfg_crc;
    p.m_epoch = s_mepoch;
    p.m_score = s_mscore;
    p.m_age = s_claim ? 0 : (s_master && now - s_mev_ms < 0xFFFF) ? (uint16_t)(now - s_mev_ms) : 0xFFFF;
    p.score = s_score_self;
    p.flags = own_flags();
    tx_fleet(T_HELLO, 0, 0, &p, offsetof(HelloP, l) + p.n * sizeof(Link), TG_HELLO | p.hseq);
}

static int64_t fleet_us(int64_t local_us) { return local_us + s_offset_us; }
// Fleet time for other tasks (black box records): the mesh task publishes the offset every 250 ms.
static portMUX_TYPE s_pub_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_pub_off = 0;
static bool s_pub_sync = false;

static bool two_way_ok(uint32_t now) { return s_off2_n >= 3 && s_pg.master == s_master && now - s_off2_ms < 10000; }
static double s_skew = 0;                 // 2-way fit: d(offset) / d(local time) (clock rate difference)
static int64_t s_fit_t = 0, s_fit_a = 0;  // ... through (s_fit_t, s_fit_a)
static int64_t s_o2_t[8];                 // local time of each 2-way sample
static int64_t off2_at(int64_t local) { return s_fit_a + (int64_t)(s_skew * (double)(local - s_fit_t)); }

static bool synced(uint32_t now)
{
    if (!s_cfgd || !s_master) return false;
    if (s_claim) return true;  // the master is the time reference
    return (s_sync_master == s_master && s_off_n >= 4 && now - s_sync_ms < 3000) || two_way_ok(now);
}

static void pub_time(uint32_t now)
{
    bool sy = synced(now);
    portENTER_CRITICAL(&s_pub_mux);
    s_pub_off = s_offset_us;
    s_pub_sync = sy;
    portEXIT_CRITICAL(&s_pub_mux);
}

// The offset used: the 2-way median (design section 7) while valid, else the one-way HELLO follow-up.
static bool s_offset_valid = false;  // this node has had a fleet time base since boot (master or synced follower)
static void offset_select(uint32_t now)
{
    if (s_claim) {
        s_offset_valid = true;
        return;
    }  // the master is the reference: its offset stays as it was when it took over
    if (two_way_ok(now)) {
        s_offset_us = off2_at(esp_timer_get_time());
        s_offset_valid = true;
    } else if (s_master && s_sync_master == s_master && s_off_n >= 4 && now - s_sync_ms < 3000) {
        s_offset_us = s_off1_us;
        s_offset_valid = true;
    }
    // else: no master, or no samples from the current one yet: hold the last offset. A lost master no longer
    // disarms (field policy), so a running or pending cue list must not see the fleet clock jump to an old
    // master's or a stale one-way value (review 2026-12-08 #1); the new master continues the same time base.
}

// HELLO of node n (caller holds s_mtx): remember its receive time; from the master: an offset sample.
static void sync_on_hello(Node *n, const HelloP &p, int64_t rx_us, uint32_t now)
{
    n->rx_hseq[n->rx_i] = p.hseq;
    n->rx_us[n->rx_i] = rx_us;
    n->rx_i = (n->rx_i + 1) % 4;
    if (n->num != s_master) {
        SyncRec &r = s_slog[s_slog_i];
        r.src = n->num;
        r.hseq = p.hseq;
        r.fleet_us = fleet_us(rx_us);
        s_slog_i = (s_slog_i + 1) % 32;
    }
    if (n->num != s_master || s_master == s_self || !p.sync_us) return;
    if (s_sync_master != n->num) {  // new master: start over
        s_sync_master = n->num;
        s_off_n = 0;
        s_off_i = 0;
    }
    for (int i = 0; i < 4; ++i)
        if (n->rx_hseq[i] == p.sync_hseq && n->rx_us[i]) {
            int64_t smp = p.sync_us - n->rx_us[i];
            s_off_s[s_off_i] = smp;
            s_off_i = (s_off_i + 1) % 8;
            if (s_off_n < 8) s_off_n++;
            int64_t t[8];
            memcpy(t, s_off_s, sizeof(t));
            for (int a = 1; a < s_off_n; ++a) {  // median
                int64_t x = t[a];
                int b = a - 1;
                while (b >= 0 && t[b] > x) {
                    t[b + 1] = t[b];
                    b--;
                }
                t[b + 1] = x;
            }
            s_off1_us = t[s_off_n / 2];
            s_off_spread = t[s_off_n - 1] - t[0];
            s_sync_ms = now;
            s_sync_samples++;
            offset_select(now);
            break;
        }
}

// ---- module LED: 50 ms flash at every fleet-time multiple of 2 s when synced, else 4 Hz ----
static const int64_t LED_PERIOD_US = 2000000, LED_ON_US = 50000, LED_FAST_US = 125000;

static void led_set(bool on)
{
    if (!s_led_ok) return;
    gpio_set_level((gpio_num_t)PIN_MODULE_LED, on ? 0 : 1);  // active low
    s_led_on = on;
}

// Synced pattern on the fleet-time grid (period 2 s): flash at +0 on every node; +250 ms on the master;
// +500 ms on a node with a client (phone/PC on its AP or a web session). All nodes in step.
static const int64_t LED_MASTER_US = 250000, LED_CLIENT_US = 500000;
static void led_plan(int64_t now_local, uint32_t now)
{
    if (synced(now)) {
        int64_t f = fleet_us(now_local);
        int64_t base = (f / LED_PERIOD_US) * LED_PERIOD_US;
        int64_t next = base + LED_PERIOD_US;
        if (s_master == s_self && base + LED_MASTER_US > f && base + LED_MASTER_US < next) next = base + LED_MASTER_US;
        if (s_client && base + LED_CLIENT_US > f && base + LED_CLIENT_US < next) next = base + LED_CLIENT_US;
        s_led_next_us = next - s_offset_us;
    } else {
        s_led_next_us = (now_local / (2 * LED_FAST_US) + 1) * (2 * LED_FAST_US);
    }
}

// mesh task: returns the ms the task may sleep before the next LED edge
static uint32_t led_step(uint32_t now)
{
    if (!s_led_ok) return 10;
    int64_t t = esp_timer_get_time();
    if (led_identify_active()) {  // phase 7: identify = 10 Hz flicker (distinct from the 4 Hz "not synced")
        bool on = ((t / 50000) & 1) == 0;
        if (on != s_led_on) led_set(on);
        s_led_off_us = 0;
        s_led_next_us = 0;
        return (uint32_t)(50 - (t / 1000) % 50);
    }
    if (s_led_on && t >= s_led_off_us) led_set(false);
    if (!s_led_on) led_plan(t, now);  // follows the current offset until the edge
    int64_t d = s_led_next_us - t;
    if (d <= 2000) {  // close: wait the last microseconds here, then switch exactly
        if (d > 0) esp_rom_delay_us((uint32_t)d);
        int64_t t1 = esp_timer_get_time();
        led_set(true);
        int32_t late = (int32_t)(t1 - s_led_next_us);
        if (late > s_led_late_max_us) s_led_late_max_us = late;
        s_led_flashes++;
        bool sy = synced(now);
        s_led_off_us = t1 + (sy ? LED_ON_US : LED_FAST_US);
        led_plan(t1 + 1000, now);
        t = t1;
    }
    int64_t w = s_led_next_us - t - 2000;
    if (s_led_on && s_led_off_us - t < w) w = s_led_off_us - t;
    if (w < 0) w = 0;
    return w > 10000 ? 10 : (uint32_t)(w / 1000);
}

static void led_init(void)
{
    gpio_reset_pin((gpio_num_t)PIN_MODULE_LED);  // input, no pulls
    gpio_set_direction((gpio_num_t)PIN_MODULE_LED, GPIO_MODE_INPUT);
    s_led_boot_level = gpio_get_level((gpio_num_t)PIN_MODULE_LED);
    gpio_set_level((gpio_num_t)PIN_MODULE_LED, 1);  // level first (off), then the output: no low glitch
    s_led_ok = gpio_set_direction((gpio_num_t)PIN_MODULE_LED, GPIO_MODE_OUTPUT) == ESP_OK;
}

static void send_lsa(uint32_t now)
{
    LsaP p = {};
    {
        Lock lk;
        p.n = own_row(p.l, now);
    }
    p.origin = s_self;
    p.lseq = ++s_lseq;
    p.boot = s_epoch;
    p.state = safety_state_now();
    p.flags = own_flags();
    tx_fleet(T_LSA, 0, 3, &p, offsetof(LsaP, l) + p.n * sizeof(Link));
}

static void sync_on_hello(Node *n, const HelloP &p, int64_t rx_us, uint32_t now);
static void on_hello(Node *n, const Rx &r, const uint8_t *pl, size_t len, uint32_t now, uint32_t epoch)
{
    if (len < offsetof(HelloP, l)) return;
    HelloP p = {};
    memcpy(&p, pl, len > sizeof(p) ? sizeof(p) : len);
    if (p.n > MAXS || len != offsetof(HelloP, l) + p.n * sizeof(Link)) return;
    memcpy(n->mac, r.mac, 6);
    // a new boot epoch = the sender rebooted (also two quick resets in a row, where the uptime did not go
    // back by much; its HELLO sequence then starts at a new random value)
    bool rebooted = n->heard && (epoch != n->epoch || p.up_ms + 1000 < n->up_ms);
    n->epoch = epoch;
    if (!n->heard || rebooted) {
        if (rebooted) {
            n->boots++;
            model_event("mesh: node #%u rebooted", n->num);
        }
        n->heard = true;
        n->first_ms = now;
        n->hhi = p.hseq;
        n->hbits = 1;
        n->rssi = r.rssi;
    } else {
        uint16_t d = (uint16_t)(p.hseq - n->hhi);
        if (d == 0) {
            // duplicate
        } else if (d < 0x8000) {
            if (d > 1000) {
                n->hbits = 1;
                n->first_ms = now;
            } else {
                n->hbits = d >= 32 ? 1 : (n->hbits << d) | 1;
                n->hmiss += d - 1;
            }
            n->hhi = p.hseq;
        } else {
            uint16_t back = (uint16_t)(n->hhi - p.hseq);
            if (back < 32) {
                n->hbits |= 1u << back;
            } else {  // far behind: the sequence restarted, resynchronise
                n->hhi = p.hseq;
                n->hbits = 1;
                n->first_ms = now;
            }
        }
        n->rssi += (r.rssi - n->rssi) * 0.125f;
    }
    if (n->hrx) {
        uint32_t g = now - n->last_ms;
        if (g > n->gap_max_ms) n->gap_max_ms = g;
        if (g > 1000) n->gaps_1s++;
    }
    n->hrx++;
    n->last_ms = now;
    n->role = p.role;
    n->state = p.state;
    n->master = p.master;
    n->boot = epoch;
    n->lstate = p.state;
    n->lflags = p.flags;
    n->c_epoch = p.m_epoch;
    n->c_score = p.m_score;
    n->c_age = p.m_age;
    n->score_rep = p.score;
    n->up_ms = p.up_ms;
    n->cfg_ver = p.cfg_ver;
    n->cfg_crc = p.cfg_crc;
    n->nrow = p.n;
    memcpy(n->row, p.l, p.n * sizeof(Link));
    n->row_ms = now;
    sync_on_hello(n, p, r.t_us, now);
    // election: its claim (it is the master) or the claim it follows, with the age of its evidence
    if (p.role & 1) {
        consider_claim(n->num, p.m_epoch, p.m_score, now, now);
    } else if (p.master && p.m_age < LOST_MS) {
        consider_claim(p.master, p.m_epoch, p.m_score, now - p.m_age, now);
    }
}

static void on_lsa(const Hdr &h, const uint8_t *pl, size_t len, uint32_t now)
{
    if (len < offsetof(LsaP, l)) return;
    LsaP p = {};
    memcpy(&p, pl, len > sizeof(p) ? sizeof(p) : len);
    if (p.n > MAXS || len != offsetof(LsaP, l) + p.n * sizeof(Link) || p.origin == s_self || !p.origin) return;
    Node *o = node_get(p.origin);
    if (!o) return;
    uint16_t d = (uint16_t)(p.lseq - o->lseq);
    bool fresh = !o->lseq_ok || (d != 0 && d < 0x8000) || now - o->row_ms > 10000;
    if (!fresh) return;
    o->lseq_ok = true;
    o->lseq = p.lseq;
    o->nrow = p.n;
    memcpy(o->row, p.l, p.n * sizeof(Link));
    o->row_ms = now;
    o->lsa_ms = now;
    o->boot = p.boot;
    if (!o->present || now - o->last_ms > 500) {  // a direct HELLO is newer: keep it
        o->lstate = p.state;
        o->lflags = p.flags;
    }
    if (h.ttl > 1) {  // flood on (jittered, the origin + lseq de-duplicate)
        relay_add(T_LSA, h.ttl - 1, pl, len, now + 5 + esp_random() % 35, 1);
        s_c.lsa_relay++;
    }
}

// Flood relay: `copies` sends, the first at `due`, then 3..10 ms apart.
static bool relay_add(uint8_t type, uint8_t ttl, const void *pl, size_t len, uint32_t due, uint8_t copies)
{
    if (len > MAXP) return false;
    Relay *ev = nullptr;  // a STOP takes the slot of another flood if the queue is full (STOP always wins)
    if (type == T_STOP) {
        bool free_slot = false;
        for (auto &rl : s_relay) free_slot |= !rl.used;
        if (!free_slot)
            for (auto &rl : s_relay)
                if (rl.type != T_STOP) ev = &rl;
        if (ev) ev->used = false;
    }
    for (auto &rl : s_relay)
        if (!rl.used) {
            rl.used = true;
            rl.due = due;
            rl.type = type;
            rl.ttl = ttl;
            rl.copies = copies;
            rl.len = (uint8_t)len;
            memcpy(rl.d, pl, len);
            return true;
        }
    return false;
}

static void relay_step(uint32_t now)
{
    for (auto &rl : s_relay)
        if (rl.used && (int32_t)(now - rl.due) >= 0) {
            tx_fleet(rl.type, 0, rl.ttl, rl.d, rl.len);
            if (rl.type != T_LSA) s_c.flood_relay++;
            if (--rl.copies) {
                rl.due = now + 3 + esp_random() % 8;
            } else {
                rl.used = false;
            }
        }
}

static void presence_step(uint32_t now)
{
    s_client = net_clients() > 0 || net_has_session();
    Lock lk;
    for (auto &x : s_nodes) {
        if (!x.used || !x.heard) continue;
        bool p = now - x.last_ms < PRESENT_MS;
        if (p != x.present) {
            x.present = p;
            if (p) {
                model_event("mesh: node #%u present (RSSI %d)", x.num, (int)x.rssi);
            } else {
                model_event("mesh: node #%u missing", x.num);
            }
        }
        if (now - x.row_ms > 3 * ROW_MS) x.nrow = 0;  // stale row
    }
}

// ---------------------------------------------------------------------------------------------
// replicated config
// ---------------------------------------------------------------------------------------------
static void cfg_send(void)
{
    CfgBlob c;
    uint32_t crc;
    {
        Lock lk;
        c = s_cfg;
        crc = s_cfg_crc;
    }
    size_t total = cfg_wire_len(&c);
    for (size_t off = 0; off < total; off += CFG_CH) {
        CfgDataP p = {};
        p.ver = c.cfg_ver;
        p.crc = crc;
        p.total = total;
        p.off = off;
        p.len = total - off > CFG_CH ? CFG_CH : total - off;
        memcpy(p.d, (const uint8_t *)&c + off, p.len);
        tx_fleet(T_CFG_DATA, 0, 0, &p, offsetof(CfgDataP, d) + p.len);
        vTaskDelay(pdMS_TO_TICKS(3));
    }
}

static void on_cfg_data(const uint8_t *pl, size_t len, uint32_t now)
{
    // one verified config at a time; none while a key rotation runs (the removed node still has the old key)
    if (len < offsetof(CfgDataP, d) || s_cfg_apply_pending || rk_busy()) return;
    CfgDataP p = {};
    memcpy(&p, pl, len > sizeof(p) ? sizeof(p) : len);
    if (len != offsetof(CfgDataP, d) + p.len || !cfg_better(p.ver, p.crc) || p.total > sizeof(CfgBlob) ||
        p.off + p.len > p.total || p.off % CFG_CH)
        return;
    if (!s_crx.active || s_crx.ver != p.ver || s_crx.crc != p.crc) {
        if (s_crx.active && !cfg_better(p.ver, p.crc)) return;
        memset(&s_crx, 0, sizeof(s_crx));
        s_crx.active = true;
        s_crx.ver = p.ver;
        s_crx.crc = p.crc;
        s_crx.total = p.total;
    }
    if (p.total != s_crx.total) return;
    memcpy(s_crx.buf + p.off, p.d, p.len);
    s_crx.bits |= 1u << (p.off / CFG_CH);
    s_crx.t_ms = now;
    int nch = (s_crx.total + CFG_CH - 1) / CFG_CH;
    if (s_crx.bits == (nch >= 32 ? 0xFFFFFFFFu : (1u << nch) - 1)) {
        const CfgBlob *c = (const CfgBlob *)s_crx.buf;
        if (esp_rom_crc32_le(0, s_crx.buf, s_crx.total) == s_crx.crc && id_cfg_check(c, s_crx.total) &&
            c->cfg_ver == s_crx.ver) {
            memset(&s_cfg_pend, 0, sizeof(s_cfg_pend));
            memcpy(&s_cfg_pend, s_crx.buf, s_crx.total);
            s_cfg_apply_pending = true;  // merged by cfg_step (NVS rules)
        }
        s_crx.active = false;
    }
}

static void factory_reset_removed(void)
{
    if (!safety_nvs_begin()) return;  // armed: later
    model_event("mesh: REMOVED from the fleet: factory reset, back to setup mode");
    id_factory_reset();
    safety_nvs_end();
    s_removed_reset = true;
    safety_request_reboot(1000, "removed from the fleet");
}

static void cfg_step(uint32_t now)
{
    if (!s_cfgd || s_removed_reset) return;
    if (s_cfg_apply_pending && safety_nvs_begin()) {  // armed: later (the verified copy waits)
        CfgBlob old;
        bool had = id_cfg_get(&old);
        int r = id_cfg_merge(&s_cfg_pend);
        safety_nvs_end();
        s_cfg_apply_pending = false;
        if (r > 0) {
            s_c.cfg_applied++;
            cfg_refresh();
            model_event("mesh: fleet config v%lu adopted (%u roster entries)", (unsigned long)s_cfg_ver, s_cfg.n);
            // a password change elsewhere in the fleet ends the web sessions here too
            if (had && memcmp(old.pw_hash, s_cfg.pw_hash, sizeof(old.pw_hash))) net_revoke_sessions();
        }
    }
    // own entry removed -> factory reset
    {
        bool removed = false;
        {
            Lock lk;
            removed = num_removed(s_self, &s_cfg);
        }
        if (removed) {
            factory_reset_removed();
            return;
        }
    }
    if (s_crx.active && now - s_crx.t_ms > 2000) s_crx.active = false;
    // pull a better config from a present neighbour
    if (s_crx.active || now - s_cfg_req_ms < 1000) return;
    uint8_t best = 0;
    uint32_t bv = s_cfg_ver, bc = s_cfg_crc;
    {
        Lock lk;
        for (auto &x : s_nodes)
            if (x.used && x.present && (x.cfg_ver > bv || (x.cfg_ver == bv && x.cfg_crc > bc))) {
                best = x.num;
                bv = x.cfg_ver;
                bc = x.cfg_crc;
            }
    }
    if (!best) return;
    CfgReqP q = {bv, bc};
    tx_fleet(T_CFG_REQ, best, 0, &q, sizeof(q));
    s_c.cfg_req_tx++;
    s_cfg_req_ms = now;
}

// ---------------------------------------------------------------------------------------------
// join: master side
// ---------------------------------------------------------------------------------------------
static void jbuf_free(uint8_t **b)
{
    if (*b) {
        memset(*b, 0, MAXB);
        free(*b);
        *b = nullptr;
    }
}

static void jm_fail(const char *why)
{
    snprintf(s_join_msg, sizeof(s_join_msg), "join of #%u failed: %s", s_jm->num, why);
    model_event("mesh: %s", s_join_msg);
    s_jm->active = false;
    s_jm->commit_pending = false;
    memset(s_jm->key, 0, sizeof(s_jm->key));
    jbuf_free(&s_jm->buf);
}

static void jm_start(const MCmd &m)
{
    char nm[16];
    snprintf(nm, sizeof(nm), "node-%02X%02X", m.sn.chipid[4], m.sn.chipid[5]);
    if (!s_jm) s_jm = (JoinM *)calloc(1, sizeof(JoinM));  // only while a join runs (heap for the TLS sessions)
    if (!s_jm) {
        model_event("mesh: join of %s: out of memory", nm);
        return;
    }
    if (s_jm->active) {
        model_event("mesh: join of %s refused: another join runs", nm);
        return;
    }
    if (!s_master || rk_busy()) {
        snprintf(s_join_msg, sizeof(s_join_msg), "join of %s refused: %s", nm, s_master ? "key rotation runs" : "no master");
        model_event("mesh: %s", s_join_msg);
        return;
    }
    if (!s_claim) {  // forward to the master (three times: broadcast frames have no MAC retries)
        JoinCmdP p = {};
        p.sn = m.sn;
        memcpy(p.keyfp, m.keyfp, 8);
        p.epoch_s = m.epoch_s;
        for (int i = 0; i < 3; ++i) {
            tx_fleet(T_JOIN_CMD, s_master, 0, &p, sizeof(p));
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        snprintf(s_join_msg, sizeof(s_join_msg), "join of %s forwarded to master #%u", nm, s_master);
        model_event("mesh: %s", s_join_msg);
        return;
    }
    // candidate with this serial + key, not ambiguous
    const Cand *cand = nullptr;
    int seen = 0;
    uint32_t now = now_ms();
    {
        Lock lk;
        for (auto &c : s_cand)
            if (c.used && id_sn_same(&c.sn, &m.sn) && now - c.last_ms < 5000) {
                seen++;
                uint8_t fp[8];
                keyfp(c.pub, fp);
                if (!memcmp(fp, m.keyfp, 8)) cand = &c;
            }
        if (!cand || seen != 1) {
            snprintf(s_join_msg, sizeof(s_join_msg), "join of %s refused: %s", nm,
                     !cand ? "not heard by the master" : "two keys for one serial");
            model_event("mesh: %s", s_join_msg);
            return;
        }
        memcpy(s_jm->upub, cand->pub, 32);
        s_jm->sn = cand->sn;
    }
    CfgBlob cur;
    if (!id_cfg_get(&cur)) return;
    for (int i = 0; i < cur.n; ++i)
        if (id_sn_same(&cur.e[i].sn, &m.sn) && !(cur.e[i].flags & ROSTER_REMOVED)) {
            snprintf(s_join_msg, sizeof(s_join_msg), "join of %s refused: already member #%u", nm, cur.e[i].num);
            model_event("mesh: %s", s_join_msg);
            return;
        }
    if (cur.next_num > 99 || cur.n >= ROSTER_MAX) {
        snprintf(s_join_msg, sizeof(s_join_msg), "join of %s refused: roster full", nm);
        model_event("mesh: %s", s_join_msg);
        return;
    }
    JoinM &j = *s_jm;
    uint8_t mpriv[32], shared[32];
    bool ok = x25519_keygen(mpriv, j.mpub) && x25519_shared(mpriv, j.upub, shared) && join_key(shared, j.upub, j.mpub, j.key);
    memset(mpriv, 0, 32);
    memset(shared, 0, 32);
    if (!ok) {
        model_event("mesh: join of %s: key agreement failed", nm);
        return;
    }
    j.num = cur.next_num;
    memcpy(j.keyfp, m.keyfp, 8);
    // the config the new node gets (and this master commits when the new node confirms)
    j.cfg2 = cur;
    RosterEntry &e = j.cfg2.e[j.cfg2.n++];
    memset(&e, 0, sizeof(e));
    e.num = j.num;
    e.sn = j.sn;
    e.joined = m.epoch_s;
    j.cfg2.next_num = j.num + 1;
    j.cfg2.cfg_ver = cur.cfg_ver + 1;
    // bundle
    const char *cert = nullptr, *key = nullptr;
    size_t cl = 0, kl = 0;
    net_tls_pem(&cert, &cl, &key, &kl);
    BundleHdr bh = {};
    bh.ver = 2;  // phase 6a: + the access record (seed of the WiFi password + TLS key)
    bh.rsv = s_kc ? s_kc->kv : 0;  // fleet key version
    bh.cfg_len = cfg_wire_len(&j.cfg2);
    bh.cert_len = cl;
    bh.key_len = kl;
    bh.fleet = *id_fleet();
    bh.fleet.node_num = j.num;
    bh.fleet.cfg_ver = j.cfg2.cfg_ver;
    bh.set = *id_settings();
    snprintf(bh.set.name, sizeof(bh.set.name), "%s", nm);
    size_t total = sizeof(bh) + bh.cfg_len + cl + kl + sizeof(FleetAccess) + sizeof(KeyEnt);
    if (!cert || !key || total > MAXB) {
        memset(&bh, 0, sizeof(bh));
        model_event("mesh: join of %s: bundle too large / no TLS material", nm);
        return;
    }
    if (!j.buf) j.buf = (uint8_t *)malloc(MAXB);
    if (!j.buf) {
        memset(&bh, 0, sizeof(bh));
        model_event("mesh: join of %s: out of memory", nm);
        return;
    }
    uint8_t *b = j.buf;
    memcpy(b, &bh, sizeof(bh));
    memcpy(b + sizeof(bh), &j.cfg2, bh.cfg_len);
    memcpy(b + sizeof(bh) + bh.cfg_len, cert, cl);
    memcpy(b + sizeof(bh) + bh.cfg_len + cl, key, kl);
    {
        FleetAccess a = s_acc;  // aid 0: never rotated (the founder's password + certificate above)
        memcpy(b + sizeof(bh) + bh.cfg_len + cl + kl, &a, sizeof(a));
        memset(&a, 0, sizeof(a));
        KeyEnt e = {};  // the new number is >= nn of the key's entitlement (numbers are never reused)
        if (s_ent_ok && s_kc && s_ent.kv == s_kc->kv) e = s_ent;
        else e.kv = s_kc ? s_kc->kv : 0, e.nn = 1;
        memcpy(b + sizeof(bh) + bh.cfg_len + cl + kl + sizeof(FleetAccess), &e, sizeof(e));
    }
    memset(&bh, 0, sizeof(bh));
    j.total = total;
    j.nch = (total + JCH - 1) / JCH;
    do {
        j.id = esp_random();
    } while (!j.id);
    j.bits = 0;
    j.got_ack = false;
    j.commit_pending = false;
    j.active = true;
    j.t_start = now;
    j.t_offer = 0;
    j.t_burst = 0;
    snprintf(s_join_msg, sizeof(s_join_msg), "joining %s as #%u (%u bytes, %u chunks)", nm, j.num, (unsigned)total, j.nch);
    model_event("mesh: %s", s_join_msg);
}

static void jm_offer(void)
{
    JoinOfferP p = {};
    p.target = s_jm->sn;
    memcpy(p.keyfp, s_jm->keyfp, 8);
    memcpy(p.mpub, s_jm->mpub, 32);
    p.join_id = s_jm->id;
    p.num = s_jm->num;
    p.nch = s_jm->nch;
    p.total = s_jm->total;
    tx_plain(T_JOIN_OFFER, s_fleet_id, &p, sizeof(p));
}

static void jm_chunk(uint8_t idx)
{
    JoinM &j = *s_jm;
    JoinChunkP p = {};
    p.join_id = j.id;
    p.idx = idx;
    p.nch = j.nch;
    size_t off = (size_t)idx * JCH;
    p.len = j.total - off > JCH ? JCH : j.total - off;
    uint8_t nonce[12] = {};
    memcpy(nonce, &j.id, 4);
    nonce[4] = 1;  // direction master -> new node
    nonce[5] = idx;
    uint8_t aad[7];
    memcpy(aad, &p, 7);  // join_id, idx, nch, len: a resent chunk is byte-identical (same nonce, same AAD)
    if (!gcm_once(true, j.key, nonce, aad, 7, j.buf + off, p.len, p.ct, p.ct + p.len)) return;
    tx_plain(T_JOIN_CHUNK, s_fleet_id, &p, offsetof(JoinChunkP, ct) + p.len + TAG);
}

static void jm_commit(void)
{
    JoinM &j = *s_jm;
    if (!safety_nvs_begin()) return;  // armed: later
    // merged, never replaced: a config adopted since the offer (password, other entries) is kept
    bool ok = id_cfg_merge(&j.cfg2) >= 0;
    // its join key (the admin compared its fingerprint) is its node key from now on: pinned here (the number is
    // new: NODEKEY announcements are only pinned for active roster numbers, so nobody could pin it before)
    if (id_pin_put(j.num, j.upub) == -1) model_event("ALARM mesh: join #%u: another node key is pinned for that number", j.num);
    safety_nvs_end();
    j.commit_pending = false;
    j.active = false;
    memset(j.key, 0, sizeof(j.key));
    jbuf_free(&j.buf);
    cfg_refresh();
    snprintf(s_join_msg, sizeof(s_join_msg), "node-%02X%02X joined as #%u (config v%lu)%s", j.sn.chipid[4], j.sn.chipid[5],
             j.num, (unsigned long)s_cfg_ver, ok ? "" : " -- roster NOT stored");
    model_event("mesh: %s", s_join_msg);
    s_ev_join_ms = (now_ms() + 20000) | 1;  // phase 6b: evaluate the channel with the new member
    Lock lk;
    for (auto &c : s_cand)
        if (c.used && id_sn_same(&c.sn, &j.sn)) c.used = false;
}

static void on_join_ack(const Hdr &h, const uint8_t *pl, size_t len, uint32_t now)
{
    if (!s_jm || !s_jm->active || len != sizeof(JoinAckP)) return;
    JoinAckP p;
    memcpy(&p, pl, sizeof(p));
    if (p.join_id != s_jm->id) return;
    uint8_t nonce[12] = {};
    memcpy(nonce, &p.join_id, 4);
    nonce[4] = 2;  // direction new node -> master
    uint64_t sq = h.seq;
    memcpy(nonce + 5, &sq, 7);
    uint8_t aad[sizeof(Hdr) + 9];
    memcpy(aad, &h, sizeof(Hdr));
    memcpy(aad + sizeof(Hdr), &p, 9);
    if (!gcm_once(false, s_jm->key, nonce, aad, sizeof(aad), nullptr, 0, nullptr, p.tag)) {
        s_c.rx_auth++;
        return;
    }
    JoinM &j = *s_jm;
    if (p.status == JA_DONE) {
        if (!j.commit_pending) model_event("mesh: join #%u: new node stored the bundle", j.num);
        j.commit_pending = true;
        return;
    }
    if (p.status == JA_ERROR) {
        jm_fail("the new node rejected the bundle");
        return;
    }
    bool news = !j.got_ack || p.bits != j.bits;
    j.got_ack = true;
    j.bits = p.bits;
    if (!news && now - j.t_burst < 250) return;
    j.t_burst = now;
    for (uint8_t i = 0; i < j.nch; ++i)
        if (!(p.bits & (1u << i))) {
            jm_chunk(i);
            vTaskDelay(pdMS_TO_TICKS(4));
        }
}

static void jm_step(uint32_t now)
{
    if (s_jm && !s_jm->active && !s_jm->buf) {  // idle: give the memory back
        JoinM *f;
        {
            Lock lk;  // the diagnostics read it under the lock
            f = s_jm;
            s_jm = nullptr;
        }
        memset(f, 0, sizeof(*f));
        free(f);
    }
    if (!s_jm || !s_jm->active) return;
    if (s_jm->commit_pending) {
        jm_commit();
        return;
    }
    if (now - s_jm->t_start > JOIN_TIMEOUT_MS) {
        jm_fail("timeout");
        return;
    }
    if (!s_jm->got_ack && now - s_jm->t_offer > 400) {
        s_jm->t_offer = now;
        jm_offer();
    }
}

// ---------------------------------------------------------------------------------------------
// join: new (unconfigured) node side
// ---------------------------------------------------------------------------------------------
static void ju_ack(uint8_t status)
{
    JoinU &u = *s_ju;
    uint8_t buf[sizeof(Hdr) + sizeof(JoinAckP)];
    Hdr *h = (Hdr *)buf;
    hdr_fill(h, T_JOIN_ACK, 0, 0, u.fleet_id);
    JoinAckP p = {};
    p.join_id = u.id;
    p.status = status;
    p.bits = u.bits;
    uint8_t nonce[12] = {};
    memcpy(nonce, &u.id, 4);
    nonce[4] = 2;
    uint64_t sq = h->seq;
    memcpy(nonce + 5, &sq, 7);
    uint8_t aad[sizeof(Hdr) + 9];
    memcpy(aad, h, sizeof(Hdr));
    memcpy(aad + sizeof(Hdr), &p, 9);
    if (!gcm_once(true, u.key, nonce, aad, sizeof(aad), nullptr, 0, nullptr, p.tag)) return;
    memcpy(buf + sizeof(Hdr), &p, sizeof(p));
    tx_raw(buf, sizeof(buf), T_JOIN_ACK);
    u.t_ack = now_ms();
}

static void on_join_offer(const uint8_t *pl, size_t len, uint32_t fleet, uint32_t now)
{
    if (!s_ju || len != sizeof(JoinOfferP) || s_ju->stored) return;
    JoinOfferP p;
    memcpy(&p, pl, sizeof(p));
    uint8_t fp[8];
    keyfp(s_upub, fp);
    if (!id_sn_same(&p.target, id_serial()) || memcmp(fp, p.keyfp, 8)) return;
    JoinU &u = *s_ju;
    if (u.active && u.id == p.join_id) return;  // repeated offer
    // offers are unauthenticated: a running join is not replaced while it makes progress, and at most one
    // key agreement (~150 ms of CPU) per 2 s
    static uint32_t last_kex = 0;
    if (u.active && now - u.t_rx < 5000) return;
    if (last_kex && now - last_kex < 2000) return;
    if (p.total < sizeof(BundleHdr) || p.total > MAXB || p.nch != (p.total + JCH - 1) / JCH || p.num < 1 || p.num > 99)
        return;
    last_kex = now;
    if (!u.buf) u.buf = (uint8_t *)malloc(MAXB);
    if (!u.buf) return;
    uint8_t shared[32];
    bool ok = x25519_shared(s_upriv, p.mpub, shared) && join_key(shared, s_upub, p.mpub, u.key);
    memset(shared, 0, 32);
    if (!ok) return;
    u.active = true;
    u.id = p.join_id;
    u.num = p.num;
    u.nch = p.nch;
    u.total = p.total;
    u.bits = 0;
    u.fleet_id = fleet;
    u.t_start = now;
    u.t_rx = now;
    u.done_sent = 0;
    snprintf(s_join_msg, sizeof(s_join_msg), "offer from fleet %08lX: number #%u, receiving %u bytes", (unsigned long)fleet,
             p.num, p.total);
    model_event("mesh: %s", s_join_msg);
    ju_ack(JA_COLLECT);
}

static bool ju_store(void)
{
    JoinU &u = *s_ju;
    BundleHdr bh;
    if (u.total < sizeof(bh)) return false;
    memcpy(&bh, u.buf, sizeof(bh));
    size_t tail = bh.ver == 2 ? sizeof(FleetAccess) + sizeof(KeyEnt) : 0;
    if ((bh.ver != 1 && bh.ver != 2) || sizeof(bh) + (size_t)bh.cfg_len + bh.cert_len + bh.key_len + tail != u.total ||
        bh.cfg_len > sizeof(CfgBlob) || bh.fleet.node_num != u.num)
        return false;
    CfgBlob c = {};
    memcpy(&c, u.buf + sizeof(bh), bh.cfg_len);
    if (!id_cfg_check(&c, bh.cfg_len)) return false;
    const char *cert = (const char *)u.buf + sizeof(bh) + bh.cfg_len;
    const char *key = cert + bh.cert_len;
    if (!safety_nvs_begin()) return false;
    FleetIdentity f = bh.fleet;
    Settings st = bh.set;
    bool ok = id_join_store(&f, &st, &c, cert, bh.cert_len, key, bh.key_len, bh.rsv);
    if (ok) ok = id_nodekey_put(s_upriv, s_upub);  // the join key becomes the node key (its code was checked)
    if (ok && tail) {  // phase 6a: the fleet's access record (the WiFi password + certificate above match `applied`)
        FleetAccess a;
        memcpy(&a, key + bh.key_len, sizeof(a));
        if (a.ver == 1 && a.aid) ok = id_access_put(&a);
        memset(&a, 0, sizeof(a));
        KeyEnt e;
        memcpy(&e, key + bh.key_len + sizeof(FleetAccess), sizeof(e));
        if (ok && e.kv == bh.rsv) ok = id_kent_put(&e);
    }
    if (ok && wm_channel()) id_chan_put(wm_channel());  // phase 6b: the channel the fleet was found on
    safety_nvs_end();
    memset(&f, 0, sizeof(f));
    memset(&bh, 0, sizeof(bh));
    memset(&c, 0, sizeof(c));
    return ok;
}

static void on_join_chunk(const uint8_t *pl, size_t len, uint32_t now)
{
    if (!s_ju || !s_ju->active || s_ju->stored || !s_ju->buf || len < offsetof(JoinChunkP, ct) + TAG) return;
    JoinChunkP p;
    memcpy(&p, pl, len > sizeof(p) ? sizeof(p) : len);
    JoinU &u = *s_ju;
    if (p.join_id != u.id || p.idx >= u.nch || p.nch != u.nch || p.len > JCH ||
        len != offsetof(JoinChunkP, ct) + p.len + TAG)
        return;
    size_t off = (size_t)p.idx * JCH;
    if (off >= u.total) return;  // (nch == ceil(total / JCH) is checked at the offer; belt and braces)
    size_t want = u.total - off > JCH ? JCH : u.total - off;
    if (p.len != want || off + want > MAXB || (u.bits & (1u << p.idx))) return;
    uint8_t nonce[12] = {};
    memcpy(nonce, &u.id, 4);
    nonce[4] = 1;
    nonce[5] = p.idx;
    uint8_t aad[7];
    memcpy(aad, &p, 7);
    if (!gcm_once(false, u.key, nonce, aad, 7, p.ct, p.len, u.buf + off, p.ct + p.len)) {
        s_c.rx_auth++;
        return;
    }
    u.bits |= 1u << p.idx;
    u.t_rx = now;
    uint32_t all = u.nch >= 32 ? 0xFFFFFFFFu : (1u << u.nch) - 1;
    if (u.bits != all) {
        if (__builtin_popcount(u.bits) % 4 == 0) ju_ack(JA_COLLECT);  // progress; ju_step acks every 300 ms
        return;
    }
    if (ju_store()) {
        u.stored = true;
        snprintf(s_join_msg, sizeof(s_join_msg), "joined fleet %08lX as #%u: restarting as a member", (unsigned long)u.fleet_id,
                 u.num);
        model_event("mesh: %s", s_join_msg);
        ju_ack(JA_DONE);
        u.done_sent = 1;
        safety_request_reboot(2000, "joined the fleet");
    } else {
        snprintf(s_join_msg, sizeof(s_join_msg), "bundle from fleet %08lX rejected", (unsigned long)u.fleet_id);
        model_event("mesh: %s", s_join_msg);
        ju_ack(JA_ERROR);
        u.active = false;
        jbuf_free(&u.buf);
    }
    (void)now;
}

static void ju_step(uint32_t now)
{
    if (!s_ju || !s_ju->active) return;
    JoinU &u = *s_ju;
    if (u.stored) {
        if (u.done_sent < 4 && now - u.t_ack > 150) {
            ju_ack(JA_DONE);
            if (++u.done_sent >= 4) {
                memset(u.key, 0, sizeof(u.key));
                jbuf_free(&u.buf);
            }
        }
        return;
    }
    if (now - u.t_start > JOIN_TIMEOUT_MS) {
        model_event("mesh: join offer timed out");
        u.active = false;
        jbuf_free(&u.buf);
        return;
    }
    if (now - u.t_ack > 300) ju_ack(JA_COLLECT);
}

static void send_join_req(void)
{
    JoinReqP p = {};
    p.pver = 1;
    p.sn = *id_serial();
    memcpy(p.pub, s_upub, 32);
    tx_plain(T_JOIN_REQ, 0, &p, sizeof(p));
}

static void on_join_req(const Rx &r, const uint8_t *pl, size_t len, uint32_t now)
{
    if (len != sizeof(JoinReqP)) return;
    JoinReqP p;
    memcpy(&p, pl, sizeof(p));
    if (p.pver != 1) return;
    // JOIN_REQ flood (unauthenticated frames): new candidates limited by a token bucket per node (burst 8,
    // 4/s refill), one update per candidate per 300 ms; the candidate being joined is never evicted
    static uint32_t tok_ms = 0;
    static int tokens = 8;
    if (now - tok_ms >= 250) {
        tokens += (int)((now - tok_ms) / 250);
        if (tokens > 8) tokens = 8;
        tok_ms = now;
    }
    Lock lk;
    Cand *slot = nullptr;
    for (auto &c : s_cand)
        if (c.used && id_sn_same(&c.sn, &p.sn) && !memcmp(c.pub, p.pub, 32)) slot = &c;
    if (slot && now - slot->last_ms < 300) return;  // a repeat within 300 ms (genuine nodes send 1/s)
    if (!slot) {
        if (tokens <= 0) {
            s_c.join_limited++;
            return;
        }
        tokens--;
        auto busy = [&](const Cand &c) { return s_jm && s_jm->active && id_sn_same(&c.sn, &s_jm->sn); };
        for (auto &c : s_cand)
            if (!c.used || now - c.last_ms > CAND_MS) {
                slot = &c;
                break;
            }
        if (!slot)  // full: replace the longest-silent entry (LRU), never the one being joined
            for (auto &c : s_cand)
                if (!busy(c) && (!slot || (int32_t)(c.last_ms - slot->last_ms) < 0)) slot = &c;
        if (!slot) return;
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        slot->sn = p.sn;
        memcpy(slot->pub, p.pub, 32);
        slot->first_ms = now;
        slot->rssi = r.rssi;
    }
    memcpy(slot->mac, r.mac, 6);
    slot->sn = p.sn;  // birth time may have been set meanwhile
    slot->rssi = (int8_t)((slot->rssi * 3 + r.rssi) / 4);
    slot->last_ms = now;
}

// ---------------------------------------------------------------------------------------------
// remove (master)
// ---------------------------------------------------------------------------------------------
static bool rk_start(const char *why, bool access, uint16_t day, char *err, size_t errlen);
static bool fleet_live(uint32_t now);
static uint16_t build_day(void);
static void do_remove(uint8_t num, uint16_t day)
{
    if (!s_master) {
        model_event("mesh: remove #%u refused: no master", num);
        return;
    }
    if (!s_claim) {
        RemoveCmdP p = {num, day};
        for (int i = 0; i < 3; ++i) {
            tx_fleet(T_REMOVE_CMD, s_master, 0, &p, sizeof(p));
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        model_event("mesh: remove #%u forwarded to master #%u", num, s_master);
        return;
    }
    if (num == s_self) {
        model_event("mesh: remove #%u refused: the master cannot remove itself", num);
        return;
    }
    CfgBlob c;
    if (!id_cfg_get(&c)) return;
    int k = -1;
    for (int i = 0; i < c.n; ++i)
        if (c.e[i].num == num) k = i;
    if (k < 0 || (c.e[k].flags & ROSTER_REMOVED)) {
        model_event("mesh: remove #%u: not an active member", num);
        return;
    }
    bool live;
    {
        Lock lk;
        live = fleet_live(now_ms());
    }
    if (live || rk_busy()) {
        model_event("mesh: remove #%u refused: %s", num, live ? "fleet is live" : "a key rotation runs");
        return;
    }
    c.e[k].flags |= ROSTER_REMOVED;
    c.cfg_ver++;
    if (!safety_nvs_begin()) {
        model_event("mesh: remove #%u refused while armed", num);
        return;
    }
    bool ok = id_cfg_merge(&c) > 0;
    safety_nvs_end();
    cfg_refresh();
    model_event("mesh: node #%u removed from the roster (config v%lu)%s", num, (unsigned long)c.cfg_ver, ok ? "" : " FAILED");
    // the removed node knows the fleet secret: rotate it (wrapped for every remaining member's node key)
    char why[24], err[40];
    snprintf(why, sizeof(why), "#%u removed", num);
    // phase 6a: the fleet WiFi password and the TLS key go with it (the removed node knows both)
    if (ok && !rk_start(why, true, day, err, sizeof(err))) model_event("mesh: key rotation after the removal NOT started: %s", err);
}

// ---------------------------------------------------------------------------------------------
// fleet firmware update (design section 9a): one upload, every member at once
// ---------------------------------------------------------------------------------------------
// The origin (the node that got POST /api/ota with X-Fleet: 1) has verified and staged the image in its own
// inactive slot. It announces it (BEGIN: session id, length, the signed 128-byte header), then broadcasts
// the app in 1024-byte chunks (ESP-NOW v2 frames, sealed with K_mesh) at a fixed pace; receivers write each
// chunk at its offset into their inactive slot (a flash sector is erased when its first chunk arrives), in
// any order. QUERY rounds collect each member's state and missing chunks (STATE, up to 80 indices per
// answer); the origin repeats what is missing. A complete receiver checks header, SHA-256 + ECDSA signature
// and the image structure itself. When every member is READY (or failed), COMMIT names a fleet time 4 s
// ahead: every READY node switches its boot slot and reboots at that fleet time (all together: the fleet is
// down ~3 s once, instead of one node after another for minutes; each node keeps its own rollback: a new
// image that does not come up boots the old one). Flash writes only in the mesh task and only while
// safety_nvs_begin() holds (never armed; arming is blocked meanwhile).
static const uint32_t FOTA_PACE_US = 20000;   // one data frame per 20 ms (receiver flash write + erase budget)
static const int FOTA_MAXC = 0x1B0000 / FOTA_CH;  // chunks of one app slot
static const uint32_t FOTA_RX_TIMEOUT_MS = 60000, FOTA_TX_TIMEOUT_MS = 600000;
enum : uint8_t { FO_IDLE = 0, FO_RECV, FO_VERIFY, FO_READY, FO_ERROR, FO_COMMITTED };
static const char *const FO_NAME[] = {"idle", "receiving", "verifying", "ready", "error", "committed"};
enum : uint8_t { FE_NONE = 0, FE_ARMED, FE_HDR, FE_FLASH, FE_VERIFY, FE_BUSY, FE_TIMEOUT, FE_SWITCH };
static const char *const FE_NAME[] = {"", "armed", "bad header / no slot", "flash write", "verify failed", "busy",
                                      "timeout", "boot slot"};

struct FotaBeginP {
    uint32_t sid, len;
    uint16_t chunk, nch;
    uint8_t hdr[OTA_HDR_LEN];
} __attribute__((packed));
struct FotaDataP {
    uint32_t sid;
    uint16_t idx, len;
    uint8_t d[FOTA_CH];
} __attribute__((packed));
struct FotaQueryP {
    uint32_t sid;
    uint8_t round;
} __attribute__((packed));
struct FotaStateP {
    uint32_t sid;
    uint8_t state, err;
    uint16_t have, missing;
    uint8_t n;
    uint16_t list[80];
} __attribute__((packed));
struct FotaCommitP {
    uint32_t sid;
    int64_t at_fleet_us;
} __attribute__((packed));
struct FotaRelayP {  // phase 5: to a relay that is READY: send the image of session sid on to target
    uint32_t sid;
    uint8_t target;
} __attribute__((packed));

static struct {  // receiver
    uint32_t sid;
    uint8_t state, err, origin;
    const esp_partition_t *part;
    uint8_t hdr[OTA_HDR_LEN];
    uint32_t len;
    uint16_t nch, have;
    uint8_t got[FOTA_MAXC / 8 + 1];
    uint8_t erased[FOTA_MAXC / 32 + 1];
    bool nvs;
    uint32_t t_last, t_resp;
    bool resp;
    char msg[48];
} s_fr;

struct FoPeer {
    uint8_t num, state, err;
    uint16_t have, missing;
    uint32_t t_ms;
};
static struct {  // origin
    bool active;
    bool targeted;      // phase 5: one node only (repair); this node does not switch itself
    uint8_t dst;        // frame destination: 0 = every member, else the one node
    uint8_t relay_for;  // != 0: dst is a relay; when it is ready it sends the image on to this node
    uint32_t sid;
    uint8_t phase;  // 1 begin, 2 send, 3 query, 4 commit, 5 done, 6 failed
    const esp_partition_t *part;
    uint8_t hdr[OTA_HDR_LEN];
    uint32_t len;
    uint16_t nch, idx;
    uint8_t need[FOTA_MAXC / 8 + 1];
    uint8_t round;
    int npeer;
    FoPeer peer[MAXS];
    uint32_t t_start, t_phase, sent;
    int64_t t_next_us, commit_at;
    char msg[208];
    uint8_t absent[MAXS];  // phase 6b: active members not present at the start (not reached at all)
    uint8_t nabsent;
} s_ft;

// phase 6b: result of the last whole-fleet update, kept over the common reboot (NVS):
// which members were NOT updated and why, so the page can offer the repair path and the origin raises an alarm
// (6a: a member that got no chunk was left out silently and the update still said "done").
enum : uint8_t { FL_NOANSWER = 1, FL_ERROR, FL_INCOMPLETE, FL_ABSENT, FL_COMMIT, FL_N };
static const char *const FL_NAME[FL_N] = {"", "no answer", "error", "incomplete", "not present at the start",
                                          "ready, but missed the switch"};
struct FotaLast {
    uint32_t magic, sid;
    uint32_t boot;          // mesh boot epoch of the origin when it was made: "repaired" is judged only after the reboot
    uint8_t ready, nfail, committed, rsv;
    uint16_t nch;
    uint8_t fnum[MAXS], fwhy[MAXS], ferr[MAXS];
    uint16_t fhave[MAXS];
    uint8_t rnum[MAXS];     // members that were ready (judged again after the reboot: a missed COMMIT keeps the old build)
    uint8_t nready_chk, rsv2[3];
    uint32_t crc;
};
// origin: kept in NVS "fotalast" over the common reboot into the new build (a layout change between builds = the record
// is ignored once: its size no longer matches)
static FotaLast s_flast;
static bool s_flast_del = false;    // the record is done: remove it from NVS when possible
static const uint32_t FLAST_MAGIC = 0x464C5354;  // "FLST"
static bool flast_ok(void)
{
    return s_flast.magic == FLAST_MAGIC && s_flast.nfail <= MAXS &&
           s_flast.crc == esp_rom_crc32_le(0, (const uint8_t *)&s_flast, offsetof(FotaLast, crc));
}
static void flast_seal(void)
{
    s_flast.magic = FLAST_MAGIC;
    s_flast.crc = esp_rom_crc32_le(0, (const uint8_t *)&s_flast, offsetof(FotaLast, crc));
}
static bool s_flast_dirty = false;  // changed after the reboot (a missed COMMIT found): store it again
static bool flast_open(void) { return flast_ok() && s_flast.committed && (s_flast.nfail || s_flast.nready_chk); }

static void fr_release(void)
{
    if (s_fr.nvs) {
        safety_nvs_end();
        s_fr.nvs = false;
    }
}

static void fr_fail(uint8_t e)
{
    s_fr.state = FO_ERROR;
    s_fr.err = e;
    fr_release();
    model_event("fleet update: %s", FE_NAME[e]);
}

static void fr_respond_later(uint32_t now)
{
    s_fr.resp = true;
    s_fr.t_resp = now + 20 + s_self * 40;  // staggered answers
}

static void on_fota_begin(const Hdr &h, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n != sizeof(FotaBeginP) || s_ft.active) return;
    FotaBeginP p;
    memcpy(&p, pt, sizeof(p));
    if (p.sid == s_fr.sid && s_fr.state != FO_IDLE) return;  // repeated
    fr_release();
    memset(&s_fr, 0, sizeof(s_fr));
    s_fr.sid = p.sid;
    s_fr.origin = h.src;
    s_fr.t_last = now;
    s_fr.part = esp_ota_get_next_update_partition(nullptr);
    uint32_t hl;
    memcpy(&hl, p.hdr + 8, 4);
    if (!s_fr.part || p.chunk != FOTA_CH || hl != p.len || p.len > s_fr.part->size || p.len < 1024 ||
        p.nch != (p.len + FOTA_CH - 1) / FOTA_CH || memcmp(p.hdr, "OFWOTA01", 8)) {
        s_fr.state = FO_ERROR;
        s_fr.err = FE_HDR;
    } else if (ota_busy() || !fota_bufs(true)) {
        s_fr.state = FO_ERROR;
        s_fr.err = FE_BUSY;
    } else if (!safety_nvs_begin()) {
        s_fr.state = FO_ERROR;
        s_fr.err = FE_ARMED;
    } else {
        s_fr.nvs = true;
        s_fr.state = FO_RECV;
        s_fr.len = p.len;
        s_fr.nch = p.nch;
        memcpy(s_fr.hdr, p.hdr, OTA_HDR_LEN);
        model_event("fleet update from #%u: receiving %lu bytes (%u chunks) into %s", h.src, (unsigned long)p.len,
                    p.nch, s_fr.part->label);
    }
    fr_respond_later(now);
}

static void on_fota_data(const uint8_t *pt, size_t n, uint32_t now)
{
    if (n < offsetof(FotaDataP, d) || s_fr.state != FO_RECV) return;
    FotaDataP p;
    memcpy(&p, pt, n > sizeof(p) ? sizeof(p) : n);
    if (p.sid != s_fr.sid || p.idx >= s_fr.nch || n != offsetof(FotaDataP, d) + p.len) return;
    uint32_t off = (uint32_t)p.idx * FOTA_CH;
    uint32_t want = s_fr.len - off > FOTA_CH ? FOTA_CH : s_fr.len - off;
    if (p.len != want || (s_fr.got[p.idx / 8] & (1 << (p.idx % 8)))) return;
    uint32_t sec = off / 4096;
    if (!(s_fr.erased[sec / 8] & (1 << (sec % 8)))) {
        if (esp_partition_erase_range(s_fr.part, sec * 4096, 4096) != ESP_OK) return fr_fail(FE_FLASH);
        s_fr.erased[sec / 8] |= 1 << (sec % 8);
    }
    if (esp_partition_write(s_fr.part, off, p.d, p.len) != ESP_OK) return fr_fail(FE_FLASH);
    s_fr.got[p.idx / 8] |= 1 << (p.idx % 8);
    s_fr.have++;
    s_fr.t_last = now;
    if (s_fr.have == s_fr.nch) s_fr.state = FO_VERIFY;  // fota_rx_step checks it
}

static void fota_yield(void)
{
    esp_task_wdt_reset();
    vTaskDelay(1);
}

static void fota_send_state(void)
{
    FotaStateP p = {};
    p.sid = s_fr.sid;
    p.state = s_fr.state;
    p.err = s_fr.err;
    p.have = s_fr.have;
    p.missing = s_fr.state == FO_RECV ? s_fr.nch - s_fr.have : 0;
    if (s_fr.state == FO_RECV)
        for (uint16_t i = 0; i < s_fr.nch && p.n < 80; ++i)
            if (!(s_fr.got[i / 8] & (1 << (i % 8)))) p.list[p.n++] = i;
    tx_fleet(T_FOTA_STATE, s_fr.origin, 0, &p, offsetof(FotaStateP, list) + p.n * 2);
}

static void on_fota_query(const Hdr &h, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n != sizeof(FotaQueryP) || s_ft.active) return;
    FotaQueryP p;
    memcpy(&p, pt, sizeof(p));
    if (p.sid != s_fr.sid) {  // missed the BEGIN: say so (state idle), the origin repeats it
        if (s_fr.state == FO_RECV || s_fr.state == FO_VERIFY || s_fr.state == FO_READY) return;  // other session
        fr_release();
        memset(&s_fr, 0, sizeof(s_fr));
        s_fr.sid = p.sid;
        s_fr.origin = h.src;
    }
    s_fr.t_last = now;
    fr_respond_later(now);
}

static void on_fota_commit(const uint8_t *pt, size_t n, uint32_t now)
{
    if (n != sizeof(FotaCommitP) || s_fr.state != FO_READY) return;
    FotaCommitP p;
    memcpy(&p, pt, sizeof(p));
    if (p.sid != s_fr.sid) return;
    if (esp_ota_set_boot_partition(s_fr.part) != ESP_OK) return fr_fail(FE_SWITCH);
    int64_t d = p.at_fleet_us - fleet_us(esp_timer_get_time());
    uint32_t ms = d > 0 ? (uint32_t)(d / 1000) : 0;
    if (ms > 10000) ms = 10000;
    s_fr.state = FO_COMMITTED;
    fr_release();
    model_event("fleet update: boot slot %s set, rebooting in %lu ms (fleet time)", s_fr.part->label, (unsigned long)ms);
    safety_request_reboot(ms, "fleet firmware update");
    fr_respond_later(now);
}

// A relay that has the image (READY) sends it on to one node itself (targeted session from here).
static void on_fota_relay(const Hdr &h, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n != sizeof(FotaRelayP) || s_ft.active || h.src != s_fr.origin) return;
    FotaRelayP p;
    memcpy(&p, pt, sizeof(p));
    if (p.sid != s_fr.sid || s_fr.state != FO_READY || !p.target || p.target == s_self || p.target > 99) return;
    if (!fota_bufs(false)) return;
    const esp_partition_t *part = s_fr.part;
    uint32_t len = s_fr.len;
    uint8_t hdr[OTA_HDR_LEN];
    memcpy(hdr, s_fr.hdr, OTA_HDR_LEN);
    s_fr.state = FO_IDLE;  // this node does not switch: it only passes the image on
    fr_release();
    memset(&s_ft, 0, sizeof(s_ft));
    s_ft.part = part;
    memcpy(s_ft.hdr, hdr, OTA_HDR_LEN);
    s_ft.len = len;
    s_ft.nch = (len + FOTA_CH - 1) / FOTA_CH;
    for (int i = 0; i < s_ft.nch; ++i) s_ft.need[i / 8] |= 1 << (i % 8);
    do {
        s_ft.sid = esp_random();
    } while (!s_ft.sid);
    s_ft.targeted = true;
    s_ft.dst = p.target;
    s_ft.peer[0].num = p.target;
    s_ft.npeer = 1;
    s_ft.t_start = now;
    s_ft.phase = 1;
    s_ft.active = true;
    snprintf(s_ft.msg, sizeof(s_ft.msg), "relay: sending %lu bytes to #%u", (unsigned long)len, p.target);
    model_event("fleet update: relaying the image to #%u", p.target);
}

static void fota_rx_step(uint32_t now)
{
    if (s_fr.state == FO_VERIFY) {
        char err[40];
        bool ok = ota_verify_partition(s_fr.part, s_fr.hdr, s_fr.len, err, sizeof(err), fota_yield);
        if (ok) {
            s_fr.state = FO_READY;
            model_event("fleet update: image complete, signature + image check ok: ready");
        } else {
            snprintf(s_fr.msg, sizeof(s_fr.msg), "%s", err);
            fr_fail(FE_VERIFY);
        }
        fr_respond_later(now);
    }
    if ((s_fr.state == FO_RECV || s_fr.state == FO_VERIFY || s_fr.state == FO_READY) &&
        now - s_fr.t_last > FOTA_RX_TIMEOUT_MS)
        fr_fail(FE_TIMEOUT);
    if (s_fr.resp && (int32_t)(now - s_fr.t_resp) >= 0) {
        s_fr.resp = false;
        fota_send_state();
    }
}

// ---- origin ----
static bool need_any(void)
{
    for (int i = 0; i < s_ft.nch; ++i)
        if (s_ft.need[i / 8] & (1 << (i % 8))) return true;
    return false;
}

static void ft_begin_frames(void)
{
    FotaBeginP p = {};
    p.sid = s_ft.sid;
    p.len = s_ft.len;
    p.chunk = FOTA_CH;
    p.nch = s_ft.nch;
    memcpy(p.hdr, s_ft.hdr, OTA_HDR_LEN);
    tx_fleet(T_FOTA_BEGIN, s_ft.dst, 0, &p, sizeof(p));
}

static void on_fota_state(const Hdr &h, const uint8_t *pt, size_t n, uint32_t now)
{
    if (!s_ft.active || n < offsetof(FotaStateP, list)) return;
    FotaStateP p = {};
    memcpy(&p, pt, n > sizeof(p) ? sizeof(p) : n);
    if (p.sid != s_ft.sid || n != offsetof(FotaStateP, list) + p.n * 2u || p.n > 80) return;
    FoPeer *q = nullptr;
    for (int i = 0; i < s_ft.npeer; ++i)
        if (s_ft.peer[i].num == h.src) q = &s_ft.peer[i];
    if (!q && s_ft.npeer < MAXS) {
        q = &s_ft.peer[s_ft.npeer++];
        memset(q, 0, sizeof(*q));
        q->num = h.src;
    }
    if (!q) return;
    q->state = p.state;
    q->err = p.err;
    q->have = p.have;
    q->missing = p.missing;
    q->t_ms = now;
    if (p.state == FO_RECV) {
        if (p.missing > 300) {  // far behind (missed a pass): send everything again
            for (int i = 0; i < s_ft.nch; ++i) s_ft.need[i / 8] |= 1 << (i % 8);
        } else {
            for (int i = 0; i < p.n; ++i)
                if (p.list[i] < s_ft.nch) s_ft.need[p.list[i] / 8] |= 1 << (p.list[i] % 8);
        }
    }
}

static bool ft_gone(const FoPeer &q, uint32_t now)  // no answer to 3 queries, or silent for 20 s: left out
{
    return (!q.t_ms && s_ft.round >= 3) || (q.t_ms && now - q.t_ms > 20000);
}

// whole-fleet update: who is ready, who is not (and why) -> s_flast; returns the number ready. `tail`: " #1 (no answer,
// 0/1300), ..." for the message.
static int ft_report(uint32_t now, bool committed, char *tail, size_t tn)
{
    Lock lk;  // (the JSON readers copy it under the lock)
    memset(&s_flast, 0, sizeof(s_flast));
    s_flast.sid = s_ft.sid;
    s_flast.boot = s_epoch;
    s_flast.nch = s_ft.nch;
    int ready = 0;
    tail[0] = 0;
    auto add = [&](uint8_t num, uint8_t why, uint8_t err, uint16_t have) {
        if (s_flast.nfail >= MAXS) return;
        int i = s_flast.nfail++;
        s_flast.fnum[i] = num;
        s_flast.fwhy[i] = why;
        s_flast.ferr[i] = err;
        s_flast.fhave[i] = have;
        size_t l = strlen(tail);
        if (l + 8 < tn)
            snprintf(tail + l, tn - l, "%s #%u (%s%s%s)", l ? "," : "", num, FL_NAME[why], why == FL_ERROR ? ": " : "",
                     why == FL_ERROR ? FE_NAME[err % 8] : "");
    };
    for (int i = 0; i < s_ft.npeer; ++i) {
        const FoPeer &q = s_ft.peer[i];
        bool gone = ft_gone(q, now);
        if (!gone && (q.state == FO_READY || q.state == FO_COMMITTED)) {
            if (s_flast.nready_chk < MAXS) s_flast.rnum[s_flast.nready_chk++] = q.num;
            ready++;
            continue;
        }
        uint8_t why = q.state == FO_ERROR && !gone ? FL_ERROR : !q.t_ms ? FL_NOANSWER : q.state == FO_RECV ? FL_INCOMPLETE : FL_NOANSWER;
        add(q.num, why, q.err, q.have);
    }
    for (int i = 0; i < s_ft.nabsent; ++i) add(s_ft.absent[i], FL_ABSENT, 0, 0);
    s_flast.ready = (uint8_t)ready;
    s_flast.committed = committed;
    flast_seal();
    return ready;
}

static void ft_done(uint8_t phase, const char *m)
{
    s_ft.phase = phase;
    s_ft.active = false;
    snprintf(s_ft.msg, sizeof(s_ft.msg), "%s", m);
    if (phase == 6 && !s_ft.targeted && s_ft.sid) {  // whole fleet failed: nothing switches; say who had what
        char tail[96];
        ft_report(now_ms(), false, tail, sizeof(tail));
        if (tail[0]) snprintf(s_ft.msg, sizeof(s_ft.msg), "%s; not updated:%s", m, tail);
    }
    model_event("fleet update: %s", s_ft.msg);
}

static void fota_tx_step(uint32_t now)
{
    if (!s_ft.active) return;
    if ((int32_t)(now - s_ft.t_start) > (int32_t)FOTA_TX_TIMEOUT_MS) return ft_done(6, "timeout");  // (signed: t_start may be newer than the loop's now)
    if (s_ft.phase >= 1 && s_ft.phase <= 3 && fleet_live(now)) return ft_done(6, "aborted: the fleet became live");
    int64_t t = esp_timer_get_time();
    switch (s_ft.phase) {
        case 1:  // BEGIN 3x, 150 ms apart
            if (now - s_ft.t_phase >= 150) {
                ft_begin_frames();
                s_ft.t_phase = now;
                if (++s_ft.idx >= 3) {
                    s_ft.phase = 2;
                    s_ft.idx = 0;
                    s_ft.t_next_us = t + 300000;  // receivers: slot + NVS claim
                }
            }
            break;
        case 2:  // data pass over the needed chunks
            if (t < s_ft.t_next_us) break;
            while (s_ft.idx < s_ft.nch && !(s_ft.need[s_ft.idx / 8] & (1 << (s_ft.idx % 8)))) s_ft.idx++;
            if (s_ft.idx >= s_ft.nch) {
                s_ft.phase = 3;
                s_ft.t_phase = 0;
                break;
            }
            {
                FotaDataP &p = *(FotaDataP *)s_fb->data;
                uint32_t off = (uint32_t)s_ft.idx * FOTA_CH;
                p.sid = s_ft.sid;
                p.idx = s_ft.idx;
                p.len = s_ft.len - off > FOTA_CH ? FOTA_CH : s_ft.len - off;
                if (esp_partition_read(s_ft.part, off, p.d, p.len) != ESP_OK) return ft_done(6, "read own slot failed");
                tx_fleet(T_FOTA_DATA, s_ft.dst, 0, &p, offsetof(FotaDataP, d) + p.len);
                s_ft.need[s_ft.idx / 8] &= ~(1 << (s_ft.idx % 8));
                s_ft.idx++;
                s_ft.sent++;
                s_ft.t_next_us += FOTA_PACE_US;
                if (s_ft.t_next_us < t) s_ft.t_next_us = t + FOTA_PACE_US / 2;
            }
            break;
        case 3: {  // query; after 1.5 s: decide
            if (!s_ft.t_phase) {
                s_ft.round++;
                FotaQueryP q = {s_ft.sid, s_ft.round};
                tx_fleet(T_FOTA_QUERY, s_ft.dst, 0, &q, sizeof(q));
                s_ft.t_phase = now;
                break;
            }
            if (now - s_ft.t_phase < 1500) break;
            int ready = 0, pend = 0, idle = 0;
            for (int i = 0; i < s_ft.npeer; ++i) {
                FoPeer &q = s_ft.peer[i];
                // no answer to 3 queries, or silent for 20 s: left out (it keeps its firmware; reported, phase 6b)
                if (ft_gone(q, now)) continue;
                if (q.state == FO_READY || q.state == FO_ERROR || q.state == FO_COMMITTED) {
                    if (q.state == FO_READY) ready++;
                } else {
                    pend++;
                    if (q.state == FO_IDLE) idle++;
                }
            }
            if (s_ft.round > 40) return ft_done(6, "too many repair rounds");
            if (pend == 0 && s_ft.relay_for) {  // the relay has the image: it sends it on
                if (!ready) return ft_done(6, "relay did not get the image");
                s_ft.phase = 7;
                s_ft.idx = 0;
                s_ft.t_phase = 0;
                break;
            }
            if (pend == 0 && s_ft.targeted && !ready) return ft_done(6, "target did not get the image");
            if (pend == 0 && !s_ft.targeted) {  // phase 6b: honest per-node result (kept over the reboot)
                char tail[96];
                int expect = s_ft.npeer + s_ft.nabsent;
                if (s_ft.npeer > 0 && ready == 0) {
                    ft_report(now, false, tail, sizeof(tail));
                    snprintf(s_ft.msg, sizeof(s_ft.msg), "no member got the image: nothing switched; not updated:%s", tail);
                    s_ft.phase = 6;
                    s_ft.active = false;
                    model_event("ALARM fleet update: %s", s_ft.msg);
                    break;
                }
                ft_report(now, true, tail, sizeof(tail));
                if (tail[0]) {
                    snprintf(s_ft.msg, sizeof(s_ft.msg), "%d of %d member(s) ready (%u rounds); NOT updated:%s", ready, expect, s_ft.round, tail);
                    model_event("ALARM fleet update: %s", s_ft.msg);
                }
            }
            if (pend == 0) {
                s_ft.phase = 4;
                s_ft.idx = 0;
                s_ft.commit_at = fleet_us(t) + 4000000;
                s_ft.t_phase = 0;
                if (s_ft.targeted || !s_flast.nfail)
                    snprintf(s_ft.msg, sizeof(s_ft.msg), "%d node(s) ready after %u rounds, %lu frames", ready, s_ft.round,
                             (unsigned long)s_ft.sent);
                model_event("fleet update: %s; switching at fleet time +4 s", s_ft.msg);
                break;
            }
            if (idle) {  // someone missed the BEGIN
                ft_begin_frames();
                for (int i = 0; i < s_ft.nch; ++i) s_ft.need[i / 8] |= 1 << (i % 8);
            }
            if (need_any()) {
                s_ft.phase = 2;
                s_ft.idx = 0;
                s_ft.t_next_us = t + 100000;
            } else {
                s_ft.t_phase = 0;  // verifying: ask again
            }
            break;
        }
        case 4:  // COMMIT 3x, then switch self
            if (now - s_ft.t_phase >= 100) {
                FotaCommitP c = {s_ft.sid, s_ft.commit_at};
                tx_fleet(T_FOTA_COMMIT, s_ft.dst, 0, &c, sizeof(c));
                s_ft.t_phase = now;
                if (++s_ft.idx >= 3 && s_ft.targeted) {  // repair of one node: this node keeps running
                    char m[48];
                    snprintf(m, sizeof(m), "#%u updated, switches at the fleet time", s_ft.dst);
                    ft_done(5, m);
                } else if (s_ft.idx >= 3) {
                    int64_t d = s_ft.commit_at - fleet_us(esp_timer_get_time());
                    uint32_t ms = d > 0 ? (uint32_t)(d / 1000) : 0;
                    bool ok = ota_commit_staged();
                    if (ok && flast_ok() && safety_nvs_begin()) {  // the per-node result survives the reboot
                        id_blob_put("fotalast", &s_flast, sizeof(s_flast));
                        s_flast_del = false;
                        safety_nvs_end();
                    }
                    if (ok) safety_request_reboot(ms, "fleet firmware update");
                    if (ok && s_flast.nfail) {  // keep the per-node result in the message
                        s_ft.phase = 5;
                        s_ft.active = false;
                        model_event("fleet update: committed with %u member(s) NOT updated", s_flast.nfail);
                    } else {
                        ft_done(ok ? 5 : 6, ok ? "committed: rebooting at the common fleet time" : "own boot slot switch failed");
                    }
                }
            }
            break;
        case 7:  // relay: RELAY 3x to it, it then sends the image to the target itself
            if (now - s_ft.t_phase >= 100) {
                FotaRelayP rp = {s_ft.sid, s_ft.relay_for};
                tx_fleet(T_FOTA_RELAY, s_ft.dst, 0, &rp, sizeof(rp));
                s_ft.t_phase = now;
                if (++s_ft.idx >= 3) {
                    char m[56];
                    snprintf(m, sizeof(m), "image handed to #%u, it updates #%u", s_ft.dst, s_ft.relay_for);
                    ft_done(5, m);
                }
            }
            break;
    }
}

// target 0: every present member; else only that node (via a relay != 0: the relay gets it first)
static bool fota_start_now(char *err, size_t errlen, uint8_t target = 0, uint8_t via = 0)
{
    const esp_partition_t *part;
    uint8_t hdr[OTA_HDR_LEN];
    uint32_t len;
    if (!ota_staged(&part, hdr, &len)) {
        snprintf(err, errlen, "nothing staged");
        return false;
    }
    if (fleet_live(now_ms())) {  // never live (design 9a; review 2026-11-29): no update traffic or flash writes then
        snprintf(err, errlen, "the fleet is live");
        return false;
    }
    if (!fota_bufs(false)) {
        snprintf(err, errlen, "out of memory");
        return false;
    }
    memset(&s_ft, 0, sizeof(s_ft));
    s_ft.part = part;
    memcpy(s_ft.hdr, hdr, OTA_HDR_LEN);
    s_ft.len = len;
    s_ft.nch = (len + FOTA_CH - 1) / FOTA_CH;
    for (int i = 0; i < s_ft.nch; ++i) s_ft.need[i / 8] |= 1 << (i % 8);
    do {
        s_ft.sid = esp_random();
    } while (!s_ft.sid);
    if (target) {
        s_ft.targeted = true;
        s_ft.dst = via ? via : target;
        s_ft.relay_for = via ? target : 0;
        s_ft.peer[0].num = s_ft.dst;
        s_ft.npeer = 1;
    } else {
        Lock lk;  // the members expected to answer: every present member
        for (auto &x : s_nodes)
            if (x.used && x.present && !num_removed(x.num, &s_cfg) && s_ft.npeer < MAXS) {
                FoPeer &q = s_ft.peer[s_ft.npeer++];
                memset(&q, 0, sizeof(q));
                q.num = x.num;
            }
        for (int i = 0; i < s_cfg.n; ++i) {  // phase 6b: active members not present now are reported as not reached
            const RosterEntry &e = s_cfg.e[i];
            if ((e.flags & ROSTER_REMOVED) || e.num == s_self || s_ft.nabsent >= MAXS) continue;
            bool in = false;
            for (int k = 0; k < s_ft.npeer; ++k) in |= s_ft.peer[k].num == e.num;
            if (!in) s_ft.absent[s_ft.nabsent++] = e.num;
        }
        s_flast.magic = 0;  // a new whole-fleet update: the old result is void
        s_flast_del = true;
    }
    s_ft.t_start = now_ms();
    s_ft.phase = 1;
    s_ft.active = true;
    if (s_ft.relay_for) {
        snprintf(s_ft.msg, sizeof(s_ft.msg), "sending %lu bytes to relay #%u for #%u", (unsigned long)len, s_ft.dst, s_ft.relay_for);
    } else if (target) {
        snprintf(s_ft.msg, sizeof(s_ft.msg), "sending %lu bytes to #%u only", (unsigned long)len, s_ft.dst);
    } else {
        snprintf(s_ft.msg, sizeof(s_ft.msg), "sending %lu bytes to %d node(s)", (unsigned long)len, s_ft.npeer);
    }
    model_event("fleet update: %s (%u chunks)", s_ft.msg, s_ft.nch);
    return true;
}

// =============================================================================================
// phase 4: election, routing + relay, 2-way fleet time, STOP flood, BOOT press flood, remote commands,
// fleet state (STATUS -> master -> FLEET), node keys + key rotation, replay after reboot
// (docs/FLEET_DESIGN.md sections 5-8 and 12)
// =============================================================================================
static const uint32_t ALIVE_MS = 3500;  // a node is in the election / routing set while heard (HELLO or LSA)

static bool node_alive(const Node &x, uint32_t now)  // caller holds s_mtx
{
    if (!x.used || x.num == s_self || num_removed(x.num, &s_cfg)) return false;
    return x.present || (x.lsa_ms && now - x.lsa_ms < ALIVE_MS);
}

// Live lock (design section 6): this node or any node in the set is armed, arming, waiting for its BOOT
// press, running a sequence or holds a loaded cue list. Caller holds s_mtx.
static bool fleet_live(uint32_t now)
{
    if (own_flags() & NF_LIVE) return true;
    for (auto &x : s_nodes)
        if (node_alive(x, now) && (x.lflags & NF_LIVE)) return true;
    return false;
}

// ---- scores and routes from the link-state database (both directions) ----
// Link cost ETX = 1 / (DR(a->b) x DR(b->a)) (x 100, integer: the C3 has no FPU); a direction below 0.1 =
// no link. Path cost with at most 3 hops (2 relays). score(n) = worst-case path cost from n to every
// alive node (the graph centre), x 1.5 for FAULT and x 1.5 for a low battery (all nodes FAULT = no change
// in the order: the penalty never leaves the fleet without a master). Ties: mean path cost, then number.
static const int MAXV = MAXS + 1;
static const uint32_t ETX_INF = 10000;  // "unreachable" (ETX 100)
struct Score {
    uint8_t num, state, flags, reach;
    uint16_t worst, mean, pen, eff;  // ETX x 100; pen x 100; eff = worst x pen / 100 (lower is better)
};
static Score s_sc[MAXV];
static int s_nsc = 0;
struct Route {
    uint8_t num, nh, hops;
    uint16_t cost;
};
static Route s_rt[MAXS];
static int s_nrt = 0;
static uint16_t s_cost[MAXV][MAXV];  // link ETX x 100 between s_vnum[i] and s_vnum[j], 0 = no link
static int8_t s_crssi[MAXV][MAXV];   // weaker RSSI of the two directions
static uint8_t s_vnum[MAXV];
static int s_nv = 0;

static uint8_t dr_at(int i, int j, uint32_t now, int8_t *rssi)  // DR (0..255) of s_vnum[i]'s HELLOs at s_vnum[j]
{
    uint8_t a = s_vnum[i], b = s_vnum[j];
    *rssi = -127;
    if (b == s_self) {
        Node *x = node_find(a);
        if (!x || !x->heard || now - x->last_ms > ROW_MS) return 0;
        *rssi = (int8_t)lroundf(x->rssi);
        return (uint8_t)lroundf(dr_of(*x, now) * 255.0f);
    }
    Node *y = node_find(b);
    if (!y || !y->nrow || now - y->row_ms > ALIVE_MS) return 0;
    for (int k = 0; k < y->nrow; ++k)
        if (y->row[k].num == a) {
            *rssi = y->row[k].rssi;
            return y->row[k].dr;
        }
    return 0;
}

static const Score *score_of(uint8_t num)  // caller holds s_mtx
{
    for (int k = 0; k < s_nsc; ++k)
        if (s_sc[k].num == num) return &s_sc[k];
    return nullptr;
}

static void elect_compute(uint32_t now)  // caller holds s_mtx
{
    int n = 0;
    s_vnum[n++] = s_self;
    for (auto &x : s_nodes)
        if (n < MAXV && node_alive(x, now)) s_vnum[n++] = x.num;
    s_nv = n;
    static uint8_t d[MAXV][MAXV];
    static int8_t rs[MAXV][MAXV];
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) d[i][j] = i == j ? 0 : dr_at(i, j, now, &rs[i][j]);
    for (int i = 0; i < n; ++i) {
        s_cost[i][i] = 0;
        for (int j = i + 1; j < n; ++j) {
            uint32_t c = 0;
            if (d[i][j] >= 26 && d[j][i] >= 26) {
                c = 100u * 255u * 255u / ((uint32_t)d[i][j] * d[j][i]);
                if (c > 9999) c = 9999;
            }
            s_cost[i][j] = s_cost[j][i] = (uint16_t)c;
            s_crssi[i][j] = s_crssi[j][i] = rs[i][j] < rs[j][i] ? rs[i][j] : rs[j][i];
        }
    }
    static uint32_t dist[MAXV], nd[MAXV];
    static uint8_t fh[MAXV], nfh[MAXV], hp[MAXV], nhp[MAXV];
    s_nrt = 0;
    for (int src = 0; src < n; ++src) {
        for (int j = 0; j < n; ++j) {
            dist[j] = j == src ? 0 : ETX_INF * 10;
            fh[j] = 0xFF;
            hp[j] = 0;
        }
        for (int round = 0; round < 3; ++round) {  // hop-limited Bellman-Ford: paths of <= 3 hops
            memcpy(nd, dist, sizeof(uint32_t) * n);
            memcpy(nfh, fh, n);
            memcpy(nhp, hp, n);
            for (int m = 0; m < n; ++m) {
                if (dist[m] >= ETX_INF * 10) continue;
                for (int j = 0; j < n; ++j) {
                    if (j == src || !s_cost[m][j]) continue;
                    uint32_t c = dist[m] + s_cost[m][j];
                    if (c < nd[j]) {
                        nd[j] = c;
                        nfh[j] = m == src ? (uint8_t)j : fh[m];
                        nhp[j] = hp[m] + 1;
                    }
                }
            }
            memcpy(dist, nd, sizeof(uint32_t) * n);
            memcpy(fh, nfh, n);
            memcpy(hp, nhp, n);
        }
        uint32_t worst = 0, sum = 0;
        uint8_t reach = 0;
        for (int j = 0; j < n; ++j) {
            if (j == src) continue;
            uint32_t c = dist[j];
            if (c < ETX_INF) {
                reach++;
            } else {
                c = ETX_INF;
            }
            if (c > worst) worst = c;
            sum += c;
        }
        Score &sc = s_sc[src];
        sc.num = s_vnum[src];
        sc.reach = reach;
        sc.worst = (uint16_t)(n > 1 ? worst : 100);
        sc.mean = (uint16_t)(n > 1 ? sum / (n - 1) : 100);
        if (src == 0) {
            sc.state = safety_state_now();
            sc.flags = own_flags();
            for (int j = 1; j < n && s_nrt < MAXS; ++j) {
                Route &r = s_rt[s_nrt++];
                r.num = s_vnum[j];
                r.nh = dist[j] < ETX_INF ? s_vnum[fh[j]] : 0;
                r.hops = hp[j];
                r.cost = (uint16_t)(dist[j] < ETX_INF ? dist[j] : ETX_INF);
            }
        } else {
            Node *x = node_find(sc.num);
            sc.state = x ? x->lstate : 0;
            sc.flags = x ? x->lflags : 0;
        }
        uint32_t pen = 100;
        if (sc.state == 3) pen = pen * 3 / 2;
        if (sc.flags & NF_BATT_LOW) pen = pen * 3 / 2;
        sc.pen = (uint16_t)pen;
        uint32_t eff = (uint32_t)sc.worst * pen / 100;
        sc.eff = (uint16_t)(eff > 65000 ? 65000 : eff);
    }
    s_nsc = n;
    for (int i = 1; i < n; ++i) {  // rank: score, then mean, then number
        Score x = s_sc[i];
        int k = i - 1;
        auto worse = [&](const Score &a, const Score &b) {
            if (a.eff != b.eff) return a.eff > b.eff;
            if (a.mean != b.mean) return a.mean > b.mean;
            return a.num > b.num;
        };
        while (k >= 0 && worse(s_sc[k], x)) {
            s_sc[k + 1] = s_sc[k];
            k--;
        }
        s_sc[k + 1] = x;
    }
    const Score *me = score_of(s_self);
    s_score_self = me ? me->eff : 0xFFFF;
}

static uint8_t route_next(uint8_t num)  // caller holds s_mtx; 0 = no route
{
    for (int k = 0; k < s_nrt; ++k)
        if (s_rt[k].num == num) return s_rt[k].nh;
    return 0;
}

// ---- floods ----
struct FloodH {
    uint8_t origin;
    uint16_t fseq;
} __attribute__((packed));
static uint16_t s_fseq = 0;
struct Seen {
    uint8_t type, origin;
    uint16_t seq;
    uint32_t t;
};
static Seen s_seen[32];
static int s_seen_i = 0;

static bool flood_new(uint8_t type, const FloodH &f, uint32_t now)
{
    for (auto &x : s_seen)
        if (x.t && x.type == type && x.origin == f.origin && x.seq == f.fseq && now - x.t < 30000) return false;
    Seen &w = s_seen[s_seen_i];
    w.type = type;
    w.origin = f.origin;
    w.seq = f.fseq;
    w.t = now | 1;
    s_seen_i = (s_seen_i + 1) % 32;
    return true;
}

// Originate a flood: pl starts with a FloodH (filled here). copies: sends in total (first one now).
static void flood_origin(uint8_t type, void *pl, size_t len, uint8_t copies, uint32_t now)
{
    FloodH *f = (FloodH *)pl;
    f->origin = s_self;
    f->fseq = ++s_fseq;
    flood_new(type, *f, now);
    tx_fleet(type, 0, 3, pl, len);
    if (copies > 1) relay_add(type, 3, pl, len, now + 3 + esp_random() % 5, copies - 1);
}

// Received flood frame: true if new (then relayed: `copies` sends; `now1` = the first one at once).
static bool s_rx_oldkey = false;  // the frame being handled came under the previous key: not relayed (but STOP)
static bool flood_rx(const Hdr &h, const uint8_t *pl, size_t len, uint32_t now, uint8_t copies, bool now1)
{
    if (len < sizeof(FloodH)) return false;
    FloodH f;
    memcpy(&f, pl, sizeof(f));
    if (!f.origin || f.origin == s_self || !flood_new(h.type, f, now)) return false;
    if (h.ttl > 1 && (!s_rx_oldkey || h.type == T_STOP)) {  // (a STOP is passed on under any key: safety first)
        if (now1) {
            tx_fleet(h.type, 0, h.ttl - 1, pl, len);
            s_c.flood_relay++;
            copies--;
        }
        if (copies) relay_add(h.type, h.ttl - 1, pl, len, now + 2 + esp_random() % 6, copies);
    }
    return true;
}

// ---- routed unicast (design section 5: hop by hop, at most 2 relays) ----
enum : uint8_t { K_STATUS = 1, K_PING, K_PONG, K_PONGFU, K_CMD, K_ACK, K_RESULT, K_RKACK, K_BBREQ, K_BBDATA,
                 K_CHREP, K_CHEVAL,  // phase 6b: channel scan report -> master, "re-evaluate" request -> master
                 K_RELIABLE = 0x80 };
struct RouteH {
    uint8_t origin, final, hops, kind;  // kind | K_RELIABLE: unicast with MAC acks + retries on every hop
} __attribute__((packed));

static void peer_ensure(const uint8_t mac[6])
{
    if (esp_now_is_peer_exist(mac)) return;
    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, mac, 6);
    p.ifidx = WIFI_IF_AP;
    p.channel = 0;
    p.encrypt = false;  // frames are sealed by the mesh layer
    if (esp_now_add_peer(&p) != ESP_OK) return;
    esp_now_rate_config_t rc = {};
    rc.phymode = WIFI_PHY_MODE_11B;
    rc.rate = WIFI_PHY_RATE_1M_L;
    esp_now_set_peer_rate_config(mac, &rc);
}

static bool rt_fwd(uint8_t *b, size_t len, uint32_t tag)
{
    RouteH *rh = (RouteH *)b;
    uint8_t nh = 0, mac[6] = {};
    bool have_mac = false;
    {
        Lock lk;
        nh = route_next(rh->final);
        Node *x = nh ? node_find(nh) : nullptr;
        if (x && x->present) {
            memcpy(mac, x->mac, 6);
            have_mac = true;
        }
    }
    if (!nh) {
        s_c.rt_noroute++;
        return false;
    }
    if ((rh->kind & K_RELIABLE) && have_mac) {
        peer_ensure(mac);
        tx_fleet(T_ROUTE, nh, 0, b, len, tag, mac);
    } else {
        tx_fleet(T_ROUTE, nh, 0, b, len, tag);
    }
    s_c.rt_tx++;
    return true;
}

static bool rt_send(uint8_t final, uint8_t kind, const void *body, size_t n, uint32_t tag = 0)
{
    if (!final || n + sizeof(RouteH) > MAXP) return false;
    static uint8_t b[MAXP];  // mesh task only
    RouteH *rh = (RouteH *)b;
    rh->origin = s_self;
    rh->final = final;
    rh->hops = 0;
    rh->kind = kind;
    memcpy(b + sizeof(RouteH), body, n);
    return rt_fwd(b, sizeof(RouteH) + n, tag);
}

// ---- STOP flood (design section 7) ----
struct StopP {
    FloodH f;
    int64_t t_fleet;  // fleet time of the STOP at the origin (latency measurement)
    uint8_t why;      // 1 web, 2 USB
} __attribute__((packed));
static volatile bool s_stop_out = false;
static volatile int64_t s_stop_out_us = 0;
static volatile uint8_t s_stop_why = 0;
static struct {
    uint8_t origin, hops, why;
    uint16_t seq;
    bool self, synced;
    int64_t t_fleet, rx_local;
    int32_t lat_us, done_us;  // receive (flag raised) and safety-task handling, vs the origin's fleet time
    uint32_t at_ms;
} s_ls;

static void stop_send(uint32_t now)
{
    StopP p = {};
    p.t_fleet = fleet_us(s_stop_out_us);
    p.why = s_stop_why;
    flood_origin(T_STOP, &p, sizeof(p), 3, now);
    memset(&s_ls, 0, sizeof(s_ls));
    s_ls.origin = s_self;
    s_ls.seq = p.f.fseq;
    s_ls.why = p.why;
    s_ls.self = true;
    s_ls.synced = synced(now);
    s_ls.t_fleet = p.t_fleet;
    s_ls.rx_local = s_stop_out_us;
    s_ls.done_us = INT32_MIN;
    s_ls.at_ms = now;
}

static void on_stop(const Hdr &h, const Rx &r, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(StopP)) return;
    StopP p;
    memcpy(&p, pl, sizeof(p));
    if (p.f.origin == s_self) return;
    {  // de-duplicate first, raise the STOP flag at once, then rebroadcast (3x)
        FloodH f = p.f;
        for (auto &x : s_seen)
            if (x.t && x.type == T_STOP && x.origin == f.origin && x.seq == f.fseq && now - x.t < 30000) return;
    }
    char who[24];
    snprintf(who, sizeof(who), "mesh STOP from #%u", p.f.origin);
    safety_stop(who);
    flood_rx(h, pl, n, now, 3, true);
    safety_stop_kick();  // handled now, after the relay
    memset(&s_ls, 0, sizeof(s_ls));
    s_ls.origin = p.f.origin;
    s_ls.seq = p.f.fseq;
    s_ls.why = p.why;
    s_ls.hops = (uint8_t)(3 - h.ttl + 1);
    s_ls.synced = synced(now);
    s_ls.t_fleet = p.t_fleet;
    s_ls.rx_local = r.t_us;
    s_ls.lat_us = (int32_t)(fleet_us(r.t_us) - p.t_fleet);
    s_ls.done_us = INT32_MIN;
    s_ls.at_ms = now;
    model_event("mesh: STOP from #%u (%s), %u hop(s), %ld us after it was raised", p.f.origin, p.why == 2 ? "USB" : "web",
                s_ls.hops, (long)s_ls.lat_us);
}

static void stop_done_step(void)
{
    if (!s_ls.at_ms || s_ls.done_us != INT32_MIN) return;
    int64_t d = safety_stop_done_us();
    if (d >= s_ls.rx_local) s_ls.done_us = (int32_t)(fleet_us(d) - s_ls.t_fleet);
}

// ---- master claims ----
static bool claim_better(uint32_t e1, uint16_t s1, uint8_t n1, uint32_t e2, uint16_t s2, uint8_t n2)
{
    if (e1 != e2) return e1 > e2;
    if (s1 != s2) return s1 < s2;
    return n1 < n2;
}

static uint32_t s_era = 0, s_fsec_base = 0, s_fsec_ms = 0;  // fleet session clock (FLEET record)
static portMUX_TYPE s_era_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_lost_ep = 0;

static void master_set(uint8_t num, uint32_t ep, uint16_t sc, uint32_t ev, uint32_t now, const char *why)
{
    bool changed = num != s_master;
    uint8_t prev = s_master;
    if (num == s_self && !s_claim) {  // taking over: continue the fleet time base exactly as estimated now
        offset_select(now);
        s_off1_us = s_offset_us;
    }
    s_master = num;
    s_mepoch = ep;
    s_mscore = sc;
    s_mev_ms = ev;
    s_m_since = now;
    s_claim = num == s_self;
    if (ep > s_epoch_max) s_epoch_max = ep;
    s_lost_ms = 0;
    s_chal = 0;
    s_live_defer_logged = false;
    s_unreach_logged = false;
    snprintf(s_mwhy, sizeof(s_mwhy), "%s", why);
    if (changed) {
        s_mchange_ms = now;
        s_c.master_changes++;
        bb_master(num, prev, ep, why);
    }
    if (s_claim && !s_era) {  // first master of a session era (fleet-wide web sessions)
        portENTER_CRITICAL(&s_era_mux);
        s_era = esp_random() | 1;
        s_fsec_base = 0;
        s_fsec_ms = now;
        portEXIT_CRITICAL(&s_era_mux);
        bb_era(s_era, 0);
    }
    model_event("mesh: master #%u (epoch %lu): %s", num, (unsigned long)ep, why);
}

static void consider_claim(uint8_t num, uint32_t ep, uint16_t sc, uint32_t ev, uint32_t now)  // caller holds s_mtx
{
    if (!s_cfgd || !num || num > 99 || num_removed(num, &s_cfg) || (int32_t)(now - ev) >= (int32_t)LOST_MS) return;
    if (ep > s_epoch_max) s_epoch_max = ep;
    if (num == s_self && !s_claim) return;  // a stale view of an own earlier claim: never adopt oneself
    if (s_master && num == s_master && ep == s_mepoch) {  // same claim: fresher evidence
        if ((int32_t)(ev - s_mev_ms) > 0) s_mev_ms = ev;
        return;
    }
    // just lost: a neighbour's evidence brings the lost master back only if it is clearly fresh (no flapping
    // while everybody's evidence runs out together)
    if (!s_master && s_lost_ms && num == s_lost_num && ep <= s_lost_ep && (int32_t)(now - ev) > (int32_t)(LOST_MS / 2)) return;
    bool have = s_master != 0;
    if (have && !claim_better(ep, sc, num, s_mepoch, s_mscore, s_master)) return;
    // only a master this node can reach (a route over two-way links): a node that hears nobody (receiver
    // failed, test: meshctl rxdrop) but is heard by all must not take the fleet over
    if (num != s_self && !route_next(num)) {
        if (!s_unreach_logged) model_event("mesh: claim of #%u (epoch %lu) ignored: no two-way link to it", num, (unsigned long)ep);
        s_unreach_logged = true;
        return;
    }
    // live lock: an established master is not replaced by a better claim of the same or a lower epoch (e.g. a
    // merge) while live. Since a lost master no longer disarms (field policy), armed nodes elect too, so the lock
    // must not freeze two masters (review 2026-12-08 #2): a claim with a higher epoch (a re-election after a
    // loss), a master of one (epoch 0) and a mastership younger than SETTLE_MS always give way. Every master
    // continues the old fleet time base, so following one does not move the clock.
    // A master that hears a better claim of its own epoch (two parts of a split fleet that elected separately)
    // gives way too; its followers then lose it and follow the better one (same time base: both came from the
    // same lost master).
    bool live = fleet_live(now) || (safety_live_flags() & (LIVE_ARMED | LIVE_ARMING));
    if (have && live && s_mepoch != 0 && ep <= s_mepoch && now - s_m_since > SETTLE_MS && !(s_claim && ep == s_mepoch)) {
        if (!s_live_defer_logged) model_event("mesh: claim of #%u (epoch %lu) deferred: fleet is live", num, (unsigned long)ep);
        s_live_defer_logged = true;
        return;
    }
    char why[64];
    if (have) {
        snprintf(why, sizeof(why), "better claim than #%u epoch %lu", s_master, (unsigned long)s_mepoch);
    } else {
        snprintf(why, sizeof(why), "claim heard (score %.2f)", sc / 100.0f);
    }
    master_set(num, ep, sc, ev, now, why);
}

struct HandoverP {
    FloodH f;
    uint8_t from, to;
    uint32_t from_boot, epoch;
    uint16_t score;
    int64_t t_fleet;
} __attribute__((packed));

static void master_step(uint32_t now)
{
    if (!s_cfgd) return;
    uint8_t ho_to = 0;
    uint32_t ho_ep = 0;
    uint16_t ho_sc = 0;
    bool lost_live = false;
    {
        Lock lk;
        elect_compute(now);
        if (s_claim) {
            s_mev_ms = now;
            const Score *me = score_of(s_self), *best = nullptr;
            for (int k = 0; k < s_nsc; ++k)
                if (s_sc[k].num != s_self) {
                    best = &s_sc[k];
                    break;
                }
            // takeover: a challenger that reaches every alive node and is >= 25 % better (score <= 0.8 x
            // the master's) for 20 s continuously, never while live; then an explicit handover (epoch + 1)
            bool cond = me && best && best->reach + 1 == s_nsc && (uint32_t)best->eff * 100 <= (uint32_t)me->eff * 80 &&
                        !fleet_live(now);
            if (!cond) {
                s_chal = 0;
            } else if (s_chal != best->num) {
                s_chal = best->num;
                s_chal_since = now;
            } else if (now - s_chal_since >= TAKEOVER_MS) {
                ho_to = best->num;
                ho_ep = s_epoch_max + 1;
                ho_sc = best->eff;
                char why[72];
                snprintf(why, sizeof(why), "handover from #%u (%.2f vs %.2f, 20 s)", s_self, best->eff / 100.0f,
                         me->eff / 100.0f);
                master_set(ho_to, ho_ep, ho_sc, now, now, why);
            }
        } else if (s_master && now - s_mev_ms >= LOST_MS) {
            s_lost_num = s_master;
            s_lost_ep = s_mepoch;
            s_lost_ms = now;
            s_master = 0;
            s_mchange_ms = now;
            lost_live = (safety_live_flags() & (LIVE_ARMED | LIVE_ARMING | LIVE_PENDING | LIVE_SEQ_RUN)) != 0;
            model_event("ALARM mesh: master #%u lost (no sign of life for %lu ms)%s", s_lost_num,
                        (unsigned long)(now - s_mev_ms), lost_live ? " while live: stays armed, cue lists go on" : "");
        } else if (!s_master && (!s_listening || (int32_t)(now - s_listen_until) >= 0)) {
            s_listening = false;
            // election: the best-ranked node claims at once, the next one after 0.5 s if no claim came, ...
            uint32_t t0 = s_lost_ms ? s_lost_ms : s_listen_until;
            int rank = 0;
            bool found = false;
            for (int k = 0; k < s_nsc; ++k) {
                if (s_sc[k].num == s_lost_num && s_lost_ms && now - s_lost_ms < 5000) continue;
                if (s_sc[k].num == s_self) {
                    found = true;
                    break;
                }
                rank++;
            }
            // Hearing nobody right now (no HELLO from any other node for 750 ms): this node is the one cut off
            // (its receiver, or every other node is gone). It becomes a fleet of one with epoch 0: every
            // claim of a connected master is better, so a node that hears nobody but is heard by all (its
            // old link rows still look fine for a few seconds) does not out-vote the fleet.
            bool hears = false;
            for (auto &x : s_nodes)
                if (x.used && x.heard && x.num != s_lost_num && now - x.last_ms < 750) hears = true;
            const Score *me = score_of(s_self);
            bool alone = !hears || !me || !me->reach;
            if (alone) rank = 2;  // waits 1 s: a fleet that answers again is followed instead
            // an armed node may claim too (field policy: a lost master never disarms, the fleet needs a new one);
            // a node without a fleet time base since boot (e.g. rebooted mid-show) never claims while the fleet is
            // live: the live nodes would follow its uptime clock (the next ranked node claims instead)
            if (found && now - t0 >= (uint32_t)rank * CLAIM_STEP_MS && (s_offset_valid || !fleet_live(now))) {
                char why[64];
                snprintf(why, sizeof(why), alone ? "alone: master of itself (epoch 0)" : "elected (rank %d of %d, score %.2f)",
                         rank + 1, s_nsc, s_score_self / 100.0f);
                master_set(s_self, alone ? 0 : s_epoch_max + 1, s_score_self, now, now, why);
            }
        }
    }
    // Field policy (owner, 2026-12-08): a lost master never disarms. Armed nodes stay armed (arm timeout, STOP
    // and the node's own web page still apply), running or pending cue lists go on on the fleet clock.
    if (lost_live) model_event("ANOMALY: master lost while live (kept armed)");
    if (ho_to) {
        HandoverP p = {};
        p.from = s_self;
        p.to = ho_to;
        p.from_boot = s_epoch;
        p.epoch = ho_ep;
        p.score = ho_sc;
        p.t_fleet = fleet_us(esp_timer_get_time());
        flood_origin(T_HANDOVER, &p, sizeof(p), 3, now);
    }
}

static void on_handover(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(HandoverP) || !flood_rx(h, pl, n, now, 1, false)) return;
    HandoverP p;
    memcpy(&p, pl, sizeof(p));
    Lock lk;
    if (s_master == p.to && s_mepoch == p.epoch) return;  // followed already (from the old master's HELLO)
    // only from the master this node follows, from its current boot, recent (replay after a reboot)
    Node *f = node_find(p.from);
    int64_t age = fleet_us(esp_timer_get_time()) - p.t_fleet;
    if (p.from != s_master || !f || f->boot != p.from_boot || p.epoch <= s_mepoch || num_removed(p.to, &s_cfg) ||
        (synced(now) && (age > 3000000 || age < -3000000))) {
        model_event("mesh: handover #%u -> #%u ignored (not current / stale)", p.from, p.to);
        return;
    }
    char why[64];
    snprintf(why, sizeof(why), "handover from #%u", p.from);
    master_set(p.to, p.epoch, p.score, now, now, why);
}

// ---- BOOT press flood (design section 7: the confirmation may come from any node) ----
struct PressP {
    FloodH f;
    int64_t t_fleet;  // release time of the press (fleet time)
} __attribute__((packed));
static struct {
    bool on, deb_low;
    int64_t raw_since, low_since, high_since;
} s_btn;

static void press_monitor(uint32_t now)
{
    bool any = (own_flags() & LIVE_PENDING) != 0;
    if (!any) {
        Lock lk;
        for (auto &x : s_nodes)
            if (node_alive(x, now) && (x.lflags & LIVE_PENDING)) any = true;
    }
    if (!any) {
        s_btn.on = false;
        return;
    }
    int64_t t = esp_timer_get_time();
    bool raw_low = gpio_get_level((gpio_num_t)PIN_BOOT_BTN) == 0;
    if (!s_btn.on) {  // window opened: the button must be seen released first
        memset(&s_btn, 0, sizeof(s_btn));
        s_btn.on = true;
        s_btn.deb_low = raw_low;
        s_btn.high_since = raw_low ? 0 : t;
        return;
    }
    if (raw_low == s_btn.deb_low) {
        s_btn.raw_since = 0;
        return;
    }
    // the same rules as the local press (safety.cpp arm_pending_step): debounce 20 ms, released >= 100 ms
    // before, 50 ms .. 3 s, taken on release
    if (!s_btn.raw_since) s_btn.raw_since = t;
    if (t - s_btn.raw_since < 20000) return;
    int64_t te = s_btn.raw_since;
    s_btn.raw_since = 0;
    s_btn.deb_low = raw_low;
    if (raw_low) {
        s_btn.low_since = te;
        return;
    }
    int64_t len = s_btn.low_since ? te - s_btn.low_since : 0;
    bool before = s_btn.high_since && s_btn.low_since - s_btn.high_since >= 100000;
    s_btn.high_since = te;
    bool valid = s_btn.low_since && before && len >= 50000 && len <= 3000000;
    s_btn.low_since = 0;
    if (!valid) return;
    if (!synced(now)) {
        model_event("BOOT press not sent to the fleet: no fleet time");
        return;
    }
    PressP p = {};
    p.t_fleet = fleet_us(te);
    flood_origin(T_PRESS, &p, sizeof(p), 3, now);
    safety_remote_press(te);
    model_event("BOOT press on this node sent to the fleet (arm confirmation)");
}

static void on_press(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(PressP) || !flood_rx(h, pl, n, now, 2, true)) return;
    PressP p;
    memcpy(&p, pl, sizeof(p));
    int64_t age = fleet_us(esp_timer_get_time()) - p.t_fleet;
    if (!synced(now) || age < -200000 || age > 1000000) {  // stale / replayed / no common clock
        model_event("BOOT press from #%u ignored (%s)", p.f.origin, synced(now) ? "stale" : "no fleet time");
        return;
    }
    if (safety_live_flags() & LIVE_PENDING) model_event("BOOT press on #%u: confirms the pending arm request", p.f.origin);
    safety_remote_press(p.t_fleet - s_offset_us);
}

// ---- fleet state: STATUS (every node -> master, 1 Hz), FLEET + FLEET_TXT (master flood) ----
enum : uint8_t { FLT_FAULT = 1, FLT_SELFTEST = 2, FLT_BATT = 4, FLT_SYNC = 8 };
struct StatusP {
    uint8_t state, flags, faults;
    int8_t temp;
    uint16_t vrest_mv;
    uint8_t ch_ok, ch_plug;  // channels: plug + continuity OK / any plug
    int32_t resid_us;        // fleet clock: 2-way residual (median), INT32_MIN = none
    uint16_t rtt_us;
    uint8_t synced, kv;
    uint32_t cfg_ver, up_s;
    int32_t stop_lat_us;  // last STOP: handled here, vs raised at the origin (INT32_MIN = none)
    uint16_t stop_seq;
    uint8_t stop_origin;
    char name[16];
    char fault[24];
    char build[8];
    // phase 7 (FLEET_DESIGN 12f): the head LED codes this node shows (ledpat.h) + its last show start
    uint8_t led_h0, led_h1, led_f, show_st;
    int32_t show_first_us, show_max_us;  // lateness of the first cue / largest |lateness| (us; INT32_MIN = none)
    uint32_t show_t_ms;                  // fleet start time T (low 32 bits of the fleet ms; 0 = local start)
    // DMX/RDM (docs/DMX_RDM_INTERFACE.md, 2026-12-26): per-node detail for the master's RDM responder. An older
    // node sends the record without these fields (accepted; shown as unknown).
    uint16_t vsys_mv, vfire_mv;
    uint8_t jcode[NCH / 2];  // per jack, 4 bits each (low nibble = even jack): RdmJack codes
    uint16_t dmx_addr;       // this node's DMX start address (1..487)
    uint8_t anom_n;          // ANOMALY events since boot (saturating)
} __attribute__((packed));
static const size_t STATUSP_V1 = offsetof(StatusP, vsys_mv);
enum : uint8_t { FS_PRESENT = 1, FS_MASTER = 2, FS_SYNCED = 4, FS_CFG = 8, FS_BUILD = 16, FS_SEEN = 32, FS_KV = 64 };
struct FlNode {  // master: from STATUS; members: from FLEET / FLEET_TXT
    uint8_t num, st;
    uint16_t age_s;  // members: the master's last-seen age when the record was made (0xFFFF = never)
    uint32_t t_ms;   // master: last STATUS; members: last FLEET record that listed it
    StatusP s;
    uint8_t ext;     // master: the last STATUS had the DMX/RDM fields
    uint32_t st_ms;  // master: last STATUS received while this node was master (0 = none yet)
};
static FlNode s_fl[MAXS];
static uint32_t s_fl_ms = 0;  // members: last FLEET record
static uint8_t s_fl_txt_i = 0;
struct FleetE {
    uint8_t num, st, state, flags, faults;
    int8_t temp;
    uint16_t vrest_mv;
    int16_t resid_10us;
    uint16_t rtt_us, age_s;
    int16_t stop_100us;
    uint8_t ch_ok, ch_plug;
    uint8_t led_h0, led_h1, led_f, show_st;  // phase 7
    int16_t show_first_us;                   // clamped +-32767 us, INT16_MIN = none
    uint16_t show_max_us;                    // clamped 65535
} __attribute__((packed));
struct FleetHdrP {
    FloodH f;
    uint32_t m_epoch, era, fsec, cfg_ver;
    uint8_t page, npages, n;
} __attribute__((packed));
static const int FLEET_PER = (int)((MAXP - sizeof(FleetHdrP)) / sizeof(FleetE));
struct FleetTxtP {
    FloodH f;
    uint8_t num;
    char name[16], fault[24], build[8];
} __attribute__((packed));

static FlNode *fl_get(uint8_t num, bool create)  // caller holds s_mtx
{
    for (auto &x : s_fl)
        if (x.num == num) return &x;
    if (!create) return nullptr;
    FlNode *v = nullptr;
    for (auto &x : s_fl)
        if (!x.num) {
            v = &x;
            break;
        }
    if (!v)  // full: the oldest
        for (auto &x : s_fl)
            if (!v || (int32_t)(x.t_ms - v->t_ms) < 0) v = &x;
    memset(v, 0, sizeof(*v));
    v->num = num;
    v->age_s = 0xFFFF;
    v->s.resid_us = INT32_MIN;
    v->s.stop_lat_us = INT32_MIN;
    v->s.show_first_us = INT32_MIN;
    return v;
}

static void scpy(char *d, size_t n, const char *src)  // truncating copy (short fields of the fleet record)
{
    size_t l = strnlen(src, n - 1);
    memcpy(d, src, l);
    d[l] = 0;
}

static DevInfo s_dev;  // mesh task: own status snapshot
static ChanInfo s_dev_ch[NCH];
static void status_make(StatusP *p, uint32_t now)
{
    memset(p, 0, sizeof(*p));
    bool have = model_snapshot(&s_dev, s_dev_ch, 5);
    uint8_t cls[NCH];
    int nc = model_ch_classes(cls);
    p->state = safety_state_now();
    if (have) {
        float vr = s_dev.vsys_rest;
        s_batt_low = vr > VSYS_PRESENT_V && vr < ARM_MIN_REST_V;
        p->vrest_mv = (uint16_t)(vr > 0 ? vr * 1000 : 0);
        p->temp = isfinite(s_dev.temp_c) ? (int8_t)lroundf(s_dev.temp_c) : -128;
        scpy(p->fault, sizeof(p->fault), s_dev.fault);
        if (s_dev.st.overall != 1) p->faults |= FLT_SELFTEST;
    }
    p->flags = own_flags();
    if (p->state == 3) p->faults |= FLT_FAULT;
    if (s_batt_low) p->faults |= FLT_BATT;
    if (!synced(now)) p->faults |= FLT_SYNC;
    memset(p->jcode, (RJ_UNKNOWN << 4) | RJ_UNKNOWN, sizeof(p->jcode));
    p->dmx_addr = dmx_start_address();
    uint32_t an = model_anomaly_count();
    p->anom_n = (uint8_t)(an > 255 ? 255 : an);
    if (have) {
        p->vsys_mv = (uint16_t)(s_dev.vsys > 0 ? s_dev.vsys * 1000 : 0);
        p->vfire_mv = (uint16_t)(s_dev.vfire > 0 ? s_dev.vfire * 1000 : 0);
        for (int i = 0; i < NCH; ++i) {
            uint8_t c = s_dev_ch[i].fired ? (uint8_t)RJ_FIRED : rdm_jack_code(s_dev_ch[i].cls);
            p->jcode[i / 2] = (uint8_t)((p->jcode[i / 2] & (i & 1 ? 0x0F : 0xF0)) | (i & 1 ? c << 4 : c));
        }
    }
    for (int i = 0; i < nc; ++i) {
        if (cls[i] == C_MATCH) p->ch_ok++;
        if (cls[i] == C_MATCH || cls[i] == C_OPEN || cls[i] == C_SHORT) p->ch_plug++;
    }
    p->resid_us = s_claim ? 0 : (s_off2_n ? (int32_t)s_resid_us : INT32_MIN);
    p->rtt_us = s_claim ? 0 : (uint16_t)(s_rtt_us > 65535 ? 65535 : s_rtt_us);
    p->synced = synced(now);
    p->kv = s_kc ? s_kc->kv : 0;
    p->cfg_ver = s_cfg_ver;
    p->up_s = now / 1000;
    p->stop_lat_us = s_ls.at_ms ? s_ls.done_us : INT32_MIN;
    p->stop_seq = s_ls.seq;
    p->stop_origin = s_ls.origin;
    scpy(p->name, sizeof(p->name), id_settings()->name);
    scpy(p->build, sizeof(p->build), OFW_BUILD_HASH);
    uint32_t lc = led_codes_packed();
    p->led_h0 = (uint8_t)lc;
    p->led_h1 = (uint8_t)(lc >> 8);
    p->led_f = (uint8_t)(lc >> 16);
    uint8_t sst;
    int32_t sf, sm;
    uint32_t stm;
    safety_show_info(&sst, &sf, &sm, &stm);  // (packed members: no pointers into p)
    p->show_st = sst;
    p->show_first_us = sf;
    p->show_max_us = sm;
    p->show_t_ms = stm;
}

static void status_step(uint32_t now)
{
    StatusP p;
    status_make(&p, now);
    if (s_claim) {
        Lock lk;
        FlNode *e = fl_get(s_self, true);
        e->s = p;
        e->t_ms = now;
        e->ext = 1;
        e->st_ms = now | 1;
    } else if (s_master) {
        rt_send(s_master, K_STATUS | K_RELIABLE, &p, sizeof(p));
    }
}

static void fleet_step(uint32_t now)  // master, 1 Hz
{
    if (!s_claim) return;
    static uint8_t buf[MAXP];
    FleetHdrP *fh = (FleetHdrP *)buf;
    FleetE *fe = (FleetE *)(buf + sizeof(FleetHdrP));
    static uint8_t nums[MAXS + ROSTER_MAX];
    int nn = 0;
    {
        Lock lk;
        for (int i = 0; i < s_cfg.n; ++i)
            if (!(s_cfg.e[i].flags & ROSTER_REMOVED) && nn < (int)sizeof(nums)) nums[nn++] = s_cfg.e[i].num;
        for (auto &x : s_fl) {
            if (!x.num || num_removed(x.num, &s_cfg)) continue;
            bool dup = false;
            for (int k = 0; k < nn; ++k) dup |= nums[k] == x.num;
            if (!dup && nn < (int)sizeof(nums)) nums[nn++] = x.num;
        }
    }
    int npages = (nn + FLEET_PER - 1) / FLEET_PER;
    uint32_t era, fsec;
    portENTER_CRITICAL(&s_era_mux);
    era = s_era;
    fsec = s_fsec_base + (now - s_fsec_ms) / 1000;
    portEXIT_CRITICAL(&s_era_mux);
    for (int pg = 0; pg < npages; ++pg) {
        memset(buf, 0, sizeof(buf));
        fh->m_epoch = s_mepoch;
        fh->era = era;
        fh->fsec = fsec;
        fh->cfg_ver = s_cfg_ver;
        fh->page = pg;
        fh->npages = npages;
        {
            Lock lk;
            for (int k = pg * FLEET_PER; k < nn && fh->n < FLEET_PER; ++k) {
                FleetE &e = fe[fh->n++];
                e.num = nums[k];
                e.age_s = 0xFFFF;
                e.resid_10us = INT16_MIN;
                e.stop_100us = INT16_MIN;
                e.show_first_us = INT16_MIN;
                FlNode *x = fl_get(nums[k], false);
                if (!x || !x->t_ms) continue;
                bool pres = x->num == s_self || now - x->t_ms < ALIVE_MS;
                e.st = FS_SEEN | (pres ? FS_PRESENT : 0) | (x->num == s_self ? FS_MASTER : 0) | (x->s.synced ? FS_SYNCED : 0) |
                       (x->s.cfg_ver != s_cfg_ver ? FS_CFG : 0) | (strncmp(x->s.build, OFW_BUILD_HASH, 7) ? FS_BUILD : 0) |
                       (s_kc && x->s.kv != s_kc->kv ? FS_KV : 0);
                x->st = e.st;
                e.state = x->s.state;
                e.flags = x->s.flags;
                e.faults = x->s.faults;
                e.temp = x->s.temp;
                e.vrest_mv = x->s.vrest_mv;
                int32_t rs = x->s.resid_us;
                e.resid_10us = rs == INT32_MIN ? INT16_MIN : (int16_t)(rs / 10 > 32767 ? 32767 : rs / 10 < -32767 ? -32767 : rs / 10);
                e.rtt_us = x->s.rtt_us;
                e.age_s = x->num == s_self ? 0 : (uint16_t)((now - x->t_ms) / 1000 > 65000 ? 65000 : (now - x->t_ms) / 1000);
                int32_t sl = x->s.stop_lat_us;
                e.stop_100us = sl == INT32_MIN ? INT16_MIN : (int16_t)(sl / 100 > 32767 ? 32767 : sl / 100 < -32767 ? -32767 : sl / 100);
                e.ch_ok = x->s.ch_ok;
                e.ch_plug = x->s.ch_plug;
                e.led_h0 = x->s.led_h0;
                e.led_h1 = x->s.led_h1;
                e.led_f = x->s.led_f;
                e.show_st = x->s.show_st;
                int32_t sf = x->s.show_first_us;
                e.show_first_us = sf == INT32_MIN ? INT16_MIN : (int16_t)(sf > 32767 ? 32767 : sf < -32767 ? -32767 : sf);
                e.show_max_us = (uint16_t)(x->s.show_max_us > 65535 ? 65535 : x->s.show_max_us < 0 ? 0 : x->s.show_max_us);
            }
        }
        flood_origin(T_FLEET, buf, sizeof(FleetHdrP) + fh->n * sizeof(FleetE), 1, now);
    }
    // one text record per second, round robin
    FleetTxtP t = {};
    {
        Lock lk;
        for (int k = 0; k < MAXS; ++k) {
            FlNode &x = s_fl[(s_fl_txt_i + k) % MAXS];
            if (!x.num || !x.t_ms) continue;
            s_fl_txt_i = (uint8_t)((s_fl_txt_i + k + 1) % MAXS);
            t.num = x.num;
            memcpy(t.name, x.s.name, sizeof(t.name));
            memcpy(t.fault, x.s.fault, sizeof(t.fault));
            memcpy(t.build, x.s.build, sizeof(t.build));
            break;
        }
    }
    if (t.num) flood_origin(T_FLEETTXT, &t, sizeof(t), 1, now);
}

static void on_fleet(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n < sizeof(FleetHdrP) || !flood_rx(h, pl, n, now, 1, false)) return;
    FleetHdrP fh;
    memcpy(&fh, pl, sizeof(fh));
    if (fh.n > FLEET_PER || n != sizeof(FleetHdrP) + fh.n * sizeof(FleetE) || fh.f.origin != s_master || s_claim) return;
    portENTER_CRITICAL(&s_era_mux);
    bool era_new = fh.era && fh.era != s_era;
    s_era = fh.era;
    s_fsec_base = fh.fsec;
    s_fsec_ms = now;
    portEXIT_CRITICAL(&s_era_mux);
    if (era_new) {
        model_event("mesh: session clock of master #%u adopted", fh.f.origin);
        bb_era(fh.era, fh.fsec);
    }
    Lock lk;
    s_fl_ms = now;
    for (int i = 0; i < fh.n; ++i) {
        FleetE e;
        memcpy(&e, pl + sizeof(FleetHdrP) + i * sizeof(FleetE), sizeof(e));
        if (!e.num || e.num > 99) continue;
        FlNode *x = fl_get(e.num, true);
        x->st = e.st;
        x->age_s = e.age_s;
        x->t_ms = now;
        x->s.state = e.state;
        x->s.flags = e.flags;
        x->s.faults = e.faults;
        x->s.temp = e.temp;
        x->s.vrest_mv = e.vrest_mv;
        x->s.resid_us = e.resid_10us == INT16_MIN ? INT32_MIN : (int32_t)e.resid_10us * 10;
        x->s.rtt_us = e.rtt_us;
        x->s.stop_lat_us = e.stop_100us == INT16_MIN ? INT32_MIN : (int32_t)e.stop_100us * 100;
        x->s.ch_ok = e.ch_ok;
        x->s.ch_plug = e.ch_plug;
        x->s.synced = (e.st & FS_SYNCED) != 0;
        x->s.led_h0 = e.led_h0;
        x->s.led_h1 = e.led_h1;
        x->s.led_f = e.led_f;
        x->s.show_st = e.show_st;
        x->s.show_first_us = e.show_first_us == INT16_MIN ? INT32_MIN : e.show_first_us;
        x->s.show_max_us = e.show_max_us;
    }
}

static void on_fleet_txt(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(FleetTxtP) || !flood_rx(h, pl, n, now, 1, false)) return;
    FleetTxtP t;
    memcpy(&t, pl, sizeof(t));
    if (t.f.origin != s_master || s_claim || !t.num) return;
    t.name[sizeof(t.name) - 1] = 0;
    t.fault[sizeof(t.fault) - 1] = 0;
    t.build[sizeof(t.build) - 1] = 0;
    Lock lk;
    FlNode *x = fl_get(t.num, true);
    memcpy(x->s.name, t.name, sizeof(t.name));
    memcpy(x->s.fault, t.fault, sizeof(t.fault));
    memcpy(x->s.build, t.build, sizeof(t.build));
}

// ---- 2-way fleet time (design section 7): PING -> master, PONG (t2) + follow-up (t3) ----
struct PingP {
    uint16_t pid;
} __attribute__((packed));
struct PongP {
    uint16_t pid;
    int64_t t;  // PONG: t2 = master receive time of the PING; follow-up: t3 = send time of the PONG (fleet)
} __attribute__((packed));

static void ping_step(uint32_t now)
{
    if (s_claim || !s_master) return;
    s_pg.pid++;
    s_pg.t1 = s_pg.t2 = s_pg.t4 = 0;
    if (s_pg.master != s_master) {  // new master: start over
        s_pg.master = s_master;
        s_off2_n = 0;
        s_off2_i = 0;
    }
    PingP p = {s_pg.pid};
    rt_send(s_master, K_PING, &p, sizeof(p), TG_PING | s_pg.pid);
    s_ping_tx++;
}

static void ping_sample(int64_t t3, uint32_t now)
{
    int64_t t1 = s_pg.t1, t2 = s_pg.t2, t4 = s_pg.t4;
    if (!t1 || !t2 || !t4) return;
    int64_t theta = ((t2 - t1) + (t3 - t4)) / 2;  // fleet - local
    int64_t rtt = (t4 - t1) - (t3 - t2);
    s_pg.t1 = 0;
    if (rtt < 0 || rtt > 100000) return;
    int64_t tm = t1 + (t4 - t1) / 2;  // local time of the sample
    s_off2_s[s_off2_i] = theta;
    s_rtt_s[s_off2_i] = rtt;
    s_o2_t[s_off2_i] = tm;
    // how far the clock in use was off at this sample (the fit predicts the drift between samples)
    s_res_s[s_off2_i] = theta - (two_way_ok(now) ? off2_at(tm) : s_offset_us);
    s_off2_i = (s_off2_i + 1) % 8;
    if (s_off2_n < 8) s_off2_n++;
    auto med = [](const int64_t *v, int n) {
        int64_t t[8];
        memcpy(t, v, sizeof(int64_t) * n);
        for (int a = 1; a < n; ++a) {
            int64_t x = t[a];
            int b = a - 1;
            while (b >= 0 && t[b] > x) {
                t[b + 1] = t[b];
                b--;
            }
            t[b + 1] = x;
        }
        return t[n / 2];
    };
    s_off2_us = med(s_off2_s, s_off2_n);
    s_rtt_us = med(s_rtt_s, s_off2_n);
    s_resid_us = med(s_res_s, s_off2_n);
    // The crystals differ by up to tens of ppm (measured: ~40 us/s between two nodes), so a plain median of
    // 16 s of samples lags by hundreds of us. Least-squares line (offset over local time) through the
    // samples whose round trip is <= 1.5 x the median (queueing outliers out); offset = line at time t.
    {
        double st = 0, so = 0, stt = 0, sto = 0;
        int k = 0;
        int64_t t0 = s_o2_t[(s_off2_i + 7) % 8], o0 = theta;
        for (int i = 0; i < s_off2_n; ++i) {
            if (s_rtt_s[i] * 2 > s_rtt_us * 3) continue;
            double x = (double)(s_o2_t[i] - t0), y = (double)(s_off2_s[i] - o0);
            st += x;
            so += y;
            stt += x * x;
            sto += x * y;
            k++;
        }
        double den = k * stt - st * st;
        double b = (k >= 3 && den > 1e12) ? (k * sto - st * so) / den : 0.0;  // needs >= ~4 s of samples
        if (b > 2e-4 || b < -2e-4) b = 0;  // > 200 ppm: not a crystal, ignore
        double a = k ? (so - b * st) / k : 0.0;
        s_skew = b;
        s_fit_t = t0;
        s_fit_a = o0 + (int64_t)a;
    }
    s_off2_ms = now;
    s_off2_samples++;
    offset_select(now);
}

// send-callback times of PING (t1, member) and PONG (t3, master: then the follow-up goes out)
static uint32_t s_tdone_r = 0;
static void tdone_step(void)
{
    while (true) {
        TDone d;
        portENTER_CRITICAL(&s_txmux);
        bool have = s_tdone_r != s_tdone_w;
        if (have) {
            if (s_tdone_w - s_tdone_r > 8) s_tdone_r = s_tdone_w - 8;
            d = s_tdone[s_tdone_r % 8];
            s_tdone_r++;
        }
        portEXIT_CRITICAL(&s_txmux);
        if (!have) return;
        uint32_t cls = d.tag & 0xFF000000u;
        uint16_t sq = (uint16_t)d.tag;
        if (cls == TG_PING && sq == s_pg.pid) s_pg.t1 = d.t;
        if (cls == TG_PONG) {
            PongP f = {sq, fleet_us(d.t)};
            rt_send((uint8_t)(d.tag >> 16), K_PONGFU, &f, sizeof(f));
        }
    }
}

// ---- remote commands (design section 7: UI -> any node -> master -> target node) ----
// The target posts "@web <command>" into its own safety task (the same rights as the web UI there); the
// master serialises and retries; ACKs (posted / refused) and the RESULT (the events the command produced)
// come back to the node that asked. Freshness at the target: the master names the target's boot epoch
// and its fleet time (a frame recorded before a reboot of the target, or > 3 s old, is refused).
struct CmdP {
    uint32_t rid;
    uint8_t asker;   // the node that asked (gets the ACKs and the RESULT)
    uint8_t target;  // 0 = every present node
    uint8_t stage;   // 0 = to the master, 1 = master -> target
    uint8_t kind;    // 1 = text command, 2 = cue list (binary: uint32 t_ms + uint8 channel per cue)
    uint8_t len;
    uint32_t dst_boot;
    int64_t t_fleet;
    uint8_t d[150];
} __attribute__((packed));
static const int CMD_MAX_CUES = 150 / 5;
struct AckP {
    uint32_t rid;
    uint8_t target, status;
} __attribute__((packed));
struct ResultP {
    uint32_t rid;
    uint8_t target;
    char msg[100];
} __attribute__((packed));
enum : uint8_t { CA_PENDING = 0, CA_MASTER, CA_POSTED, CA_BUSY, CA_STALE, CA_NOROUTE, CA_INVALID, CA_NOMASTER, CA_DONE };
static const char *const CA_NAME[] = {"pending", "accepted by the master", "posted", "busy (queue full)",
                                      "refused: stale",  "no route / no answer", "invalid",  "no master", "done"};

struct MCRes {  // results at the asking node
    uint32_t rid, t_ms;
    uint8_t num, status;
    char msg[100];
};
static MCRes s_cr[10];
static int s_cr_i = 0;
static void cr_set(uint32_t rid, uint8_t num, uint8_t status, const char *msg)  // caller holds s_mtx
{
    MCRes *e = nullptr;
    for (auto &x : s_cr)
        if (x.rid == rid && x.num == num) e = &x;
    if (!e) {
        e = &s_cr[s_cr_i];
        s_cr_i = (s_cr_i + 1) % 10;
        memset(e, 0, sizeof(*e));
        e->rid = rid;
        e->num = num;
    }
    if (status != CA_PENDING && !(e->status == CA_DONE && status == CA_POSTED)) e->status = status;
    if (msg) snprintf(e->msg, sizeof(e->msg), "%s", msg);
    e->t_ms = now_ms();
}

struct OCmd {  // asking node: until the master accepted it
    bool active, macked;
    uint8_t tries;
    uint32_t t_last;
    CmdP p;
};
static OCmd s_oc[2];
struct MBody {  // master: the command being dispatched
    uint32_t rid, t;
    uint8_t origin;
    CmdP p;
};
static MBody s_mb[2];
struct MDisp {  // master: one target of a command
    bool used, acked;
    uint32_t rid, t_last;
    uint8_t origin, target, tries, body;
};
static MDisp s_md[MAXS];
struct TExec {  // target: a command taken (de-duplication, result)
    bool used, done;
    uint32_t rid, t;
    uint8_t origin, master;
};
static TExec s_te[6];

static size_t cmd_len(const CmdP &p) { return offsetof(CmdP, d) + p.len; }

static void cmd_ack(uint8_t to, uint32_t rid, uint8_t target, uint8_t status)
{
    if (to != s_self) {
        AckP a = {rid, target, status};
        rt_send(to, K_ACK | K_RELIABLE, &a, sizeof(a));
        return;
    }
    if (status == CA_MASTER) {
        for (auto &o : s_oc)
            if (o.active && o.p.rid == rid) o.macked = true;
        Lock lk;
        for (auto &x : s_cr)
            if (x.rid == rid && x.status == CA_PENDING) x.status = CA_MASTER;
        return;
    }
    Lock lk;
    cr_set(rid, target, status, nullptr);
}

// stage 1 at the target. origin = the asking node, from = the master that sent it.
static void target_exec(uint8_t origin, uint8_t from, const CmdP &p, uint32_t now)
{
    uint8_t ackto = from == s_self ? origin : from;  // ACKs go via the master (it retries until one comes)
    for (auto &t : s_te)
        if (t.used && t.rid == p.rid && t.origin == origin) {  // a repeat: the ACK got lost
            cmd_ack(ackto, p.rid, s_self, CA_POSTED);
            return;
        }
    int64_t age = fleet_us(esp_timer_get_time()) - p.t_fleet;
    // stop / disarm only make the node safer: no freshness needed (an unsynced node or a new master)
    bool safe = p.kind == 1 && ((p.len == 4 && !memcmp(p.d, "stop", 4)) || (p.len == 6 && !memcmp(p.d, "disarm", 6)));
    if (!safe && (p.stage != 1 || from != s_master || p.dst_boot != s_epoch || !synced(now) || age > 3000000 || age < -3000000)) {
        s_c.rx_stale++;
        model_event("mesh: command from #%u refused (stale: boot %lu/%lu, age %lld ms)", origin, (unsigned long)p.dst_boot,
                    (unsigned long)s_epoch, (long long)(age / 1000));
        cmd_ack(ackto, p.rid, s_self, CA_STALE);
        return;
    }
    TExec *te = &s_te[0];
    for (auto &t : s_te)
        if (!t.used || (int32_t)(t.t - te->t) < 0) te = &t;
    te->used = true;
    te->done = false;
    te->rid = p.rid;
    te->origin = origin;
    te->master = from;
    te->t = now;
    uint8_t st = CA_POSTED;
    if (p.kind == 1) {
        char text[64];
        size_t l = p.len < sizeof(text) - 1 ? p.len : sizeof(text) - 1;
        memcpy(text, p.d, l);
        text[l] = 0;
        char line[80];
        snprintf(line, sizeof(line), "@web %s", text);
        if (!mesh_cmd_valid(text)) {
            st = CA_INVALID;
            te->done = true;
        } else if (!strcmp(text, "identify")) {  // phase 7: display only (LEDs), no safety-task command
            led_identify_start(LED_IDENT_MS);
            model_event("mesh: identify from #%u: all LEDs blink white for %lu s", origin, (unsigned long)(LED_IDENT_MS / 1000));
            te->done = true;
            ResultP r = {};
            r.rid = p.rid;
            r.target = s_self;
            snprintf(r.msg, sizeof(r.msg), "identify: LEDs of #%u blink white for %lu s", s_self, (unsigned long)(LED_IDENT_MS / 1000));
            if (origin == s_self) {
                Lock lk;
                cr_set(p.rid, s_self, CA_DONE, r.msg);
            } else {
                rt_send(origin, K_RESULT | K_RELIABLE, &r, offsetof(ResultP, msg) + strlen(r.msg) + 1);
            }
        } else {
            model_event("mesh: command \"%s\" from #%u (via master #%u)", text, origin, from);  // before: not in its result
            if (!safety_post_command_tag(line, p.rid)) {
                st = CA_BUSY;
                te->done = true;
            }
        }
    } else if (p.kind == 2 && p.len % 5 == 0) {
        static Cue cues[CMD_MAX_CUES];
        int n = p.len / 5;
        for (int i = 0; i < n; ++i) {
            memcpy(&cues[i].t_ms, p.d + i * 5, 4);
            cues[i].ch = p.d[i * 5 + 4];
        }
        char err[64] = "";
        bool ok = safety_seq_upload(cues, n, err, sizeof(err));
        te->done = true;
        ResultP r = {};
        r.rid = p.rid;
        r.target = s_self;
        if (ok) {
            snprintf(r.msg, sizeof(r.msg), "cue list loaded: %d cue(s) (from #%u)", n, origin);
        } else {
            snprintf(r.msg, sizeof(r.msg), "cue list refused: %s", err);
        }
        if (origin == s_self) {
            Lock lk;
            cr_set(p.rid, s_self, CA_DONE, r.msg);
        } else {
            rt_send(origin, K_RESULT | K_RELIABLE, &r, offsetof(ResultP, msg) + strlen(r.msg) + 1);
        }
    } else {
        st = CA_INVALID;
        te->done = true;
    }
    cmd_ack(ackto, p.rid, s_self, st);
}

static const int64_t SHOW_LEAD_MS = 1500;  // phase 7: fleet start this far ahead of the master's acceptance
static void master_accept(uint8_t origin, const CmdP &p, uint32_t now)
{
    for (auto &b : s_mb)
        if (b.rid == p.rid && b.origin == origin && now - b.t < 30000) {  // repeat: accepted already
            cmd_ack(origin, p.rid, 0, CA_MASTER);
            return;
        }
    int bi = (int32_t)(s_mb[0].t - s_mb[1].t) <= 0 ? 0 : 1;
    for (auto &d : s_md)  // the older body's dispatches end
        if (d.used && d.body == bi) d.used = false;
    MBody &b = s_mb[bi];
    b.rid = p.rid;
    b.origin = origin;
    b.p = p;
    b.t = now | 1;
    // phase 7 (FLEET_DESIGN 12f): a fleet-wide "seq start" becomes a start at one fleet time T, 1.5 s ahead (the
    // dispatch retries 4 x 300 ms within it); every node starts its list at T on its fleet clock, a node that gets it
    // too late or is not ready refuses (its result and the "show" state in the fleet record say so)
    if (!p.target && p.kind == 1 && p.len == 9 && !memcmp(p.d, "seq start", 9)) {
        long long T = (long long)(fleet_us(esp_timer_get_time()) / 1000) + SHOW_LEAD_MS;
        int l = snprintf((char *)b.p.d, sizeof(b.p.d), "seq start @%lld", T);
        b.p.len = (uint8_t)l;
        model_event("mesh: fleet show start at fleet %lld.%03lld s (from #%u)", T / 1000, T % 1000, origin);
    }
    int nt = 0;
    {
        Lock lk;
        uint8_t tg[MAXS + 1];
        if (p.target) {
            tg[nt++] = p.target;
        } else {  // fleet-wide: this node + every alive node
            tg[nt++] = s_self;
            for (auto &x : s_nodes)
                if (node_alive(x, now) && nt < MAXS) tg[nt++] = x.num;
        }
        for (int k = 0; k < nt; ++k) {
            MDisp *d = nullptr;
            for (auto &x : s_md)
                if (!x.used) {
                    d = &x;
                    break;
                }
            if (!d) break;
            memset(d, 0, sizeof(*d));
            d->used = true;
            d->rid = p.rid;
            d->origin = origin;
            d->target = tg[k];
            d->body = bi;
        }
    }
    cmd_ack(origin, p.rid, 0, CA_MASTER);
}

static void master_dispatch_step(uint32_t now)
{
    for (auto &d : s_md) {
        if (!d.used || d.acked || now - d.t_last < 300) continue;
        if (!s_claim || d.tries >= 4) {
            cmd_ack(d.origin, d.rid, d.target, s_claim ? CA_NOROUTE : CA_NOMASTER);
            d.used = false;
            continue;
        }
        d.tries++;
        d.t_last = now;
        CmdP p = s_mb[d.body].p;
        p.stage = 1;
        p.target = d.target;
        p.t_fleet = fleet_us(esp_timer_get_time());
        if (d.target == s_self) {
            p.dst_boot = s_epoch;
            d.used = false;
            target_exec(d.origin, s_self, p, now);
            continue;
        }
        {
            Lock lk;
            Node *x = node_find(d.target);
            p.dst_boot = x ? x->boot : 0;
        }
        rt_send(d.target, K_CMD | K_RELIABLE, &p, cmd_len(p));
    }
}

static void origin_step(uint32_t now)
{
    for (auto &o : s_oc) {
        if (o.active && o.macked && now - o.t_last > 30000) {  // accepted, but no answer since: say so
            Lock lk;
            for (auto &x : s_cr)
                if (x.rid == o.p.rid && (x.status == CA_MASTER || x.status == CA_PENDING || x.status == CA_POSTED)) {
                    x.status = x.status == CA_POSTED ? CA_DONE : CA_NOROUTE;
                    if (!x.msg[0] || x.status == CA_NOROUTE) snprintf(x.msg, sizeof(x.msg), "no answer within 30 s");
                }
            o.active = false;
            continue;
        }
        if (!o.active || o.macked || now - o.t_last < 400) continue;
        if (o.tries >= 4 || (!s_master && o.tries >= 1)) {
            Lock lk;
            cr_set(o.p.rid, o.p.target, s_master ? CA_NOROUTE : CA_NOMASTER, "the master did not answer");
            o.active = false;
            continue;
        }
        o.tries++;
        o.t_last = now;
        if (s_claim) {
            o.macked = true;
            master_accept(s_self, o.p, now);
        } else if (s_master) {
            rt_send(s_master, K_CMD | K_RELIABLE, &o.p, cmd_len(o.p));
        }
    }
}

static void result_step(uint32_t now)
{
    for (auto &t : s_te) {
        if (!t.used || t.done) continue;
        ResultP r = {};
        r.rid = t.rid;
        r.target = s_self;
        bool fin = safety_cmd_result(t.rid, r.msg, sizeof(r.msg));
        if (!fin && now - t.t < 20000) continue;
        if (!fin) snprintf(r.msg, sizeof(r.msg), "no result within 20 s");
        t.done = true;
        if (t.origin == s_self) {
            Lock lk;
            cr_set(t.rid, s_self, CA_DONE, r.msg);
        } else {
            rt_send(t.origin, K_RESULT | K_RELIABLE, &r, offsetof(ResultP, msg) + strlen(r.msg) + 1);
        }
    }
}

// ---- node keys (TOFU pins) and fleet key rotation ----
struct NodeKeyP {
    FloodH f;
    uint8_t pub[32];
} __attribute__((packed));
static uint8_t s_nk_priv[32], s_nk_pub[32];
static bool s_nk_ok = false;

static uint32_t key_fp32(const uint8_t pub[32])
{
    uint8_t h[32];
    mbedtls_sha256(pub, 32, h, 0);
    uint32_t v;
    memcpy(&v, h, 4);
    return v | 1;
}

static void nodekey_step(uint32_t now)
{
    if (!s_nk_ok) return;
    NodeKeyP p = {};
    memcpy(p.pub, s_nk_pub, 32);
    flood_origin(T_NODEKEY, &p, sizeof(p), 1, now);
}

static void on_nodekey(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(NodeKeyP) || !flood_rx(h, pl, n, now, 1, false)) return;
    NodeKeyP p;
    memcpy(&p, pl, sizeof(p));
    uint8_t o = p.f.origin;
    uint32_t fp = key_fp32(p.pub);
    {
        Lock lk;
        bool member = false;  // only an active number of the roster (no pins for numbers not given yet)
        for (int i = 0; i < s_cfg.n; ++i)
            if (s_cfg.e[i].num == o && !(s_cfg.e[i].flags & ROSTER_REMOVED)) member = true;
        if (!member) return;
        Node *x = node_get(o);
        if (!x || x->key_fp == fp || x->key_fp == (fp ^ 0xFFFFFFFEu)) return;  // known (or known conflicting)
    }
    if (!safety_nvs_begin()) return;  // armed: next announcement
    int r = id_pin_put(o, p.pub);
    safety_nvs_end();
    Lock lk;
    Node *x = node_get(o);
    if (!x) return;
    if (r >= 0) {
        x->key_fp = fp;
        if (r == 1) model_event("mesh: node key of #%u pinned (first seen)", o);
    } else if (r == -1) {
        x->key_fp = fp ^ 0xFFFFFFFEu;
        s_c.key_conflict++;
        model_event("ALARM mesh: #%u announces a different node key than the pinned one (ignored)", o);
    }
}

static MKey *key_new(const uint8_t secret[32], uint8_t kv)
{
    MKey *k = (MKey *)calloc(1, sizeof(MKey));
    if (!k) return nullptr;
    uint8_t km[16];
    bool ok = hkdf16(secret, 32, nullptr, 0, "ofw-mesh-v1", km);
    mbedtls_gcm_init(&k->g);
    ok = ok && !mbedtls_gcm_setkey(&k->g, MBEDTLS_CIPHER_ID_AES, km, 128);
    memset(km, 0, sizeof(km));
    if (!ok) {
        mbedtls_gcm_free(&k->g);
        free(k);
        return nullptr;
    }
    k->kv = kv;
    return k;
}

static void key_free(MKey **k)
{
    if (!*k) return;
    mbedtls_gcm_free(&(*k)->g);
    free(*k);
    *k = nullptr;
}

// phase 6a: the wrap carries the fleet secret AND the access seed (WiFi password + TLS key), plus the access
// version and the certificate's day in the clear (bound as AAD)
struct RekeyP {
    FloodH f;
    uint8_t kv, target, master;
    int64_t switch_fleet;  // fleet time of the switch (0 = at once)
    uint8_t aid;           // access version (0 = never rotated: seed all zero)
    uint16_t day;          // UTC day of the access record (certificate validity)
    KeyEnt ent;            // entitlement of this key (kv, nn, member bits)
    uint8_t nonce[12];     // random per wrap (the X25519 key of a pair never changes)
    uint8_t ct[64], tag[16];  // secret | seed
} __attribute__((packed));

// Wrap / unwrap the new fleet secret + access seed for one member: K = HKDF(X25519(own node key, peer node
// key), salt = fleet id | kv | target | master | aid | day | nonce), AES-GCM with the random nonce; the salt is
// also the AAD.
static bool rk_wrap(bool enc, uint8_t kv, uint8_t target, uint8_t master, uint8_t aid, uint16_t day, const KeyEnt &ent,
                    const uint8_t peer_pub[32], const uint8_t nonce[12], const uint8_t *in, uint8_t *out, uint8_t tag[16])
{
    uint8_t shared[32], key[16], salt[22 + sizeof(KeyEnt)];
    memcpy(salt, &s_fleet_id, 4);
    salt[4] = kv;
    salt[5] = target;
    salt[6] = master;
    salt[7] = aid;
    memcpy(salt + 8, &day, 2);
    memcpy(salt + 10, nonce, 12);
    memcpy(salt + 22, &ent, sizeof(KeyEnt));
    bool ok = s_nk_ok && x25519_shared(s_nk_priv, peer_pub, shared) &&
              hkdf16(shared, 32, salt, sizeof(salt), "ofw-rekey-v2", key) && gcm_once(enc, key, nonce, salt, sizeof(salt), in, 64, out, tag);
    memset(shared, 0, sizeof(shared));
    memset(key, 0, sizeof(key));
    return ok;
}

// The access record (aid, day, seed) to send: the current one, or zeros when never rotated
static void acc_plain(const FleetAccess &a, const uint8_t secret[32], uint8_t pt[64])
{
    memcpy(pt, secret, 32);
    if (a.aid) memcpy(pt + 32, a.seed, 32);
    else memset(pt + 32, 0, 32);
}
static bool aid_newer(uint8_t a, uint8_t b) { return (int8_t)(a - b) > 0; }

// May number `num` get the current key from this node (help / catch-up)? Never a removed number of the local
// roster, and -- with the entitlement that came with the key -- only a member of the rotation or a number joined
// after it: a node whose roster is not up to date (it was off during a removal) still refuses the removed one.
static bool ent_bit(const KeyEnt &e, uint8_t num) { return num && num < 104 && (e.bits[num >> 3] >> (num & 7) & 1); }
static bool entitled(uint8_t num)
{
    bool removed;
    {
        Lock lk;
        removed = num_removed(num, &s_cfg);
    }
    if (removed) return false;
    if (!s_ent_ok || !s_kc || s_ent.kv != s_kc->kv) return true;  // a key from before phase 6a: the roster only
    return ent_bit(s_ent, num) || num >= s_ent.nn;
}

// A newer access record received (rotation, help, catch-up): stored (or kept in RAM while armed) and the
// restart that applies it planned at `reboot_us` (local). Mesh task.
// nvs: 1 = the caller holds safety_nvs_begin(), 0 = try to get it, -1 = not now (armed): RAM only
static void acc_adopt(uint8_t aid, uint16_t day, const uint8_t seed[32], int64_t reboot_us, int nvs)
{
    if (!aid || !aid_newer(aid, s_acc.aid)) return;
    FleetAccess a = {};
    a.ver = 1;
    a.aid = aid;
    a.day = day;
    memcpy(a.seed, seed, 32);
    a.applied = s_acc.applied;
    bool stored = nvs == 1 ? id_access_put(&a) : false;
    if (nvs == 0 && safety_nvs_begin()) {
        stored = id_access_put(&a);
        safety_nvs_end();
    }
    if (!stored) {
        s_acc_unst = a;
        s_acc_unstored = true;
    } else {
        s_acc_unstored = false;
    }
    s_acc = a;
    memset(&a, 0, sizeof(a));
    s_acc_reboot_us = reboot_us ? reboot_us : 1;
    model_event("mesh: fleet access v%u received (%s): WiFi password + certificate change at the coordinated restart", aid,
                stored ? "stored" : "in RAM, stored after disarm");
}

struct RkTarget {
    uint8_t num;
    bool acked, nopin;
    uint8_t nonce[12], ct[64], tag[16];
};
struct Rekey {
    uint8_t kv;
    uint8_t secret[32];
    FleetAccess acc;  // phase 6a: the access record that goes with this key (new one when access rotates)
    bool access;
    KeyEnt ent;       // who may get this key later (the members now + numbers from nn on)
    bool stored;
    int nt, prep;
    int64_t switch_fleet;
    uint32_t t_start, t_send;
    RkTarget t[MAXS];
    char why[40];
};
static Rekey *s_rk = nullptr;  // master, while a rotation runs (heap)
static bool rk_busy(void) { return s_rk || s_kn; }
static char s_rk_msg[80] = "";
static uint32_t s_lag_ms[8];   // last help for a lagging member (rate limit), by number % 8

static uint16_t build_day(void)  // UTC day of the firmware build (a lower bound of "now")
{
    static const char *M = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {__DATE__[0], __DATE__[1], __DATE__[2], 0};
    int m = (int)((strstr(M, mon) - M) / 3) + 1, d = atoi(__DATE__ + 4), y = atoi(__DATE__ + 7);
    y -= m <= 2;  // days from civil (H. Hinnant)
    int era = y / 400;
    unsigned yoe = (unsigned)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint16_t)(era * 146097 + (int)doe - 719468);
}

static bool rk_start(const char *why, bool access, uint16_t day, char *err, size_t errlen)
{
    if (!s_claim) return snprintf(err, errlen, "only the master rotates the key"), false;
    if (s_rk || s_kn) return snprintf(err, errlen, "a rotation runs"), false;
    if (!s_nk_ok || !s_kc) return snprintf(err, errlen, "no node key"), false;
    {
        Lock lk;
        if (fleet_live(now_ms())) return snprintf(err, errlen, "fleet is live"), false;
        // phase 6a: the rotation frames changed with this build: a present member on another build could not take
        // the new key (update it first; a member that is away catches up later with the frozen KEY_REQ frames)
        for (auto &x : s_fl)
            if (x.num && x.num != s_self && (x.st & FS_PRESENT) && (x.st & FS_BUILD) && !num_removed(x.num, &s_cfg))
                return snprintf(err, errlen, "#%u on another build: update first", x.num), false;
    }
    s_rk = (Rekey *)calloc(1, sizeof(Rekey));
    if (!s_rk) return snprintf(err, errlen, "out of memory"), false;
    s_rk->kv = (uint8_t)(s_kc->kv + 1);
    id_random_bytes(s_rk->secret, 32);
    s_rk->access = access;
    s_rk->acc = s_acc;
    if (access) {  // new access record: WiFi password + TLS key from a new seed, certificate valid from `day`
        uint16_t bd = build_day();
        s_rk->acc.ver = 1;
        s_rk->acc.aid = (uint8_t)(s_acc.aid + 1) ? (uint8_t)(s_acc.aid + 1) : 1;
        s_rk->acc.day = day > bd && day < bd + 3650 ? day : bd;
        id_random_bytes(s_rk->acc.seed, 32);
        s_rk->acc.applied = s_acc.applied;
    }
    snprintf(s_rk->why, sizeof(s_rk->why), "%s", why);
    s_rk->t_start = now_ms();
    Lock lk;
    for (int i = 0; i < s_cfg.n && s_rk->nt < MAXS; ++i)
        if (!(s_cfg.e[i].flags & ROSTER_REMOVED) && s_cfg.e[i].num != s_self) s_rk->t[s_rk->nt++].num = s_cfg.e[i].num;
    s_rk->ent.kv = s_rk->kv;  // entitlement: these members + this node + every number joined later (>= next_num)
    s_rk->ent.nn = s_cfg.next_num;
    for (int i = 0; i < s_cfg.n; ++i) {
        uint8_t m = s_cfg.e[i].num;
        if (!(s_cfg.e[i].flags & ROSTER_REMOVED) && m < 104) s_rk->ent.bits[m >> 3] |= (uint8_t)(1 << (m & 7));
    }
    s_rk->ent.bits[s_self >> 3] |= (uint8_t)(1 << (s_self & 7));
    snprintf(s_rk_msg, sizeof(s_rk_msg), "rotation to key v%u%s started (%s): %d member(s)", s_rk->kv,
             access ? " + WiFi/TLS" : "", why, s_rk->nt);
    model_event("mesh: %s", s_rk_msg);
    return true;
}

static void rk_end(const char *m)
{
    snprintf(s_rk_msg, sizeof(s_rk_msg), "key v%u: %s", s_rk->kv, m);
    model_event("mesh: %s", s_rk_msg);
    memset(s_rk, 0, sizeof(*s_rk));
    free(s_rk);
    s_rk = nullptr;
}

static void rk_send(RkTarget &t, uint32_t now)
{
    RekeyP p = {};
    p.kv = s_rk->kv;
    p.target = t.num;
    p.master = s_self;
    p.switch_fleet = s_rk->switch_fleet;
    p.aid = s_rk->acc.aid;
    p.day = s_rk->acc.day;
    p.ent = s_rk->ent;
    memcpy(p.nonce, t.nonce, 12);
    memcpy(p.ct, t.ct, 64);
    memcpy(p.tag, t.tag, 16);
    // after the switch the target (it did not confirm) still has the old key only
    MKey *k = s_kc && s_kc->kv == s_rk->kv && s_ko ? s_ko : nullptr;
    FloodH *f = &p.f;
    f->origin = s_self;
    f->fseq = ++s_fseq;
    flood_new(T_REKEY, *f, now);
    tx_fleet(T_REKEY, 0, 3, &p, sizeof(p), 0, nullptr, k);
}

static void rk_step(uint32_t now)
{
    if (!s_rk) return;
    Rekey &k = *s_rk;
    if (k.prep < k.nt) {  // one key agreement per loop pass (~150 ms each)
        RkTarget &t = k.t[k.prep++];
        uint8_t pub[32];
        if (!id_pin_get(t.num, pub)) {
            t.nopin = true;
            t.acked = true;
            model_event("mesh: key v%u: #%u has no pinned node key: it keeps the old key (re-join it)", k.kv, t.num);
        } else {
            uint8_t pt[64];
            acc_plain(k.acc, k.secret, pt);
            id_random_bytes(t.nonce, 12);
            if (!rk_wrap(true, k.kv, t.num, s_self, k.acc.aid, k.acc.day, k.ent, pub, t.nonce, pt, t.ct, t.tag)) {
                t.nopin = true;
                t.acked = true;
            }
            memset(pt, 0, sizeof(pt));
        }
        return;
    }
    if (!k.stored) {
        MKey *nk = key_new(k.secret, k.kv);  // first the memory, then NVS: never a stored key not in use
        if (!nk) return rk_end("out of memory");
        if (!safety_nvs_begin()) {
            key_free(&nk);
            return;  // armed / arming: later
        }
        // the access record first: a reset in between leaves a node one key behind (catch-up), never with a
        // new key and the old access record
        bool ok = !k.access || id_access_put(&k.acc);
        ok = ok && id_kent_put(&k.ent) && id_rekey_store(k.secret, k.kv);  // (an entitlement for another kv is not used)
        safety_nvs_end();
        if (!ok) {
            key_free(&nk);
            return rk_end("NOT stored (NVS)");
        }
        {
            Lock lk;
            s_kn = nk;
            s_kn_ent = k.ent;
            s_kn_ent_ok = true;
        }
        int64_t t = esp_timer_get_time();
        s_kn_switch_us = t + 8000000;  // everyone switches 8 s from now (fleet time in the frames)
        k.switch_fleet = fleet_us(t) + 8000000;
        k.stored = true;
        if (k.access) {  // all nodes restart with the new WiFi password + certificate 3 s after the key switch
            s_acc = k.acc;
            s_acc_reboot_us = s_kn_switch_us + 5000000;
            model_event("mesh: fleet access v%u: WiFi password + certificate change at the restart in 13 s", k.acc.aid);
        }
        net_keys_changed();
        k.t_send = 0;
    }
    int open = 0;
    for (int i = 0; i < k.nt; ++i) {
        RkTarget &t = k.t[i];
        if (!t.acked) {  // its frames use the new key: it has it (the ACK may have gone to a helper)
            Lock lk;
            Node *x = node_find(t.num);
            if (x && x->kv == k.kv && now - x->last_ms < 2000 && s_kc && s_kc->kv == k.kv) {
                t.acked = true;
                model_event("mesh: key v%u in use by #%u", k.kv, t.num);
            }
        }
        open += !t.acked;
    }
    if (!open || now - k.t_start > 90000) {
        char m[48];
        snprintf(m, sizeof(m), open ? "%d member(s) did not confirm" : "all members confirmed", open);
        return rk_end(m);
    }
    if (now - k.t_send < 1500) return;
    k.t_send = now;
    for (int i = 0; i < k.nt; ++i)
        if (!k.t[i].acked) rk_send(k.t[i], now);
}

static void on_rkack(uint8_t origin, const uint8_t *b, size_t n)
{
    if (!s_rk || n != 1 || b[0] != s_rk->kv) return;
    for (int i = 0; i < s_rk->nt; ++i)
        if (s_rk->t[i].num == origin && !s_rk->t[i].acked) {
            s_rk->t[i].acked = true;
            model_event("mesh: key v%u confirmed by #%u", s_rk->kv, origin);
        }
}

static void kq_add(uint8_t from, uint8_t kv, uint8_t aid, uint16_t day, const KeyEnt &ent, const uint8_t pt[64], uint32_t now);
static bool ku_busy(void);
static void on_rekey(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n != sizeof(RekeyP) || !flood_rx(h, pl, n, now, 1, false)) return;
    RekeyP p;
    memcpy(&p, pl, sizeof(p));
    if (p.target != s_self || !s_kc) return;
    uint8_t ack = p.kv;
    int64_t t = esp_timer_get_time();
    if (p.kv == s_kc->kv || (s_kn && s_kn->kv == p.kv)) {  // have it: the ACK got lost
        if (s_kn && s_kn->kv == p.kv && !p.switch_fleet) s_kn_switch_us = t;  // help frame: switch now
        rt_send(p.master, K_RKACK | K_RELIABLE, &ack, 1);
        return;
    }
    if (p.kv != (uint8_t)(s_kc->kv + 1) || num_removed(p.master, &s_cfg)) return;  // only the next version
    uint8_t pub[32], pt[64], sec[32];
    if (p.ent.kv != p.kv || !id_pin_get(p.master, pub) ||
        !rk_wrap(false, p.kv, s_self, p.master, p.aid, p.day, p.ent, pub, p.nonce, p.ct, pt, p.tag)) {
        model_event("mesh: key v%u from #%u NOT accepted (node key not pinned / wrong)", p.kv, p.master);
        return;
    }
    if (!p.switch_fleet) {  // help frame (this node missed the rotation): only with a second member's agreement
        kq_add(p.master, p.kv, p.aid, p.day, p.ent, pt, now);
        memset(pt, 0, sizeof(pt));
        return;
    }
    // a rotation: only from the master this node follows, and not while it catches up (then its roster may be
    // old and the sender a node removed meanwhile)
    if (p.master != s_master || s_master == s_self || ku_busy()) {
        memset(pt, 0, sizeof(pt));
        model_event("mesh: key v%u from #%u NOT accepted (not the master followed here / catching up)", p.kv, p.master);
        return;
    }
    memcpy(sec, pt, 32);
    // RAM first: the switch happens at the common time even if this node is armed now (stored when possible)
    MKey *k = key_new(sec, p.kv);
    if (!k) {
        memset(sec, 0, sizeof(sec));
        memset(pt, 0, sizeof(pt));
        return;
    }
    // switch at the announced fleet time, as a local deadline (at most 15 s: a node with a wrong clock does
    // not wait for hours); a help frame (no time) switches at once
    int64_t d = !p.switch_fleet ? 0 : synced(now) ? p.switch_fleet - fleet_us(t) : 8000000;
    if (d < 0) d = 0;
    if (d > 15000000) d = 15000000;
    bool stored = false;
    if (safety_nvs_begin()) {
        // phase 6a: a newer access record first (then the key: a reset in between leaves this node one key
        // behind = catch-up, never a new key with the old access record); restart with it 3 s after the key
        // switch (help frame: 2 s from now)
        acc_adopt(p.aid, p.day, pt + 32, t + d + (p.switch_fleet ? 5000000 : 2000000), 1);
        stored = id_kent_put(&p.ent) && id_rekey_store(sec, p.kv);
        safety_nvs_end();
    } else {
        acc_adopt(p.aid, p.day, pt + 32, t + d + 5000000, -1);  // armed: RAM, stored after disarm
    }
    memset(pt, 0, sizeof(pt));
    memcpy(s_kn_secret, sec, 32);
    s_kn_unstored = !stored;
    if (stored) memset(s_kn_secret, 0, 32);
    memset(sec, 0, sizeof(sec));
    {
        Lock lk;
        key_free(&s_kn);
        s_kn = k;
        s_kn_ent = p.ent;
        s_kn_ent_ok = true;
    }
    s_ent_unstored = !stored;
    s_kn_switch_us = t + d;
    if (stored) net_keys_changed();
    model_event("mesh: fleet key v%u received from #%u (%s), switch in %lld ms", p.kv, p.master,
                stored ? "stored" : "in RAM, stored after disarm", (long long)(d / 1000));
    rt_send(p.master, K_RKACK | K_RELIABLE, &ack, 1);
}

static void key_step(uint32_t now)
{
    // phase 6a: an access record that came while armed: stored first (before its key, see on_rekey)
    if (s_acc_unstored && safety_nvs_begin()) {
        if (id_access_put(&s_acc_unst)) {
            s_acc_unstored = false;
            memset(&s_acc_unst, 0, sizeof(s_acc_unst));
            model_event("mesh: fleet access v%u stored", s_acc.aid);
        }
        safety_nvs_end();
    }
    if (s_kn_unstored && !s_kn && !s_acc_unstored && safety_nvs_begin()) {  // a key that came while armed: store it now
        uint8_t kv = s_kc ? s_kc->kv : 0;
        bool ok = (!s_ent_unstored || id_kent_put(&s_ent)) && id_rekey_store(s_kn_secret, kv);
        safety_nvs_end();
        if (ok) {
            s_kn_unstored = false;
            s_ent_unstored = false;
            memset(s_kn_secret, 0, 32);
            net_keys_changed();
            model_event("mesh: fleet key v%u stored", kv);
        }
    }
    if (!s_kn) return;
    if (esp_timer_get_time() < s_kn_switch_us) return;
    {
        Lock lk;
        key_free(&s_ko);
        s_ko = s_kc;
        s_kc = s_kn;
        s_kn = nullptr;
        s_ent = s_kn_ent;
        s_ent_ok = s_kn_ent_ok;
        s_kn_ent_ok = false;
    }
    // the old key is accepted normally for 3 s more (everyone switches at the same fleet time, < 1 ms apart);
    // after that a frame under it means a member that missed the rotation: it gets help, not a hearing (a
    // lagging node that elected itself master must not take the fleet over with its old-key HELLOs)
    s_ko_until = now + 3000;
    s_ko_grace = true;
    model_event("mesh: fleet key v%u in use (v%u: 3 s grace)", s_kc->kv, s_ko ? s_ko->kv : 0);
}

// phase 6a, every 250 ms: the coordinated restart with the new WiFi password + certificate (net_start derives
// them; never while this node or any node of the fleet is live; the safety task also waits while armed)
static void access_step(uint32_t now)
{
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
    }
    if (s_acc_reboot_us && !s_acc_unstored && !s_kn && !s_kn_unstored && !live && esp_timer_get_time() >= s_acc_reboot_us) {
        s_acc_reboot_us = 0;
        if (s_rk) rk_end("restart: members that did not confirm catch up later");
        model_event("mesh: restart for fleet access v%u (new WiFi password + TLS certificate)", s_acc.aid);
        safety_request_reboot(300, "fleet WiFi password + certificate rotated");  // waits while armed
    }
}

// ---- phase 6a: key catch-up (FLEET_DESIGN 12d) ----
// A node that missed >= 2 rotations (switched off) has no key any member still uses. It sees frames with a newer
// key version and asks one of their senders directly with a plain KEY_REQ, authenticated with the pair key of the
// two long-term node keys (pinned at join): K_pair = HKDF(X25519(own node key, pinned key), fleet id | lower
// number | higher number, "ofw-pair-v1"). The answer KEY_RESP carries the current fleet secret + access seed,
// AES-GCM under HKDF(K_pair, request nonce, "ofw-kresp-v1"): only the pinned holder of that number can read it,
// and only for its own fresh request. Removed numbers get nothing; requests are rate limited per number and in
// total. Frame formats are frozen (pver 1): a node on an older build can still catch up with a newer fleet.
struct KeyReqP {
    uint8_t pver;  // 1
    uint8_t to, from, kv_have, aid_have;
    uint8_t nonce[16];
    uint8_t mac[16];
} __attribute__((packed));
struct KeyRespP {
    uint8_t pver;  // 1
    uint8_t to, from, kv, aid;
    uint16_t day;
    KeyEnt ent;    // entitlement of this key (authenticated)
    uint8_t iv[12];
    uint8_t ct[64], tag[16];  // secret | seed
} __attribute__((packed));
struct PairKey {
    uint8_t num;
    uint8_t k[32];
    uint32_t used_ms;  // last use (the least recently used one is replaced)
};
static PairKey s_pk[8];
static uint32_t s_pk_ms = 0;  // last X25519 for a pair key (one per 500 ms at most)
static uint32_t s_kr_ms[16];  // last answer per requesting number (% 16)
static uint32_t s_kr_any_ms = 0;
static struct {
    bool active;
    uint32_t first_ms, last_ms, sent_ms;
    uint8_t kv_seen;
    uint16_t seen;
    uint8_t cand[MAXS];
    uint32_t cand_ms[MAXS];
    uint8_t next;
    uint32_t tries;
    uint8_t nonce[16];
    uint8_t to;
    uint8_t last_from, last_kv;
    uint32_t done_ms;
} s_ku;

static bool pair_key(uint8_t num, uint8_t out[32], uint32_t now, bool limited)
{
    for (auto &x : s_pk)
        if (x.num == num) {
            memcpy(out, x.k, 32);
            x.used_ms = now | 1;
            return true;
        }
    if (!s_nk_ok) return false;
    if (limited && s_pk_ms && now - s_pk_ms < 500) {
        s_c.kreq_limited++;
        return false;
    }
    uint8_t pub[32], shared[32], salt[6];
    if (!id_pin_get(num, pub)) {
        s_c.kreq_nopin++;
        return false;
    }
    s_pk_ms = now | 1;
    memcpy(salt, &s_fleet_id, 4);
    salt[4] = num < s_self ? num : s_self;
    salt[5] = num < s_self ? s_self : num;
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    bool ok = x25519_shared(s_nk_priv, pub, shared) &&
              !mbedtls_hkdf(md, salt, 6, shared, 32, (const uint8_t *)"ofw-pair-v1", 11, out, 32);
    memset(shared, 0, sizeof(shared));
    if (!ok) return false;
    PairKey *v = &s_pk[0];
    for (auto &x : s_pk)
        if (!x.num || (v->num && (int32_t)(x.used_ms - v->used_ms) < 0)) v = &x;  // a free one, else the LRU
    v->num = num;
    memcpy(v->k, out, 32);
    v->used_ms = now | 1;
    return true;
}

static void kreq_mac(const uint8_t k[32], const KeyReqP &p, uint8_t out[16])
{
    uint8_t m[4 + 4 + 16], h[32];
    memcpy(m, "kreq", 4);
    m[4] = p.to;
    m[5] = p.from;
    m[6] = p.kv_have;
    m[7] = p.aid_have;
    memcpy(m + 8, p.nonce, 16);
    uint8_t salt[4];
    memcpy(salt, &s_fleet_id, 4);
    mbedtls_md_context_t c;
    mbedtls_md_init(&c);
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    bool ok = !mbedtls_md_setup(&c, md, 1) && !mbedtls_md_hmac_starts(&c, k, 32) && !mbedtls_md_hmac_update(&c, salt, 4) &&
              !mbedtls_md_hmac_update(&c, m, sizeof(m)) && !mbedtls_md_hmac_finish(&c, h);
    mbedtls_md_free(&c);
    if (!ok) memset(h, 0xA5, sizeof(h));  // never matches a real MAC by chance in a useful way
    memcpy(out, h, 16);
    memset(h, 0, sizeof(h));
}

static bool kresp_crypt(bool enc, const uint8_t k[32], const uint8_t req_nonce[16], KeyRespP &r, const uint8_t *in, uint8_t *out)
{
    uint8_t key[16], aad[11 + sizeof(KeyEnt)];
    memcpy(aad, &s_fleet_id, 4);
    aad[4] = r.to;
    aad[5] = r.from;
    aad[6] = r.kv;
    aad[7] = r.aid;
    memcpy(aad + 8, &r.day, 2);
    aad[10] = r.pver;
    memcpy(aad + 11, &r.ent, sizeof(KeyEnt));
    bool ok = hkdf16(k, 32, req_nonce, 16, "ofw-kresp-v1", key) && gcm_once(enc, key, r.iv, aad, sizeof(aad), in, 64, out, r.tag);
    memset(key, 0, sizeof(key));
    return ok;
}

static void tx_plain_to(uint8_t type, uint8_t dst, const void *pl, size_t n)
{
    uint8_t buf[MAXF];
    if (n + sizeof(Hdr) > MAXF) return;
    hdr_fill((Hdr *)buf, type, dst, 0, s_fleet_id);
    memcpy(buf + sizeof(Hdr), pl, n);
    tx_raw(buf, sizeof(Hdr) + n, type);
}

// on_rx: a frame of this fleet under a key version this node does not have
static void ku_note(uint8_t src, uint8_t kv, uint32_t now)
{
    if (!s_kc || !aid_newer(kv, s_kc->kv) || (s_kn && s_kn->kv == kv)) return;
    if (!s_ku.seen || now - s_ku.last_ms > 5000) {
        s_ku.first_ms = now;
        s_ku.seen = 0;
    }
    s_ku.last_ms = now;
    s_ku.kv_seen = kv;
    if (s_ku.seen < 0xFFFF) s_ku.seen++;
    int f = -1;
    for (int i = 0; i < MAXS; ++i)
        if (s_ku.cand[i] == src) f = i;
    if (f < 0)
        for (int i = 0; i < MAXS && f < 0; ++i)
            if (!s_ku.cand[i] || now - s_ku.cand_ms[i] > 15000) f = i;
    if (f >= 0) {
        s_ku.cand[f] = src;
        s_ku.cand_ms[f] = now;
    }
    // >= 3 frames of a newer key within 5 s (one stray or forged header does not start it)
    if (!s_ku.active && s_ku.seen >= 3) {
        s_ku.active = true;
        s_ku.tries = 0;
        s_ku.sent_ms = 0;
        model_event("mesh: the fleet uses key v%u, this node has v%u (missed rotations): asking a member for it", kv, s_kc->kv);
    }
}

static void kq_decide(uint32_t now);
static bool ku_busy(void) { return s_ku.active; }
static void ku_step(uint32_t now)  // requester, 1 Hz
{
    kq_decide(now);
    if (!s_ku.active) return;
    if (now - s_ku.last_ms > 30000) {  // no newer frames any more (the fleet went away / we have the key)
        s_ku.active = false;
        return;
    }
    uint32_t gap = s_ku.tries < 6 ? 2000 : 10000;  // then every 10 s (refused: removed, or no pin anywhere)
    if (s_ku.sent_ms && now - s_ku.sent_ms < gap) return;
    // next pinned candidate that was heard recently
    for (int k = 0; k < MAXS; ++k) {
        uint8_t i = (uint8_t)((s_ku.next + k) % MAXS);
        uint8_t c = s_ku.cand[i];
        if (!c || now - s_ku.cand_ms[i] > 15000) continue;
        uint8_t pk[32];
        if (!pair_key(c, pk, now, false)) continue;
        s_ku.next = (uint8_t)(i + 1);
        KeyReqP p = {};
        p.pver = 1;
        p.to = c;
        p.from = s_self;
        p.kv_have = s_kc ? s_kc->kv : 0;
        p.aid_have = s_acc.aid;
        id_random_bytes(p.nonce, 16);
        kreq_mac(pk, p, p.mac);
        memset(pk, 0, sizeof(pk));
        memcpy(s_ku.nonce, p.nonce, 16);
        s_ku.to = c;
        s_ku.sent_ms = now | 1;
        s_ku.tries++;
        s_c.kreq_tx++;
        tx_plain_to(T_KEY_REQ, c, &p, sizeof(p));
        return;
    }
    s_ku.sent_ms = now | 1;  // nobody to ask (no pin for any sender): look again later
    s_ku.tries++;
}

static void on_keyreq(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)  // responder (any member)
{
    s_c.kreq_rx++;
    KeyReqP p;
    if (n != sizeof(p) || h.dst != s_self || !s_kc) return;
    memcpy(&p, pl, sizeof(p));
    if (p.pver != 1 || p.to != s_self || p.from != h.src || !p.from || p.from == s_self) return;
    bool member = false;
    {
        Lock lk;
        for (int i = 0; i < s_cfg.n; ++i)
            if (s_cfg.e[i].num == p.from && !(s_cfg.e[i].flags & ROSTER_REMOVED)) member = true;
    }
    if (!member || !entitled(p.from)) {  // removed (or never a member, or not entitled to this key): no answer
        s_c.kreq_removed++;
        return;
    }
    uint32_t &last = s_kr_ms[p.from % 16];
    if ((last && now - last < 2000) || (s_kr_any_ms && now - s_kr_any_ms < 250)) {
        s_c.kreq_limited++;
        return;
    }
    if (s_kn || s_kn_unstored || s_acc_unstored || s_rk) return;  // a rotation runs here: the next request
    if (p.kv_have == s_kc->kv && p.aid_have == s_acc.aid) return;  // nothing newer to give
    last = now | 1;  // counted before the key agreement: a forged request costs at most one X25519 per number per 2 s
    s_kr_any_ms = now | 1;
    uint8_t pk[32], mac[16];
    if (!pair_key(p.from, pk, now, true)) return;
    kreq_mac(pk, p, mac);
    if (!id_ct_eq(mac, p.mac, 16)) {
        memset(pk, 0, sizeof(pk));
        s_c.kreq_bad++;
        return;
    }
    KeyRespP r = {};
    r.pver = 1;
    r.to = p.from;
    r.from = s_self;
    r.kv = s_kc->kv;
    r.aid = s_acc.aid;
    r.day = s_acc.day;
    if (s_ent_ok && s_ent.kv == r.kv) {
        r.ent = s_ent;
    } else {
        r.ent.kv = r.kv;
        r.ent.nn = 1;
    }
    id_random_bytes(r.iv, 12);
    uint8_t sec[32], pt[64];
    bool ok = id_fleet_secret(sec);
    if (ok) {
        acc_plain(s_acc, sec, pt);
        ok = kresp_crypt(true, pk, p.nonce, r, pt, r.ct);
    }
    memset(sec, 0, sizeof(sec));
    memset(pt, 0, sizeof(pt));
    memset(pk, 0, sizeof(pk));
    if (!ok) return;
    s_c.kresp_tx++;
    tx_plain_to(T_KEY_RESP, p.from, &r, sizeof(r));
    model_event("mesh: #%u missed key rotations (has v%u): current key v%u sent (catch-up)", p.from, p.kv_have, r.kv);
}

// Answers (KEY_RESP, help REKEY) are collected and adopted only when two different members agree on the same key
// + access record -- or when only one member is around (no other sender of the newer key heard for a while). A
// node that was off during a removal still trusts the removed node (its roster and pins are old), and the removed
// node holds a valid pair key with it: alone it can answer, but it cannot make a second number agree, and a
// conflicting answer is never adopted (ALARM: re-join this node if it stays).
struct KCand {
    uint8_t from, kv, aid;
    uint16_t day;
    KeyEnt ent;
    uint8_t pt[64];  // secret | seed
    uint8_t h[8];
    uint32_t ms;
};
static KCand s_kq[4];
static uint32_t s_kq_first = 0, s_kq_conflicts = 0;
static bool s_kq_alarm = false;
static uint8_t s_kq_single = 0;  // adoptions from a single member (no second one around)

static void kq_clear(void)
{
    memset(s_kq, 0, sizeof(s_kq));
    s_kq_first = 0;
    s_kq_alarm = false;
}

static void ku_adopt(const KCand &c, uint32_t now)
{
    if (!safety_nvs_begin()) return;  // armed (on its own): later
    uint8_t old_aid = s_acc.aid;
    acc_adopt(c.aid, c.day, c.pt + 32, esp_timer_get_time() + 2000000, 1);
    bool stored = c.kv == s_kc->kv || (id_kent_put(&c.ent) && id_rekey_store(c.pt, c.kv) && id_oldkey_drop());
    safety_nvs_end();
    MKey *k = c.kv == s_kc->kv ? nullptr : key_new(c.pt, c.kv);
    if (!stored) {
        key_free(&k);
        model_event("mesh: catch-up key v%u NOT stored (NVS)", c.kv);
        return;
    }
    uint8_t had = s_kc->kv;
    if (k) {
        Lock lk;
        key_free(&s_ko);
        key_free(&s_kn);
        // the old key is dropped (also in NVS: id_oldkey_drop): nobody else uses it any more, and this node's
        // roster may be out of date (it was off): it must not "help" a node still sending under it, nor accept
        // anything under it -- that could be a node removed meanwhile
        key_free(&s_kc);
        s_kc = k;
        s_ent = c.ent;
        s_ent_ok = true;
    }
    net_keys_changed();
    s_ku.active = false;
    s_ku.last_from = c.from;
    s_ku.last_kv = c.kv;
    s_ku.done_ms = now | 1;
    model_event("mesh: caught up: fleet key v%u (had v%u) from #%u%s", c.kv, had, c.from,
                aid_newer(c.aid, old_aid) ? ", new WiFi password + certificate: restarting" : "");
    kq_clear();
}

static void kq_decide(uint32_t now)
{
    int n = 0, best = -1, bestn = 0, groups = 0;
    for (int i = 0; i < 4; ++i) {
        KCand &a = s_kq[i];
        if (!a.from) continue;
        if (now - a.ms > 30000) {  // stale
            memset(&a, 0, sizeof(a));
            continue;
        }
        n++;
        int same = 0;
        bool first_of_group = true;
        for (int k = 0; k < 4; ++k)
            if (s_kq[k].from && !memcmp(s_kq[k].h, a.h, 8)) {
                same++;
                if (k < i) first_of_group = false;
            }
        groups += first_of_group;
        if (same > bestn) {
            bestn = same;
            best = i;
        }
    }
    if (!n) {
        s_kq_first = 0;
        return;
    }
    if (groups > 1 && !s_kq_alarm) {
        s_kq_alarm = true;
        s_kq_conflicts++;
        model_event("ALARM mesh: members answer with DIFFERENT fleet keys (a removed node?): waiting for agreement; "
                    "if this stays, factory-reset and re-join this node");
    }
    if (bestn >= 2) return ku_adopt(s_kq[best], now);
    // one answer only: adopted when no other member was heard sending the newer key for 8 s (a fleet of two)
    int senders = 0;
    for (int i = 0; i < MAXS; ++i)
        if (s_ku.cand[i] && now - s_ku.cand_ms[i] < 15000) senders++;
    if (groups == 1 && senders <= 1 && s_kq_first && now - s_kq_first >= 8000) {
        s_kq_single++;
        model_event("mesh: catch-up from #%u alone (no second member heard to confirm it)", s_kq[best].from);
        ku_adopt(s_kq[best], now);
    }
}

static void kq_add(uint8_t from, uint8_t kv, uint8_t aid, uint16_t day, const KeyEnt &ent, const uint8_t pt[64], uint32_t now)
{
    KCand *v = nullptr;
    for (auto &x : s_kq)
        if (x.from == from) v = &x;
    if (!v)
        for (auto &x : s_kq)
            if (!x.from || !v || (int32_t)(x.ms - v->ms) < 0) v = &x;  // a free one, else the oldest
    v->from = from;
    v->kv = kv;
    v->aid = aid;
    v->day = day;
    v->ent = ent;
    memcpy(v->pt, pt, 64);
    uint8_t m[5 + sizeof(KeyEnt) + 64], hh[32];
    m[0] = kv;
    m[1] = aid;
    memcpy(m + 2, &day, 2);
    m[4] = 0;
    memcpy(m + 5, &ent, sizeof(KeyEnt));
    memcpy(m + 5 + sizeof(KeyEnt), pt, 64);
    mbedtls_sha256(m, sizeof(m), hh, 0);
    memcpy(v->h, hh, 8);
    memset(m, 0, sizeof(m));
    memset(hh, 0, sizeof(hh));
    v->ms = now | 1;
    if (!s_kq_first) s_kq_first = now | 1;
    kq_decide(now);
}

static void on_keyresp(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)  // requester
{
    KeyRespP r;
    if (n != sizeof(r) || h.dst != s_self || !s_ku.active || !s_ku.sent_ms || !s_kc) return;
    memcpy(&r, pl, sizeof(r));
    if (r.pver != 1 || r.to != s_self || r.from != h.src || r.from != s_ku.to) return;
    if (!aid_newer(r.kv, s_kc->kv) && !(r.kv == s_kc->kv && aid_newer(r.aid, s_acc.aid))) return;
    if (r.ent.kv != r.kv) return;
    uint8_t pk[32], pt[64];
    if (!pair_key(r.from, pk, now, false)) return;
    bool ok = kresp_crypt(false, pk, s_ku.nonce, r, r.ct, pt);
    memset(pk, 0, sizeof(pk));
    if (!ok) {
        s_c.kresp_bad++;
        return;
    }
    s_c.kresp_rx++;
    memset(s_ku.nonce, 0, 16);  // one answer per request
    kq_add(r.from, r.kv, r.aid, r.day, r.ent, pt, now);
    memset(pt, 0, sizeof(pt));
}

// A frame under the previous key after the grace: a member that missed the rotation. Any node that has the
// current key sends it the current secret again, wrapped for its pinned node key (the receiver checks the
// wrap with this node's pinned key), sealed with the old key (it can read nothing else). A removed number
// never gets here (dropped before), and only the holder of the member's node key can unwrap it.
static void rk_help_lagging(uint8_t src, uint32_t now)
{
    if (!s_ko || !s_kc || !s_nk_ok || s_kn || !entitled(src)) return;
    uint32_t &last = s_lag_ms[src % 8];
    if (last && now - last < 10000) return;
    last = now | 1;
    uint8_t pub[32];
    if (s_kn_unstored || !id_pin_get(src, pub)) return;  // (the identity holds the current key only once stored)
    RekeyP p = {};
    p.kv = s_kc->kv;
    p.target = src;
    p.master = s_self;
    p.switch_fleet = 0;
    id_random_bytes(p.nonce, 12);
    uint8_t sec[32], pt[64];
    if (s_acc_unstored || !id_fleet_secret(sec)) return;
    p.aid = s_acc.aid;
    p.day = s_acc.day;
    if (s_ent_ok && s_ent.kv == p.kv) {
        p.ent = s_ent;
    } else {  // a key from before phase 6a: no entitlement stored -> "everybody" (the receiver stores it as such)
        p.ent.kv = p.kv;
        p.ent.nn = 1;
    }
    acc_plain(s_acc, sec, pt);
    bool ok = rk_wrap(true, p.kv, src, s_self, p.aid, p.day, p.ent, pub, p.nonce, pt, p.ct, p.tag);
    memset(sec, 0, sizeof(sec));
    memset(pt, 0, sizeof(pt));
    if (!ok) return;
    FloodH *f = &p.f;
    f->origin = s_self;
    f->fseq = ++s_fseq;
    tx_fleet(T_REKEY, 0, 1, &p, sizeof(p), 0, nullptr, s_ko);
    model_event("mesh: #%u still uses key v%u: current key sent again", src, s_ko->kv);
}

// ---- replay after a reboot of this node: highest boot epoch seen per sender (NVS, written rarely) ----
static uint8_t s_rxe_num[ROSTER_MAX];
static uint32_t s_rxe_ep[ROSTER_MAX];
static int s_rxe_n = 0;
static bool s_rxe_dirty = false;
static uint32_t s_rxe_ms = 0;

// The mark only rises from HELLOs whose new epoch stayed the same for 10 s, by at most 100000 (boots): one
// forged frame of a key holder cannot poison it (alternating forged / real epochs never become stable).
static uint32_t s_rxe_pend[ROSTER_MAX], s_rxe_pms[ROSTER_MAX];
static bool rxep_ok(uint8_t src, uint32_t ep, bool hello, uint32_t now)  // caller holds s_mtx
{
    int i = 0;
    while (i < s_rxe_n && s_rxe_num[i] != src) i++;
    if (i == s_rxe_n) {
        if (s_rxe_n >= ROSTER_MAX || !hello) return true;
        s_rxe_num[i] = src;
        s_rxe_ep[i] = 0;
        s_rxe_pend[i] = 0;
        s_rxe_n++;
    }
    if (ep < s_rxe_ep[i]) return false;
    if (ep > s_rxe_ep[i] && hello && ep - s_rxe_ep[i] <= 100000) {
        if (s_rxe_pend[i] != ep) {
            s_rxe_pend[i] = ep;
            s_rxe_pms[i] = now;
        } else if (now - s_rxe_pms[i] >= 10000) {
            s_rxe_ep[i] = ep;
            s_rxe_dirty = true;
        }
    }
    return true;
}

static void rxep_step(uint32_t now)
{
    if (!s_rxe_dirty || now - s_rxe_ms < 5000) return;
    if (!safety_nvs_begin()) return;
    uint8_t num[ROSTER_MAX];
    uint32_t ep[ROSTER_MAX];
    int n;
    {
        Lock lk;
        n = s_rxe_n;
        memcpy(num, s_rxe_num, n);
        memcpy(ep, s_rxe_ep, n * 4);
        s_rxe_dirty = false;
    }
    id_rxep_store(num, ep, n);
    safety_nvs_end();
    s_rxe_ms = now;
}

// =============================================================================================
// phase 5: black box over the mesh, periodic link records, alarm tracker (docs/FLEET_DESIGN.md 12c)
// =============================================================================================
// The node serving the UI asks a node for a page of its black box (records with seq >= from); the node
// answers with up to 8 routed frames of whole records. One fetch at a time per asking node.
struct BbReqP {
    uint16_t rid, max;
    uint32_t from;
} __attribute__((packed));
static const int BBF_MAXF = 8;
struct BbDataHdr {
    uint16_t rid;
    uint8_t idx, nfr;
    uint32_t next, last;  // next: seq to ask for next (0 = end); last: newest seq on that node
} __attribute__((packed));
static const size_t BBF_FR = MAXP - sizeof(RouteH) - sizeof(BbDataHdr);  // record bytes per frame
struct BbPage {
    uint8_t nfr;
    uint32_t next, last;
    uint16_t flen[BBF_MAXF];
    uint8_t d[BBF_MAXF][BBF_FR];
};
struct BbFetch {  // asking node (heap while a fetch runs; under s_mtx)
    bool done;
    uint8_t node, tries;
    uint16_t rid;
    uint32_t from, t0, t_req, got;
    BbPage pg;
};
static BbFetch *s_bbf = nullptr;
static uint16_t s_bb_rid = 0;
struct BbTx {  // answering node (mesh task only)
    uint8_t to, i;
    uint16_t rid;
    uint32_t t_ms;
    BbPage pg;
};
static BbTx *s_bbt = nullptr;
static uint32_t s_bb_served = 0, s_bb_frames = 0;

static void bbf_send(uint32_t now)  // mesh task: (re)send the request of the running fetch
{
    BbReqP q;
    uint8_t node;
    {
        Lock lk;
        if (!s_bbf || s_bbf->done) return;
        if (s_bbf->tries) s_bbf->rid = ++s_bb_rid;  // a resend: frames of the earlier request are not mixed in
        q.rid = s_bbf->rid;
        q.max = (uint16_t)(BBF_MAXF * BBF_FR);
        q.from = s_bbf->from;
        node = s_bbf->node;
        s_bbf->t_req = now;
        s_bbf->tries++;
        s_bbf->got = 0;
    }
    rt_send(node, K_BBREQ | K_RELIABLE, &q, sizeof(q));
}

static void on_bbreq(uint8_t origin, const uint8_t *b, size_t bn, uint32_t now)
{
    if (bn != sizeof(BbReqP)) return;
    BbReqP q;
    memcpy(&q, b, sizeof(q));
    if (s_bbt && s_bbt->to != origin && now - s_bbt->t_ms < 3000) return;  // busy with another node's page
    if (!s_bbt) s_bbt = (BbTx *)malloc(sizeof(BbTx));
    if (!s_bbt) return;
    size_t cap = BBF_MAXF * BBF_FR;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        free(s_bbt);
        s_bbt = nullptr;
        return;
    }
    memset(s_bbt, 0, sizeof(BbTx));
    s_bbt->to = origin;
    s_bbt->rid = q.rid;
    s_bbt->t_ms = now;
    uint32_t next = 0;
    size_t got = bb_read(q.from, buf, q.max < cap ? q.max : cap, &next);
    BbPage &pg = s_bbt->pg;
    size_t off = 0;
    int fi = 0;
    while (off + sizeof(BbHdr) <= got) {
        uint8_t l = buf[off];
        if (l < sizeof(BbHdr) || off + l > got) break;
        if (pg.flen[fi] + l > BBF_FR) {
            if (fi + 1 >= BBF_MAXF) {  // the page is full: the rest is the next page
                next = ((const BbHdr *)(buf + off))->seq;
                break;
            }
            fi++;
        }
        memcpy(pg.d[fi] + pg.flen[fi], buf + off, l);
        pg.flen[fi] += l;
        off += l;
    }
    free(buf);
    pg.nfr = (uint8_t)(fi + 1);
    pg.next = next;
    pg.last = bb_last_seq();
    s_bb_served++;
}

static void bbt_step(uint32_t now)
{
    if (s_bbt && now - s_bbt->t_ms >= 6) {  // one frame per 6 ms (unicast with MAC retries)
        static uint8_t f[MAXP];
        BbDataHdr *h = (BbDataHdr *)f;
        h->rid = s_bbt->rid;
        h->idx = s_bbt->i;
        h->nfr = s_bbt->pg.nfr;
        h->next = s_bbt->pg.next;
        h->last = s_bbt->pg.last;
        uint16_t l = s_bbt->pg.flen[s_bbt->i];
        memcpy(f + sizeof(BbDataHdr), s_bbt->pg.d[s_bbt->i], l);
        rt_send(s_bbt->to, K_BBDATA | K_RELIABLE, f, sizeof(BbDataHdr) + l);
        s_bb_frames++;
        s_bbt->t_ms = now;
        if (++s_bbt->i >= s_bbt->pg.nfr) {
            free(s_bbt);
            s_bbt = nullptr;
        }
    }
    bool resend = false;
    {
        Lock lk;
        if (s_bbf && !s_bbf->done && now - s_bbf->t_req > 1500 && s_bbf->tries < 3) resend = true;
        if (s_bbf && now - s_bbf->t0 > 20000) {  // nobody picked it up
            free(s_bbf);
            s_bbf = nullptr;
        }
    }
    if (resend) bbf_send(now);
}

static void on_bbdata(uint8_t origin, const uint8_t *b, size_t bn)
{
    if (bn < sizeof(BbDataHdr) || bn > sizeof(BbDataHdr) + BBF_FR) return;
    BbDataHdr h;
    memcpy(&h, b, sizeof(h));
    if (h.idx >= BBF_MAXF || !h.nfr || h.nfr > BBF_MAXF || h.idx >= h.nfr) return;
    Lock lk;
    if (!s_bbf || s_bbf->done || s_bbf->node != origin || s_bbf->rid != h.rid) return;
    BbPage &pg = s_bbf->pg;
    pg.flen[h.idx] = (uint16_t)(bn - sizeof(BbDataHdr));
    memcpy(pg.d[h.idx], b + sizeof(BbDataHdr), pg.flen[h.idx]);
    pg.nfr = h.nfr;
    pg.next = h.next;
    pg.last = h.last;
    s_bbf->got |= 1u << h.idx;
    if (s_bbf->got == (1u << h.nfr) - 1) s_bbf->done = true;
}

// Periodic link record (every 60 s): both directions to every neighbour, clock, master, battery, temperature.
// While live (armed, show loaded) it goes to the RAM ring only while that is at most half full.
static uint32_t s_bbl_ms = 0;
static void bb_link_step(uint32_t now)
{
    if (s_bbl_ms && now - s_bbl_ms < 60000) return;
    if (now < 15000) return;  // let the links settle after boot
    s_bbl_ms = now;
    BbLinkN e[BB_LINK_MAXN];
    int n = 0;
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
        for (auto &x : s_nodes) {
            if (!x.used || !x.heard || now - x.last_ms > ROW_MS || n >= BB_LINK_MAXN) continue;
            BbLinkN &l = e[n++];
            l.num = x.num;
            l.dr_in = (uint8_t)lroundf(dr_of(x, now) * 100.0f);
            l.rssi = (int8_t)lroundf(x.rssi);
            l.dr_out = 255;
            if (x.nrow && now - x.row_ms < 3 * ROW_MS)
                for (int k = 0; k < x.nrow; ++k)
                    if (x.row[k].num == s_self) l.dr_out = (uint8_t)((x.row[k].dr * 100 + 127) / 255);
        }
    }
    int32_t resid = s_claim ? 0 : (s_off2_n ? (int32_t)s_resid_us : INT32_MIN);
    uint16_t rtt = s_claim ? 0 : (uint16_t)(s_rtt_us > 65535 ? 65535 : s_rtt_us);
    uint16_t vr = (uint16_t)(s_dev.vsys_rest > 0 ? s_dev.vsys_rest * 1000 : 0);
    int8_t tc = isfinite(s_dev.temp_c) ? (int8_t)lroundf(s_dev.temp_c) : -128;
    bb_link(s_master, synced(now), resid, rtt, vr, tc, e, n, live);
}

static void alarm_step(uint32_t now);  // JSON section (needs the election snapshot)

// =============================================================================================
// phase 6b: fleet radio channel (automatic choice, coordinated switch, search for the fleet) and the hotspot
// station of the master (docs/FLEET_DESIGN.md section 12e). WiFi primitives: wifiman.cpp.
// =============================================================================================
// The master owns the channel record (T_CHAN flood every 2 s, every 300 ms while a switch is pending): channel, why,
// a pending switch "channel c at fleet time T", the last scan table and the hotspot state. Members take it only from
// the master they follow. A channel evaluation = scan request (T_CHSCAN: every node scans the same channels at the
// same fleet time, one channel at a time, ~0.1 s each, back on the fleet channel in between) -> reports (K_CHREP) ->
// the master picks the channel whose worst node sees the least foreign WiFi, with hysteresis. Never while live.
// A node that hears no member (missed a switch, returning, a partition) searches for its fleet's AP beacons
// (the fleet SSID) on the other channels and moves there.
enum : uint8_t { CW_NONE = 0, CW_BOOT, CW_SETUP, CW_LINK, CW_MANUAL, CW_HOTSPOT, CW_MERGE, CW_JOIN, CW_SEARCH, CW_ADMIN, CW_N };
static const char *const CW_NAME[CW_N] = {"default (never evaluated)", "found the fleet at boot", "fleet start",
                                          "mesh link quality dropped", "manual re-evaluation", "follows the hotspot",
                                          "joined the rest of the fleet", "new member", "found the fleet by search",
                                          "moved by the admin"};
// evaluation results
enum : uint8_t { SR_NONE = 0, SR_RUN, SR_STAY_GOOD, SR_STAY_MARGIN, SR_SWITCH, SR_INCOMPLETE, SR_LIVE, SR_HOTSPOT, SR_BUILD,
                 SR_STAY_BEST, SR_N };
static const char *const SR_NAME[SR_N] = {"", "scanning", "stay: the current channel is quiet", "stay: no channel clearly better",
                                          "switch", "incomplete: not every present node answered", "not while live",
                                          "the hotspot holds the channel", "not every present node runs this build",
                                          "stay: the current channel is the best"};
// hotspot states (master; members mirror the master's)
enum : uint8_t { HS_NONE = 0, HS_IDLE, HS_FIND, HS_SWITCH, HS_CONN, HS_UP, HS_LOST, HS_CONFLICT, HS_WAITLIVE, HS_N };
static const char *const HS_NAME[HS_N] = {"none", "set (the master uses it)", "searching", "moving the fleet to its channel",
                                          "connecting", "connected", "not found / lost", "address range of the fleet AP",
                                          "waiting (fleet live)"};
static const int CH_SLOTS = 4;
struct ChanRep {
    uint8_t num, dr;        // node, mean delivery ratio of its incoming mesh links (0..255)
    uint8_t cnt[CH_SLOTS];  // foreign APs on / overlapping each scanned channel
    int8_t dbm[CH_SLOTS];   // their summed power (overlap-weighted), -128 = none
} __attribute__((packed));
struct ChanP {
    FloodH f;
    uint8_t ver;            // 1
    uint8_t ch, next, why, why_next;
    uint16_t cv;            // +1 per announced switch / cancel
    int64_t at_us;          // fleet time of the pending switch
    int8_t w_cur, w_new;    // last decision: worst-case power of the channel then in use / the best one (dBm, -128 n/a)
    uint8_t res, res_why;   // last evaluation result (SR_*) and its trigger (CW_*)
    uint16_t scan_age_s;    // 0xFFFF = none
    uint8_t chans[CH_SLOTS];
    uint8_t hs, hs_ch;      // hotspot state (HS_*), its channel
    int8_t hs_rssi;
    uint8_t hs_ip[4];
    uint8_t n;
    ChanRep e[MAXS];
} __attribute__((packed));
static_assert(sizeof(ChanP) <= MAXP, "chan record");
struct ChScanP {
    FloodH f;
    uint32_t sid;
    int64_t t0_us;          // fleet time to start (all nodes leave the channel together)
    uint8_t chans[CH_SLOTS];
    uint8_t dwell_ms4;      // dwell per channel / 4
} __attribute__((packed));
struct ChRepP {
    uint32_t sid;
    uint8_t ok;
    ChanRep r;
} __attribute__((packed));
struct ChEvalP {
    uint8_t why;
    uint8_t ch;             // 0 = evaluate (scan); 1..13 = move the fleet to this channel (manual)
} __attribute__((packed));

static const uint32_t CHAN_TX_MS = 2000, CHAN_TX_PEND_MS = 300;
static const int64_t CHAN_LEAD_US = 3000000;   // a switch is announced 3 s ahead
static const uint16_t SCAN_DWELL_MS = 100, SCAN_GAP_MS = 400;
static const int8_t W_QUIET = -85;             // a channel whose worst node sees less than this is "quiet": stay
static const int W_MARGIN = 6;                 // a switch needs >= 6 dB less worst-case interference
static const uint32_t EVAL_AUTO_MIN_MS = 15 * 60000u;  // automatic evaluations (link drop) at most every 15 min

// own record (master) / mirror of the master's (member); readers on other tasks copy it under s_mtx
static ChanP s_chn;
static bool s_chn_pend = false;     // a switch is pending here (next / at_us valid)
static bool s_chn_store = false;    // the channel changed: store it in NVS when possible
static uint32_t s_chn_rx_ms = 0;    // member: last record from the master
static uint32_t s_chn_scan_ms = 0;  // when the shown scan table was made (local)
static uint32_t s_chn_switches = 0;
static int64_t s_chn_sw_late_us = 0;   // last switch: how late after T (local view)
static uint32_t s_chn_sw_ms = 0;       // last switch (local ms)
static uint32_t s_chn_cancel_until = 0;  // master: repeat the record quickly until then (a cancel must reach everyone)

enum : uint8_t { JK_NONE = 0, JK_SELECT, JK_SEARCH, JK_HOTSPOT, JK_UNCONF };
static uint8_t s_jk = JK_NONE;   // purpose of the running scan job

// scan request (every node) / evaluation (master)
static struct {
    bool pending;
    uint32_t sid;
    int64_t t0_us;
    uint8_t chans[CH_SLOTS];
    uint16_t dwell;
    uint32_t got_ms;
} s_sq;
static struct {
    bool active;
    uint32_t sid;
    uint8_t why;
    int64_t t0_us;
    uint32_t t_end;           // local ms: decide then
    uint8_t chans[CH_SLOTS];
    int n;
    ChanRep rep[MAXS + 1];
    uint8_t ok[MAXS + 1];
    uint32_t last_ms, last_auto_ms;
    bool first_done;
    uint32_t q_low_since;
} s_ev;
// search (lone node / partition master; unconfigured node: any fleet)
static struct {
    uint8_t stage;
    uint32_t since, last;
    uint32_t runs, moves;
    uint8_t last_found_ch, last_found_n;
} s_srch;
// hotspot station (master)
static struct {
    uint8_t st;
    uint8_t ch, bssid[6];
    uint32_t t_state, t_next, fails;
    uint32_t cred_crc;
    uint32_t ip;
    int8_t rssi;
    uint32_t ups, losses;
    uint32_t up_ms;
} s_hs;

static void chan_note_change(uint8_t ch, uint8_t why, uint32_t now)
{
    s_chn.ch = ch;
    s_chn.why = why;
    s_chn_store = true;
    s_chn_switches++;
    s_chn_sw_ms = now;
}

// Every present member runs this build (a switch must not strand a node that does not know the channel record).
static bool flast_open(void);
static bool chan_all_same_build(uint8_t *odd)  // caller holds s_mtx
{
    uint32_t now = now_ms();
    for (auto &x : s_nodes) {
        if (!node_alive(x, now)) continue;
        FlNode *f = fl_get(x.num, false);
        if (!f || !f->t_ms || strncmp(f->s.build, OFW_BUILD_HASH, 7)) {
            if (odd) *odd = x.num;
            return false;
        }
    }
    // an absent member whose last known build differs (an older build cannot search for a moved fleet), or members the
    // last fleet update left out: the channel stays until they are updated
    for (int i = 0; i < s_cfg.n; ++i) {
        const RosterEntry &e = s_cfg.e[i];
        if ((e.flags & ROSTER_REMOVED) || e.num == s_self) continue;
        FlNode *f = fl_get(e.num, false);
        if (f && f->t_ms && f->s.build[0] && strncmp(f->s.build, OFW_BUILD_HASH, 7)) {
            if (odd) *odd = e.num;
            return false;
        }
    }
    if (flast_open()) {
        if (odd) *odd = s_flast.nfail ? s_flast.fnum[0] : 0;
        return false;
    }
    return true;
}

static void chan_send(uint32_t now)  // master
{
    ChanP p;
    {
        Lock lk;
        p = s_chn;
    }
    p.ver = 1;
    p.scan_age_s = s_chn_scan_ms ? (uint16_t)((now - s_chn_scan_ms) / 1000 > 0xFFFE ? 0xFFFE : (now - s_chn_scan_ms) / 1000) : 0xFFFF;
    p.hs = s_hs.st;
    p.hs_ch = s_hs.st == HS_UP ? s_hs.ch : 0;
    p.hs_rssi = s_hs.st == HS_UP ? s_hs.rssi : 0;
    memcpy(p.hs_ip, &s_hs.ip, 4);
    if (s_hs.st != HS_UP) memset(p.hs_ip, 0, 4);
    flood_origin(T_CHAN, &p, offsetof(ChanP, e) + p.n * sizeof(ChanRep), s_chn_pend ? 2 : 1, now);
}

// master: announce "channel ch at fleet time now + 3 s"
static bool chan_announce(uint8_t ch, uint8_t why, uint32_t now, char *err, size_t errlen)
{
    uint8_t odd = 0;
    bool live, same;
    {
        Lock lk;
        live = fleet_live(now);
        same = chan_all_same_build(&odd);
    }
    if (!s_claim) return snprintf(err, errlen, "not the master"), false;
    if (ch < 1 || ch > 13) return snprintf(err, errlen, "channel"), false;
    if (live) return snprintf(err, errlen, "fleet live"), false;
    if (s_chn_pend) return snprintf(err, errlen, "a switch is pending"), false;
    if (!same) return snprintf(err, errlen, "#%u runs another build", odd), false;
    if (ch == wm_channel()) return snprintf(err, errlen, "already on channel %u", ch), false;
    {
        Lock lk;
        s_chn.next = ch;
        s_chn.why_next = why;
        s_chn.at_us = fleet_us(esp_timer_get_time()) + CHAN_LEAD_US;
        s_chn.cv++;
        s_chn_pend = true;
    }
    model_event("mesh: fleet channel %u -> %u at fleet time +3 s (%s)", wm_channel(), ch, CW_NAME[why % CW_N]);
    chan_send(now);
    return true;
}

static void chan_cancel(uint32_t now, const char *why)  // master
{
    if (!s_chn_pend) return;
    {
        Lock lk;
        s_chn.next = 0;
        s_chn.at_us = 0;
        s_chn.cv++;
        s_chn_pend = false;
    }
    model_event("mesh: channel switch cancelled (%s)", why);
    chan_send(now);  // + every CHAN_TX_PEND_MS for 1 s (chan_tx_step): copies spread out, not in one burst
    s_chn_cancel_until = now + 1000;
}

// every node, every loop: switch at the announced fleet time
static uint32_t chan_switch_check(uint32_t now)  // returns ms until the switch (for the loop wait), 0xFFFFFFFF none
{
    if (!s_chn_pend) return 0xFFFFFFFFu;
    int64_t d = s_chn.at_us - fleet_us(esp_timer_get_time());
    if (d > 0) return (uint32_t)(d / 1000) + 1;
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
    }
    if (live) {  // never change the channel while this node or a node it hears is live (the master cancels too)
        {
            Lock lk;
            s_chn_pend = false;
            s_chn.next = 0;
            s_chn.at_us = 0;
        }
        model_event("ALARM mesh: channel switch dropped: fleet live");
        return 0xFFFFFFFFu;
    }
    uint8_t ch = s_chn.next, why = s_chn.why_next;
    uint8_t old = wm_channel();
    bool ok = wm_set_channel(ch);
    {
        Lock lk;
        s_chn_pend = false;
        s_chn.next = 0;
        s_chn.at_us = 0;
        if (ok) chan_note_change(ch, why, now);
    }
    s_chn_sw_late_us = -d;
    if (ok) {
        model_event("mesh: fleet channel %u -> %u (%s), %ld us after the fleet time", old, ch, CW_NAME[why % CW_N], (long)-d);
    } else {
        model_event("ALARM mesh: channel switch to %u failed (still on %u)", ch, wm_channel());
    }
    if (s_claim && ok) chan_send(now);
    return 0xFFFFFFFFu;
}

static void chan_store_step(void)
{
    if ((s_flast_del || s_flast_dirty) && safety_nvs_begin()) {  // (fleet update result: also here, 1 Hz)
        FotaLast c;
        bool del, put;
        {
            Lock lk;
            c = s_flast;
            del = s_flast_del;
            put = s_flast_dirty && !del && flast_ok();
            s_flast_del = s_flast_dirty = false;
        }
        if (del) id_blob_del("fotalast");
        if (put) id_blob_put("fotalast", &c, sizeof(c));
        safety_nvs_end();
    }
    if (!s_chn_store || !safety_nvs_begin()) return;
    uint8_t c = wm_channel();
    if (c && id_chan_put(c)) s_chn_store = false;
    safety_nvs_end();
}

// member: the master's record
static void on_chan(const Hdr &h, const uint8_t *pl, size_t n, uint32_t now)
{
    if (n < offsetof(ChanP, e) || n > sizeof(ChanP)) return;
    ChanP p = {};
    memcpy(&p, pl, n);
    if (p.ver != 1 || p.n > MAXS || n != offsetof(ChanP, e) + p.n * sizeof(ChanRep)) return;
    if (!flood_rx(h, pl, n, now, 1, false)) return;
    if (p.f.origin != s_master || s_claim) return;  // only the master this node follows
    bool cancel = false, plan = false;
    {
        Lock lk;
        uint8_t ch = wm_channel();
        bool pend = s_chn_pend;
        int64_t keep_at = s_chn.at_us;  // a planned switch keeps its time (unsynced: the local estimate)
        s_chn = p;
        s_chn.ch = ch;  // what this node runs on (= the master's: it hears the master here)
        s_chn_rx_ms = now;
        if (p.scan_age_s != 0xFFFF) s_chn_scan_ms = now - (uint32_t)p.scan_age_s * 1000;
        if (p.next && p.at_us && p.next != ch) {
            plan = !pend;
            s_chn_pend = true;
            if (plan && !synced(now)) {  // without the fleet clock: about the master's lead time from now
                int64_t lead = p.at_us - fleet_us(esp_timer_get_time());
                if (lead < 0 || lead > CHAN_LEAD_US) s_chn.at_us = fleet_us(esp_timer_get_time()) + CHAN_LEAD_US * 2 / 3;
            } else if (pend) {
                s_chn.at_us = keep_at;
            }
        } else {
            cancel = pend;
            s_chn_pend = false;
            s_chn.next = 0;
        }
    }
    if (plan) model_event("mesh: master #%u: fleet channel -> %u at its fleet time (%s)", p.f.origin, p.next, CW_NAME[p.why_next % CW_N]);
    if (cancel) model_event("mesh: master #%u cancelled the channel switch", p.f.origin);
}

// ---- scans ----
static void scan_job_begin(uint8_t kind, uint16_t mask, uint16_t dwell, uint16_t gap, const char *exact, const char *prefix)
{
    if (wm_scan_busy()) {
        if (kind != JK_SELECT) return;
        wm_scan_cancel();  // a channel evaluation goes first (all nodes scan together)
    }
    if (wm_scan_begin(mask, dwell, gap, exact, prefix)) s_jk = kind;
}

static void on_chscan(const Hdr *h, const uint8_t *pl, size_t n, uint32_t now)  // h == nullptr: own request (master)
{
    if (n != sizeof(ChScanP)) return;
    ChScanP p;
    memcpy(&p, pl, sizeof(p));
    if (h && !flood_rx(*h, pl, n, now, 1, true)) return;
    if (h && p.f.origin != s_master) return;
    s_sq.pending = true;
    s_sq.sid = p.sid;
    s_sq.t0_us = p.t0_us;
    memcpy(s_sq.chans, p.chans, CH_SLOTS);
    s_sq.dwell = (uint16_t)p.dwell_ms4 * 4;
    s_sq.got_ms = now;
}

static void chan_rep_make(ChanRep *r, const WmAp *ap, int nap)
{
    memset(r, 0, sizeof(*r));
    r->num = s_self;
    float pw[CH_SLOTS] = {};
    for (int k = 0; k < nap; ++k) {
        if (ap[k].mark & WM_EXACT) continue;  // own fleet APs
        for (int s = 0; s < CH_SLOTS; ++s) {
            uint8_t c = s_sq.chans[s];
            if (!c) continue;
            int d = (int)ap[k].ch - c;
            if (d < 0) d = -d;
            if (d > 4) continue;
            pw[s] += (5 - d) / 5.0f * powf(10.0f, ap[k].rssi / 10.0f);
            if (d <= 2 && r->cnt[s] < 255) r->cnt[s]++;
        }
    }
    for (int s = 0; s < CH_SLOTS; ++s) {
        if (pw[s] <= 0) {
            r->dbm[s] = -128;
        } else {
            long v = lroundf(10.0f * log10f(pw[s]));
            r->dbm[s] = (int8_t)(v < -127 ? -127 : v > 0 ? 0 : v);
        }
    }
    Link l[MAXS];
    uint32_t now = now_ms(), sum = 0;
    int nl;
    {
        Lock lk;
        nl = own_row(l, now);
    }
    for (int i = 0; i < nl; ++i) sum += l[i].dr;
    r->dr = nl ? (uint8_t)(sum / nl) : 0;
}

static void ev_add(const ChanRep &r, bool ok)  // master
{
    if (!s_ev.active) return;
    int k = 0;
    while (k < s_ev.n && s_ev.rep[k].num != r.num) k++;
    if (k == s_ev.n) {
        if (s_ev.n >= MAXS + 1) return;
        s_ev.n++;
    }
    s_ev.rep[k] = r;
    s_ev.ok[k] = ok;
}

static void on_chrep(uint8_t origin, const uint8_t *b, size_t n)  // master
{
    if (n != sizeof(ChRepP) || !s_claim) return;
    ChRepP p;
    memcpy(&p, b, sizeof(p));
    if (p.sid != s_ev.sid || p.r.num != origin) return;
    ev_add(p.r, p.ok);
}

static bool hs_holds_channel(void) { return s_hs.st == HS_UP || s_hs.st == HS_CONN || s_hs.st == HS_SWITCH; }
// A fleet update streams 1 kB frames every 20 ms: no scan may take the radio away meanwhile.
static bool fota_running(void) { return s_ft.active || s_fr.state == FO_RECV || s_fr.state == FO_VERIFY || s_fr.state == FO_READY; }

static void ev_start(uint8_t why, uint32_t now)  // master
{
    if (s_ev.active || s_chn_pend || fota_running()) return;
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
    }
    s_ev.last_ms = now;
    s_ev.first_done = true;
    if (live || hs_holds_channel()) {
        Lock lk;
        s_chn.res = live ? SR_LIVE : SR_HOTSPOT;
        s_chn.res_why = why;
        return;
    }
    memset(s_ev.rep, 0, sizeof(s_ev.rep));
    s_ev.n = 0;
    s_ev.active = true;
    s_ev.why = why;
    do {
        s_ev.sid = esp_random();
    } while (!s_ev.sid);
    uint8_t cur = wm_channel();
    uint8_t ch[CH_SLOTS] = {1, 6, 11, 0};
    if (cur != 1 && cur != 6 && cur != 11) ch[3] = cur;  // the channel in use is always measured too
    memcpy(s_ev.chans, ch, CH_SLOTS);
    int nch = ch[3] ? 4 : 3;
    s_ev.t0_us = fleet_us(esp_timer_get_time()) + 700000;  // every node has the request by then (flood + relay)
    s_ev.t_end = now + 700 + nch * (SCAN_DWELL_MS + SCAN_GAP_MS) + 2500;
    ChScanP p = {};
    p.sid = s_ev.sid;
    p.t0_us = s_ev.t0_us;
    memcpy(p.chans, ch, CH_SLOTS);
    p.dwell_ms4 = SCAN_DWELL_MS / 4;
    flood_origin(T_CHSCAN, &p, sizeof(p), 2, now);
    on_chscan(nullptr, (const uint8_t *)&p, sizeof(p), now);  // the master scans too
    {
        Lock lk;
        s_chn.res = SR_RUN;
        s_chn.res_why = why;
    }
    model_event("mesh: channel evaluation (%s): every node scans channels %u/%u/%u%s", CW_NAME[why % CW_N], ch[0], ch[1], ch[2],
                ch[3] ? " + the current one" : "");
}

static void ev_decide(uint32_t now)  // master
{
    s_ev.active = false;
    uint8_t cur = wm_channel(), missing = 0;
    {
        Lock lk;
        for (auto &x : s_nodes) {
            if (!node_alive(x, now)) continue;
            bool got = false;
            for (int k = 0; k < s_ev.n; ++k) got |= s_ev.rep[k].num == x.num && s_ev.ok[k];
            if (!got && !missing) missing = x.num;
        }
    }
    int worst[CH_SLOTS];
    for (int s = 0; s < CH_SLOTS; ++s) {
        worst[s] = -128;
        for (int k = 0; k < s_ev.n; ++k)
            if (s_ev.ok[k] && s_ev.rep[k].dbm[s] > worst[s]) worst[s] = s_ev.rep[k].dbm[s];
        if (worst[s] < -100) worst[s] = -100;  // nothing heard counts as -100 dBm
    }
    int scur = -1, sbest = -1;
    for (int s = 0; s < CH_SLOTS; ++s) {
        uint8_t c = s_ev.chans[s];
        if (!c) continue;
        if (c == cur) scur = s;
        if (s == 3) continue;  // only 1 / 6 / 11 are candidates
        if (sbest < 0) {
            sbest = s;
            continue;
        }
        auto tot = [&](int q) {
            int t = 0;
            for (int k = 0; k < s_ev.n; ++k) t += s_ev.rep[k].cnt[q];
            return t;
        };
        if (worst[s] < worst[sbest] - 2 || (worst[s] <= worst[sbest] + 2 && tot(s) < tot(sbest))) sbest = s;
    }
    uint8_t res;
    if (missing) {
        res = SR_INCOMPLETE;
    } else if (scur < 0 || sbest < 0) {
        res = SR_STAY_MARGIN;
    } else if (s_ev.chans[sbest] == cur) {
        res = SR_STAY_BEST;
    } else if (worst[scur] <= W_QUIET) {
        res = SR_STAY_GOOD;
    } else if (worst[scur] - worst[sbest] < W_MARGIN) {
        res = SR_STAY_MARGIN;
    } else {
        res = SR_SWITCH;
    }
    {
        Lock lk;
        s_chn.n = 0;
        for (int k = 0; k < s_ev.n && s_chn.n < MAXS; ++k)
            if (s_ev.ok[k]) s_chn.e[s_chn.n++] = s_ev.rep[k];
        memcpy(s_chn.chans, s_ev.chans, CH_SLOTS);
        s_chn.w_cur = scur >= 0 ? (int8_t)worst[scur] : -128;
        s_chn.w_new = sbest >= 0 ? (int8_t)worst[sbest] : -128;
        s_chn.res = res;
        s_chn.res_why = s_ev.why;
        s_chn_scan_ms = now;
    }
    model_event("mesh: channel evaluation: ch %u worst %d dBm, best ch %u worst %d dBm -> %s%s", cur, scur >= 0 ? worst[scur] : -128,
                sbest >= 0 ? s_ev.chans[sbest] : 0, sbest >= 0 ? worst[sbest] : -128, SR_NAME[res],
                missing ? " (no answer from a node)" : "");
    if (res == SR_SWITCH) {
        char e[40];
        if (!chan_announce(s_ev.chans[sbest], s_ev.why, now, e, sizeof(e))) {
            Lock lk;
            s_chn.res = strstr(e, "build") ? SR_BUILD : strstr(e, "live") ? SR_LIVE : SR_STAY_MARGIN;
            model_event("mesh: channel switch not announced: %s", e);
        }
    }
    chan_send(now);
}

// every node: run the requested scan at the common fleet time, report to the master
static void sq_step(uint32_t now)
{
    if (!s_sq.pending || s_jk == JK_SELECT) return;
    if (now - s_sq.got_ms > 10000) {
        s_sq.pending = false;
        return;
    }
    if (fleet_us(esp_timer_get_time()) < s_sq.t0_us) return;
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
    }
    uint16_t mask = 0;
    for (int s = 0; s < CH_SLOTS; ++s)
        if (s_sq.chans[s] >= 1 && s_sq.chans[s] <= 13) mask |= 1u << s_sq.chans[s];
    if (live || !mask || hs_holds_channel()) {  // never while live; report "no" (the master then keeps the channel)
        s_sq.pending = false;
        ChRepP p = {};
        p.sid = s_sq.sid;
        p.r.num = s_self;
        if (s_claim) ev_add(p.r, false);
        else rt_send(s_master, K_CHREP | K_RELIABLE, &p, sizeof(p));
        return;
    }
    s_sq.pending = false;
    scan_job_begin(JK_SELECT, mask, s_sq.dwell ? s_sq.dwell : SCAN_DWELL_MS, SCAN_GAP_MS, id_ap_ssid(), nullptr);
    if (s_jk != JK_SELECT) return;
    s_srch.last = now;  // (a search does not start right after)
}

// ---- search: a node that hears no member, or a partition (master with active members missing) ----
static int present_members(int *missing)  // caller holds s_mtx
{
    uint32_t now = now_ms();
    int pres = 0, miss = 0;
    for (int i = 0; i < s_cfg.n; ++i) {
        const RosterEntry &e = s_cfg.e[i];
        if ((e.flags & ROSTER_REMOVED) || e.num == s_self) continue;
        Node *x = node_find(e.num);
        if (x && node_alive(*x, now)) pres++;
        else miss++;
    }
    *missing = miss;
    return pres;
}

static void search_step(uint32_t now)  // 1 Hz, configured nodes
{
    int missing = 0, pres;
    bool live;
    {
        Lock lk;
        pres = present_members(&missing);
        live = fleet_live(now);
    }
    if (!missing || !s_claim || live || s_chn_pend || s_hs.st == HS_UP || s_hs.st == HS_CONN || wm_scan_busy() || s_sq.pending ||
        s_ev.active || fota_running()) {
        if (!missing) {
            s_srch.stage = 0;
            s_srch.since = 0;
        }
        return;
    }
    if (!s_srch.since) s_srch.since = now;
    static const uint32_t BACK[] = {30000, 60000, 120000, 300000};
    uint32_t first = pres ? 20000 : 8000;  // alone: soon (it missed a switch?); a partition: a little later
    uint32_t wait = s_srch.stage == 0 ? first : BACK[s_srch.stage - 1 > 3 ? 3 : s_srch.stage - 1];
    if (now - s_srch.since < first || (s_srch.stage && now - s_srch.last < wait)) return;
    uint8_t cur = wm_channel();
    scan_job_begin(JK_SEARCH, 0x3FFE & ~(1u << cur), 80, 250, id_ap_ssid(), nullptr);
    if (s_jk != JK_SEARCH) return;
    s_srch.last = now;
    s_srch.runs++;
    if (s_srch.stage < 5) s_srch.stage++;
}

static void search_done(const WmAp *ap, int nap, uint32_t now)
{
    uint8_t cur = wm_channel();
    int cnt[14] = {};
    for (int k = 0; k < nap; ++k)
        if ((ap[k].mark & WM_EXACT) && ap[k].ch >= 1 && ap[k].ch <= 13 && ap[k].ch != cur) cnt[ap[k].ch]++;
    int best = 0;
    for (int c = 1; c <= 13; ++c)
        if (cnt[c] > cnt[best]) best = c;
    s_srch.last_found_ch = best ? (uint8_t)best : 0;
    s_srch.last_found_n = best ? (uint8_t)cnt[best] : 0;
    if (!best) return;
    int missing = 0, pres;
    bool live;
    uint8_t own_min = s_self, other_min = 0xFF;
    {
        Lock lk;
        pres = present_members(&missing);
        live = fleet_live(now);
        for (auto &x : s_nodes)
            if (node_alive(x, now) && x.num < own_min) own_min = x.num;
        // the other part's numbers: roster serial chip id -> AP MAC (factory MAC + 1 in the last byte)
        for (int k = 0; k < nap; ++k) {
            if (!(ap[k].mark & WM_EXACT) || ap[k].ch != best) continue;
            for (int i = 0; i < s_cfg.n; ++i) {
                const RosterEntry &e = s_cfg.e[i];
                if ((e.flags & ROSTER_REMOVED) || memcmp(e.sn.chipid, ap[k].bssid, 5) || (uint8_t)(e.sn.chipid[5] + 1) != ap[k].bssid[5])
                    continue;
                if (e.num < other_min) other_min = e.num;
            }
        }
    }
    if (live) return;
    int own = pres + 1;  // this part of the fleet (with this node)
    // The part that holds the lowest number stays: the other one moves (both see each other's APs in part only; a
    // count alone lets two halves of equal size both stay). Fallback when the other numbers are unknown: the count.
    bool move = other_min != 0xFF ? other_min < own_min : (cnt[best] > own || (cnt[best] == own && best < cur));
    if (!move) {
        model_event("mesh: %d fleet AP(s) on channel %d, this part has %d: it stays (the other part moves)", cnt[best], best, own);
        return;
    }
    if (!pres) {  // alone: move now
        bool ok = wm_set_channel((uint8_t)best);
        if (ok) {
            Lock lk;
            chan_note_change((uint8_t)best, CW_SEARCH, now);
        }
        s_srch.moves++;
        model_event("mesh: found the fleet on channel %d (%d AP(s)): %s", best, cnt[best], ok ? "moved there" : "move FAILED");
        return;
    }
    char e[40];
    if (chan_announce((uint8_t)best, CW_MERGE, now, e, sizeof(e))) {
        s_srch.moves++;
    } else {
        model_event("mesh: rest of the fleet on channel %d, not moving: %s", best, e);
    }
}

// unconfigured node: put the setup AP (and the join beacons) on the channel of the nearest fleet
static void unconf_search_step(uint32_t now)
{
    static uint32_t last = 0;
    static uint8_t stage = 0;
    bool heard = false;
    {
        Lock lk;
        for (auto &x : s_heard)
            if (x.used && now - x.last_ms < 15000) heard = true;
    }
    if (heard) {
        stage = 0;
        return;
    }
    uint32_t wait = stage == 0 ? 10000 : stage < 3 ? 30000 : 120000;
    if ((last && now - last < wait) || now < 10000 || wm_scan_busy()) return;
    last = now;
    if (stage < 5) stage++;
    scan_job_begin(JK_UNCONF, 0x3FFE & ~(1u << wm_channel()), 80, 250, nullptr, "nodes-");
}

static void unconf_done(const WmAp *ap, int nap, uint32_t now)
{
    int cnt[14] = {};
    for (int k = 0; k < nap; ++k)
        if ((ap[k].mark & WM_PREFIX) && ap[k].ch >= 1 && ap[k].ch <= 13) cnt[ap[k].ch]++;
    int best = 0;
    for (int c = 1; c <= 13; ++c)
        if (cnt[c] > cnt[best]) best = c;
    if (!best || best == wm_channel()) return;
    if (net_clients() > 0) {
        model_event("setup: a fleet is on channel %d; a phone is connected here, staying on %u", best, wm_channel());
        return;
    }
    bool ok = wm_set_channel((uint8_t)best);
    model_event("setup: fleet AP(s) on channel %d: setup AP %s", best, ok ? "moved there" : "move FAILED");
    (void)now;
}

// ---- hotspot station (master only) ----
static uint32_t hs_cred_crc(const char *ssid, const char *pass)
{
    uint32_t c = esp_rom_crc32_le(0, (const uint8_t *)ssid, strlen(ssid));
    return esp_rom_crc32_le(c, (const uint8_t *)pass, strlen(pass));
}

static void hs_set(uint8_t st, uint32_t now)
{
    if (s_hs.st != st) model_event("hotspot: %s", HS_NAME[st % HS_N]);
    s_hs.st = st;
    s_hs.t_state = now;
}

static void hs_fail(uint32_t now, uint8_t st)
{
    static const uint32_t BACK[] = {5000, 15000, 30000, 60000, 120000};
    wm_sta_end();
    wm_mdns_fleet(0);
    s_hs.ip = 0;
    s_hs.t_next = now + BACK[s_hs.fails > 4 ? 4 : s_hs.fails];
    s_hs.fails++;
    hs_set(st, now);
}

static void hs_step(uint32_t now)  // every 250 ms
{
    static char ssid[33], pass[64];
    bool have = id_hotspot_get(ssid, pass);
    uint32_t crc = have ? hs_cred_crc(ssid, pass) : 0;
    if (crc != s_hs.cred_crc) {  // new / changed / cleared: start over
        s_hs.cred_crc = crc;
        s_hs.fails = 0;
        s_hs.t_next = now;
        if (s_hs.st >= HS_CONN) {
            wm_sta_end();
            wm_mdns_fleet(0);
            s_hs.ip = 0;
        }
        s_hs.st = have ? HS_IDLE : HS_NONE;
    }
    if (!have || !s_claim || now - s_m_since < 3000) {
        if (s_hs.st >= HS_FIND) {
            wm_sta_end();
            wm_mdns_fleet(0);
            s_hs.ip = 0;
            if (s_jk == JK_HOTSPOT) wm_scan_cancel();
            if (s_hs.st == HS_UP) model_event("hotspot: released (no longer the master)");
            s_hs.st = have ? HS_IDLE : HS_NONE;
            s_hs.t_next = now + 3000;
        }
        if (!have) s_hs.st = HS_NONE;
        return;
    }
    bool live;
    {
        Lock lk;
        live = fleet_live(now);
    }
    switch (s_hs.st) {
        case HS_NONE:
        case HS_IDLE:
        case HS_LOST:
        case HS_CONFLICT:
        case HS_WAITLIVE:
            if (live) {  // never a scan or a connect attempt while live (both may leave the fleet channel)
                if (s_hs.st != HS_WAITLIVE) hs_set(HS_WAITLIVE, now);
                s_hs.t_next = now + 2000;
                break;
            }
            if ((int32_t)(now - s_hs.t_next) < 0 || wm_scan_busy() || s_ev.active || s_sq.pending || s_chn_pend || fota_running())
                break;
            if (s_hs.fails == 0 && s_hs.st == HS_IDLE && s_chn.hs_ch && s_chn.hs_ch == wm_channel()) {
                // a new master: the old one was on the hotspot on this channel -- try it directly (no scan, ~6 s faster)
                s_hs.ch = s_chn.hs_ch;
                s_hs.fails = 1;  // (if this fails: the scan path next time)
                if (wm_sta_begin(ssid, pass, s_hs.ch, nullptr)) {
                    hs_set(HS_CONN, now);
                    break;
                }
            }
            scan_job_begin(JK_HOTSPOT, 0x3FFE, 100, 300, ssid, nullptr);
            if (s_jk == JK_HOTSPOT) hs_set(HS_FIND, now);
            break;
        case HS_FIND:
            if (s_jk != JK_HOTSPOT && !wm_scan_busy()) hs_set(HS_LOST, now);  // (cancelled by an evaluation)
            break;
        case HS_SWITCH:
            if (!s_chn_pend) {
                if (wm_channel() == s_hs.ch) {
                    if (wm_sta_begin(ssid, pass, s_hs.ch, s_hs.bssid)) hs_set(HS_CONN, now);
                    else hs_fail(now, HS_LOST);
                } else {
                    hs_fail(now, HS_LOST);  // cancelled (fleet live)
                }
            }
            break;
        case HS_CONN: {
            uint32_t ip;
            int8_t rssi;
            uint8_t ch;
            uint8_t st = wm_sta_state(&ip, &rssi, &ch);
            if (live && st != WS_UP) {  // a connect attempt may scan other channels: not while live
                hs_fail(now, HS_WAITLIVE);
                break;
            }
            if (st == WS_UP) {
                if ((ip & 0x00FFFFFF) == 0x0004A8C0) {  // 192.168.4.x: the fleet AP's own range
                    model_event("ALARM hotspot: it gives addresses in 192.168.4.x (the fleet AP's range): not used");
                    s_hs.fails = 4;
                    hs_fail(now, HS_CONFLICT);
                    break;
                }
                s_hs.ip = ip;
                s_hs.rssi = rssi;
                s_hs.fails = 0;
                s_hs.ups++;
                s_hs.up_ms = now;
                wm_mdns_fleet(ip);
                hs_set(HS_UP, now);
                model_event("hotspot: connected on channel %u, address %u.%u.%u.%u (https://nodes.local/)", ch, (unsigned)(ip & 255),
                            (unsigned)(ip >> 8 & 255), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 24));
            } else if (now - s_hs.t_state > 20000) {
                hs_fail(now, HS_LOST);
            }
            break;
        }
        case HS_UP: {
            uint32_t ip;
            int8_t rssi;
            uint8_t ch;
            uint8_t st2 = wm_sta_state(&ip, &rssi, &ch);
            uint8_t fch = s_chn_pend ? 0 : wm_channel();
            if (st2 == WS_UP && fch && fch != s_hs.ch) {
                // the hotspot changed its channel and took the AP + ESP-NOW of this node along (AP+STA mode follows the
                // station): leave it, put the fleet AP back; the next search plans a coordinated switch (not while live)
                s_hs.losses++;
                s_hs.fails = 0;
                hs_fail(now, HS_LOST);
                bool back = wm_set_channel(s_chn.ch ? s_chn.ch : s_hs.ch);
                model_event("ALARM hotspot: it moved to channel %u on its own: left it, fleet AP back on %u (%s)", fch,
                            s_chn.ch, back ? "ok" : "FAILED");
                break;
            }
            if (st2 != WS_UP) {
                s_hs.losses++;
                s_hs.fails = 0;
                hs_fail(now, HS_LOST);
                model_event("ALARM hotspot: connection lost (the fleet keeps running on its own WiFi)");
            } else {
                s_hs.rssi = rssi;
                s_hs.ip = ip;
            }
            break;
        }
        default: break;
    }
}

static void hs_found(const WmAp *ap, int nap, uint32_t now)
{
    const WmAp *b = nullptr;
    for (int k = 0; k < nap; ++k)
        if ((ap[k].mark & WM_EXACT) && ap[k].ch <= 13 && (!b || ap[k].rssi > b->rssi)) b = &ap[k];
    if (!b) return hs_fail(now, HS_LOST);
    s_hs.ch = b->ch;
    memcpy(s_hs.bssid, b->bssid, 6);
    if (b->ch == wm_channel()) {
        static char ssid[33], pass[64];
        if (!id_hotspot_get(ssid, pass)) return;
        if (wm_sta_begin(ssid, pass, b->ch, b->bssid)) hs_set(HS_CONN, now);
        else hs_fail(now, HS_LOST);
        return;
    }
    char e[40];
    if (chan_announce(b->ch, CW_HOTSPOT, now, e, sizeof(e))) {
        hs_set(HS_SWITCH, now);
    } else {
        model_event("hotspot: on channel %u, the fleet cannot move now: %s", b->ch, e);
        s_hs.t_next = now + 10000;
        hs_set(strstr(e, "live") ? HS_WAITLIVE : HS_LOST, now);
    }
}

// ---- scan job completion, evaluation triggers, periodic record ----
static void scan_done(uint32_t now)
{
    const WmAp *ap;
    int nap = wm_scan_results(&ap);
    uint8_t k = s_jk;
    s_jk = JK_NONE;
    if (k == JK_SELECT) {
        ChRepP p = {};
        p.sid = s_sq.sid;
        p.ok = 1;
        chan_rep_make(&p.r, ap, nap);
        if (s_claim) ev_add(p.r, true);
        else rt_send(s_master, K_CHREP | K_RELIABLE, &p, sizeof(p));
        // (own fleet APs on another channel seen meanwhile: the search handles partitions)
    } else if (k == JK_SEARCH) {
        search_done(ap, nap, now);
    } else if (k == JK_HOTSPOT) {
        if (s_hs.st == HS_FIND) hs_found(ap, nap, now);
    } else if (k == JK_UNCONF) {
        unconf_done(ap, nap, now);
    }
}

static uint8_t link_quality_median(uint32_t now)  // caller holds s_mtx; 0..255, 255 = no links
{
    uint8_t v[64];
    int n = 0;
    Link l[MAXS];
    int nl = own_row(l, now);
    for (int i = 0; i < nl && n < 64; ++i) {
        Node *x = node_find(l[i].num);
        if (x && node_alive(*x, now)) v[n++] = l[i].dr;
    }
    for (auto &x : s_nodes) {
        if (!node_alive(x, now) || !x.nrow || now - x.row_ms > ALIVE_MS) continue;
        for (int k = 0; k < x.nrow && n < 64; ++k) {
            Node *y = x.row[k].num == s_self ? nullptr : node_find(x.row[k].num);
            if (x.row[k].num == s_self || (y && node_alive(*y, now))) v[n++] = x.row[k].dr;
        }
    }
    if (!n) return 255;
    for (int i = 1; i < n; ++i)
        for (int k = i; k > 0 && v[k - 1] > v[k]; --k) {
            uint8_t t = v[k];
            v[k] = v[k - 1];
            v[k - 1] = t;
        }
    return v[n / 2];
}

static void ev_step(uint32_t now)  // master, 1 Hz
{
    if (s_ev.active) {
        if ((int32_t)(now - s_ev.t_end) >= 0) ev_decide(now);
        return;
    }
    if (!s_claim || s_chn_pend) return;
    if (fota_running()) return;
    if (!s_ev.first_done && now - s_m_since > 30000) return ev_start(CW_SETUP, now);
    if (s_ev_join_ms && (int32_t)(now - s_ev_join_ms) >= 0) {
        s_ev_join_ms = 0;
        return ev_start(CW_JOIN, now);
    }
    uint8_t q;
    {
        Lock lk;
        q = link_quality_median(now);
    }
    if (q < 204) {  // median delivery < 0.8
        if (!s_ev.q_low_since) s_ev.q_low_since = now;
        if (now - s_ev.q_low_since > 60000 && (!s_ev.last_auto_ms || now - s_ev.last_auto_ms > EVAL_AUTO_MIN_MS)) {
            s_ev.last_auto_ms = now;
            s_ev.q_low_since = 0;
            ev_start(CW_LINK, now);
        }
    } else {
        s_ev.q_low_since = 0;
    }
}

static void chan_tx_step(uint32_t now)  // every loop
{
    static uint32_t last = 0;
    if (!s_claim) return;
    if (s_chn_pend) {
        bool live;
        {
            Lock lk;
            live = fleet_live(now);
        }
        if (live) chan_cancel(now, "fleet became live");
    }
    bool fast = s_chn_pend || (s_chn_cancel_until && (int32_t)(now - s_chn_cancel_until) < 0);
    uint32_t iv = fast ? CHAN_TX_PEND_MS / 3 : CHAN_TX_MS;
    if (now - last < iv) return;
    last = now;
    {
        Lock lk;
        uint8_t c = wm_channel();
        if (!s_chn_pend && c) s_chn.ch = c;
    }
    chan_send(now);
}

// web: "re-evaluate the channel" / "move the fleet to channel ch" (any node: forwarded to the master)
static void chan_eval_request(uint8_t why, uint32_t now, uint8_t ch = 0)
{
    if (s_claim && ch) {
        char e[40];
        if (hs_holds_channel()) {
            model_event("mesh: channel %u requested: refused, the hotspot holds the channel", ch);
        } else if (!chan_announce(ch, why, now, e, sizeof(e))) {
            model_event("mesh: channel %u requested: refused (%s)", ch, e);
        }
        return;
    }
    if (s_claim) {
        if (now - s_ev.last_ms < 10000 && s_ev.last_ms) return;
        ev_start(why, now);
        return;
    }
    ChEvalP p = {why, ch};
    if (s_master) rt_send(s_master, K_CHEVAL | K_RELIABLE, &p, sizeof(p));
}

static void chan_json(String &j, uint32_t now);
static void fota_last_json(String &j, uint32_t now);

// ---- routed frame dispatch ----
static void on_route(const Hdr &h, const Rx &r, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n < sizeof(RouteH)) return;
    RouteH rh;
    memcpy(&rh, pt, sizeof(rh));
    if (rh.final != s_self) {  // relay
        if (rh.hops >= 2) {
            s_c.rt_drop++;
            return;
        }
        static uint8_t fb[MAXP];
        memcpy(fb, pt, n);
        ((RouteH *)fb)->hops++;
        if (rt_fwd(fb, n, 0)) s_c.rt_relay++;
        return;
    }
    const uint8_t *b = pt + sizeof(RouteH);
    size_t bn = n - sizeof(RouteH);
    switch (rh.kind & 0x7F) {
        case K_STATUS:
            if ((bn == sizeof(StatusP) || bn == STATUSP_V1) && s_claim) {
                Lock lk;
                FlNode *e = fl_get(rh.origin, true);
                memset(&e->s, 0, sizeof(StatusP));
                memset(e->s.jcode, (RJ_UNKNOWN << 4) | RJ_UNKNOWN, sizeof(e->s.jcode));
                memcpy(&e->s, b, bn);
                e->ext = bn == sizeof(StatusP);
                e->st_ms = now | 1;
                e->s.name[sizeof(e->s.name) - 1] = 0;
                e->s.fault[sizeof(e->s.fault) - 1] = 0;
                e->s.build[sizeof(e->s.build) - 1] = 0;
                e->t_ms = now;
            }
            break;
        case K_PING:
            if (bn == sizeof(PingP) && s_claim) {
                PingP p;
                memcpy(&p, b, sizeof(p));
                PongP q = {p.pid, fleet_us(r.t_us)};
                rt_send(rh.origin, K_PONG, &q, sizeof(q), TG_PONG | ((uint32_t)rh.origin << 16) | p.pid);
            }
            break;
        case K_PONG:
        case K_PONGFU:
            if (bn == sizeof(PongP) && rh.origin == s_master) {
                PongP q;
                memcpy(&q, b, sizeof(q));
                if (q.pid != s_pg.pid) break;
                if ((rh.kind & 0x7F) == K_PONG) {
                    s_pg.t2 = q.t;
                    s_pg.t4 = r.t_us;
                } else {
                    ping_sample(q.t, now);
                }
            }
            break;
        case K_CMD:
            if (bn >= offsetof(CmdP, d) && bn <= sizeof(CmdP)) {
                CmdP p = {};
                memcpy(&p, b, bn);
                if (cmd_len(p) != bn || p.len > sizeof(p.d)) break;
                if (p.stage == 0 && s_claim && p.asker == rh.origin) master_accept(rh.origin, p, now);
                if (p.stage == 1) target_exec(p.asker, rh.origin, p, now);
            }
            break;
        case K_ACK:
            if (bn == sizeof(AckP)) {
                AckP a;
                memcpy(&a, b, sizeof(a));
                bool disp = false;
                for (auto &d : s_md)  // master: from a target -> to the asking node
                    if (d.used && d.rid == a.rid && d.target == rh.origin && a.target == rh.origin) {
                        d.used = false;
                        disp = true;
                        cmd_ack(d.origin, a.rid, a.target, a.status);
                    }
                if (!disp) cmd_ack(s_self, a.rid, a.target, a.status);  // asking node
            }
            break;
        case K_RESULT:
            if (bn > offsetof(ResultP, msg) && bn <= sizeof(ResultP)) {
                ResultP q = {};
                memcpy(&q, b, bn);
                q.msg[sizeof(q.msg) - 1] = 0;
                Lock lk;
                cr_set(q.rid, rh.origin, CA_DONE, q.msg);
            }
            break;
        case K_RKACK: on_rkack(rh.origin, b, bn); break;
        case K_BBREQ: on_bbreq(rh.origin, b, bn, now); break;
        case K_BBDATA: on_bbdata(rh.origin, b, bn); break;
        case K_CHREP: on_chrep(rh.origin, b, bn); break;
        case K_CHEVAL:
            if (bn == sizeof(ChEvalP) && s_claim) chan_eval_request(b[1] && b[1] <= 13 ? CW_ADMIN : CW_MANUAL, now, b[1] <= 13 ? b[1] : 0);
            break;
        default: break;
    }
}

static void cmd_origin_start(const MCmd &m, uint32_t now)
{
    OCmd *o = &s_oc[0];
    for (auto &x : s_oc)
        if (!x.active) {
            o = &x;
            break;
        }
    memset(o, 0, sizeof(*o));
    o->active = true;
    CmdP &p = o->p;
    p.rid = m.rid;
    p.asker = s_self;
    p.target = m.num;
    p.kind = m.kind;
    p.len = m.len > sizeof(p.d) ? sizeof(p.d) : m.len;
    memcpy(p.d, m.d, p.len);
    {
        Lock lk;
        cr_set(p.rid, p.target, CA_PENDING, "");
    }
    o->t_last = now - 1000;  // origin_step sends it at once
}

// ---------------------------------------------------------------------------------------------
// receive dispatch
// ---------------------------------------------------------------------------------------------
static void note_heard(const Hdr &h, int8_t rssi, uint32_t now)
{
    if (!h.fleet_id) return;
    Lock lk;
    Heard *slot = nullptr;
    for (auto &x : s_heard)
        if (x.used && x.fleet_id == h.fleet_id && x.src == h.src) slot = &x;
    if (!slot)
        for (auto &x : s_heard)
            if (!x.used || now - x.last_ms > 60000) {
                slot = &x;
                memset(slot, 0, sizeof(*slot));
                break;
            }
    if (!slot) return;
    slot->used = true;
    slot->fleet_id = h.fleet_id;
    slot->src = h.src;
    slot->rssi = rssi;
    slot->last_ms = now;
    slot->frames++;
}

static void on_rx(const Rx &r, uint32_t now)
{
    s_c.rx++;
    s_c.rx_bytes += r.len;
    Hdr h;
    memcpy(&h, r.d, sizeof(h));
    s_c.rx_type[type_idx(h.type)]++;
    const uint8_t *pl = r.d + sizeof(Hdr);
    size_t plen = r.len - sizeof(Hdr);
    if (h.type >= 0x40) {  // plain join frames
        if ((h.type == T_KEY_REQ || h.type == T_KEY_RESP) && s_cfgd && h.fleet_id == s_fleet_id && h.src && h.src <= 99 &&
            h.src != s_self) {  // phase 6a: key catch-up (no fleet key needed)
            note_heard(h, r.rssi, now);
            bool removed;
            {
                Lock lk;
                removed = num_removed(h.src, &s_cfg);
            }
            if (!removed) {
                if (h.type == T_KEY_REQ) on_keyreq(h, pl, plen, now);
                else on_keyresp(h, pl, plen, now);
            } else {
                s_c.kreq_removed++;
            }
            return;
        }
        if (h.type == T_JOIN_REQ) {
            if (s_cfgd) on_join_req(r, pl, plen, now);
        } else {
            note_heard(h, r.rssi, now);
            if (h.type == T_JOIN_OFFER && !s_cfgd) on_join_offer(pl, plen, h.fleet_id, now);
            if (h.type == T_JOIN_CHUNK && !s_cfgd) on_join_chunk(pl, plen, now);
            if (h.type == T_JOIN_ACK && s_cfgd && h.fleet_id == s_fleet_id) on_join_ack(h, pl, plen, now);
        }
        return;
    }
    note_heard(h, r.rssi, now);
    if (!s_cfgd || h.fleet_id != s_fleet_id) {
        s_c.rx_fleet++;
        return;
    }
    if (h.src == s_self) {  // own number from elsewhere: must never happen in a fleet
        s_c.rx_self++;
        return;
    }
    if (!h.src || h.src > 99 || plen <= TAG || (h.dst && h.dst != s_self)) return;
    // receive drop test (meshctl rxdrop/rxmask): a weak link on purpose, never the fleet update or a STOP
    if (s_rxdrop && h.type != T_FOTA_DATA && h.type != T_STOP && (!s_rxmask || (h.src < 32 && (s_rxmask & (1u << h.src)))) &&
        esp_random() % 100 < s_rxdrop) {
        s_c.rx_testdrop++;
        return;
    }
    {
        Lock lk;
        if (num_removed(h.src, &s_cfg)) {
            s_c.rx_removed++;
            return;
        }
        Node *n = node_find(h.src);
        if (n && !replay_check(n, h.seq)) {
            s_c.rx_replay++;
            return;
        }
    }
    // key by version (header flags): current, pending new (others switched first), previous (grace)
    MKey *k = s_kc && h.flags == s_kc->kv ? s_kc : s_kn && h.flags == s_kn->kv ? s_kn : s_ko && h.flags == s_ko->kv ? s_ko : nullptr;
    if (!k) {
        s_c.rx_kv++;
        ku_note(h.src, h.flags, now);  // phase 6a: a newer key than ours -> catch-up
        return;
    }
    static uint8_t spt[MAXF];  // mesh task only
    if (plen > MAXF && !s_fb) return;
    uint8_t *pt = plen > MAXF ? s_fb->pt : spt;
    size_t n = plen - TAG;
    uint8_t nonce[12] = {h.src, r.mac[3], r.mac[4], r.mac[5]};  // sender's AP MAC (a forged one only fails the tag)
    uint64_t sq = h.seq;
    memcpy(nonce + 4, &sq, 8);
    if (mbedtls_gcm_auth_decrypt(&k->g, n, nonce, 12, r.d, sizeof(Hdr), pl + n, TAG, pl, pt)) {
        s_c.rx_auth++;
        return;
    }
    s_rx_oldkey = k == s_ko;
    if (k == s_ko) {
        // The previous key (a removed node still has it): only STOP (safety first) and REKEY (lagging
        // members are helped with it) are taken under it; anything else from it is a member that missed the
        // rotation (after the short grace: help it) -- never a config, command, claim or key announcement.
        if (s_ko_grace && (int32_t)(now - s_ko_until) >= 0) s_ko_grace = false;
        if (h.type != T_STOP && h.type != T_REKEY) {
            s_c.rx_lag++;
            memset(pt, 0, n);
            if (!s_ko_grace) rk_help_lagging(h.src, now);
            return;
        }
    }
    {
        Lock lk;
        if (!rxep_ok(h.src, (uint32_t)(h.seq >> 32), h.type == T_HELLO, now)) {  // an older boot of the sender: a replay
            s_c.rx_oldboot++;
            memset(pt, 0, n);
            return;
        }
        Node *nd = node_get(h.src);
        if (!nd) return;
        if (!replay_check(nd, h.seq)) {
            s_c.rx_replay++;
            return;
        }
        replay_commit(nd, h.seq);
        nd->kv = h.flags;
        if (h.type == T_HELLO) on_hello(nd, r, pt, n, now, (uint32_t)(h.seq >> 32));
        if (h.type == T_LSA) on_lsa(h, pt, n, now);
    }
    switch (h.type) {
        case T_ROUTE: on_route(h, r, pt, n, now); break;
        case T_STOP: on_stop(h, r, pt, n, now); break;
        case T_HANDOVER: on_handover(h, pt, n, now); break;
        case T_PRESS: on_press(h, pt, n, now); break;
        case T_FLEET: on_fleet(h, pt, n, now); break;
        case T_FLEETTXT: on_fleet_txt(h, pt, n, now); break;
        case T_NODEKEY: on_nodekey(h, pt, n, now); break;
        case T_REKEY: on_rekey(h, pt, n, now); break;
        case T_CHAN: on_chan(h, pt, n, now); break;
        case T_CHSCAN: on_chscan(&h, pt, n, now); break;
        case T_CFG_REQ:
            if (h.dst == s_self && now - s_cfg_send_ms > 300) {
                s_cfg_send_ms = now;
                cfg_send();
            }
            break;
        case T_CFG_DATA: on_cfg_data(pt, n, now); break;
        case T_FOTA_BEGIN: on_fota_begin(h, pt, n, now); break;
        case T_FOTA_DATA: on_fota_data(pt, n, now); break;
        case T_FOTA_QUERY: on_fota_query(h, pt, n, now); break;
        case T_FOTA_STATE:
            if (h.dst == s_self) on_fota_state(h, pt, n, now);
            break;
        case T_FOTA_COMMIT: on_fota_commit(pt, n, now); break;
        case T_FOTA_RELAY: on_fota_relay(h, pt, n, now); break;
        case T_CTL:
            if (n == sizeof(CtlP)) {
                CtlP c;
                memcpy(&c, pt, sizeof(c));
                MeshCtl m;
                m.lr_rx = c.lr_rx;
                m.lr_tx = c.lr_tx;
                m.hello = c.hello;
                m.rxdrop = c.rxdrop;
                m.rxmask = c.rxmask;
                m.revert_s = c.revert_s;
                mesh_ctl2(m);
            }
            break;
        case T_JOIN_CMD:
            if (n == sizeof(JoinCmdP) && h.dst == s_self && s_claim && (!s_jm || !s_jm->active)) {
                JoinCmdP p;
                memcpy(&p, pt, sizeof(p));
                MCmd m = {};
                m.type = MC_JOIN;
                m.sn = p.sn;
                memcpy(m.keyfp, p.keyfp, 8);
                m.epoch_s = p.epoch_s;
                jm_start(m);
            }
            break;
        case T_REMOVE_CMD:
            if ((n == sizeof(RemoveCmdP) || n == 1) && h.dst == s_self && s_claim) {  // (1 byte: an older build)
                // repeated commands (sent 3x): only an active member is removed, so repeats are no-ops
                bool active = false;
                {
                    Lock lk;
                    for (int i = 0; i < s_cfg.n; ++i)
                        if (s_cfg.e[i].num == pt[0] && !(s_cfg.e[i].flags & ROSTER_REMOVED)) active = true;
                }
                RemoveCmdP rp = {};
                memcpy(&rp, pt, n);
                if (active) do_remove(rp.num, rp.day);
            }
            break;
        default: break;
    }
    memset(pt, 0, n);
}

// ---------------------------------------------------------------------------------------------
// task
// ---------------------------------------------------------------------------------------------
// phase 7 (FLEET_DESIGN 12f): the fleet part of the head-1 LED input for the safety task (ledpat.h led_codes)
static void led_word_step(uint32_t now)
{
    uint32_t w = 0;
    int pct = -1;
    bool ota = ota_busy() || s_ft.active || s_fr.state == FO_RECV || s_fr.state == FO_VERIFY || s_fr.state == FO_READY;
    if (ota_busy()) {
        pct = ota_progress_pct();
    } else if (s_fr.state == FO_RECV && s_fr.nch) {
        pct = s_fr.have * 100 / s_fr.nch;
    } else if (s_fr.state == FO_VERIFY || s_fr.state == FO_READY) {
        pct = 100;
    } else if (s_ft.active && s_ft.nch) {
        pct = s_ft.phase <= 2 ? s_ft.idx * 100 / s_ft.nch : 100;
    }
    if (ota) w |= LMW_OTA;
    if (pct >= 0) w |= (uint32_t)((pct > 100 ? 100 : pct) + 1) << 16;
    if (s_client) w |= LMW_CLIENT;
    if (!s_cfgd) {
        w |= LMW_SETUP;
    } else {
        w |= LMW_FLEET | (uint32_t)s_self << 8;
        if (synced(now)) w |= LMW_SYNC;
        Lock lk;
        int others = 0, present = 0;
        for (int i = 0; i < s_cfg.n; ++i)
            if (!(s_cfg.e[i].flags & ROSTER_REMOVED) && s_cfg.e[i].num != s_self) others++;
        for (auto &x : s_nodes)
            if (x.used && x.present && x.num != s_self && !num_removed(x.num, &s_cfg)) present++;
        if (others && !present) w |= LMW_ALONE;  // members exist, none heard: fleet not found
        if (s_claim) {
            w |= LMW_MASTER;
        } else if (s_master) {  // weak: the path to the master (quality < 0.6) or its first hop (RSSI < -85 dBm)
            bool weak = true;
            for (int r = 0; r < s_nrt; ++r)
                if (s_rt[r].num == s_master && s_rt[r].cost) {
                    float q = 100.0f / s_rt[r].cost;
                    int8_t rs = 0;
                    int a = -1, b = -1;
                    for (int i = 0; i < s_nv; ++i) {
                        if (s_vnum[i] == s_self) a = i;
                        if (s_vnum[i] == s_rt[r].nh) b = i;
                    }
                    if (a >= 0 && b >= 0) rs = s_crssi[a][b];
                    weak = q < 0.6f || rs < -85;
                }
            if (weak) w |= LMW_WEAK;
        }
    }
    led_mesh_publish(w);
}

static void mesh_task(void *)
{
    esp_task_wdt_add(nullptr);  // a stuck mesh task panics -> reboot (crash guard below)
    uint32_t t_hello = now_ms() + 100, t_lsa = now_ms() + 500, t_jreq = now_ms() + 300, t_sec = now_ms();
    uint32_t t_1s = now_ms(), t_ping = now_ms();
    uint32_t t_prev = now_ms();
    for (;;) {
        esp_task_wdt_reset();
        {
            uint32_t t = now_ms(), g = t - t_prev;
            if (g > s_c.sched_gap_max_ms) s_c.sched_gap_max_ms = g;
            t_prev = t;
        }
        static RxQ q;
        uint32_t wait_ms = led_step(now_ms());
        if (s_cfgd) {  // phase 6b: a pending channel switch happens at its fleet time (not up to a loop later)
            uint32_t ws = chan_switch_check(now_ms());
            if (ws < wait_ms) wait_ms = ws;
        }
        if (wm_scan_busy() && wait_ms > 50) wait_ms = 50;  // scan job steps
        if (s_qb && uxQueueMessagesWaiting(s_qb)) wait_ms = 0;
        bool got = xQueueReceive(s_q, &q, pdMS_TO_TICKS(wait_ms)) == pdTRUE;
        if (got && !q.len) got = false;  // wake-up marker (STOP to send)
        Rx r;
        r.t_us = q.t_us;
        memcpy(r.mac, q.mac, 6);
        r.rssi = q.rssi;
        r.len = q.len;
        r.d = q.d;
        int64_t t0 = esp_timer_get_time();
        uint32_t now = now_ms();
        if (got) on_rx(r, now);
        if (s_qb && s_fb) {
            RxQB &b = s_fb->loop;
            if (xQueueReceive(s_qb, &b, 0) == pdTRUE) {
                Rx v;
                v.t_us = b.t_us;
                memcpy(v.mac, b.mac, 6);
                v.rssi = b.rssi;
                v.len = b.len;
                v.d = b.d;
                on_rx(v, now);
            }
        }
        MCmd m;
        if (xQueueReceive(s_cmdq, &m, 0) == pdTRUE) {
            if (m.type == MC_JOIN && s_cfgd) jm_start(m);
            if (m.type == MC_REMOVE && s_cfgd) do_remove(m.num, (uint16_t)(m.epoch_s / 86400));
            if (m.type == MC_CTL && s_cfgd)
                for (int i = 0; i < (m.num ? 3 : 1); ++i) tx_fleet(T_CTL, m.num, 0, &m.ctl, sizeof(m.ctl));
            if (m.type == MC_CFG) cfg_refresh();
            if (m.type == MC_CMD && s_cfgd) cmd_origin_start(m, now);
            if (m.type == MC_REKEY && s_cfgd) {
                char e[40];
                if (!rk_start(m.kind ? "admin request, with WiFi + TLS" : "admin request", m.kind != 0, (uint16_t)(m.epoch_s / 86400), e,
                              sizeof(e)))
                    model_event("mesh: key rotation not started: %s", e);
            }
            if (m.type == MC_FOTA && s_cfgd) {
                char e[32];
                if (!fota_start_now(e, sizeof(e), m.num, m.kind)) model_event("fleet update not started: %s", e);
            }
            if (m.type == MC_BB && s_cfgd) bbf_send(now);
            if (m.type == MC_CHEVAL && s_cfgd) chan_eval_request(m.num ? CW_ADMIN : CW_MANUAL, now, m.num);
        }
        if (s_cfgd) {
            if (s_hello_on && (int32_t)(now - t_hello) >= 0) {
                send_hello(now);
                t_hello = now + HELLO_MS - 25 + esp_random() % 51;  // +-25 ms jitter, mean 250 ms
            }
            if (s_hello_on && (int32_t)(now - t_lsa) >= 0) {
                send_lsa(now);
                t_lsa = now + LSA_MS - 50 + esp_random() % 101;
            }
            relay_step(now);
            {  // phase 6b
                if (wm_scan_busy()) {
                    bool live;
                    {
                        Lock lk;
                        live = fleet_live(now);
                    }
                    if (live) {
                        wm_scan_cancel();
                        model_event("mesh: scan stopped: fleet live");
                    }
                }
                int st = wm_scan_step();
                if (st == 1) scan_done(now);
                else if (st < 0) s_jk = JK_NONE;  // (a job cancelled elsewhere)
            }
            sq_step(now);
            chan_tx_step(now);
            bbt_step(now);
            jm_step(now);
            fota_tx_step(now);
            fota_rx_step(now);
            // phase 4
            if (s_stop_out) {
                s_stop_out = false;
                stop_send(now);
                safety_stop_kick();  // this node handles it now (the flood went out first)
            }
            tdone_step();
            press_monitor(now);
            origin_step(now);
            master_dispatch_step(now);
            rk_step(now);
            if (now - t_1s >= 1000) {
                t_1s = now;
                status_step(now);
                fleet_step(now);
                alarm_step(now);
                bb_link_step(now);
                result_step(now);
                rxep_step(now);
                ku_step(now);
                stop_done_step();
                ev_step(now);  // phase 6b
                search_step(now);
                chan_store_step();
                static uint32_t t_nk = 0;
                if (!t_nk || now - t_nk >= (now < 60000 ? 3000u : 10000u)) {
                    t_nk = now;
                    nodekey_step(now);
                }
            }
            if (now - t_ping >= 2000) {
                t_ping = now;
                ping_step(now);
            }
        } else {
            if ((int32_t)(now - t_jreq) >= 0) {
                if (!s_ju->stored) send_join_req();
                t_jreq = now + JOINREQ_MS - 100 + esp_random() % 201;
            }
            ju_step(now);
            {  // phase 6b: find the channel of a fleet nearby
                int st = wm_scan_step();
                if (st == 1) scan_done(now);
                else if (st < 0) s_jk = JK_NONE;
            }
            unconf_search_step(now);
        }
        if (now - t_sec >= 250) {
            t_sec = now;
            presence_step(now);
            master_step(now);
            key_step(now);
            if (s_cfgd) access_step(now);
            if (s_cfgd) hs_step(now);  // phase 6b
            offset_select(now);
            pub_time(now);
            led_word_step(now);  // phase 7
            static uint8_t k = 0;
            if (++k % 4 == 0) {
                cfg_refresh();
                if (now > 120000 && s_rtc_crashes) s_rtc_crashes = 0;  // ran 2 min: crash counter cleared
            }
            cfg_step(now);
            if (s_revert_at && (int32_t)(now - s_revert_at) >= 0) {
                s_revert_at = 0;
                model_event("mesh: radio test window over, defaults restored");
                s_lr_rx = OFW_MESH_LR_RX;
                s_lr_tx = OFW_MESH_LR_TX;
                s_hello_on = 1;
                s_rxdrop = 0;
                s_rxmask = 0;
                radio_apply();
            }
            if (!s_valid_marked && now - s_t0_ms > MESH_VALID_MS) {
                s_valid_marked = true;
                ota_mark_valid();  // the new firmware ran its mesh for 30 s: confirm it
            }
        }
        bb_service();  // black box: RAM ring -> flash (rate limited, never while armed / arming)
        uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
        s_c.busy_us += dt;
        if (dt > s_c.loop_max_us) s_c.loop_max_us = dt;
    }
}

// ---------------------------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------------------------
bool mesh_start(void)
{
    s_t0_ms = now_ms();
    // crash guard: 3 crash resets in a row (each within 2 min of boot) -> no mesh this boot, so the node
    // stays reachable for a firmware update.
    esp_reset_reason_t rr = esp_reset_reason();
    if (s_rtc_magic != RTC_MAGIC || rr == ESP_RST_POWERON) {
        s_rtc_magic = RTC_MAGIC;
        s_rtc_crashes = 0;
    }
    if (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT) s_rtc_crashes++;
    s_rtc_crashes_seen = s_rtc_crashes;
    if (s_rtc_crashes >= 3) {
        s_disabled = "3 crash resets in a row";
        model_event("mesh NOT started: %s (a power cycle or 2 min uptime re-enables it)", s_disabled);
        s_rtc_crashes = 0;  // next boot tries again
        return false;
    }
    s_mtx = xSemaphoreCreateMutex();
    s_json_mtx = xSemaphoreCreateMutex();
    // 12 frames (was 20; 272 B each): at most 4 were ever waiting (diag rxQueueMax: fleet update, dense STOP tests,
    // soak); a full queue drops its oldest frame for a STOP (FLEET_DESIGN 12h)
    s_q = xQueueCreate(12, sizeof(RxQ));
    s_cmdq = xQueueCreate(4, sizeof(MCmd));
    s_cfgd = id_configured();
    if (!s_mtx || !s_q || !s_cmdq) {
        s_disabled = "out of memory";
        return false;
    }
    if (s_cfgd) {
        const FleetIdentity *f = id_fleet();
        s_self = f->node_num;
        s_fleet_id = f->fleet_id;
        s_kc = key_new(f->secret, id_kver());
        id_access_get(&s_acc);  // phase 6a: access record (aid 0 = never rotated)
        s_ent_ok = id_kent_get(&s_ent) && s_kc && s_ent.kv == s_kc->kv;
        {  // previous key (after a rotation): accepted for 15 s after boot, then only to help a lagging member
            uint8_t ok_[32], kv = 0;
            if (id_oldkey(ok_, &kv) && s_kc && kv != s_kc->kv) s_ko = key_new(ok_, kv);
            memset(ok_, 0, sizeof(ok_));
            s_ko_until = now_ms() + 15000;  // a reboot around a rotation
            s_ko_grace = true;
        }
        if (!s_kc) {
            s_disabled = "crypto init";
            return false;
        }
        // long-term node key (key rotation): the join key of a node joined by this firmware, else made now
        s_nk_ok = id_nodekey_get(s_nk_priv, s_nk_pub);
        if (!s_nk_ok && x25519_keygen(s_nk_priv, s_nk_pub) && safety_nvs_begin()) {
            s_nk_ok = id_nodekey_put(s_nk_priv, s_nk_pub);
            safety_nvs_end();
            if (s_nk_ok) model_event("mesh: node key created (announced to the fleet, pinned on first sight)");
        }
        s_rxe_n = id_rxep_load(s_rxe_num, s_rxe_ep, ROSTER_MAX);
        if (!id_blob_get("fotalast", &s_flast, sizeof(s_flast)) || !flast_ok()) memset(&s_flast, 0, sizeof(s_flast));
        s_fseq = (uint16_t)esp_random();  // flood ids: no collision with the last boot's (de-dup window 30 s)
        s_listen_until = now_ms() + LISTEN_MS;
        cfg_refresh();
    } else {
        s_ju = (JoinU *)calloc(1, sizeof(JoinU));
        if (!s_ju || !x25519_keygen(s_upriv, s_upub)) {
            s_disabled = "join key";
            return false;
        }
        code_of(s_upub, s_code, sizeof(s_code));
    }
    // seq epoch: persistent and increasing (nonce uniqueness + the neighbours' replay windows); without it
    // no mesh (never a random or repeated epoch)
    if (safety_nvs_begin()) {
        s_epoch = id_mesh_boot_epoch();
        safety_nvs_end();
    }
    bb_boot_record(s_epoch, s_self);
    if (!s_epoch) {
        s_disabled = "no boot epoch (NVS)";
        model_event("mesh NOT started: %s", s_disabled);
        return false;
    }
    {
        uint8_t mac[6] = {};
        esp_wifi_get_mac(WIFI_IF_AP, mac);
        memcpy(s_mac3, mac + 3, 3);
    }
    s_hseq = (uint16_t)esp_random();
    if (esp_now_init() != ESP_OK) {
        s_disabled = "esp_now_init failed";
        model_event("mesh NOT started: %s", s_disabled);
        return false;
    }
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, BCAST, 6);
    peer.ifidx = WIFI_IF_AP;
    peer.channel = 0;
    peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(on_recv);
    esp_now_register_send_cb(on_sent);
    radio_apply();
    led_init();
    s_chn.ver = 1;
    s_chn.ch = wm_channel();  // phase 6b: chosen by net_start (stored / found by the boot scan)
    s_chn.why = s_chan_boot_why;
    s_chn.w_cur = s_chn.w_new = -128;
    // (8 kB kept: 4.7 kB used at most in phases 6-7, 6.4 kB in an early phase-2/3 build -- FLEET_DESIGN 12h)
    if (xTaskCreate(mesh_task, "mesh", 8192, nullptr, MESH_PRIO, &s_task) != pdPASS) {
        esp_now_deinit();
        s_disabled = "task";
        return false;
    }
    s_started = true;
    if (s_cfgd) {
        model_event("mesh up: fleet %08lX, node #%u, config v%lu", (unsigned long)s_fleet_id, s_self, (unsigned long)s_cfg_ver);
    } else {
        model_event("mesh up: unconfigured, announcing (join code %s)", s_code);
    }
    return true;
}

void mesh_join_code(char *out, size_t n) { snprintf(out, n, "%s", s_code); }

// ---- phase 6b public ----
void mesh_chan_boot(bool moved) { s_chan_boot_why = moved ? CW_BOOT : CW_NONE; }

bool mesh_chan_eval(char *err, size_t errlen) { return mesh_chan_set(0, err, errlen); }

bool mesh_chan_set(int ch, char *err, size_t errlen)
{
    if (ch < 0 || ch > 13) return snprintf(err, errlen, "channel 1..13"), false;
    if (!s_started || !s_cfgd) return snprintf(err, errlen, "mesh not running"), false;
    if (!s_master) return snprintf(err, errlen, "no master"), false;
    MCmd m = {};
    m.type = MC_CHEVAL;
    m.num = (uint8_t)ch;
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) return snprintf(err, errlen, "busy"), false;
    return true;
}

bool mesh_running(void) { return s_started; }

bool mesh_fleet_live_now(void)
{
    if (!s_started || !s_cfgd) return false;
    Lock lk;
    return fleet_live(now_ms());
}

bool mesh_fleet_ms(int32_t *ms)
{
    if (!s_started || !s_cfgd) return false;
    portENTER_CRITICAL(&s_pub_mux);
    int64_t off = s_pub_off;
    bool sy = s_pub_sync;
    portEXIT_CRITICAL(&s_pub_mux);
    *ms = (int32_t)((esp_timer_get_time() + off) / 1000);
    return sy;
}

bool mesh_fleet_us(int64_t *us)
{
    // always a value: without the mesh the last published offset (a running list keeps its time base), "not synced"
    portENTER_CRITICAL(&s_pub_mux);
    int64_t off = s_pub_off;
    bool sy = s_pub_sync && s_started && s_cfgd;
    portEXIT_CRITICAL(&s_pub_mux);
    *us = esp_timer_get_time() + off;
    return sy;
}

bool mesh_fota_start(char *err, size_t errlen) { return mesh_fota_start2(0, 0, err, errlen); }

bool mesh_fota_start2(int target, int via, char *err, size_t errlen)
{
    if (!s_started || !s_cfgd) {
        snprintf(err, errlen, "mesh not running");
        return false;
    }
    if (s_ft.active) {
        snprintf(err, errlen, "a fleet update runs");
        return false;
    }
    {
        Lock lk;
        if (fleet_live(now_ms())) {  // (checked again when it starts)
            snprintf(err, errlen, "the fleet is live");
            return false;
        }
    }
    if (target) {
        bool tok = false, vok = !via;
        Lock lk;
        for (int i = 0; i < s_cfg.n; ++i)
            if (!(s_cfg.e[i].flags & ROSTER_REMOVED)) {
                if (s_cfg.e[i].num == target) tok = true;
                if (s_cfg.e[i].num == via) vok = true;
            }
        Node *v = via ? node_find((uint8_t)via) : nullptr;
        if (via && (!v || !v->present)) vok = false;  // a relay must be a direct neighbour
        FlNode *vf = via ? fl_get((uint8_t)via, false) : nullptr;
        if (via && (!vf || !vf->t_ms || strncmp(vf->s.build, OFW_BUILD_HASH, 7))) vok = false;  // ... running this build
        if (!tok || target == s_self || via == s_self || via == target || !vok) {
            snprintf(err, errlen, !tok || target == s_self ? "bad target" : "bad relay (a present neighbour on this build)");
            return false;
        }
    }
    MCmd m = {};
    m.type = MC_FOTA;
    m.num = (uint8_t)target;
    m.kind = (uint8_t)via;
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) {
        snprintf(err, errlen, "busy");
        return false;
    }
    return true;
}

bool mesh_fota_busy(void)
{
    return s_started && (s_ft.active || s_fr.state == FO_RECV || s_fr.state == FO_VERIFY || s_fr.state == FO_READY);
}


void mesh_cfg_changed(void)
{
    if (!s_started) return;
    MCmd m = {};
    m.type = MC_CFG;
    xQueueSend(s_cmdq, &m, 0);
}

static bool parse_serial(const char *s, const char *code, DeviceSerial *out, uint8_t fp[8])
{
    // the serial string as shown in /api/candidates; matched against the candidates heard
    uint32_t now = now_ms();
    int found = 0;
    Lock lk;
    for (auto &c : s_cand) {
        // only keys heard in the last 5 s: a node that rebooted announces a new key, its old entry ages out
        if (!c.used || now - c.last_ms > 5000) continue;
        char b[48];
        id_sn_format(&c.sn, b, sizeof(b));
        char cc[16];
        code_of(c.pub, cc, sizeof(cc));
        if (!strcmp(b, s) && (!code || !strcmp(cc, code))) {  // mesh_join (USB / old API): no code; web: must match
            *out = c.sn;
            keyfp(c.pub, fp);
            found++;
        }
    }
    return found == 1;
}

bool mesh_join(const char *serial, uint32_t epoch_s, char *err, size_t errlen) { return mesh_join2(serial, nullptr, epoch_s, err, errlen); }

bool mesh_join2(const char *serial, const char *code, uint32_t epoch_s, char *err, size_t errlen)
{
    if (!s_started || !s_cfgd) {
        snprintf(err, errlen, "mesh");
        return false;
    }
    MCmd m = {};
    m.type = MC_JOIN;
    if (!parse_serial(serial, code, &m.sn, m.keyfp)) {
        snprintf(err, errlen, code && code[0] ? "join code does not match (or candidate unknown)" : "unknown or ambiguous candidate");
        return false;
    }
    m.epoch_s = epoch_s;
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) {
        snprintf(err, errlen, "busy");
        return false;
    }
    return true;
}

bool mesh_remove(int num, char *err, size_t errlen) { return mesh_remove2(num, 0, err, errlen); }

bool mesh_remove2(int num, uint32_t epoch_s, char *err, size_t errlen)
{
    if (!s_started || !s_cfgd) {
        snprintf(err, errlen, "mesh");
        return false;
    }
    bool ok = false;
    {
        Lock lk;
        for (int i = 0; i < s_cfg.n; ++i)
            if (s_cfg.e[i].num == num && !(s_cfg.e[i].flags & ROSTER_REMOVED)) ok = true;
    }
    if (!ok) {
        snprintf(err, errlen, "not an active member");
        return false;
    }
    if (num == s_self && s_master == s_self) {
        snprintf(err, errlen, "the master cannot remove itself");
        return false;
    }
    MCmd m = {};
    m.type = MC_REMOVE;
    m.num = num;
    m.epoch_s = epoch_s;
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) {
        snprintf(err, errlen, "busy");
        return false;
    }
    return true;
}

bool mesh_ctl(int lr_rx, int lr_tx, int hello, uint32_t revert_s, bool fleet)
{
    MeshCtl c;
    c.lr_rx = lr_rx;
    c.lr_tx = lr_tx;
    c.hello = hello;
    c.revert_s = revert_s;
    c.fleet = fleet;
    return mesh_ctl2(c);
}

bool mesh_ctl2(const MeshCtl &c)
{
    if (!s_started) return false;
    if ((c.fleet || c.node) && s_cfgd) {  // to every node (one hop) or to one node
        MCmd m = {};
        m.type = MC_CTL;
        m.num = c.fleet ? 0 : (uint8_t)c.node;
        m.ctl.lr_rx = c.lr_rx;
        m.ctl.lr_tx = c.lr_tx;
        m.ctl.hello = c.hello;
        m.ctl.revert_s = c.revert_s;
        m.ctl.rxdrop = c.rxdrop;
        m.ctl.rxmask = c.rxmask;
        xQueueSend(s_cmdq, &m, 0);
        if (!c.fleet && c.node != s_self) return true;  // for another node only
    }
    // Any setting off the defaults reverts (default 5 min), also when it came in a CTL frame: a mistake or a
    // replayed frame cannot leave the fleet silent, and the LR bit on the AP interface (it hides the fleet AP
    // from phones, measured: README "Fleet mesh") always comes off again.
    uint32_t revert_s = c.revert_s;
    if (c.lr_rx >= 0) s_lr_rx = c.lr_rx ? 1 : 0;
    if (c.lr_tx >= 0) s_lr_tx = c.lr_tx ? 1 : 0;
    if (c.hello >= 0) s_hello_on = c.hello ? 1 : 0;
    if (c.rxdrop >= 0) {
        s_rxdrop = (uint8_t)(c.rxdrop > 100 ? 100 : c.rxdrop);
        s_rxmask = c.rxmask;
    }
    bool deflt = s_lr_rx == OFW_MESH_LR_RX && s_lr_tx == OFW_MESH_LR_TX && s_hello_on == 1 && !s_rxdrop;
    if (!deflt && !revert_s) revert_s = 300;
    if (revert_s > 3600) revert_s = 3600;
    s_revert_at = revert_s ? (now_ms() + revert_s * 1000) | 1 : 0;
    radio_apply();
    if (c.rxdrop >= 0) model_event("mesh test: drop %u %% of received frames (from mask %08lx)", s_rxdrop, (unsigned long)s_rxmask);
    return true;
}

// ---- phase 4 public ----
static const RxQ s_wake = {};  // empty queue item: wakes the mesh task
void mesh_stop_flood(const char *who)
{
    if (!s_started || !s_cfgd) return;
    s_stop_why = who && !strcmp(who, "usb") ? 2 : 1;
    s_stop_out_us = esp_timer_get_time();
    s_stop_out = true;
    xQueueSendToFront(s_q, &s_wake, 0);
}

// The remote command whitelist (the same rights as the web UI on the target, checked again there).
bool mesh_cmd_valid(const char *t)
{
    static const char *const fixed[] = {"arm", "stop", "disarm", "scan", "selftest", "batt", "seq start", "seq clear", "identify"};
    for (const char *f : fixed)
        if (!strcmp(t, f)) return true;
    int ch = -1, n = 0;
    long long tms = -1;
    if (!strncmp(t, "seq start @", 11) && isdigit((unsigned char)t[11]) && sscanf(t, "seq start @%lld%n", &tms, &n) == 1 && !t[n])
        return tms >= 0 && tms <= (1LL << 40);  // phase 7: fleet start at fleet time (ms)
#if OFW_BENCH
    int sec = -1;
    if (sscanf(t, "bench simarm %d%n", &sec, &n) == 1 && !t[n]) return sec >= 0 && sec <= 600;  // bench build only
#endif
    char onoff[4] = "";
    if (sscanf(t, "fire %d%n", &ch, &n) == 1 && !t[n]) return ch >= 0 && ch < NCH;
    if (!strncmp(t, "dmxfire ", 8)) return dmx_fire_text_valid(t + 8);  // DMX: fleet-wide multi-node fire
    if (!strncmp(t, "dmx ", 4)) return dmx_cfg_text_valid(t + 4);       // DMX settings, sent to every node
    if (sscanf(t, "override %d %3s%n", &ch, onoff, &n) == 2 && !t[n])
        return ch >= 0 && ch < NCH && (!strcmp(onoff, "on") || !strcmp(onoff, "off"));
    float ms = 0;
    if (sscanf(t, "pulse %f%n", &ms, &n) == 1 && !t[n]) return ms >= 2.0f && ms <= 15.0f;
    if (!strncmp(t, "name ", 5)) {
        size_t l = strlen(t + 5);
        if (l < 1 || l > 23) return false;
        for (const char *p = t + 5; *p; ++p)
            if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return false;
        return true;
    }
    return false;
}

bool mesh_cmd(int target, const char *text, const Cue *cues, int ncues, uint32_t *rid, char *err, size_t errlen)
{
    if (!s_started || !s_cfgd) return snprintf(err, errlen, "mesh not running"), false;
    if (target < 0 || target > 99) return snprintf(err, errlen, "node"), false;
    if (!s_master) return snprintf(err, errlen, "no master"), false;
    MCmd m = {};
    m.type = MC_CMD;
    m.num = (uint8_t)target;
    if (cues) {
        if (!target || ncues < 0 || ncues > CMD_MAX_CUES) return snprintf(err, errlen, "1 node, <= %d cues", CMD_MAX_CUES), false;
        m.kind = 2;
        for (int i = 0; i < ncues; ++i) {
            memcpy(m.d + i * 5, &cues[i].t_ms, 4);
            m.d[i * 5 + 4] = cues[i].ch;
        }
        m.len = (uint8_t)(ncues * 5);
    } else {
        if (!text || strlen(text) >= sizeof(m.d) || !mesh_cmd_valid(text)) return snprintf(err, errlen, "command not allowed"), false;
        m.kind = 1;
        m.len = (uint8_t)strlen(text);
        memcpy(m.d, text, m.len);
    }
    do {
        m.rid = esp_random();
    } while (!m.rid);
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) return snprintf(err, errlen, "busy"), false;
    *rid = m.rid;
    return true;
}

bool mesh_rekey(char *err, size_t errlen) { return mesh_rekey2(false, 0, err, errlen); }

bool mesh_rekey2(bool access, uint32_t epoch_s, char *err, size_t errlen)
{
    if (!s_started || !s_cfgd) return snprintf(err, errlen, "mesh not running"), false;
    if (!s_claim) return snprintf(err, errlen, "not the master (ask master #%u)", s_master), false;
    if (rk_busy()) return snprintf(err, errlen, "a rotation runs"), false;
    MCmd m = {};
    m.type = MC_REKEY;
    m.kind = access;
    m.epoch_s = epoch_s;
    if (xQueueSend(s_cmdq, &m, 0) != pdTRUE) return snprintf(err, errlen, "busy"), false;
    return true;
}

uint8_t mesh_kver(void)
{
    if (!s_started || !s_mtx) return 0;
    Lock lk;
    return s_kc ? s_kc->kv : 0;
}

bool mesh_session_clock(uint32_t *era, uint32_t *sec)
{
    if (!s_started || !s_cfgd) {  // no mesh: a clock of this node alone (sessions end at its reboot)
        static uint32_t local_era = 0;
        if (!local_era) local_era = esp_random() | 1;
        *era = local_era;
        *sec = now_ms() / 1000;
        return true;
    }
    portENTER_CRITICAL(&s_era_mux);
    *era = s_era;
    *sec = s_fsec_base + (now_ms() - s_fsec_ms) / 1000;
    portEXIT_CRITICAL(&s_era_mux);
    return *era != 0;
}

// ---------------------------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------------------------
static void fota_json(String &j, uint32_t now);
static void jkv(String &j, const char *k, long v)
{
    j += '"';
    j += k;
    j += "\":";
    j += String(v);
    j += ',';
}
static void jku(String &j, const char *k, unsigned long v)
{
    j += '"';
    j += k;
    j += "\":";
    j += String(v);
    j += ',';
}
static void jkf(String &j, const char *k, float v, int dec)
{
    j += '"';
    j += k;
    j += "\":";
    j += isfinite(v) ? String(v, dec) : String("null");
    j += ',';
}
static void jks(String &j, const char *k, const char *v)
{
    j += '"';
    j += k;
    j += "\":\"";
    for (; *v; ++v) {
        if (*v == '"' || *v == '\\') j += '\\';
        j += (uint8_t)*v < 0x20 ? ' ' : *v;
    }
    j += "\",";
}
static void jend(String &j, char c)  // replace a trailing comma by c
{
    if (j.length() && j[j.length() - 1] == ',') j.remove(j.length() - 1);
    j += c;
}

static const char *ST[] = {"BOOT", "SAFE", "ARMED", "FAULT"};

// snapshot for the JSON builders (httpd task only)
// Snapshot for the JSON builders: on the heap only while one is built (4 kB not kept for the TLS sessions);
// the builders run in the httpd task and the console task, serialised by s_json_mtx.
struct El {  // election + routing snapshot (JSON)
    Score sc[MAXV];
    int nsc;
    Route rt[MAXS];
    int nrt;
    uint16_t cost[MAXV][MAXV];
    int8_t crssi[MAXV][MAXV];
    uint8_t vnum[MAXV];
    int nv;
    uint8_t master, chal, lost_num;
    uint32_t mepoch, m_since, chal_since, lost_ms, mchange_ms, mev_ms;
    uint16_t mscore;
    bool claim, live;
    char why[72];
};
static void el_copy(El *e, uint32_t now)  // caller holds s_mtx
{
    memcpy(e->sc, s_sc, sizeof(e->sc));
    e->nsc = s_nsc;
    memcpy(e->rt, s_rt, sizeof(e->rt));
    e->nrt = s_nrt;
    memcpy(e->cost, s_cost, sizeof(e->cost));
    memcpy(e->crssi, s_crssi, sizeof(e->crssi));
    memcpy(e->vnum, s_vnum, sizeof(e->vnum));
    e->nv = s_nv;
    e->master = s_master;
    e->chal = s_chal;
    e->lost_num = s_lost_num;
    e->mepoch = s_mepoch;
    e->m_since = s_m_since;
    e->chal_since = s_chal_since;
    e->lost_ms = s_lost_ms;
    e->mchange_ms = s_mchange_ms;
    e->mev_ms = s_mev_ms;
    e->mscore = s_mscore;
    e->claim = s_claim;
    e->live = fleet_live(now);
    memcpy(e->why, s_mwhy, sizeof(e->why));
}
struct NodeSpan {  // the used entries of the node table (snapshot)
    Node *p;
    int n;
    Node *begin() const { return p; }
    Node *end() const { return p + n; }
};
struct Snap {
    CfgBlob cfg;
    El el;
    NodeSpan nodes;
};
static Snap *s_sn = nullptr;
#define s_snap (s_sn->nodes)
#define s_snap_cfg (s_sn->cfg)
static void snap_nodes(void)  // caller holds s_mtx: copy only the used node entries (heap during a TLS session)
{
    int k = 0;
    for (auto &x : s_nodes) k += x.used;
    Node *a = k ? (Node *)malloc(k * sizeof(Node)) : nullptr;
    int n = 0;
    if (a)
        for (auto &x : s_nodes)
            if (x.used) a[n++] = x;
    s_sn->nodes.p = a;
    s_sn->nodes.n = n;
}
struct JsonGuard {  // takes the builder mutex and the snapshot memory
    bool ok = false;
    JsonGuard()
    {
        if (!s_json_mtx) return;
        xSemaphoreTake(s_json_mtx, portMAX_DELAY);
        s_sn = (Snap *)calloc(1, sizeof(Snap));
        ok = s_sn != nullptr;
    }
    ~JsonGuard()
    {
        if (!s_json_mtx) return;
        if (s_sn) free(s_sn->nodes.p);
        free(s_sn);
        s_sn = nullptr;
        xSemaphoreGive(s_json_mtx);
    }
};

static float q_of(uint16_t etx100) { return etx100 ? 100.0f / etx100 : 0.0f; }

// "#3: best worst-case link 0.91 to 4 present nodes; #1 would be 0.87"
static void reason_str(const El &e, char *out, size_t n)
{
    const Score *m = nullptr, *alt = nullptr;
    for (int k = 0; k < e.nsc; ++k)
        if (e.sc[k].num == e.master) m = &e.sc[k];
    for (int k = 0; k < e.nsc; ++k)
        if (e.sc[k].num != e.master) {
            alt = &e.sc[k];
            break;
        }
    if (!e.master || !m) {
        snprintf(out, n, e.lost_ms ? "no master: electing (#%u lost)" : "no master yet", e.lost_num);
        return;
    }
    int nf = 0;
    for (int k = 0; k < e.nsc; ++k) nf += e.sc[k].pen > 100;
    size_t o = snprintf(out, n, "#%u: %s worst-case link %.2f to %d present node%s", e.master,
                        e.nsc && e.sc[0].num == e.master ? "best" : "master (hysteresis),", q_of(m->eff), e.nsc,
                        e.nsc == 1 ? "" : "s");
    if (alt && o < n) o += snprintf(out + o, n - o, "; #%u would be %.2f", alt->num, q_of(alt->eff));
    if (nf && o < n) o += snprintf(out + o, n - o, nf == e.nsc ? " (FAULT/battery penalty on all)" : " (penalty on %d)", nf);
    if (e.live && o < n) snprintf(out + o, n - o, "; live lock: no master change");
}

static void election_json(String &j, const El &e, uint32_t now)
{
    j += "\"election\":{";
    jks(j, "state", e.claim ? "master" : e.master ? "member" : s_listening ? "listening" : "electing");
    jku(j, "claim", e.claim);
    jkf(j, "claimScore", e.mscore / 100.0f, 2);
    jku(j, "masterForMs", e.master ? now - e.m_since : 0);
    jku(j, "evidenceAgeMs", e.master ? now - e.mev_ms : 0);
    jks(j, "why", e.why);
    jku(j, "liveLock", e.live);
    jku(j, "challenger", e.chal);
    jku(j, "challengerForMs", e.chal ? now - e.chal_since : 0);
    jku(j, "lost", e.lost_num);
    jku(j, "lostAgoMs", e.lost_ms ? now - e.lost_ms : 0);
    jku(j, "changedAgoMs", e.mchange_ms ? now - e.mchange_ms : 0);
    jku(j, "changes", s_c.master_changes);
    char rs[160];
    reason_str(e, rs, sizeof(rs));
    jks(j, "reason", rs);
    j += "\"scores\":[";
    for (int k = 0; k < e.nsc; ++k) {
        const Score &x = e.sc[k];
        j += '{';
        jku(j, "num", x.num);
        jkf(j, "q", q_of(x.eff), 3);
        jkf(j, "worstEtx", x.worst / 100.0f, 2);
        jkf(j, "meanEtx", x.mean / 100.0f, 2);
        jkf(j, "penalty", x.pen / 100.0f, 2);
        jku(j, "reach", x.reach);
        jend(j, '}');
        if (k < e.nsc - 1) j += ',';
    }
    j += "],\"routes\":[";
    for (int k = 0; k < e.nrt; ++k) {
        const Route &r = e.rt[k];
        j += '{';
        jku(j, "num", r.num);
        jku(j, "via", r.nh);
        jku(j, "hops", r.hops);
        jkf(j, "etx", r.cost / 100.0f, 2);
        jend(j, '}');
        if (k < e.nrt - 1) j += ',';
    }
    j += "]},";
}

static void sync_json(String &j, uint32_t now)
{
    j += "\"time\":{";
    jku(j, "synced", synced(now));
    jku(j, "twoWay", two_way_ok(now));
    j += "\"skewPpm\":" + String(s_skew * 1e6, 2) + ",";
    j += "\"offsetUs\":" + String((long long)s_offset_us) + ",\"offset1Us\":" + String((long long)s_off1_us) +
         ",\"offset2Us\":" + String((long long)s_off2_us) + ",\"rttUs\":" + String((long long)s_rtt_us) +
         ",\"residualUs\":" + String((long long)s_resid_us) + ",";
    jku(j, "samples2", s_off2_samples);
    jku(j, "n2", s_off2_n);
    jku(j, "pings", s_ping_tx);
    jku(j, "sample2AgeMs", s_off2_ms ? now - s_off2_ms : 0);
    jend(j, '}');
    j += ",\"lastStop\":{";
    if (s_ls.at_ms) {
        jku(j, "origin", s_ls.origin);
        jku(j, "seq", s_ls.seq);
        jks(j, "from", s_ls.why == 2 ? "usb" : "web");
        jku(j, "self", s_ls.self);
        jku(j, "hops", s_ls.hops);
        jku(j, "synced", s_ls.synced);
        jkv(j, "rxLatUs", s_ls.lat_us);
        if (s_ls.done_us != INT32_MIN) jkv(j, "doneLatUs", s_ls.done_us);
        jku(j, "agoMs", now - s_ls.at_ms);
    }
    jend(j, '}');
    j += ",\"rekey\":{";
    {
        Lock lk;  // key pointers change under s_mtx (mesh task)
        jku(j, "kv", s_kc ? s_kc->kv : 0);
        jkv(j, "pending", s_kn ? s_kn->kv : -1);
        jkv(j, "old", s_ko ? s_ko->kv : -1);
        jku(j, "running", s_rk != nullptr);
    }
    jku(j, "nodeKey", s_nk_ok);
    jks(j, "msg", s_rk_msg);
    // phase 6a: access record + catch-up
    jku(j, "aid", s_acc.aid);
    jku(j, "aidApplied", s_acc.applied);
    jku(j, "accDay", s_acc.day);
    {
        int64_t r = s_acc_reboot_us ? s_acc_reboot_us - esp_timer_get_time() : -1;
        jkv(j, "restartInMs", s_acc_reboot_us ? (long)(r > 0 ? r / 1000 : 0) : -1);
    }
    jku(j, "kqSingle", s_kq_single);
    jku(j, "kqConflicts", s_kq_conflicts);
    {
        int nb = 0;
        for (int i = 0; i < 104; ++i) nb += ent_bit(s_ent, (uint8_t)i);
        jku(j, "entKv", s_ent_ok ? s_ent.kv : 0);
        jku(j, "entOk", s_ent_ok && s_kc && s_ent.kv == s_kc->kv);
        jku(j, "entMembers", nb);
        jku(j, "entFrom", s_ent.nn);
    }
    j += "\"catchup\":{";
    jku(j, "active", s_ku.active);
    jku(j, "kvSeen", s_ku.kv_seen);
    jku(j, "tries", s_ku.tries);
    jku(j, "asked", s_ku.to);
    jku(j, "lastFrom", s_ku.last_from);
    jku(j, "lastKv", s_ku.last_kv);
    jkv(j, "agoMs", s_ku.done_ms ? (long)(now - s_ku.done_ms) : -1);
    jku(j, "reqTx", s_c.kreq_tx);
    jku(j, "reqRx", s_c.kreq_rx);
    jku(j, "reqBad", s_c.kreq_bad);
    jku(j, "reqRemoved", s_c.kreq_removed);
    jku(j, "reqLimited", s_c.kreq_limited);
    jku(j, "noPin", s_c.kreq_nopin);
    jku(j, "respTx", s_c.kresp_tx);
    jku(j, "respRx", s_c.kresp_rx);
    jku(j, "respBad", s_c.kresp_bad);
    jend(j, '}');
    jend(j, '}');
    j += ',';
}

static void nodes_json(String &j, uint32_t now)
{
    j += "\"nodes\":[";
    j += "{\"num\":";
    j += String(s_self);
    j += ",\"self\":1,\"present\":1,";
    jks(j, "role", s_claim ? "master" : "member");
    jku(j, "boot", s_epoch);
    jku(j, "flags", own_flags());
    jku(j, "score", s_score_self);
    jku(j, "clients", net_clients());
    jku(j, "session", net_has_session());
    jks(j, "state", ST[safety_state_now() & 3]);
    jku(j, "up", now);
    jku(j, "cfgVer", s_cfg_ver);
    jend(j, '}');
    for (auto &x : s_snap) {
        if (!x.used || (!x.heard && !x.lsa_ms)) continue;
        j += ",{";
        jku(j, "num", x.num);
        jku(j, "present", x.present);
        jku(j, "heard", x.heard);
        jku(j, "lastSeenMs", now - x.last_ms);
        jkf(j, "rssi", x.rssi, 1);
        jkf(j, "dr", dr_of(x, now), 2);
        jku(j, "helloRx", x.hrx);
        jku(j, "helloMissed", x.hmiss);
        jku(j, "reboots", x.boots);
        jku(j, "rxGapMaxMs", x.gap_max_ms);
        jku(j, "rxGaps1s", x.gaps_1s);
        jku(j, "hseq", x.hhi);
        char hb[12];
        snprintf(hb, sizeof(hb), "%08lx", (unsigned long)x.hbits);
        jks(j, "hbits", hb);
        jku(j, "firstAgoMs", now - x.first_ms);
        jku(j, "up", x.up_ms);
        jks(j, "state", ST[x.state & 3]);
        jks(j, "role", x.role & 1 ? "master" : "member");
        jku(j, "client", (x.role & 2) ? 1 : 0);
        jku(j, "master", x.master);
        jku(j, "claimEpoch", x.c_epoch);
        jku(j, "claimAgeMs", x.c_age);
        jku(j, "score", x.score_rep);
        jku(j, "boot", x.boot);
        jku(j, "flags", x.lflags);
        jku(j, "kv", x.kv);
        jku(j, "lsaAgeMs", x.lsa_ms ? now - x.lsa_ms : 0);
        jku(j, "cfgVer", x.cfg_ver);
        char h[12];
        snprintf(h, sizeof(h), "%08lx", (unsigned long)x.cfg_crc);
        jks(j, "cfgCrc", h);
        jend(j, '}');
    }
    j += "],";
}

static void links_json(String &j, uint32_t now)
{
    // one entry per directed link: rx hears tx with rssi (dBm, EWMA at rx) and dr (tx -> rx delivery ratio)
    j += "\"links\":[";
    bool first = true;
    Link own[MAXS];
    int n = 0;
    for (auto &x : s_snap) {
        if (!x.used || !x.heard || now - x.last_ms > ROW_MS || n >= MAXS) continue;
        own[n].num = x.num;
        own[n].rssi = (int8_t)lroundf(x.rssi);
        own[n].dr = (uint8_t)lroundf(dr_of(x, now) * 255.0f);
        n++;
    }
    auto row = [&](uint8_t rx, const Link *l, int cnt, uint32_t age) {
        for (int i = 0; i < cnt; ++i) {
            if (!first) j += ',';
            first = false;
            j += "{\"rx\":";
            j += String(rx);
            j += ",\"tx\":";
            j += String(l[i].num);
            j += ",\"rssi\":";
            j += String(l[i].rssi);
            j += ",\"dr\":";
            j += String(l[i].dr / 255.0f, 2);
            j += ",\"ageMs\":";
            j += String((unsigned long)age);
            j += '}';
        }
    };
    row(s_self, own, n, 0);
    for (auto &x : s_snap)
        if (x.used && x.nrow && now - x.row_ms < 3 * ROW_MS) row(x.num, x.row, x.nrow, now - x.row_ms);
    j += "],";
}

static void roster_json(String &j, uint32_t now)
{
    j += "\"roster\":[";
    for (int i = 0; i < s_snap_cfg.n; ++i) {
        const RosterEntry &e = s_snap_cfg.e[i];
        char sn[48], nm[16];
        id_sn_format(&e.sn, sn, sizeof(sn));
        snprintf(nm, sizeof(nm), "node-%02X%02X", e.sn.chipid[4], e.sn.chipid[5]);
        j += '{';
        jku(j, "num", e.num);
        jks(j, "serial", sn);
        jks(j, "name", nm);
        jku(j, "joined", e.joined);
        jku(j, "removed", e.flags & ROSTER_REMOVED ? 1 : 0);
        bool self = e.num == s_self;
        const Node *x = nullptr;
        for (auto &y : s_snap)
            if (y.used && y.num == e.num && y.heard) x = &y;
        jku(j, "present", self || (x && x->present));
        if (x) jku(j, "lastSeenMs", now - x->last_ms);
        jend(j, '}');
        if (i < s_snap_cfg.n - 1) j += ',';
    }
    j += "],";
}

// ---- phase 6b: radio channel + hotspot block ("radio") of /api/fleet and /api/mesh ----
static void ip_str(const uint8_t ip[4], char *out, size_t n) { snprintf(out, n, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]); }

static void chan_json(String &j, uint32_t now)
{
    ChanP c;
    bool pend;
    uint32_t scan_ms, rx_ms;
    {
        Lock lk;
        c = s_chn;
        pend = s_chn_pend;
        scan_ms = s_chn_scan_ms;
        rx_ms = s_chn_rx_ms;
    }
    uint8_t cur = wm_channel();
    j += "\"radio\":{";
    jku(j, "ch", cur);
    jku(j, "cv", c.cv);
    jku(j, "whyCode", c.why);
    jks(j, "why", CW_NAME[c.why % CW_N]);
    jku(j, "next", pend ? c.next : 0);
    if (pend) {
        int64_t d = c.at_us - fleet_us(esp_timer_get_time());
        jkv(j, "inMs", d > 0 ? (long)(d / 1000) : 0);
        jks(j, "nextWhy", CW_NAME[c.why_next % CW_N]);
    }
    jku(j, "switches", s_chn_switches);
    if (s_chn_sw_ms) {
        jku(j, "lastSwitchAgoS", (now - s_chn_sw_ms) / 1000);
        jkv(j, "lastSwitchLateUs", (long)s_chn_sw_late_us);
    }
    jku(j, "recordAgeMs", s_claim ? 0 : rx_ms ? now - rx_ms : 0xFFFFFFFFul);
    j += "\"eval\":{";
    jku(j, "active", s_claim && s_ev.active);
    jku(j, "resCode", c.res);
    jks(j, "res", SR_NAME[c.res % SR_N]);
    jks(j, "trigger", c.res ? CW_NAME[c.res_why % CW_N] : "");
    jkv(j, "wCur", c.w_cur);
    jkv(j, "wNew", c.w_new);
    jkv(j, "ageS", scan_ms ? (long)((now - scan_ms) / 1000) : -1);
    jkv(j, "quiet", W_QUIET);
    jkv(j, "margin", W_MARGIN);
    j += "\"chans\":[";
    for (int s = 0; s < CH_SLOTS; ++s) {
        if (s) j += ',';
        j += String(c.chans[s]);
    }
    j += "]},\"scan\":[";
    for (int k = 0; k < c.n && k < MAXS; ++k) {
        const ChanRep &r = c.e[k];
        if (k) j += ',';
        j += '[';
        j += String(r.num);
        j += ',';
        j += String(r.dr * 100 / 255);
        for (int s = 0; s < CH_SLOTS; ++s) {
            j += ',';
            j += String(r.cnt[s]);
            j += ',';
            j += String(r.dbm[s]);
        }
        j += ']';
    }
    j += "],\"search\":{";
    jku(j, "runs", s_srch.runs);
    jku(j, "moves", s_srch.moves);
    jku(j, "foundCh", s_srch.last_found_ch);
    jku(j, "foundN", s_srch.last_found_n);
    jend(j, '}');
    j += ",\"hs\":{";
    static char ssid[33], pass[64];
    bool have = id_hotspot_get(ssid, pass);
    memset(pass, 0, sizeof(pass));
    jku(j, "set", have);
    jks(j, "ssid", have ? ssid : "");
    uint8_t st = s_claim ? s_hs.st : (have ? c.hs : (uint8_t)HS_NONE);
    if (!s_claim && have && st == HS_NONE) st = HS_IDLE;
    jku(j, "stateCode", st);
    jks(j, "state", HS_NAME[st % HS_N]);
    jku(j, "byMaster", s_claim ? s_self : s_master);
    if (st == HS_UP) {
        uint8_t ip[4];
        if (s_claim) {
            memcpy(ip, &s_hs.ip, 4);
        } else {
            memcpy(ip, c.hs_ip, 4);
        }
        char b[16];
        ip_str(ip, b, sizeof(b));
        jks(j, "ip", b);
        jku(j, "ch", s_claim ? s_hs.ch : c.hs_ch);
        jkv(j, "rssi", s_claim ? s_hs.rssi : c.hs_rssi);
    }
    if (s_claim) {
        jku(j, "ups", s_hs.ups);
        jku(j, "losses", s_hs.losses);
        if (st == HS_UP) jku(j, "upS", (now - s_hs.up_ms) / 1000);
    }
    jend(j, '}');
    j += "},";
}

void mesh_json_mesh(String &j)
{
    j = "{";
    if (!s_started) {
        jks(j, "error", s_disabled[0] ? s_disabled : "mesh not running");
        jend(j, '}');
        return;
    }
    JsonGuard g;
    if (!g.ok) {
        jks(j, "error", "out of memory");
        jend(j, '}');
        return;
    }
    uint32_t now = now_ms();
    uint8_t master;
    {
        Lock lk;
        snap_nodes();
        s_snap_cfg = s_cfg;
        master = s_master;
        el_copy(&s_sn->el, now);
    }
    jku(j, "self", s_self);
    jku(j, "master", master);
    jku(j, "epoch", s_sn->el.mepoch);
    jku(j, "kv", mesh_kver());
    char fid[12];
    snprintf(fid, sizeof(fid), "%08lx", (unsigned long)s_fleet_id);
    jks(j, "fleet", fid);
    jks(j, "ssid", id_ap_ssid());
    jku(j, "cfgVer", s_cfg_ver);
    snprintf(fid, sizeof(fid), "%08lx", (unsigned long)s_cfg_crc);
    jks(j, "cfgCrc", fid);
    jku(j, "lrRx", s_lr_rx);
    jku(j, "lrTx", s_lr_tx);
    jku(j, "hello", s_hello_on);
    jku(j, "helloMs", HELLO_MS);
    chan_json(j, now);
    nodes_json(j, now);
    links_json(j, now);
    roster_json(j, now);
    fota_json(j, now);
    j += ',';
    election_json(j, s_sn->el, now);
    sync_json(j, now);
    jks(j, "masterRule", "graph centre: best worst-case path ETX (both directions) to all present nodes; "
                         "takeover >= 25 % better for 20 s; never while live");
    jend(j, '}');
}

// ---- GET /api/fleet and the WebSocket push (phase 5): every node of the roster, links both directions,
// election, alarms (active + history), fleet update state; the same on any node (from the FLEET record) ----
struct FSnap {
    CfgBlob cfg;
    FlNode fl[MAXS];
    El el;
    uint32_t fl_ms;
    uint8_t ddr[MAXV][MAXV];  // delivery ratio s_vnum[i] -> s_vnum[j] (measured at j), 0..255
    int8_t drs[MAXV][MAXV];   // its RSSI at j
};

static void fsnap_take(FSnap *f, uint32_t now)
{
    Lock lk;
    f->cfg = s_cfg;
    memcpy(f->fl, s_fl, sizeof(f->fl));
    el_copy(&f->el, now);
    f->fl_ms = s_fl_ms;
    for (int i = 0; i < s_nv; ++i)
        for (int k = 0; k < s_nv; ++k) {
            f->drs[i][k] = -127;
            f->ddr[i][k] = i == k ? 0 : dr_at(i, k, now, &f->drs[i][k]);
        }
}

// numbers shown: the active roster, then any other node in the record
static int fsnap_nums(const FSnap *f, uint8_t *nums, int max)
{
    int nn = 0;
    for (int i = 0; i < f->cfg.n && nn < max; ++i)
        if (!(f->cfg.e[i].flags & ROSTER_REMOVED)) nums[nn++] = f->cfg.e[i].num;
    for (auto &x : f->fl) {
        bool dup = !x.num;
        for (int k = 0; k < nn && !dup; ++k) dup = nums[k] == x.num;
        if (!dup && nn < max && !num_removed(x.num, &f->cfg)) nums[nn++] = x.num;
    }
    return nn;
}

static const FlNode *fsnap_fl(const FSnap *f, uint8_t num)
{
    for (auto &x : f->fl)
        if (x.num == num) return &x;
    return nullptr;
}

static bool fsnap_present(const FSnap *f, const FlNode *x, uint32_t now)
{
    if (!x || !x->t_ms) return false;
    return x->num == s_self || (f->el.claim ? now - x->t_ms < ALIVE_MS : (x->st & FS_PRESENT) && now - x->t_ms < 5000);
}

// ---- alarm conditions (design section 8), the same rules as phase 4 ----
typedef void (*AlarmCb)(void *ctx, const char *type, uint8_t node, uint8_t node2, const char *text);
static void alarm_scan(const FSnap *f, uint32_t now, AlarmCb cb, void *ctx)
{
    const El &e = f->el;
    char m[100];
    if (!e.master) {
        snprintf(m, sizeof(m), e.lost_num ? "master #%u lost: electing" : "no master yet", e.lost_num);
        cb(ctx, "no master", 0, 0, m);
    }
    // (not while electing: master 0 would show "master is #0" as an alarm of its own -- a new id, one more beep;
    // the "no master" alarm covers that time, the previous "master changed" stays until it ages out)
    if (e.master && e.mchange_ms && now - e.mchange_ms < 60000) {
        snprintf(m, sizeof(m), "master is #%u (epoch %lu): %s", e.master, (unsigned long)e.mepoch, e.why);
        cb(ctx, "master changed", e.master, 0, m);
    }
    uint8_t nums[ROSTER_MAX + MAXS];
    int nn = fsnap_nums(f, nums, (int)sizeof(nums));
    for (int k = 0; k < nn; ++k) {
        uint8_t num = nums[k];
        const FlNode *x = fsnap_fl(f, num);
        if (!x || !x->t_ms) continue;
        if (!fsnap_present(f, x, now)) {
            snprintf(m, sizeof(m), "#%u %s missing", num, x->s.name);
            cb(ctx, "node missing", num, 0, m);
            continue;
        }
        const StatusP &st = x->s;
        if (st.state == 3) {
            snprintf(m, sizeof(m), "#%u FAULT: %s", num, st.fault);
            cb(ctx, "FAULT", num, 0, m);
        }
        if (st.faults & FLT_BATT) {
            snprintf(m, sizeof(m), "#%u battery low (%.2f V)", num, st.vrest_mv / 1000.0f);
            cb(ctx, "battery low", num, 0, m);
        }
        if (num != e.master && (!st.synced || (st.resid_us != INT32_MIN && (st.resid_us > 5000 || st.resid_us < -5000)))) {
            if (st.synced) {
                snprintf(m, sizeof(m), "#%u clock off by %.1f ms", num, st.resid_us / 1000.0f);
            } else {
                snprintf(m, sizeof(m), "#%u not synced to the fleet clock", num);
            }
            cb(ctx, "clock", num, 0, m);
        }
        if (x->st & FS_CFG) {
            snprintf(m, sizeof(m), "#%u has another config version than the master", num);
            cb(ctx, "config mismatch", num, 0, m);
        }
        if (x->st & FS_BUILD) {
            snprintf(m, sizeof(m), "#%u runs build %s", num, st.build);
            cb(ctx, "firmware mismatch", num, 0, m);
        }
        if (x->st & FS_KV) {
            snprintf(m, sizeof(m), "#%u uses another fleet key version", num);
            cb(ctx, "key mismatch", num, 0, m);
        }
        bool routed = num == s_self, inv = false;
        for (int i = 0; i < e.nv; ++i) inv |= e.vnum[i] == num;
        for (int r = 0; r < e.nrt; ++r)
            if (e.rt[r].num == num && e.rt[r].nh) routed = true;
        if (!routed && inv) {
            snprintf(m, sizeof(m), "no route to #%u within 2 relays", num);
            cb(ctx, "no route", num, 0, m);
        }
    }
    for (int a = 0; a < e.nv; ++a)
        for (int b = a + 1; b < e.nv; ++b) {
            if (!e.cost[a][b]) continue;
            float q = q_of(e.cost[a][b]);
            if (q < 0.6f || e.crssi[a][b] < -85) {
                snprintf(m, sizeof(m), "link #%u-#%u quality %.2f, RSSI %d dBm", e.vnum[a], e.vnum[b], q, e.crssi[a][b]);
                cb(ctx, "weak link", e.vnum[a], e.vnum[b], m);
            }
        }
    // phase 6b: members the last fleet update did not reach (this node was its origin); judged after the common reboot
    // (before it, the left-out node still runs the same build as this node)
    if (flast_ok() && s_flast.committed && s_flast.boot != s_epoch) {
        int open_n = 0;
        for (int i = 0; i < s_flast.nready_chk; ++i) {  // ready members: on the new build after the reboot?
            const FlNode *x = fsnap_fl(f, s_flast.rnum[i]);
            if (!x || !x->t_ms || !fsnap_present(f, x, now) || !x->s.build[0]) {
                open_n++;  // (not judged yet)
                continue;
            }
            if (strncmp(x->s.build, OFW_BUILD_HASH, 7) && s_flast.nfail < MAXS) {  // missed the COMMIT: a failure
                int k = s_flast.nfail++;
                s_flast.fnum[k] = s_flast.rnum[i];
                s_flast.fwhy[k] = FL_COMMIT;
                s_flast.ferr[k] = 0;
                s_flast.fhave[k] = s_flast.nch;
                if (s_flast.ready) s_flast.ready--;
            }
            s_flast.rnum[i--] = s_flast.rnum[--s_flast.nready_chk];  // judged
            flast_seal();
            s_flast_dirty = true;
        }
        for (int i = 0; i < s_flast.nfail; ++i) {
            uint8_t num = s_flast.fnum[i];
            const FlNode *x = fsnap_fl(f, num);
            bool removed = num_removed(num, &f->cfg);
            // repaired = present and on this node's build (FS_BUILD compares with the master's build, which may be old)
            if (removed || (x && x->t_ms && fsnap_present(f, x, now) && !strncmp(x->s.build, OFW_BUILD_HASH, 7))) continue;
            open_n++;
            snprintf(m, sizeof(m), "#%u not updated by the fleet update (%s): Settings, Update this node", num,
                     FL_NAME[s_flast.fwhy[i] % FL_N]);
            cb(ctx, "update incomplete", num, 0, m);
        }
        if (!open_n) {  // all repaired: the record is done
            s_flast.magic = 0;
            s_flast_del = true;
        }
    }
    {  // phase 6b: hotspot set but not reachable for 30 s (the fleet keeps running on its own WiFi)
        static uint32_t bad_since = 0;
        uint8_t hst = s_claim ? s_hs.st : s_chn.hs;
        bool bad = s_hs.cred_crc && hst != HS_UP && hst != HS_IDLE && hst != HS_NONE;  // (searching between retries counts)
        if (!bad) bad_since = 0;
        else if (!bad_since) bad_since = now | 1;
        if (bad && now - bad_since > 30000) {
            snprintf(m, sizeof(m), "hotspot %s: the fleet runs on its own WiFi (channel %u)", HS_NAME[hst % HS_N], wm_channel());
            cb(ctx, "hotspot lost", 0, 0, m);
        }
    }
    if (s_c.key_conflict) {
        snprintf(m, sizeof(m), "%lu node key conflict(s) seen", (unsigned long)s_c.key_conflict);
        cb(ctx, "node key", 0, 0, m);
    }
}

// ---- alarm tracker (mesh task, 1 Hz): active alarms + history with ids, acknowledged per node ----
// An alarm clears only after its condition was absent for 5 s (weak link, clock: 60 s; no flapping at a
// threshold, no black box full of raise / clear pairs).
struct Alarm {
    uint16_t id;
    uint8_t node, node2;
    bool active, acked, seen;
    uint32_t on_ms, off_ms, last_ms;
    char type[18];
    char text[72];
};
static const int ALH = 16;
static Alarm s_al[ALH];  // under s_mtx
static uint16_t s_al_id = 0;
static uint32_t s_al_gen = 0;      // +1 on raise / clear / acknowledge
static uint32_t s_push_sig = 0;    // fleet state signature (WebSocket push "on change")
static const uint32_t AL_CLEAR_MS = 5000;
static const uint32_t AL_CLEAR_SLOW_MS = 60000;  // link quality and clock hover around their limits: 1 min

static void alarm_cb(void *ctx, const char *type, uint8_t node, uint8_t node2, const char *text)
{
    uint32_t now = *(uint32_t *)ctx;
    for (auto &a : s_al)
        if (a.active && a.node == node && a.node2 == node2 && !strcmp(a.type, type)) {
            a.seen = true;
            a.last_ms = now;
            snprintf(a.text, sizeof(a.text), "%s", text);
            return;
        }
    Alarm *v = nullptr;  // a free slot: the oldest cleared one, else the oldest acknowledged, else the oldest
    for (auto &a : s_al)
        if (!a.id) {
            v = &a;
            break;
        }
    for (int pass = 0; pass < 3 && !v; ++pass)
        for (auto &a : s_al) {
            bool ok = pass == 0 ? !a.active : pass == 1 ? a.acked : true;
            if (ok && (!v || (int32_t)(a.on_ms - v->on_ms) < 0)) v = &a;
        }
    memset(v, 0, sizeof(*v));
    v->id = ++s_al_id ? s_al_id : ++s_al_id;
    v->node = node;
    v->node2 = node2;
    v->active = v->seen = true;
    v->on_ms = v->last_ms = now;
    snprintf(v->type, sizeof(v->type), "%s", type);
    snprintf(v->text, sizeof(v->text), "%s", text);
    s_al_gen++;
    bb_alarm(true, node, v->id, text);
}

static void alarm_step(uint32_t now)
{
    FSnap *f = (FSnap *)malloc(sizeof(FSnap));
    if (!f) return;
    fsnap_take(f, now);
    uint32_t sig = 2166136261u;  // FNV-1a over what the UI shows as state (not the ages)
    auto mix = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            sig ^= (v >> (8 * i)) & 0xFF;
            sig *= 16777619u;
        }
    };
    mix(f->el.master);
    mix(f->el.mepoch);
    for (auto &x : f->fl)
        if (x.num) {
            mix(x.num | (fsnap_present(f, &x, now) << 8) | (x.s.state << 9) | (x.s.flags << 12) | ((uint32_t)x.s.faults << 20));
            mix(x.st);
        }
    {
        Lock lk;
        for (auto &a : s_al) a.seen = false;
        alarm_scan(f, now, alarm_cb, &now);
        for (auto &a : s_al)
            if (a.active && !a.seen &&
                now - a.last_ms >= (!strcmp(a.type, "weak link") || !strcmp(a.type, "clock") ? AL_CLEAR_SLOW_MS : AL_CLEAR_MS)) {
                a.active = false;
                a.off_ms = now;
                s_al_gen++;
                bb_alarm(false, a.node, a.id, a.text);
            }
        mix(s_al_gen);
        s_push_sig = sig;
    }
    free(f);
}

bool mesh_alarm_ack(int id)
{
    if (!s_started || !s_cfgd) return false;
    bool any = false;
    Lock lk;
    for (auto &a : s_al)
        if (a.id && !a.acked && (id == 0 || a.id == id)) {
            a.acked = true;
            any = true;
        }
    if (any) {
        s_al_gen++;
        s_push_sig ^= 0x9E3779B9u;
    }
    return any;
}

uint32_t mesh_push_sig(void) { return s_push_sig; }

void mesh_json_fleet(String &j) { mesh_json_fleet2(j, false); }

void mesh_json_fleet2(String &j, bool lite)
{
    j = "{";
    if (!s_started || !s_cfgd) {
        jks(j, "error", s_disabled[0] ? s_disabled : "mesh not running");
        jend(j, '}');
        return;
    }
    if (!s_json_mtx) return;
    xSemaphoreTake(s_json_mtx, portMAX_DELAY);
    FSnap *f = (FSnap *)malloc(sizeof(FSnap));
    Alarm *al = (Alarm *)malloc(sizeof(s_al));
    if (!f || !al) {
        free(f);
        free(al);
        xSemaphoreGive(s_json_mtx);
        jks(j, "error", "out of memory");
        jend(j, '}');
        return;
    }
    uint32_t now = now_ms();
    fsnap_take(f, now);
    uint32_t agen;
    {
        Lock lk;
        memcpy(al, s_al, sizeof(s_al));
        agen = s_al_gen;
    }
    const El &e = f->el;
    uint32_t era = 0, fsec = 0;
    mesh_session_clock(&era, &fsec);
    jku(j, "self", s_self);
    jku(j, "master", e.master);
    jku(j, "epoch", e.mepoch);
    char rs[160];
    reason_str(e, rs, sizeof(rs));
    jks(j, "reason", rs);
    jks(j, "why", e.why);
    jku(j, "masterForS", e.master ? (now - e.m_since) / 1000 : 0);
    jku(j, "changes", s_c.master_changes);
    jku(j, "liveLock", e.live);
    jku(j, "challenger", e.chal);
    jku(j, "challengerForS", e.chal ? (now - e.chal_since) / 1000 : 0);
    jku(j, "cfgVer", s_cfg_ver);
    jku(j, "kv", mesh_kver());
    jku(j, "fleetS", fsec);
    char fid[12];
    snprintf(fid, sizeof(fid), "%08lx", (unsigned long)era);
    jks(j, "era", fid);
    jks(j, "ssid", id_ap_ssid());
    jks(j, "build", OFW_BUILD_HASH);
    jku(j, "recordAgeMs", e.claim ? 0 : f->fl_ms ? now - f->fl_ms : 0);
    chan_json(j, now);  // phase 6b
    fota_last_json(j, now);
    {
        int32_t fm = 0;
        bool sy = mesh_fleet_ms(&fm);
        jku(j, "synced", sy);
        jkv(j, "fleetMs", fm);
    }
    uint8_t nums[ROSTER_MAX + MAXS];
    int nn = fsnap_nums(f, nums, (int)sizeof(nums));
    auto vidx = [&](uint8_t num) -> int {
        for (int i = 0; i < e.nv; ++i)
            if (e.vnum[i] == num) return i;
        return -1;
    };
    j += "\"nodes\":[";
    for (int k = 0; k < nn; ++k) {
        uint8_t num = nums[k];
        const FlNode *x = fsnap_fl(f, num);
        bool seen = x && x->t_ms && (x->st & FS_SEEN || e.claim);
        uint32_t age_s = !seen ? 0xFFFF : e.claim ? (num == s_self ? 0 : (now - x->t_ms) / 1000)
                                                  : (x->age_s == 0xFFFF ? 0xFFFF : x->age_s + (now - x->t_ms) / 1000);
        bool present = seen && fsnap_present(f, x, now);
        if (k) j += ',';
        j += '{';
        jku(j, "num", num);
        char id[16] = "";
        for (int i = 0; i < f->cfg.n; ++i)
            if (f->cfg.e[i].num == num) snprintf(id, sizeof(id), "node-%02X%02X", f->cfg.e[i].sn.chipid[4], f->cfg.e[i].sn.chipid[5]);
        jks(j, "id", id);
        jks(j, "name", x && x->s.name[0] ? x->s.name : id);
        jks(j, "status", !seen ? "never" : present ? "present" : "missing");
        if (age_s != 0xFFFF) jku(j, "lastSeenS", age_s);
        jks(j, "role", num == e.master ? "master" : "member");
        jku(j, "self", num == s_self);
        if (seen) {
            const StatusP &st = x->s;
            jks(j, "state", ST[st.state & 3]);
            j += "\"live\":[";
            static const char *const LV[] = {"armed", "arming", "armPending", "seqRunning", "seqLoaded"};
            bool fl1 = true;
            for (int b = 0; b < 5; ++b)
                if (st.flags & (1 << b)) {
                    if (!fl1) j += ',';
                    fl1 = false;
                    j += '"';
                    j += LV[b];
                    j += '"';
                }
            j += "],";
            jkf(j, "vsysRest", st.vrest_mv / 1000.0f, 2);
            if (st.temp != -128) jkv(j, "tempC", st.temp);
            j += "\"faults\":[";
            static const char *const FN[] = {"FAULT", "selftest", "battery low", "not synced"};
            fl1 = true;
            for (int b = 0; b < 4; ++b)
                if (st.faults & (1 << b)) {
                    if (!fl1) j += ',';
                    fl1 = false;
                    j += '"';
                    j += FN[b];
                    j += '"';
                }
            j += "],";
            if (st.fault[0]) jks(j, "fault", st.fault);
            if (st.build[0]) jks(j, "build", st.build);
            j += "\"channels\":{";
            jku(j, "ok", st.ch_ok);
            jku(j, "plugged", st.ch_plug);
            jend(j, '}');
            j += ",\"clock\":{";
            jku(j, "synced", num == e.master || st.synced);
            if (st.resid_us != INT32_MIN) jkv(j, "residualUs", st.resid_us);
            if (num != e.master) jku(j, "rttUs", st.rtt_us);
            jend(j, '}');
            j += ',';
            if (st.stop_lat_us != INT32_MIN) jkv(j, "stopLatUs", st.stop_lat_us);
            j += "\"led\":{";  // phase 7: the head LED codes (ledpat.h; the page renders them with the same table)
            jku(j, "h0", st.led_h0);
            jku(j, "h1", st.led_h1);
            jku(j, "f", st.led_f);
            jend(j, '}');
            j += ',';
            if (st.show_st) {
                j += "\"show\":{";
                static const char *const SS[] = {"none", "scheduled", "running", "done", "not started", "stopped", "no cue list"};
                jks(j, "st", SS[st.show_st < 7 ? st.show_st : 0]);
                if (st.show_first_us != INT32_MIN) jkv(j, "firstLateUs", st.show_first_us);
                jkv(j, "maxLateUs", st.show_max_us);
                jend(j, '}');
                j += ',';
            }
            jku(j, "cfgMismatch", (x->st & FS_CFG) ? 1 : 0);
            jku(j, "buildMismatch", (x->st & FS_BUILD) ? 1 : 0);
            jku(j, "keyMismatch", (x->st & FS_KV) ? 1 : 0);
        }
        int vi = vidx(num);
        if (vi >= 0) {  // link summary from the link-state matrix of this node
            float best = 0, weak = 2;
            int8_t rmin = 0;
            int nl = 0;
            for (int i = 0; i < e.nv; ++i) {
                if (i == vi || !e.cost[vi][i]) continue;
                float q = q_of(e.cost[vi][i]);
                if (q > best) best = q;
                if (q < weak) weak = q;
                if (!nl || e.crssi[vi][i] < rmin) rmin = e.crssi[vi][i];
                nl++;
            }
            j += "\"link\":{";
            jku(j, "links", nl);
            if (nl) {
                jkf(j, "best", best, 2);
                jkf(j, "weakest", weak, 2);
                jkv(j, "rssiMin", rmin);
            }
            for (int r = 0; r < e.nrt; ++r)
                if (e.rt[r].num == num) {
                    jku(j, "via", e.rt[r].nh);
                    jku(j, "hops", e.rt[r].hops);
                    jkf(j, "pathQ", e.rt[r].nh ? q_of(e.rt[r].cost) : 0.0f, 2);
                }
            for (int r = 0; r < e.nsc; ++r)
                if (e.sc[r].num == num) jkf(j, "score", q_of(e.sc[r].eff), 2);
            jend(j, '}');
        }
        jend(j, '}');
    }
    // removed roster entries (numbers are never reused)
    for (int i = 0; i < f->cfg.n; ++i)
        if (f->cfg.e[i].flags & ROSTER_REMOVED) {
            j += nn ? ",{" : "{";
            nn++;
            jku(j, "num", f->cfg.e[i].num);
            char id[16];
            snprintf(id, sizeof(id), "node-%02X%02X", f->cfg.e[i].sn.chipid[4], f->cfg.e[i].sn.chipid[5]);
            jks(j, "id", id);
            jks(j, "name", id);
            jks(j, "status", "removed");
            jks(j, "role", "member");
            jend(j, '}');
        }
    // every directed link of the matrix: [from, to, delivery ratio x100, RSSI at "to"]
    j += "],\"links\":[";
    bool first = true;
    for (int a = 0; a < e.nv; ++a)
        for (int b = 0; b < e.nv; ++b) {
            if (a == b || !f->ddr[a][b]) continue;
            if (!first) j += ',';
            first = false;
            j += '[' + String(e.vnum[a]) + ',' + String(e.vnum[b]) + ',' + String((f->ddr[a][b] * 100 + 127) / 255) + ',' +
                 String(f->drs[a][b]) + ']';
        }
    // election: score per node (q = 1 / worst-case path ETX incl. penalty), best first
    j += "],\"scores\":[";
    for (int k = 0; k < e.nsc; ++k) {
        const Score &x = e.sc[k];
        if (k) j += ',';
        j += '{';
        jku(j, "num", x.num);
        jkf(j, "q", q_of(x.eff), 3);
        jkf(j, "worstEtx", x.worst / 100.0f, 2);
        jkf(j, "meanEtx", x.mean / 100.0f, 2);
        jkf(j, "penalty", x.pen / 100.0f, 2);
        jku(j, "reach", x.reach);
        jend(j, '}');
    }
    // alarms: active (newest first) + history of this node (acknowledged here)
    j += "],\"alarmGen\":" + String((unsigned long)agen) + ",\"alarms\":[";
    first = true;
    for (int pass = 0; pass < (lite ? 1 : 2); ++pass) {  // lite (most pushes): without the history
        if (pass) j += "],\"alarmLog\":[";
        first = true;
        for (int k = ALH - 1; k >= 0; --k) {  // id order, newest first
            const Alarm *best = nullptr;
            for (int i = 0; i < ALH; ++i) {
                const Alarm &a = al[i];
                if (!a.id || (pass == 0 && !a.active)) continue;
                int rank = 0;  // how many are newer
                for (int q = 0; q < ALH; ++q)
                    if (al[q].id && (pass == 1 || al[q].active) && (int16_t)(al[q].id - a.id) > 0) rank++;
                if (rank == ALH - 1 - k) best = &a;
            }
            if (!best) continue;
            if (!first) j += ',';
            first = false;
            j += '{';
            jku(j, "id", best->id);
            jks(j, "type", best->type);
            if (best->node) jku(j, "node", best->node);
            if (best->node2) jku(j, "node2", best->node2);
            jks(j, "text", best->text);
            jku(j, "onAgoS", (now - best->on_ms) / 1000);
            if (!best->active) jku(j, "offAgoS", (now - best->off_ms) / 1000);
            jku(j, "active", best->active);
            jku(j, "acked", best->acked);
            jend(j, '}');
        }
    }
    j += "],";
    fota_json(j, now);
    j += '}';
    free(al);
    free(f);
    xSemaphoreGive(s_json_mtx);
}

// GET /api/bb?node=n (another node): one page of its black box over the mesh. 0 = done (j filled), 1 = pending
// (ask again), 2 = another fetch runs, -1 = mesh not running / memory, -2 = no answer.
int mesh_bb_fetch(int node, uint32_t from, String &j)
{
    if (!s_started || !s_cfgd || node < 1 || node > 99 || node == s_self) return -1;
    uint32_t now = now_ms();
    BbFetch *done = nullptr;
    {
        Lock lk;
        if (s_bbf && s_bbf->node == node && s_bbf->from == from) {
            if (s_bbf->done) {
                done = s_bbf;
                s_bbf = nullptr;
            } else if (now - s_bbf->t0 < 6000) {
                return 1;
            } else {
                free(s_bbf);
                s_bbf = nullptr;
                return -2;
            }
        } else if (s_bbf && !s_bbf->done && now - s_bbf->t0 < 6000) {
            return 2;
        }
        if (!done) {
            if (!s_bbf) s_bbf = (BbFetch *)malloc(sizeof(BbFetch));
            if (!s_bbf) return -1;
            memset(s_bbf, 0, sizeof(BbFetch));
            s_bbf->node = (uint8_t)node;
            s_bbf->from = from;
            s_bbf->rid = ++s_bb_rid;
            s_bbf->t0 = now;
        }
    }
    if (!done) {
        MCmd m = {};
        m.type = MC_BB;
        xQueueSend(s_cmdq, &m, 0);
        return 1;
    }
    j = "{\"node\":" + String(node) + ",\"from\":" + String((unsigned long)from) + ",\"next\":" +
        String((unsigned long)done->pg.next) + ",\"last\":" + String((unsigned long)done->pg.last) + ",\"ms\":" +
        String((unsigned long)(now - done->t0)) + ",\"recs\":[";
    bool first = true;
    for (int fi = 0; fi < done->pg.nfr && fi < BBF_MAXF; ++fi) {
        size_t off = 0;
        while (off + sizeof(BbHdr) <= done->pg.flen[fi]) {
            const uint8_t *r = done->pg.d[fi] + off;
            if (!bb_valid(r, done->pg.flen[fi] - off)) break;
            if (!first) j += ',';
            first = false;
            bb_rec_json(j, r);
            off += r[0];
        }
    }
    j += "]}";
    free(done);
    return 0;
}

uint32_t mesh_bb_stats(uint32_t *frames)
{
    *frames = s_bb_frames;
    return s_bb_served;
}

void mesh_json_cmd(String &j)
{
    j = "{\"results\":[";
    if (s_started && s_cfgd) {
        MCRes c[10];
        int ci;
        {
            Lock lk;
            memcpy(c, s_cr, sizeof(c));
            ci = s_cr_i;
        }
        uint32_t now = now_ms();
        bool first = true;
        for (int k = 0; k < 10; ++k) {
            const MCRes &x = c[(ci - 1 - k + 20) % 10];
            if (!x.rid) continue;
            if (!first) j += ',';
            first = false;
            char rid[12];
            snprintf(rid, sizeof(rid), "%08lx", (unsigned long)x.rid);
            j += '{';
            jks(j, "rid", rid);
            jku(j, "node", x.num);
            jks(j, "status", CA_NAME[x.status % 9]);
            jks(j, "msg", x.msg);
            jku(j, "ageMs", now - x.t_ms);
            jend(j, '}');
        }
    }
    j += "]}";
}

void mesh_json_candidates(String &j)
{
    j = "{\"candidates\":[";
    uint32_t now = now_ms();
    Cand c[8];
    if (s_started) {
        Lock lk;
        memcpy(c, s_cand, sizeof(c));
    } else {
        memset(c, 0, sizeof(c));
    }
    bool first = true;
    for (int i = 0; i < 8; ++i) {
        if (!c[i].used || now - c[i].last_ms > CAND_MS) continue;
        int same = 0;
        for (int k = 0; k < 8; ++k)
            if (c[k].used && now - c[k].last_ms < 5000 && id_sn_same(&c[k].sn, &c[i].sn)) same++;
        char sn[48], nm[16], code[12];
        id_sn_format(&c[i].sn, sn, sizeof(sn));
        snprintf(nm, sizeof(nm), "node-%02X%02X", c[i].sn.chipid[4], c[i].sn.chipid[5]);
        code_of(c[i].pub, code, sizeof(code));
        if (!first) j += ',';
        first = false;
        j += '{';
        jks(j, "serial", sn);
        jks(j, "name", nm);
        jks(j, "code", code);
        jkv(j, "rssi", c[i].rssi);
        jku(j, "ageMs", now - c[i].last_ms);
        jku(j, "conflict", same > 1);
        jku(j, "stale", now - c[i].last_ms > 5000);  // older key of a node that rebooted, not joinable
        jend(j, '}');
    }
    j += "]}";
}

void mesh_json_diag(String &j)
{
    JsonGuard g;
    uint32_t now = now_ms();
    j = "{";
    jks(j, "build", OFW_BUILD_HASH);
    const esp_partition_t *rp = esp_ota_get_running_partition();
    jks(j, "slot", rp ? rp->label : "?");
    jku(j, "pendingVerify", ota_pending_verify());
    jku(j, "uptime", now);
    jku(j, "heap", esp_get_free_heap_size());
    jku(j, "heapMin", esp_get_minimum_free_heap_size());
    jku(j, "heapLargest", heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (s_task) jku(j, "meshStackFree", uxTaskGetStackHighWaterMark(s_task));
    jku(j, "resetReason", (unsigned long)esp_reset_reason());
    jks(j, "mode", id_configured() ? "member" : "setup");
    jks(j, "node", id_node_name());
    jks(j, "state", ST[safety_state_now() & 3]);
    jku(j, "nodeNum", s_self);
    jku(j, "clients", net_clients());
    j += "\"mesh\":{";
    jku(j, "started", s_started);
    jks(j, "disabled", s_disabled);
    jku(j, "crashResets", s_rtc_crashes_seen);
    jku(j, "epoch", s_epoch);
    jku(j, "lrRx", s_lr_rx);
    jku(j, "lrTx", s_lr_tx);
    jku(j, "hello", s_hello_on);
    jkv(j, "radioErr", s_radio_err);
    jku(j, "master", s_master);
    jku(j, "epochM", s_mepoch);
    jku(j, "claim", s_claim);
    jku(j, "cfgVer", s_cfg_ver);
    jku(j, "rxdrop", s_rxdrop);
    // fleet time base + LED
    {
        int64_t tl = esp_timer_get_time();
        j += "\"sync\":{";
        jku(j, "synced", synced(now));
        jku(j, "master", s_sync_master);
        j += "\"offsetUs\":";
        j += String((long long)s_offset_us);
        j += ",\"spreadUs\":";
        j += String((long long)s_off_spread);
        j += ',';
        jku(j, "samples", s_sync_samples);
        jku(j, "sampleAgeMs", s_sync_ms ? now - s_sync_ms : 0);
        j += "\"fleetUs\":";
        j += String((long long)fleet_us(tl));
        j += ",\"localUs\":";
        j += String((long long)tl);
        j += ',';
        jkv(j, "led8AtBoot", s_led_boot_level);
        jku(j, "ledFlashes", s_led_flashes);
        jkv(j, "ledLateMaxUs", s_led_late_max_us);
        jend(j, '}');
        j += ',';
    }
    jks(j, "joinCode", s_code);
    jks(j, "join", s_join_msg);
    if (s_cfgd) {
        Lock lk;
        jku(j, "joinActive", s_jm ? s_jm->active : 0);
        jku(j, "joinBits", s_jm ? s_jm->bits : 0);
        jku(j, "joinChunks", s_jm ? s_jm->nch : 0);
    }
    if (s_ju) {
        jku(j, "joinActive", s_ju->active);
        jku(j, "joinBits", s_ju->bits);
        jku(j, "joinChunks", s_ju->nch);
        jku(j, "joinStored", s_ju->stored);
    }
    Counters c = s_c;
    const struct {
        const char *k;
        uint32_t v;
    } cs[] = {{"tx", c.tx},           {"txErr", c.tx_err},       {"txCbOk", c.tx_cb_ok},       {"txCbFail", c.tx_cb_fail},
              {"txBytes", c.tx_bytes}, {"rx", c.rx},              {"rxQueueDrop", c.rx_qdrop}, {"rxQueueMax", c.rx_qmax}, {"rxShort", c.rx_short},
              {"rxMagic", c.rx_magic}, {"rxOtherFleet", c.rx_fleet}, {"rxAuthFail", c.rx_auth}, {"rxReplay", c.rx_replay},
              {"rxRemoved", c.rx_removed}, {"rxOwnNum", c.rx_self}, {"rxBytes", c.rx_bytes}, {"lsaRelay", c.lsa_relay},
              {"cfgApplied", c.cfg_applied}, {"cfgReqTx", c.cfg_req_tx}, {"airUs", c.air_us}, {"busyUs", c.busy_us},
              {"loopMaxUs", c.loop_max_us}, {"helloGapMaxMs", c.hello_gap_max_ms}, {"helloGaps500", c.hello_gaps_500},
              {"schedGapMaxMs", c.sched_gap_max_ms}, {"rxKeyVer", c.rx_kv}, {"rxOldBoot", c.rx_oldboot},
              {"rxLagging", c.rx_lag}, {"rxTestDrop", c.rx_testdrop}, {"rxStaleCmd", c.rx_stale}, {"rtTx", c.rt_tx},
              {"rtRelay", c.rt_relay}, {"rtNoRoute", c.rt_noroute}, {"rtDrop", c.rt_drop}, {"floodRelay", c.flood_relay},
              {"joinLimited", c.join_limited}, {"keyConflict", c.key_conflict}, {"masterChanges", c.master_changes}};
    for (auto &x : cs) jku(j, x.k, x.v);
    jkv(j, "lastTxErr", c.last_tx_err);
    float up_s = (now - s_t0_ms) / 1000.0f;
    if (up_s > 1) {
        jkf(j, "txPerS", c.tx / up_s, 1);
        jkf(j, "rxPerS", c.rx / up_s, 1);
        jkf(j, "airPct", c.air_us / up_s / 1e4f, 2);
        jkf(j, "cpuPct", c.busy_us / up_s / 1e4f, 2);
    }
    j += "\"txType\":{";
    for (int i = 0; i < NTYPES - 2; ++i) jku(j, TYPE_NAME[i], c.tx_type[i]);
    jend(j, '}');
    j += ",\"rxType\":{";
    for (int i = 0; i < NTYPES - 2; ++i) jku(j, TYPE_NAME[i], c.rx_type[i]);
    jku(j, "other", c.rx_type[NTYPES - 1]);
    jend(j, '}');
    j += "},";
    // fleets heard
    j += "\"heard\":[";
    {
        Heard h[8];
        if (s_started) {
            Lock lk;
            memcpy(h, s_heard, sizeof(h));
        } else {
            memset(h, 0, sizeof(h));
        }
        bool first = true;
        for (auto &x : h) {
            if (!x.used) continue;
            if (!first) j += ',';
            first = false;
            char fid[12];
            snprintf(fid, sizeof(fid), "%08lx", (unsigned long)x.fleet_id);
            j += '{';
            jks(j, "fleet", fid);
            jku(j, "src", x.src);
            jkv(j, "rssi", x.rssi);
            jku(j, "ageMs", now - x.last_ms);
            jku(j, "frames", x.frames);
            jend(j, '}');
        }
    }
    j += "],";
    if (s_started) {
        {
            Lock lk;
            if (g.ok) {
                snap_nodes();
                s_snap_cfg = s_cfg;
            }
        }
        if (s_cfgd && g.ok) nodes_json(j, now);
    }
    // probe log: fleet time at which this node received the last HELLOs of the non-master nodes; the same
    // (src, hseq) on two nodes = one radio event, so the difference is their fleet-clock disagreement
    if (s_started) {
        static SyncRec sl[32];
        int si;
        {
            Lock lk;
            memcpy(sl, s_slog, sizeof(sl));
            si = s_slog_i;
        }
        j += "\"syncLog\":[";
        bool first = true;
        for (int k = 0; k < 32; ++k) {
            const SyncRec &x = sl[(si + k) % 32];
            if (!x.src) continue;
            if (!first) j += ',';
            first = false;
            j += '[';
            j += String(x.src);
            j += ',';
            j += String(x.hseq);
            j += ',';
            j += String((long long)x.fleet_us);
            j += ']';
        }
        j += "],";
    }
    // event log (model events, newest first)
    Event *ev = (Event *)malloc(sizeof(Event) * NEVENTS);
    int n = ev ? model_events(ev, NEVENTS) : 0;
    j += "\"ev\":[";
    for (int i = 0; i < n; ++i) {
        j += "{\"t\":";
        j += String((unsigned long)ev[i].t_ms);
        j += ',';
        jks(j, "m", ev[i].msg);
        jend(j, '}');
        if (i < n - 1) j += ',';
    }
    free(ev);
    j += "]}";
}
// fleet update status (this node as receiver; as origin with every member's state)
static void fota_last_json(String &j, uint32_t now)
{
    FotaLast c;
    {
        Lock lk;
        if (!flast_ok()) return;
        c = s_flast;
    }
#define s_flast c
    char sid[12];
    snprintf(sid, sizeof(sid), "%08lx", (unsigned long)s_flast.sid);
    j += "\"otaLast\":{";
    jks(j, "session", sid);
    jku(j, "ready", s_flast.ready);
    jku(j, "committed", s_flast.committed);
    jku(j, "chunks", s_flast.nch);
    j += "\"failed\":[";
    for (int i = 0; i < s_flast.nfail; ++i) {
        if (i) j += ',';
        j += '{';
        jku(j, "num", s_flast.fnum[i]);
        jks(j, "why", FL_NAME[s_flast.fwhy[i] % FL_N]);
        if (s_flast.fwhy[i] == FL_ERROR) jks(j, "err", FE_NAME[s_flast.ferr[i] % 8]);
        jku(j, "have", s_flast.fhave[i]);
        jend(j, '}');
    }
    j += "]},";
#undef s_flast
    (void)now;
}

static void fota_json(String &j, uint32_t now)
{
    j += "\"ota\":{\"rx\":{";
    jks(j, "state", FO_NAME[s_fr.state % 6]);
    jks(j, "err", FE_NAME[s_fr.err % 8]);
    jks(j, "detail", s_fr.msg);
    char sid[12];
    snprintf(sid, sizeof(sid), "%08lx", (unsigned long)s_fr.sid);
    jks(j, "session", sid);
    jku(j, "from", s_fr.origin);
    jku(j, "have", s_fr.have);
    jku(j, "chunks", s_fr.nch);
    jend(j, '}');
    j += ",\"origin\":{";
    static const char *const PH[] = {"idle", "begin", "sending", "query", "commit", "done", "failed", "relay"};
    jks(j, "phase", PH[s_ft.phase % 8]);
    jku(j, "target", s_ft.targeted ? (s_ft.relay_for ? s_ft.relay_for : s_ft.dst) : 0);
    jku(j, "via", s_ft.relay_for ? s_ft.dst : 0);
    jks(j, "msg", s_ft.msg);
    snprintf(sid, sizeof(sid), "%08lx", (unsigned long)s_ft.sid);
    jks(j, "session", sid);
    jku(j, "chunks", s_ft.nch);
    jku(j, "framesSent", s_ft.sent);
    jku(j, "round", s_ft.round);
    jku(j, "elapsedMs", s_ft.t_start ? now - s_ft.t_start : 0);
    j += "\"peers\":[";
    for (int i = 0; i < s_ft.npeer; ++i) {
        const FoPeer &q = s_ft.peer[i];
        j += '{';
        jku(j, "num", q.num);
        jks(j, "state", FO_NAME[q.state % 6]);
        jks(j, "err", FE_NAME[q.err % 8]);
        jku(j, "have", q.have);
        jku(j, "missing", q.missing);
        jku(j, "ageMs", q.t_ms ? now - q.t_ms : 0);
        jend(j, '}');
        if (i < s_ft.npeer - 1) j += ',';
    }
    j += "]},";
    fota_last_json(j, now);
    jend(j, '}');
}

void mesh_json_fota(String &j)
{
    j = "{";
    fota_json(j, now_ms());
    j += '}';
}

// ---- phase 6a ----
uint8_t mesh_access_aid(int32_t *restart_ms)
{
    if (restart_ms) {
        int64_t r = s_acc_reboot_us ? s_acc_reboot_us - esp_timer_get_time() : -1;
        *restart_ms = !s_acc_reboot_us ? -1 : r > 0 ? (int32_t)(r / 1000) : 0;
    }
    return s_acc.aid;
}

bool mesh_rotation_busy(void) { return s_started && (s_rk || s_kn); }

// ---- DMX / RDM (dmx.cpp, docs/DMX_RDM_INTERFACE.md): the master answers RDM for every fleet node ----
bool mesh_is_master(void) { return s_cfgd && s_claim; }

// a remote command is still being dispatched (DMX fire waits briefly so it does not evict one; approximate read)
// master: command bodies that still have undelivered targets (a third body evicts the oldest) and free
// dispatch slots (approximate reads from another task; DMX fire paces itself on them)
void mesh_cmd_load(int *bodies_busy, int *disp_free)
{
    bool b[2] = {false, false};
    int fr = 0;
    for (auto &d : s_md) {
        if (!d.used) fr++;
        else if (!d.acked && d.body < 2) b[d.body] = true;
    }
    *bodies_busy = (int)b[0] + (int)b[1];
    *disp_free = fr;
}

// DMX (master): a short list of the fleet nodes and one node's full record on demand (no big copies)
static uint32_t node_devid_of(uint8_t num)  // RDM device id: last 4 bytes of the birth serial (s_cfg under Lock)
{
    uint32_t d = 0;
    for (int k = 0; k < s_cfg.n && k < ROSTER_MAX; ++k)
        if (s_cfg.e[k].num == num) {
            const uint8_t *c = s_cfg.e[k].sn.chipid;
            d = (uint32_t)c[2] << 24 | (uint32_t)c[3] << 16 | (uint32_t)c[4] << 8 | c[5];
        }
    if (!d || d == 0xFFFFFFFFUL) d = 0x0F000000UL | num;  // serial unknown: stable per node number
    return d;
}

int mesh_node_list(MeshNodeBrief *out, int max)
{
    if (!s_cfgd || !s_claim || max <= 0) return 0;
    uint32_t now = millis();
    int n = 0;
    Lock lk;
    for (auto &x : s_fl) {
        if (!x.num || n >= max || num_removed(x.num, &s_cfg)) continue;
        MeshNodeBrief &o = out[n++];
        o.num = x.num;
        o.present = x.t_ms && (int32_t)(now - x.t_ms) < (int32_t)ALIVE_MS;
        o.status_ok = x.st_ms && (int32_t)(now - x.st_ms) < (int32_t)ALIVE_MS;  // a STATUS reached this master
        o.dmx_addr = x.ext ? x.s.dmx_addr : 0;
        o.devid = node_devid_of(x.num);
    }
    return n;
}

bool mesh_node_info(uint8_t num, MeshNodeInfo *o)
{
    if (!s_cfgd || !s_claim || !num) return false;
    uint32_t now = millis();
    Lock lk;
    for (auto &x : s_fl) {
        if (x.num != num || num_removed(x.num, &s_cfg)) continue;
        memset(o, 0, sizeof(*o));
        o->num = x.num;
        o->present = x.t_ms && (int32_t)(now - x.t_ms) < (int32_t)ALIVE_MS;
        o->state = x.s.state;
        o->flags = x.s.flags;
        o->temp = x.s.temp;
        o->vsys_mv = x.s.vsys_mv;
        o->vfire_mv = x.s.vfire_mv;
        o->dmx_addr = x.ext ? x.s.dmx_addr : 0;
        o->anom_n = x.s.anom_n;
        for (int i = 0; i < NCH; ++i) o->jcode[i] = x.ext ? (x.s.jcode[i / 2] >> (i & 1 ? 4 : 0)) & 0x0F : RJ_UNKNOWN;
        memcpy(o->name, x.s.name, sizeof(o->name));
        o->name[sizeof(o->name) - 1] = 0;
        memcpy(o->build, x.s.build, sizeof(o->build));
        o->build[sizeof(o->build) - 1] = 0;
        return true;
    }
    return false;
}

#endif  // OFW_SHOW

