// Black box: see bb.h and docs/FLEET_DESIGN.md sections 9a, 12c.
//
// Flash layout: the partition is a ring of 4 kB sectors. Records never cross a sector; a sector always starts
// with a record (it is erased when the writer enters it). The newest sector is the one whose first record has
// the highest seq; the oldest is the next valid one after it. A record that fails its CRC (power lost while
// it was written) ends that sector: the writer continues in the next sector.
// RAM ring (RTC memory, kept across resets): records waiting for the flash. It is only written here under a
// spinlock (any task); the flush (bb_service) copies records out under the lock and writes them with the
// flash mutex held, never while armed or arming (safety_nvs_begin).
#include <Arduino.h>
#include <string.h>
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "bb.h"
#include "build_info.h"
#include "safety.h"
#include "mesh.h"

static const uint32_t SEC = 4096;
static const uint32_t RTC_MAGIC_BB = 0x42424F58;  // "BBOX"
static const size_t RING = 4096;
static const uint32_t LINK_LIVE_FILL = RING / 2;  // link samples while live only while the ring is half empty
static const int RING_MAX_RECS = RING / 16 + 2;   // records are >= 16 bytes: bound for every walk of the ring

struct BbRtc {
    uint32_t magic;
    uint32_t head, tail;  // byte offsets: head = next write, tail = next flush; head == tail: empty
    uint32_t next_seq;
    uint32_t dropped;
    uint8_t buf[RING];
};
static RTC_NOINIT_ATTR BbRtc s_r;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_fmtx = nullptr;  // flash ring state (flush, read)

static const esp_partition_t *s_part = nullptr;
static uint32_t s_nsec = 0;
static uint32_t s_first[128];     // seq of the first record per sector, 0 = sector empty / invalid
static uint32_t s_wsec = 0, s_woff = SEC;  // write position (s_woff == SEC: open the next sector first)
static uint32_t s_flushed = 0, s_flush_bytes = 0, s_erases = 0, s_flash_err = 0, s_flush_us_max = 0;
static uint32_t s_last_flush_ms = 0, s_boot_recovered = 0;
static bool s_ok = false;
static volatile bool s_ring_ready = false;  // bb_init checked the RTC ring (records before that are lost)

static uint16_t crc_of(const uint8_t *r, size_t len) { return esp_rom_crc16_le(0, r + 4, len - 4); }

bool bb_valid(const uint8_t *r, size_t avail)
{
    if (avail < sizeof(BbHdr)) return false;
    const BbHdr *h = (const BbHdr *)r;
    if (h->len < sizeof(BbHdr) || h->len > BB_REC_MAX || (h->len & 3) || h->len > avail || !h->type || h->type > BB_ERA)
        return false;
    // the smallest payload each type is written with (records from other nodes are read with these offsets)
    static const uint8_t MINP[] = {0, 28, 2, 28, 1, 16, 16, 8, 4, 8};
    if (h->len - sizeof(BbHdr) < MINP[h->type]) return false;
    return crc_of(r, h->len) == h->crc;
}

// ---- RAM ring (caller holds s_mux) ----
static uint32_t ring_used(void) { return (s_r.head + RING - s_r.tail) % RING; }

static bool ring_put(const uint8_t *rec, size_t len)
{
    // a record is contiguous: at the end of the buffer a pad byte (len 0) sends the reader to offset 0
    uint32_t free_b = RING - 1 - ring_used();
    uint32_t to_end = RING - s_r.head;
    uint32_t need = len + (to_end < len ? to_end : 0);
    if (need > free_b) return false;
    if (to_end < len) {
        s_r.buf[s_r.head] = 0;
        s_r.head = 0;
    }
    memcpy(s_r.buf + s_r.head, rec, len);
    s_r.head = (s_r.head + len) % RING;
    return true;
}

// next record at the tail (copied out); false = empty. pop: advance the tail.
static bool ring_peek(uint8_t *out, size_t *len, uint32_t *at)
{
    uint32_t t = s_r.tail;
    for (int guard = 0; guard < 2 && t != s_r.head; ++guard) {
        uint8_t l = s_r.buf[t];
        if (l == 0 || RING - t < sizeof(BbHdr)) {  // pad: wrap
            t = 0;
            continue;
        }
        if (l > BB_REC_MAX || RING - t < l || !bb_valid(s_r.buf + t, l)) return false;
        memcpy(out, s_r.buf + t, l);
        *len = l;
        *at = t;
        return true;
    }
    return false;
}

static void ring_check_after_reset(void)
{
    // the ring survives a reset (RTC memory) but not a power loss: check it record by record
    bool ok = s_r.magic == RTC_MAGIC_BB && s_r.head < RING && s_r.tail < RING;
    uint32_t n = 0;
    if (ok) {
        uint32_t t = s_r.tail;
        for (int guard = 0; guard < RING_MAX_RECS && t != s_r.head; ++guard) {
            uint8_t l = s_r.buf[t];
            if (l == 0 || RING - t < sizeof(BbHdr)) {
                t = 0;
                continue;
            }
            if (!bb_valid(s_r.buf + t, RING - t)) {
                ok = false;
                break;
            }
            t = (t + l) % RING;
            n++;
        }
        if (t != s_r.head) ok = false;
    }
    if (!ok) {
        uint32_t seq = s_r.magic == RTC_MAGIC_BB ? s_r.next_seq : 0;
        memset(&s_r, 0, sizeof(s_r));
        s_r.magic = RTC_MAGIC_BB;
        s_r.next_seq = seq;
        n = 0;
    }
    s_boot_recovered = n;
}

// ---- record building ----
static void add(uint8_t type, const void *payload, size_t plen)
{
    if (!s_ring_ready) return;
    uint8_t rec[BB_REC_MAX];
    if (plen > BB_REC_MAX - sizeof(BbHdr)) plen = BB_REC_MAX - sizeof(BbHdr);
    size_t len = (sizeof(BbHdr) + plen + 3) & ~3u;
    memset(rec, 0, len);
    BbHdr *h = (BbHdr *)rec;
    h->len = (uint8_t)len;
    h->type = type;
    h->up_ms = millis();
    int32_t fm;
    h->fleet_ms = mesh_fleet_ms(&fm) ? fm : INT32_MIN;
    memcpy(rec + sizeof(BbHdr), payload, plen);
    portENTER_CRITICAL(&s_mux);
    h->seq = ++s_r.next_seq;
    h->crc = crc_of(rec, len);
    if (!ring_put(rec, len)) s_r.dropped++;
    portEXIT_CRITICAL(&s_mux);
}

static uint8_t cat_of(const char *m)
{
    auto pre = [&](const char *p) { return !strncmp(m, p, strlen(p)); };
    auto has = [&](const char *p) { return strstr(m, p) != nullptr; };
    if (pre("DISARMED")) return BC_DISARM;
    if (pre("STOP") || has("STOP")) return BC_STOP;
    if (pre("ARM") || pre("arm ") || pre("BOOT press") || has("arming")) return BC_ARM;
    if (pre("fire ") || pre("cue ") || pre("sequence") || pre("cue list")) return BC_FIRE;
    if (pre("self-test") || pre("boot checks")) return BC_SELFTEST;
    if (has("battery")) return BC_BATT;
    if (pre("FAULT") || pre("ERROR") || has("FAULT")) return BC_FAULT;
    if (has("firmware") || has("fleet update")) return BC_OTA;
    if (pre("mesh") || pre("fleet") || has("join") || has("remov") || has("key rotation")) return BC_FLEET;
    if (pre("web") || pre("setup")) return BC_WEB;
    if (pre("CH") && m[2] >= '0' && m[2] <= '9') return BC_CONT;
    return BC_OTHER;
}

void bb_event(const char *msg)
{
    if (!strncmp(msg, "FIRE CH", 7)) return;  // logged as a PULSE record
    uint8_t p[1 + 80];
    size_t l = strnlen(msg, 80);
    p[0] = cat_of(msg);
    memcpy(p + 1, msg, l);
    add(BB_EVENT, p, 1 + l);
}

struct PulseP {
    uint8_t ch, res;
    uint16_t pulse_10us, vbefore_mv, vmin_mv;
    char src[8];
    char why[20];
} __attribute__((packed));

void bb_pulse(uint8_t ch, uint8_t res, uint32_t pulse_us, float v_before, float v_min, const char *src, const char *why)
{
    PulseP p = {};
    p.ch = ch;
    p.res = res;
    p.pulse_10us = (uint16_t)(pulse_us / 10 > 65535 ? 65535 : pulse_us / 10);
    p.vbefore_mv = (uint16_t)(v_before > 0 && v_before < 60 ? v_before * 1000 : 0);
    p.vmin_mv = (uint16_t)(v_min > 0 && v_min < 60 ? v_min * 1000 : 0);
    strncpy(p.src, src ? src : "", sizeof(p.src) - 1);
    strncpy(p.why, why ? why : "", sizeof(p.why) - 1);
    add(BB_PULSE, &p, sizeof(p));
}

void bb_stop(const char *who)
{
    char p[32] = {};
    strncpy(p, who ? who : "", sizeof(p) - 1);
    add(BB_STOP, p, strnlen(p, sizeof(p)) + 1);
}

void bb_cont(uint8_t when, const uint8_t cls[NCH])
{
    uint8_t p[4 + NCH / 2] = {};
    p[0] = when;
    for (int i = 0; i < NCH; ++i) {
        p[4 + i / 2] |= (cls[i] & 0xF) << ((i & 1) * 4);
        if (cls[i] == 2) p[1]++;                                       // C_MATCH: plug + continuity OK
        if (cls[i] == 1 || cls[i] == 2 || cls[i] == 3) p[2]++;        // any plug
    }
    add(BB_CONT, p, sizeof(p));
}

struct LinkP {
    uint8_t master, synced, n, rsv;
    int32_t resid_us;
    uint16_t rtt_us, vrest_mv;
    int8_t temp;
    uint8_t rsv2[3];
    BbLinkN e[BB_LINK_MAXN];
} __attribute__((packed));

void bb_link(uint8_t master, uint8_t synced, int32_t resid_us, uint16_t rtt_us, uint16_t vrest_mv, int8_t temp,
             const BbLinkN *n, int cnt, bool live)
{
    if (live) {  // while live the RAM ring must keep room for the pulses and events
        portENTER_CRITICAL(&s_mux);
        uint32_t u = ring_used();
        portEXIT_CRITICAL(&s_mux);
        if (u > LINK_LIVE_FILL) return;
    }
    LinkP p = {};
    p.master = master;
    p.synced = synced;
    p.resid_us = resid_us;
    p.rtt_us = rtt_us;
    p.vrest_mv = vrest_mv;
    p.temp = temp;
    if (cnt > BB_LINK_MAXN) cnt = BB_LINK_MAXN;
    p.n = (uint8_t)cnt;
    memcpy(p.e, n, cnt * sizeof(BbLinkN));
    add(BB_LINK, &p, offsetof(LinkP, e) + cnt * sizeof(BbLinkN));
}

void bb_master(uint8_t master, uint8_t prev, uint32_t epoch, const char *why)
{
    uint8_t p[8 + 60] = {};
    p[0] = master;
    p[1] = prev;
    memcpy(p + 4, &epoch, 4);
    size_t l = strnlen(why ? why : "", 60);
    if (l) memcpy(p + 8, why, l);
    add(BB_MASTER, p, 8 + l);
}

void bb_alarm(bool on, uint8_t node, uint16_t id, const char *text)
{
    uint8_t p[4 + 72] = {};
    p[0] = on;
    p[1] = node;
    memcpy(p + 2, &id, 2);
    size_t l = strnlen(text ? text : "", 72);
    if (l) memcpy(p + 4, text, l);
    add(BB_ALARM, p, 4 + l);
}

void bb_era(uint32_t era, uint32_t fsec)
{
    uint32_t p[2] = {era, fsec};
    add(BB_ERA, p, sizeof(p));
}

struct BootP {
    uint32_t mesh_boot;
    uint8_t reason, slot, num, rsv;
    char build[12];
    uint32_t recovered, dropped;
} __attribute__((packed));

void bb_boot_record(uint32_t mesh_boot, uint8_t node_num)
{
    BootP p = {};
    p.mesh_boot = mesh_boot;
    p.reason = (uint8_t)esp_reset_reason();
    const esp_partition_t *rp = esp_ota_get_running_partition();
    p.slot = rp && rp->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? 1 : 0;
    p.num = node_num;
    memcpy(p.build, OFW_BUILD_HASH, strnlen(OFW_BUILD_HASH, sizeof(p.build)));
    p.recovered = s_boot_recovered;
    portENTER_CRITICAL(&s_mux);
    p.dropped = s_r.dropped;
    portEXIT_CRITICAL(&s_mux);
    add(BB_BOOT, &p, sizeof(p));
}

// ---- flash ring ----
static bool sec_first(uint32_t s, uint32_t *seq)
{
    uint8_t r[BB_REC_MAX];
    if (esp_partition_read(s_part, s * SEC, r, sizeof(BbHdr)) != ESP_OK) return false;
    uint8_t l = r[0];
    if (l < sizeof(BbHdr) || l > BB_REC_MAX || (l & 3)) return false;
    if (esp_partition_read(s_part, s * SEC, r, l) != ESP_OK || !bb_valid(r, l)) return false;
    *seq = ((BbHdr *)r)->seq;
    return true;
}

void bb_init(void)
{
    ring_check_after_reset();
    s_ring_ready = true;
    s_fmtx = xSemaphoreCreateMutex();
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x99, "blackbox");
    if (!s_part || s_part->size < 8 * SEC) return;
    s_nsec = s_part->size / SEC;
    if (s_nsec > 128) s_nsec = 128;
    uint32_t best = 0, maxseq = 0;
    bool any = false;
    for (uint32_t s = 0; s < s_nsec; ++s) {
        uint32_t q = 0;
        s_first[s] = sec_first(s, &q) ? q : 0;
        if (s_first[s] && (!any || q > maxseq)) {
            maxseq = q;
            best = s;
            any = true;
        }
    }
    if (any) {
        // walk the newest sector to its end
        uint32_t off = 0, last = maxseq;
        uint8_t r[BB_REC_MAX];
        while (off + sizeof(BbHdr) <= SEC) {
            if (esp_partition_read(s_part, best * SEC + off, r, sizeof(BbHdr)) != ESP_OK) break;
            uint8_t l = r[0];
            if (l == 0xFF) break;
            if (l < sizeof(BbHdr) || l > BB_REC_MAX || (l & 3) || off + l > SEC ||
                esp_partition_read(s_part, best * SEC + off, r, l) != ESP_OK || !bb_valid(r, l)) {
                off = SEC;  // damaged tail: continue in the next sector
                break;
            }
            last = ((BbHdr *)r)->seq;
            off += l;
        }
        // the rest of the sector must still be erased (a write cut by a power loss can leave programmed bytes
        // behind an 0xFF length byte): else continue in the next sector
        for (uint32_t o = off; o < SEC && o < off + BB_REC_MAX; o += 16) {
            uint8_t z[16];
            if (esp_partition_read(s_part, best * SEC + o, z, sizeof(z)) != ESP_OK) break;
            bool ff = true;
            for (uint8_t c : z) ff &= c == 0xFF;
            if (!ff) {
                off = SEC;
                break;
            }
        }
        s_wsec = best;
        s_woff = off;
        if (last > s_r.next_seq) s_r.next_seq = last;  // seq continues (the RTC ring may be ahead already)
        // records of the RTC ring that reached the flash before the reset (written, tail not yet moved): drop them,
        // else they would be written twice
        portENTER_CRITICAL(&s_mux);
        uint32_t dup = 0;
        for (int guard = 0; guard < RING_MAX_RECS && s_r.tail != s_r.head; ++guard) {
            uint8_t l = s_r.buf[s_r.tail];
            if (l == 0 || RING - s_r.tail < sizeof(BbHdr)) {
                s_r.tail = 0;
                continue;
            }
            if (((const BbHdr *)(s_r.buf + s_r.tail))->seq > last) break;
            s_r.tail = (s_r.tail + l) % RING;
            dup++;
        }
        portEXIT_CRITICAL(&s_mux);
        s_boot_recovered = s_boot_recovered > dup ? s_boot_recovered - dup : 0;
    } else {
        s_wsec = s_nsec - 1;  // nothing valid: the first write opens (erases) sector 0
        s_woff = SEC;
    }
    s_ok = true;
}

// write one record (caller holds s_fmtx and safety_nvs_begin)
static bool flash_put(const uint8_t *rec, size_t len)
{
    if (s_woff + len > SEC) {
        uint32_t ns = (s_wsec + 1) % s_nsec;
        if (esp_partition_erase_range(s_part, ns * SEC, SEC) != ESP_OK) {
            s_flash_err++;
            return false;
        }
        s_erases++;
        s_first[ns] = 0;
        s_wsec = ns;
        s_woff = 0;
    }
    if (esp_partition_write(s_part, s_wsec * SEC + s_woff, rec, len) != ESP_OK) {
        s_flash_err++;
        s_woff = SEC;  // do not write behind a failed record
        return false;
    }
    if (!s_woff) s_first[s_wsec] = ((const BbHdr *)rec)->seq;
    s_woff += len;
    return true;
}

void bb_service(void)
{
    if (!s_ok) return;
    portENTER_CRITICAL(&s_mux);
    bool empty = s_r.head == s_r.tail;
    portEXIT_CRITICAL(&s_mux);
    uint32_t now = millis();
    if (empty || now - s_last_flush_ms < 1500) return;
    // armed, arming or an arm request waiting for BOOT: the records wait in RTC memory (a flush must not
    // collide with the arming sequence, which refuses while NVS / flash is busy)
    if (safety_live_flags() & (LIVE_ARMED | LIVE_ARMING | LIVE_PENDING)) return;
    // ... nor while any node of the fleet is live: an erase stalls this node's CPU (relay, STOP flood)
    if (mesh_fleet_live_now()) return;
    if (!safety_nvs_begin()) return;
    s_last_flush_ms = now;
    int64_t t0 = esp_timer_get_time();
    xSemaphoreTake(s_fmtx, portMAX_DELAY);
    for (int k = 0; k < 8; ++k) {  // at most 8 records per call (the mesh task must keep its pace)
        uint8_t rec[BB_REC_MAX];
        size_t len = 0;
        uint32_t at = 0;
        portENTER_CRITICAL(&s_mux);
        bool have = ring_peek(rec, &len, &at);
        if (!have && s_r.head != s_r.tail) {  // damaged ring: drop it
            s_r.tail = s_r.head;
            s_r.dropped++;
        }
        portEXIT_CRITICAL(&s_mux);
        if (!have) break;
        bool ok = flash_put(rec, len);
        portENTER_CRITICAL(&s_mux);
        if (ok) s_r.tail = (at + len) % RING;
        portEXIT_CRITICAL(&s_mux);
        if (!ok) break;
        s_flushed++;
        s_flush_bytes += len;
    }
    xSemaphoreGive(s_fmtx);
    safety_nvs_end();
    uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
    if (dt > s_flush_us_max) s_flush_us_max = dt;
}

uint32_t bb_last_seq(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t q = s_r.next_seq;
    portEXIT_CRITICAL(&s_mux);
    return q;
}

#if OFW_SHOW
size_t bb_read(uint32_t from, uint8_t *out, size_t max, uint32_t *next)
{
    *next = 0;
    if (!s_ok) return 0;
    size_t o = 0;
    bool full = false;
    xSemaphoreTake(s_fmtx, portMAX_DELAY);
    // the sector to start in: the last one (ring order from the oldest) whose first seq <= from
    uint32_t oldest = (s_wsec + 1) % s_nsec, start = s_nsec;
    for (uint32_t k = 0; k < s_nsec; ++k) {
        uint32_t s = (oldest + k) % s_nsec;
        if (!s_first[s]) continue;
        if (start == s_nsec || s_first[s] <= from) start = s;
        if (s_first[s] > from) break;
    }
    uint32_t last_flash = 0;
    if (start < s_nsec) {
        for (uint32_t k = 0; k < s_nsec && !full; ++k) {
            uint32_t s = (start + k) % s_nsec;
            if (!s_first[s] && s != s_wsec) continue;
            uint32_t off = 0, end = s == s_wsec ? s_woff : SEC;
            while (off + sizeof(BbHdr) <= end) {
                uint8_t r[BB_REC_MAX];
                if (esp_partition_read(s_part, s * SEC + off, r, sizeof(BbHdr)) != ESP_OK) break;
                uint8_t l = r[0];
                if (l == 0xFF || l < sizeof(BbHdr) || l > BB_REC_MAX || (l & 3) || off + l > end) break;
                if (esp_partition_read(s_part, s * SEC + off, r, l) != ESP_OK || !bb_valid(r, l)) break;
                uint32_t q = ((BbHdr *)r)->seq;
                last_flash = q;
                if (q >= from) {
                    if (o + l > max) {
                        *next = q;
                        full = true;
                        break;
                    }
                    memcpy(out + o, r, l);
                    o += l;
                }
                off += l;
            }
            if (s == s_wsec) break;
        }
    }
    if (full) {
        xSemaphoreGive(s_fmtx);
        return o;
    }
    // then the records still in the RAM ring (newer than everything in flash; the flash mutex is still held,
    // so no flush moves records between the two parts meanwhile)
    portENTER_CRITICAL(&s_mux);
    uint32_t t = s_r.tail;
    for (int guard = 0; guard < RING_MAX_RECS && t != s_r.head; ++guard) {
        uint8_t l = s_r.buf[t];
        if (l == 0 || RING - t < sizeof(BbHdr)) {
            t = 0;
            continue;
        }
        if (l > BB_REC_MAX || RING - t < l) break;
        uint32_t q = ((BbHdr *)(s_r.buf + t))->seq;
        if (q >= from && q > last_flash) {
            if (o + l > max) {
                *next = q;
                break;
            }
            memcpy(out + o, s_r.buf + t, l);
            o += l;
        }
        t = (t + l) % RING;
    }
    portEXIT_CRITICAL(&s_mux);
    xSemaphoreGive(s_fmtx);
    return o;
}

static void jstr(String &j, const char *s, size_t max)
{
    j += '"';
    for (size_t i = 0; i < max && s[i]; ++i) {
        char c = s[i];
        if (c == '"' || c == '\\') j += '\\';
        j += (uint8_t)c < 0x20 ? ' ' : c;
    }
    j += '"';
}

static const char *const TN[] = {"", "boot", "event", "pulse", "stop", "cont", "link", "master", "alarm", "era"};
static const char *const CN[] = {"other", "arm", "disarm", "stop", "fire", "selftest", "battery", "fault", "fleet", "ota", "web", "continuity"};
static const char *const FRN[] = {"", "ok", "ok-bridge", "aborted", "error"};

void bb_rec_json(String &j, const uint8_t *rec)
{
    const BbHdr *h = (const BbHdr *)rec;
    const uint8_t *p = rec + sizeof(BbHdr);
    size_t pl = h->len - sizeof(BbHdr);
    j += "{\"s\":";
    j += String((unsigned long)h->seq);
    j += ",\"u\":";
    j += String((unsigned long)h->up_ms);
    j += ",\"f\":";
    j += h->fleet_ms == INT32_MIN ? String("null") : String((long)h->fleet_ms);
    j += ",\"k\":\"";
    j += TN[h->type <= BB_ERA ? h->type : 0];
    j += '"';
    switch (h->type) {
        case BB_BOOT: {
            BootP b = {};
            memcpy(&b, p, pl < sizeof(b) ? pl : sizeof(b));
            j += ",\"boot\":" + String((unsigned long)b.mesh_boot) + ",\"reason\":" + String(b.reason) + ",\"slot\":" +
                 String(b.slot) + ",\"num\":" + String(b.num) + ",\"recovered\":" + String((unsigned long)b.recovered) +
                 ",\"dropped\":" + String((unsigned long)b.dropped) + ",\"build\":";
            jstr(j, b.build, sizeof(b.build));
            break;
        }
        case BB_EVENT:
            j += ",\"c\":\"";
            j += CN[p[0] <= BC_CONT ? p[0] : 0];
            j += "\",\"m\":";
            jstr(j, (const char *)p + 1, pl - 1);
            break;
        case BB_PULSE: {
            PulseP q = {};
            memcpy(&q, p, pl < sizeof(q) ? pl : sizeof(q));
            j += ",\"ch\":" + String(q.ch + 1) + ",\"res\":\"" + FRN[q.res <= 4 ? q.res : 0] + "\",\"ms\":" +
                 String(q.pulse_10us / 100.0f, 2) + ",\"vBefore\":" + String(q.vbefore_mv / 1000.0f, 2) + ",\"vMin\":" +
                 String(q.vmin_mv / 1000.0f, 2) + ",\"sag\":" +
                 String(q.vbefore_mv > q.vmin_mv ? (q.vbefore_mv - q.vmin_mv) / 1000.0f : 0.0f, 2) + ",\"src\":";
            jstr(j, q.src, sizeof(q.src));
            j += ",\"why\":";
            jstr(j, q.why, sizeof(q.why));
            break;
        }
        case BB_STOP:
            j += ",\"who\":";
            jstr(j, (const char *)p, pl);
            break;
        case BB_CONT: {
            static const char *const W[] = {"scan", "armed", "after disarm"};
            static const char CC[] = "?SOonx";  // unknown, Short, Ok (match), open, no plug
            j += ",\"when\":\"";
            j += W[p[0] < 3 ? p[0] : 0];
            j += "\",\"ok\":" + String(p[1]) + ",\"plugged\":" + String(p[2]) + ",\"cls\":\"";
            for (int i = 0; i < NCH; ++i) {
                uint8_t c = (p[4 + i / 2] >> ((i & 1) * 4)) & 0xF;
                j += CC[c < 5 ? c : 0];
            }
            j += '"';
            break;
        }
        case BB_LINK: {
            LinkP q = {};
            memcpy(&q, p, pl < sizeof(q) ? pl : sizeof(q));
            j += ",\"master\":" + String(q.master) + ",\"synced\":" + String(q.synced) + ",\"residUs\":" +
                 (q.resid_us == INT32_MIN ? String("null") : String((long)q.resid_us)) + ",\"rttUs\":" + String(q.rtt_us) +
                 ",\"vRest\":" + String(q.vrest_mv / 1000.0f, 2) + ",\"temp\":" +
                 (q.temp == -128 ? String("null") : String(q.temp)) + ",\"n\":[";
            for (int i = 0; i < q.n && i < BB_LINK_MAXN; ++i) {
                if (i) j += ',';
                j += "[" + String(q.e[i].num) + "," + String(q.e[i].dr_in) + "," + String(q.e[i].dr_out) + "," +
                     String(q.e[i].rssi) + "]";
            }
            j += ']';
            break;
        }
        case BB_MASTER: {
            uint32_t ep;
            memcpy(&ep, p + 4, 4);
            j += ",\"master\":" + String(p[0]) + ",\"prev\":" + String(p[1]) + ",\"epoch\":" + String((unsigned long)ep) +
                 ",\"why\":";
            jstr(j, (const char *)p + 8, pl - 8);
            break;
        }
        case BB_ALARM: {
            uint16_t id;
            memcpy(&id, p + 2, 2);
            j += ",\"on\":" + String(p[0]) + ",\"node\":" + String(p[1]) + ",\"id\":" + String(id) + ",\"m\":";
            jstr(j, (const char *)p + 4, pl - 4);
            break;
        }
        case BB_ERA: {
            uint32_t e[2];
            memcpy(e, p, 8);
            char hx[12];
            snprintf(hx, sizeof(hx), "%08lx", (unsigned long)e[0]);
            j += ",\"era\":\"";
            j += hx;
            j += "\",\"fleetS\":" + String((unsigned long)e[1]);
            break;
        }
        default: break;
    }
    j += '}';
}

void bb_json_info(String &j)
{
    uint32_t first = 0, used = 0;
    if (s_ok) {
        xSemaphoreTake(s_fmtx, portMAX_DELAY);
        uint32_t oldest = (s_wsec + 1) % s_nsec;
        for (uint32_t k = 0; k < s_nsec; ++k) {
            uint32_t s = (oldest + k) % s_nsec;
            if (s_first[s]) {
                if (!first) first = s_first[s];
                used++;
            }
        }
        xSemaphoreGive(s_fmtx);
    }
    portENTER_CRITICAL(&s_mux);
    uint32_t last = s_r.next_seq, pend = ring_used(), drop = s_r.dropped;
    portEXIT_CRITICAL(&s_mux);
    j += "\"bb\":{\"ok\":" + String(s_ok ? 1 : 0) + ",\"first\":" + String((unsigned long)first) + ",\"last\":" +
         String((unsigned long)last) + ",\"sectorsUsed\":" + String((unsigned long)used) + ",\"sectors\":" +
         String((unsigned long)s_nsec) + ",\"pendingBytes\":" + String((unsigned long)pend) + ",\"ringBytes\":" +
         String((unsigned long)RING) + ",\"dropped\":" + String((unsigned long)drop) + ",\"flushed\":" +
         String((unsigned long)s_flushed) + ",\"flushBytes\":" + String((unsigned long)s_flush_bytes) + ",\"erases\":" +
         String((unsigned long)s_erases) + ",\"flashErrors\":" + String((unsigned long)s_flash_err) + ",\"flushUsMax\":" +
         String((unsigned long)s_flush_us_max) + ",\"recoveredAtBoot\":" + String((unsigned long)s_boot_recovered) + "}";
}
#endif
