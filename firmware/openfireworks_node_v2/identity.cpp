// Identity + settings in NVS. Birth serial and PBKDF2 admin hash ported from the v1 node's security
// layer; fleet identity, setup and factory reset per docs/FLEET_DESIGN.md (phase 1: fleet of one).
// English only, no product name in any SSID.
//
// NVS namespace "ofw": serial (forever), tlscert/tlskey (net.cpp, kept over a factory reset),
// pwsalt/pwhash (admin), fleet (FleetIdentity), settings. "appw" is the pre-fleet AP password (removed).
#include <Arduino.h>
#include <Preferences.h>
#include "identity.h"
#include "olog.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/md.h"
#include "mbedtls/hkdf.h"
#include "bootloader_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const uint32_t PBKDF2_ITERS = 20000;  // ~0.5 s on the C3 per login [tune on the bench]
static Preferences s_prefs;
// s_prefs is shared by the httpd task (setup, password change) and the safety task (USB commands,
// factory reset): every begin..end block runs under this mutex. PBKDF2 runs outside it.
static SemaphoreHandle_t s_nvs_mtx = nullptr;
struct NvsLock {
    NvsLock() { if (s_nvs_mtx) xSemaphoreTake(s_nvs_mtx, portMAX_DELAY); }
    ~NvsLock() { if (s_nvs_mtx) xSemaphoreGive(s_nvs_mtx); }
};
static DeviceSerial s_sn;
static char s_sn_str[48];
static char s_name[16];        // node-XXXX
static char s_setup_ssid[24];  // node-XXXX-setup
static uint8_t s_salt[16], s_hash[32];
static bool s_pw_set = false;
static FleetIdentity s_fleet;
static bool s_fleet_ok = false;
static Settings s_set;
struct RosterStore {  // NVS "roster"
    uint8_t next_num;
    uint8_t n;
    RosterEntry e[ROSTER_MAX];
} __attribute__((packed));
static RosterStore s_roster;
static const uint8_t FLEET_VER = 1;
// WiFi password charset: no 0/O/1/l/I (read from a screen, typed on a phone)
static const char WIFI_CS[] = "abcdefghijkmnpqrstuvwxyz23456789";

static bool fkey_load(uint8_t *kv, uint8_t secret[32]);  // (phase 4 section below)

void id_random_bytes(uint8_t *b, size_t n) { esp_fill_random(b, n); }

void id_to_hex(const uint8_t *b, size_t n, char *out)
{
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = H[b[i] >> 4];
        out[2 * i + 1] = H[b[i] & 15];
    }
    out[2 * n] = 0;
}

bool id_ct_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; ++i) d |= a[i] ^ b[i];
    return d == 0;
}

static void b32(uint64_t v, char *out)
{
    static const char A[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    char t[16];
    int n = 0;
    if (!v) {
        strcpy(out, "0");
        return;
    }
    while (v) {
        t[n++] = A[v & 31];
        v >>= 5;
    }
    for (int i = 0; i < n; ++i) out[i] = t[n - 1 - i];
    out[n] = 0;
}

static void sn_format(void)
{
    char ts[16], ms[16];
    uint64_t mac = 0;
    for (int i = 0; i < 6; ++i) mac = (mac << 8) | s_sn.chipid[i];
    b32(s_sn.birth_ms, ts);
    b32(mac, ms);
    snprintf(s_sn_str, sizeof(s_sn_str), "OF%u-%s-%s-%08lX", s_sn.ver, ts, ms, (unsigned long)s_sn.rnd);
}

static void rand_str(char *out, int n, const char *cs)
{
    size_t m = strlen(cs);
    for (int i = 0; i < n; ++i) out[i] = cs[esp_random() % m];
    out[n] = 0;
}

static void pbkdf2(const char *pw, const uint8_t *salt, uint8_t out[32])
{
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const uint8_t *)pw, strlen(pw), salt, 16, PBKDF2_ITERS, 32, out);
}

// Salt and hash change together under the lock (the mesh task reads them for the replicated config: a
// half-updated pair, new salt with the old hash, once replicated a password that matched nothing).
// Configured: the config version goes up in the same step, so the fleet adopts the new hash.
bool id_pw_set(const char *pw)
{
    if (strlen(pw) > 64) return false;
    uint8_t salt[16], hash[32];
    id_random_bytes(salt, 16);
    pbkdf2(pw, salt, hash);  // ~0.5 s, outside the lock
    NvsLock lk;
    memcpy(s_salt, salt, 16);
    memcpy(s_hash, hash, 32);
    bool bump = id_configured();
    if (bump) {
        s_fleet.cfg_ver++;
        s_fleet.rsv++;  // FleetIdentity.rsv = password version (pw_ver of the replicated config)
    }
    s_pw_set = true;
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("pwsalt", s_salt, 16);
    s_prefs.putBytes("pwhash", s_hash, 32);
    if (bump) s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));
    s_prefs.end();
    memset(hash, 0, sizeof(hash));
    return true;
}

static bool printable(const char *s);

// empty admin password: cached per hash (one PBKDF2 of "" after a change, in the caller's task)
static uint8_t s_empty_for[32];
static int8_t s_empty = -1;  // -1 unknown, 0 no, 1 yes
bool id_pw_is_empty(void)
{
    uint8_t salt[16], want[32];
    {
        NvsLock lk;
        if (!s_pw_set) return false;
        memcpy(salt, s_salt, 16);
        memcpy(want, s_hash, 32);
        if (s_empty >= 0 && !memcmp(s_empty_for, want, 32)) return s_empty == 1;
    }
    uint8_t h[32];
    pbkdf2("", salt, h);
    bool e = id_ct_eq(h, want, 32);
    NvsLock lk;
    memcpy(s_empty_for, want, 32);
    s_empty = e ? 1 : 0;
    return e;
}

bool id_ap_set(const char *ssid, const char *pass)
{
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (!id_configured() || sl < 1 || sl >= sizeof(s_fleet.ap_ssid) || pl < 8 || pl >= sizeof(s_fleet.ap_pass)) return false;
    if (!printable(ssid) || !printable(pass)) return false;
    NvsLock lk;
    memset(s_fleet.ap_ssid, 0, sizeof(s_fleet.ap_ssid));
    memcpy(s_fleet.ap_ssid, ssid, sl);
    memset(s_fleet.ap_pass, 0, sizeof(s_fleet.ap_pass));
    memcpy(s_fleet.ap_pass, pass, pl);
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));
    s_prefs.end();
    return true;
}

bool id_pw_verify(const char *pw)
{
    if (!s_pw_set) return false;
    uint8_t salt[16], want[32], h[32];
    {
        NvsLock lk;
        memcpy(salt, s_salt, 16);
        memcpy(want, s_hash, 32);
    }
    pbkdf2(pw, salt, h);
    return id_ct_eq(h, want, 32);
}

bool id_pw_reset_random(void)
{
    if (!id_configured()) return false;  // unconfigured: the setup page sets the password
    char pw[17];
    rand_str(pw, 16, "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789");
    bool ok = id_pw_set(pw);
    if (ok)
        olog("\n================ NEW WEB ADMIN PASSWORD (shown once) ================\n   %s\n"
             "   Record it now. Only a salted PBKDF2 hash is kept.\n\n",
             pw);
    memset(pw, 0, sizeof(pw));
    return ok;
}

static void settings_default(void)
{
    memset(&s_set, 0, sizeof(s_set));
    s_set.arm_button = 0;  // owner 2026-12-07: BOOT is not reachable in the enclosure; the admin login is enough
    s_set.pulse_ms10 = 80;  // 8 ms default (valid under both pulse clamps)
    strcpy(s_set.name, "node");
}

// New fleet identity (this node creates the fleet and takes number 1). Not stored here.
static void fleet_create(FleetIdentity *f)
{
    memset(f, 0, sizeof(*f));
    f->ver = FLEET_VER;
    f->node_num = 1;
    do {
        f->fleet_id = esp_random();
    } while (f->fleet_id == 0);
    f->cfg_ver = 1;
    id_random_bytes(f->secret, sizeof(f->secret));
    snprintf(f->ap_ssid, sizeof(f->ap_ssid), "nodes-%04X", (unsigned)(f->fleet_id & 0xFFFF));
    rand_str(f->ap_pass, 12, WIFI_CS);
}

static void fleet_store(void)
{
    s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));
    s_prefs.remove("appw");  // pre-fleet AP password
}

static bool fleet_valid(const FleetIdentity *f)
{
    return f->ver == FLEET_VER && f->fleet_id != 0 && f->node_num >= 1 && f->node_num <= 99 &&
           memchr(f->ap_ssid, 0, sizeof(f->ap_ssid)) && memchr(f->ap_pass, 0, sizeof(f->ap_pass)) &&
           strlen(f->ap_pass) >= 8 && memchr(f->hs_ssid, 0, sizeof(f->hs_ssid)) &&
           memchr(f->hs_pass, 0, sizeof(f->hs_pass));
}

static bool printable(const char *s)
{
    for (; *s; ++s)
        if ((uint8_t)*s < 0x20 || *s == 0x7F) return false;
    return true;
}

// Roster of a fleet of one (founder, or a node configured by an older firmware without a roster).
static void roster_self_init(void)
{
    memset(&s_roster, 0, sizeof(s_roster));
    s_roster.n = 1;
    s_roster.e[0].num = s_fleet.node_num;
    s_roster.e[0].sn = s_sn;
    s_roster.next_num = s_fleet.node_num + 1;
}

static bool roster_valid(const RosterStore *r)
{
    if (r->n > ROSTER_MAX) return false;
    for (int i = 0; i < r->n; ++i) {
        uint8_t m = r->e[i].num;
        if (m < 1 || m > 99 || m >= r->next_num) return false;
        for (int k = 0; k < i; ++k)
            if (r->e[k].num == m) return false;
    }
    return r->next_num >= 2 && r->next_num <= 100;
}

bool id_setup(const char *pw, const char *hs_ssid, const char *hs_pass)
{
    if (id_configured()) return false;
    size_t pl = strlen(pw), sl = strlen(hs_ssid), hl = strlen(hs_pass);
    if (pl > 64) return false;
    if (sl > 32 || !printable(hs_ssid) || !printable(hs_pass)) return false;
    if (sl && hl && (hl < 8 || hl > 63)) return false;  // WPA2: 8..63, or an open hotspot
    if (!sl && hl) return false;
    FleetIdentity f;
    fleet_create(&f);
    memcpy(f.hs_ssid, hs_ssid, sl + 1);
    if (sl) memcpy(f.hs_pass, hs_pass, hl + 1);
    if (!id_pw_set(pw)) return false;  // stores the hash
    NvsLock lk;
    s_fleet = f;
    s_fleet_ok = true;
    roster_self_init();
    s_prefs.begin("ofw", false);
    fleet_store();
    s_prefs.putBytes("roster", &s_roster, sizeof(s_roster));
    s_prefs.end();
    memset(&f, 0, sizeof(f));
    return true;
}

void id_factory_reset(void)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    static const char *const K[] = {"pwsalt",  "pwhash", "fleet", "appw",    "settings", "roster", "ftlscert",
                                    "ftlskey", "kver",   "ksold", "nodekey", "nkpin",    "rxep",   "fkey",  "facc",
                                    "fkent",   "fchan",  "fotalast", "planned"};
    for (const char *k : K) s_prefs.remove(k);
    s_prefs.end();
    memset(s_salt, 0, sizeof(s_salt));
    memset(s_hash, 0, sizeof(s_hash));
    memset(&s_fleet, 0, sizeof(s_fleet));
    memset(&s_roster, 0, sizeof(s_roster));
    s_pw_set = false;
    s_fleet_ok = false;
    settings_default();
}

void id_init(void)
{
    // Called before the ADC and RF start: switch on the SAR-ADC entropy source so first-boot secrets
    // (serial random part, a migrated fleet identity) come from a true RNG (review 2 #10). The setup
    // secrets are made later with the radio on (RF entropy).
    bootloader_random_enable();
    s_nvs_mtx = xSemaphoreCreateMutex();
    s_prefs.begin("ofw", false);
    bool have = s_prefs.getBytesLength("serial") == sizeof(s_sn);
    if (have) {
        s_prefs.getBytes("serial", &s_sn, sizeof(s_sn));
    } else {  // birth
        memset(&s_sn, 0, sizeof(s_sn));
        s_sn.ver = 1;
        esp_efuse_mac_get_default(s_sn.chipid);
        s_sn.rnd = esp_random();
        s_sn.flags = 1;
        s_prefs.putBytes("serial", &s_sn, sizeof(s_sn));
    }
    s_pw_set = s_prefs.getBytesLength("pwhash") == 32;
    if (s_pw_set) {
        s_prefs.getBytes("pwsalt", s_salt, 16);
        s_prefs.getBytes("pwhash", s_hash, 32);
    }
    memset(&s_fleet, 0, sizeof(s_fleet));
    s_fleet_ok = s_prefs.getBytesLength("fleet") == sizeof(s_fleet) &&
                 s_prefs.getBytes("fleet", &s_fleet, sizeof(s_fleet)) == sizeof(s_fleet) && fleet_valid(&s_fleet);
    bool migrated = false;
    if (s_pw_set && !s_fleet_ok) {
        // Admin password from the pre-fleet firmware (or a damaged fleet record): keep the password,
        // create a fleet of one. The WiFi password is new and printed below (also via USB "wifi").
        fleet_create(&s_fleet);
        s_fleet_ok = true;
        fleet_store();
        migrated = true;
    }
    if (s_fleet_ok) {
        uint8_t kv, sec[32];
        if (fkey_load(&kv, sec)) memcpy(s_fleet.secret, sec, 32);  // the current key (atomic record)
        memset(sec, 0, sizeof(sec));
        bool rok = s_prefs.getBytesLength("roster") == sizeof(s_roster) &&
                   s_prefs.getBytes("roster", &s_roster, sizeof(s_roster)) == sizeof(s_roster) && roster_valid(&s_roster);
        if (!rok) {  // fleet configured by an older firmware: a fleet of one
            roster_self_init();
            s_prefs.putBytes("roster", &s_roster, sizeof(s_roster));
        }
    }
    if (s_prefs.getBytesLength("settings") == sizeof(s_set)) {
        s_prefs.getBytes("settings", &s_set, sizeof(s_set));
    } else {
        settings_default();
    }
    s_set.name[sizeof(s_set.name) - 1] = 0;
    s_prefs.end();
    sn_format();
    snprintf(s_name, sizeof(s_name), "node-%04X", (unsigned)id_short());
    snprintf(s_setup_ssid, sizeof(s_setup_ssid), "%s-setup", s_name);
    if (!have) olog("** first boot: serial %s generated (birth time unknown) **\n", s_sn_str);
    if (migrated)
        olog("** admin password kept, fleet identity created: WiFi %s, password %s **\n", s_fleet.ap_ssid,
             s_fleet.ap_pass);
    bootloader_random_disable();
}

uint16_t id_short(void) { return (uint16_t)((s_sn.chipid[4] << 8) | s_sn.chipid[5]); }
const char *id_serial_str(void) { return s_sn_str; }
const DeviceSerial *id_serial(void) { return &s_sn; }
const char *id_node_name(void) { return s_name; }
bool id_configured(void) { return s_pw_set && s_fleet_ok; }
const FleetIdentity *id_fleet(void) { return id_configured() ? &s_fleet : nullptr; }
const char *id_ap_ssid(void) { return id_configured() ? s_fleet.ap_ssid : s_setup_ssid; }
const char *id_ap_pass(void) { return id_configured() ? s_fleet.ap_pass : ""; }
const Settings *id_settings(void) { return &s_set; }

bool id_set_birth_time(uint64_t epoch_ms)
{
    if (!(s_sn.flags & 1) || epoch_ms == 0) return false;
    s_sn.birth_ms = epoch_ms;
    s_sn.flags &= ~1;
    NvsLock lk;
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("serial", &s_sn, sizeof(s_sn));
    s_prefs.end();
    sn_format();
    return true;
}

void id_settings_save(const Settings *s)
{
    s_set = *s;
    s_set.name[sizeof(s_set.name) - 1] = 0;
    NvsLock lk;
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("settings", &s_set, sizeof(s_set));
    s_prefs.end();
}

// ---------------------------------------------------------------------------------------------
// replicated config, roster, join (docs/FLEET_DESIGN.md sections 3, 4; mesh.cpp)
// ---------------------------------------------------------------------------------------------
bool id_sn_same(const DeviceSerial *a, const DeviceSerial *b)
{
    return a->ver == b->ver && !memcmp(a->chipid, b->chipid, 6) && a->rnd == b->rnd;
}

void id_sn_format(const DeviceSerial *sn, char *out, size_t n)
{
    char ts[16], ms[16];
    uint64_t mac = 0;
    for (int i = 0; i < 6; ++i) mac = (mac << 8) | sn->chipid[i];
    b32(sn->birth_ms, ts);
    b32(mac, ms);
    snprintf(out, n, "OF%u-%s-%s-%08lX", sn->ver, ts, ms, (unsigned long)sn->rnd);
}

bool id_cfg_get(CfgBlob *c)
{
    memset(c, 0, sizeof(*c));
    NvsLock lk;
    if (!id_configured()) return false;
    c->cfg_ver = s_fleet.cfg_ver;
    c->pw_ver = s_fleet.rsv;
    memcpy(c->pw_salt, s_salt, 16);
    memcpy(c->pw_hash, s_hash, 32);
    memcpy(c->hs_ssid, s_fleet.hs_ssid, sizeof(c->hs_ssid));
    memcpy(c->hs_pass, s_fleet.hs_pass, sizeof(c->hs_pass));
    c->next_num = s_roster.next_num;
    c->n = s_roster.n;
    memcpy(c->e, s_roster.e, sizeof(c->e));
    return true;
}

bool id_cfg_check(const CfgBlob *c, size_t len)
{
    if (len < offsetof(CfgBlob, e) || c->n > ROSTER_MAX || len != cfg_wire_len(c)) return false;
    if (!memchr(c->hs_ssid, 0, sizeof(c->hs_ssid)) || !memchr(c->hs_pass, 0, sizeof(c->hs_pass))) return false;
    RosterStore r = {};
    r.next_num = c->next_num;
    r.n = c->n;
    memcpy(r.e, c->e, c->n * sizeof(RosterEntry));
    return roster_valid(&r) && c->cfg_ver != 0;
}

static void cfg_from_state(CfgBlob *c)  // caller holds the lock
{
    memset(c, 0, sizeof(*c));
    c->cfg_ver = s_fleet.cfg_ver;
    c->pw_ver = s_fleet.rsv;
    memcpy(c->pw_salt, s_salt, 16);
    memcpy(c->pw_hash, s_hash, 32);
    memcpy(c->hs_ssid, s_fleet.hs_ssid, sizeof(c->hs_ssid));
    memcpy(c->hs_pass, s_fleet.hs_pass, sizeof(c->hs_pass));
    c->next_num = s_roster.next_num;
    c->n = s_roster.n;
    memcpy(c->e, s_roster.e, s_roster.n * sizeof(RosterEntry));
}

static bool cfg_same(const CfgBlob *a, const CfgBlob *b, bool with_ver)
{
    if (a->n != b->n) return false;
    size_t off = with_ver ? 0 : sizeof(a->cfg_ver);
    return !memcmp((const uint8_t *)a + off, (const uint8_t *)b + off, cfg_wire_len(a) - off);
}

int id_cfg_merge(const CfgBlob *in)
{
    if (!id_cfg_check(in, cfg_wire_len(in))) return -1;
    NvsLock lk;
    if (!id_configured()) return -1;
    CfgBlob cur;
    cfg_from_state(&cur);
    static CfgBlob m;  // ~800 B; one caller at a time (the lock)
    m = *in;
    memset(m.e + m.n, 0, (ROSTER_MAX - m.n) * sizeof(RosterEntry));
    for (int i = 0; i < cur.n; ++i) {  // roster union
        int k = -1;
        for (int q = 0; q < m.n; ++q)
            if (m.e[q].num == cur.e[i].num) k = q;
        if (k >= 0) {
            m.e[k].flags |= cur.e[i].flags & ROSTER_REMOVED;
        } else if (m.n < ROSTER_MAX) {
            m.e[m.n++] = cur.e[i];
        }
    }
    for (int i = 1; i < m.n; ++i) {  // sorted by number: equal sets give equal bytes (and CRC)
        RosterEntry x = m.e[i];
        int k = i - 1;
        while (k >= 0 && m.e[k].num > x.num) {
            m.e[k + 1] = m.e[k];
            k--;
        }
        m.e[k + 1] = x;
    }
    if (cur.next_num > m.next_num) m.next_num = cur.next_num;
    for (int i = 0; i < m.n; ++i)
        if (m.e[i].num >= m.next_num) m.next_num = m.e[i].num + 1;
    if (cur.pw_ver > in->pw_ver || (cur.pw_ver == in->pw_ver && memcmp(cur.pw_hash, in->pw_hash, 32) > 0)) {
        m.pw_ver = cur.pw_ver;
        memcpy(m.pw_salt, cur.pw_salt, 16);
        memcpy(m.pw_hash, cur.pw_hash, 32);
    }
    if (cur.cfg_ver > in->cfg_ver) {
        memcpy(m.hs_ssid, cur.hs_ssid, sizeof(m.hs_ssid));
        memcpy(m.hs_pass, cur.hs_pass, sizeof(m.hs_pass));
    }
    uint32_t vmax = cur.cfg_ver > in->cfg_ver ? cur.cfg_ver : in->cfg_ver;
    m.cfg_ver = cfg_same(&m, in, false) ? in->cfg_ver : vmax + 1;
    if (cfg_same(&m, &cur, false) && m.cfg_ver <= cur.cfg_ver) return 0;  // nothing new
    if (!id_cfg_check(&m, cfg_wire_len(&m))) return -1;
    s_fleet.cfg_ver = m.cfg_ver;
    s_fleet.rsv = m.pw_ver;
    memcpy(s_fleet.hs_ssid, m.hs_ssid, sizeof(s_fleet.hs_ssid));
    memcpy(s_fleet.hs_pass, m.hs_pass, sizeof(s_fleet.hs_pass));
    memcpy(s_salt, m.pw_salt, 16);
    memcpy(s_hash, m.pw_hash, 32);
    memset(&s_roster, 0, sizeof(s_roster));
    s_roster.next_num = m.next_num;
    s_roster.n = m.n;
    memcpy(s_roster.e, m.e, m.n * sizeof(RosterEntry));
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("pwsalt", s_salt, 16);
    s_prefs.putBytes("pwhash", s_hash, 32);
    s_prefs.putBytes("roster", &s_roster, sizeof(s_roster));
    s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));  // last: the version that says "complete"
    s_prefs.end();
    return 1;
}

bool id_join_store(const FleetIdentity *f, const Settings *set, const CfgBlob *c, const char *cert, size_t cert_len,
                   const char *key, size_t key_len, uint8_t kver)
{
    if (id_configured() || !fleet_valid(f) || !id_cfg_check(c, cfg_wire_len(c))) return false;
    if (cert_len < 100 || cert_len > 2000 || key_len < 100 || key_len > 1000) return false;
    bool mine = false;  // the bundle must name this node under its number
    for (int i = 0; i < c->n; ++i)
        if (c->e[i].num == f->node_num && id_sn_same(&c->e[i].sn, &s_sn) && !(c->e[i].flags & ROSTER_REMOVED)) mine = true;
    if (!mine) return false;
    String cs(cert, cert_len), ks(key, key_len);
    if (!cs.startsWith("-----BEGIN CERTIFICATE-----") || ks.indexOf("PRIVATE KEY-----") < 0) return false;
    NvsLock lk;
    s_fleet = *f;
    s_fleet.cfg_ver = c->cfg_ver;
    s_fleet.rsv = c->pw_ver;
    memcpy(s_fleet.hs_ssid, c->hs_ssid, sizeof(s_fleet.hs_ssid));
    memcpy(s_fleet.hs_pass, c->hs_pass, sizeof(s_fleet.hs_pass));
    memcpy(s_salt, c->pw_salt, 16);
    memcpy(s_hash, c->pw_hash, 32);
    memset(&s_roster, 0, sizeof(s_roster));
    s_roster.next_num = c->next_num;
    s_roster.n = c->n;
    memcpy(s_roster.e, c->e, c->n * sizeof(RosterEntry));
    s_set = *set;
    s_set.name[sizeof(s_set.name) - 1] = 0;
    s_prefs.begin("ofw", false);
    s_prefs.putString("ftlscert", cs);
    s_prefs.putString("ftlskey", ks);
    s_prefs.putBytes("settings", &s_set, sizeof(s_set));
    s_prefs.putBytes("roster", &s_roster, sizeof(s_roster));
    s_prefs.putBytes("pwsalt", s_salt, 16);
    s_prefs.putBytes("pwhash", s_hash, 32);  // the password hash makes the node "configured": second last
    {
        uint8_t fk[33];  // current fleet key: version + secret in one blob (one atomic write)
        fk[0] = kver;
        memcpy(fk + 1, f->secret, 32);
        s_prefs.putBytes("fkey", fk, sizeof(fk));
        memset(fk, 0, sizeof(fk));
    }
    s_prefs.remove("kver");
    s_prefs.remove("ksold");
    s_prefs.remove("nkpin");
    s_prefs.remove("rxep");
    s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));
    s_prefs.remove("appw");
    s_prefs.end();
    s_pw_set = true;
    s_fleet_ok = true;
    cs.clear();
    ks.clear();
    return true;
}

bool id_fleet_tls_get(String *cert, String *key)
{
    NvsLock lk;
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.isKey("ftlscert") && s_prefs.isKey("ftlskey");
    if (ok) {
        *cert = s_prefs.getString("ftlscert", "");
        *key = s_prefs.getString("ftlskey", "");
        ok = cert->length() > 0 && key->length() > 0;
    }
    s_prefs.end();
    return ok;
}

bool id_fleet_tls_put(const char *cert, const char *key)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.putString("ftlscert", cert) > 0 && s_prefs.putString("ftlskey", key) > 0;
    s_prefs.end();
    return ok;
}

uint32_t id_mesh_boot_epoch(void)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    uint32_t e = s_prefs.getUInt("mboot", 0) + 1;
    bool ok = e != 0 && s_prefs.putUInt("mboot", e) == sizeof(uint32_t) && s_prefs.getUInt("mboot", 0) == e;
    s_prefs.end();
    return ok ? e : 0;  // 0 = not stored: the caller must not use it
}

// ---------------------------------------------------------------------------------------------
// phase 4: key rotation, node keys, pins, rx epochs
// ---------------------------------------------------------------------------------------------
// The current fleet key is NVS "fkey" = version + secret in ONE blob (atomic: a reset between two writes can
// never pair a version with the wrong secret); the secret in "fleet" is a copy (fkey wins at boot). Older
// stores: "kver" + the secret in "fleet".
static bool fkey_load(uint8_t *kv, uint8_t secret[32])  // caller holds the lock and an open s_prefs
{
    uint8_t fk[33];
    bool ok = s_prefs.getBytesLength("fkey") == sizeof(fk) && s_prefs.getBytes("fkey", fk, sizeof(fk)) == sizeof(fk);
    if (ok) {
        *kv = fk[0];
        memcpy(secret, fk + 1, 32);
    }
    memset(fk, 0, sizeof(fk));
    return ok;
}

uint8_t id_kver(void)
{
    NvsLock lk;
    s_prefs.begin("ofw", true);
    uint8_t v = 0, sec[32];
    if (!fkey_load(&v, sec)) v = s_prefs.isKey("kver") ? s_prefs.getUChar("kver", 0) : 0;
    s_prefs.end();
    memset(sec, 0, sizeof(sec));
    return v;
}

bool id_fleet_secret(uint8_t out[32])
{
    NvsLock lk;
    if (!s_fleet_ok) return false;
    memcpy(out, s_fleet.secret, 32);
    return true;
}

struct OldKey {
    uint8_t kv;
    uint8_t secret[32];
} __attribute__((packed));

bool id_rekey_store(const uint8_t secret[32], uint8_t kv)
{
    NvsLock lk;
    if (!id_configured()) return false;
    OldKey o = {};
    s_prefs.begin("ofw", false);
    uint8_t sec[32];
    if (!fkey_load(&o.kv, sec)) o.kv = s_prefs.isKey("kver") ? s_prefs.getUChar("kver", 0) : 0;
    memset(sec, 0, sizeof(sec));
    memcpy(o.secret, s_fleet.secret, 32);
    FleetIdentity f = s_fleet;
    memcpy(f.secret, secret, 32);
    uint8_t fk[33];
    fk[0] = kv;
    memcpy(fk + 1, secret, 32);
    // the previous key first, then the new current one (version + secret atomically), then the copy in
    // "fleet": a reset at any point leaves a consistent current key (fkey wins at boot)
    bool ok = s_prefs.putBytes("ksold", &o, sizeof(o)) == sizeof(o) && s_prefs.putBytes("fkey", fk, sizeof(fk)) == sizeof(fk) &&
              s_prefs.putBytes("fleet", &f, sizeof(f)) == sizeof(f);
    s_prefs.remove("kver");
    s_prefs.end();
    memset(fk, 0, sizeof(fk));
    if (ok) s_fleet = f;
    memset(&o, 0, sizeof(o));
    memset(&f, 0, sizeof(f));
    return ok;
}

bool id_oldkey(uint8_t secret[32], uint8_t *kv)
{
    NvsLock lk;
    OldKey o = {};
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength("ksold") == sizeof(o) && s_prefs.getBytes("ksold", &o, sizeof(o)) == sizeof(o);
    s_prefs.end();
    if (ok) {
        memcpy(secret, o.secret, 32);
        *kv = o.kv;
    }
    memset(&o, 0, sizeof(o));
    return ok;
}

bool id_nodekey_get(uint8_t priv[32], uint8_t pub[32])
{
    NvsLock lk;
    uint8_t b[64];
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength("nodekey") == 64 && s_prefs.getBytes("nodekey", b, 64) == 64;
    s_prefs.end();
    if (ok) {
        memcpy(priv, b, 32);
        memcpy(pub, b + 32, 32);
    }
    memset(b, 0, sizeof(b));
    return ok;
}

bool id_nodekey_put(const uint8_t priv[32], const uint8_t pub[32])
{
    NvsLock lk;
    uint8_t b[64];
    memcpy(b, priv, 32);
    memcpy(b + 32, pub, 32);
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.putBytes("nodekey", b, 64) == 64;
    s_prefs.end();
    memset(b, 0, sizeof(b));
    return ok;
}

struct PinStore {
    uint8_t n;
    struct {
        uint8_t num;
        uint8_t pub[32];
    } __attribute__((packed)) e[ROSTER_MAX];
} __attribute__((packed));

static bool pins_load(PinStore *p)
{
    memset(p, 0, sizeof(*p));
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength("nkpin") == sizeof(*p) && s_prefs.getBytes("nkpin", p, sizeof(*p)) == sizeof(*p) &&
              p->n <= ROSTER_MAX;
    s_prefs.end();
    if (!ok) memset(p, 0, sizeof(*p));
    return ok;
}

bool id_pin_get(uint8_t num, uint8_t pub[32])
{
    PinStore *p = (PinStore *)malloc(sizeof(PinStore));  // rare: heap, not a static
    if (!p) return false;
    bool found = false;
    {
        NvsLock lk;
        pins_load(p);
        for (int i = 0; i < p->n && !found; ++i)
            if (p->e[i].num == num) {
                memcpy(pub, p->e[i].pub, 32);
                found = true;
            }
    }
    free(p);
    return found;
}

int id_pin_put(uint8_t num, const uint8_t pub[32])
{
    PinStore *p = (PinStore *)malloc(sizeof(PinStore));
    if (!p) return -2;
    int r = 1;
    {
        NvsLock lk;
        pins_load(p);
        for (int i = 0; i < p->n && r == 1; ++i)
            if (p->e[i].num == num) r = memcmp(p->e[i].pub, pub, 32) ? -1 : 0;
        if (r == 1 && p->n >= ROSTER_MAX) r = -2;
        if (r == 1) {
            p->e[p->n].num = num;
            memcpy(p->e[p->n].pub, pub, 32);
            p->n++;
            s_prefs.begin("ofw", false);
            if (s_prefs.putBytes("nkpin", p, sizeof(*p)) != sizeof(*p)) r = -2;
            s_prefs.end();
        }
    }
    free(p);
    return r;
}

int id_rxep_load(uint8_t *num, uint32_t *ep, int max)
{
    NvsLock lk;
    uint8_t b[ROSTER_MAX * 5];
    s_prefs.begin("ofw", true);
    size_t l = s_prefs.getBytesLength("rxep");
    int n = 0;
    if (l && l % 5 == 0 && l <= sizeof(b) && s_prefs.getBytes("rxep", b, l) == l) {
        n = (int)(l / 5);
        if (n > max) n = max;
        for (int i = 0; i < n; ++i) {
            num[i] = b[i * 5];
            memcpy(&ep[i], b + i * 5 + 1, 4);
        }
    }
    s_prefs.end();
    return n;
}

bool id_rxep_store(const uint8_t *num, const uint32_t *ep, int n)
{
    NvsLock lk;
    uint8_t b[ROSTER_MAX * 5];
    if (n > ROSTER_MAX) n = ROSTER_MAX;
    for (int i = 0; i < n; ++i) {
        b[i * 5] = num[i];
        memcpy(b + i * 5 + 1, &ep[i], 4);
    }
    s_prefs.begin("ofw", false);
    bool ok = n ? s_prefs.putBytes("rxep", b, n * 5) == (size_t)n * 5 : true;
    s_prefs.end();
    return ok;
}

// ---------------------------------------------------------------------------------------------
// phase 6a: fleet access secrets (WiFi password + TLS key derived from a seed), pending password hash
// ---------------------------------------------------------------------------------------------
bool id_access_get(FleetAccess *a)
{
    NvsLock lk;
    memset(a, 0, sizeof(*a));
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength("facc") == sizeof(*a) && s_prefs.getBytes("facc", a, sizeof(*a)) == sizeof(*a) && a->ver == 1;
    s_prefs.end();
    if (!ok) memset(a, 0, sizeof(*a));
    return ok && a->aid;
}

bool id_access_put(const FleetAccess *a)
{
    NvsLock lk;
    if (!id_configured()) return false;
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.putBytes("facc", a, sizeof(*a)) == sizeof(*a);
    s_prefs.end();
    return ok;
}

void id_access_wifi_pass(const uint8_t seed[32], char out[13])
{
    uint8_t b[12];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (mbedtls_hkdf(md, nullptr, 0, seed, 32, (const uint8_t *)"ofw-ap-v1", 9, b, sizeof(b))) memset(b, 0, sizeof(b));
    for (int i = 0; i < 12; ++i) out[i] = WIFI_CS[b[i] & 31];  // 32 symbols: unbiased
    out[12] = 0;
    memset(b, 0, sizeof(b));
}

bool id_access_apply(uint8_t aid, const char *ap_pass, const char *cert, const char *key)
{
    NvsLock lk;
    if (!s_fleet_ok || strlen(ap_pass) < 8 || strlen(ap_pass) >= sizeof(s_fleet.ap_pass)) return false;
    FleetAccess a = {};
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.getBytesLength("facc") == sizeof(a) && s_prefs.getBytes("facc", &a, sizeof(a)) == sizeof(a) && a.aid == aid;
    FleetIdentity f = s_fleet;
    memset(f.ap_pass, 0, sizeof(f.ap_pass));
    strcpy(f.ap_pass, ap_pass);
    // TLS first, then the password, then "applied": a reset in between derives everything again at the next boot
    ok = ok && s_prefs.putString("ftlscert", cert) > 0 && s_prefs.putString("ftlskey", key) > 0 &&
         s_prefs.putBytes("fleet", &f, sizeof(f)) == sizeof(f);
    if (ok) {
        s_fleet = f;
        a.applied = aid;
        ok = s_prefs.putBytes("facc", &a, sizeof(a)) == sizeof(a);
    }
    s_prefs.end();
    memset(&a, 0, sizeof(a));
    memset(&f, 0, sizeof(f));
    return ok;
}

bool id_oldkey_drop(void)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    s_prefs.remove("ksold");
    bool ok = !s_prefs.isKey("ksold");
    s_prefs.end();
    return ok;
}

// ---- phase 6b ----
uint8_t id_chan_get(void)
{
    NvsLock lk;
    s_prefs.begin("ofw", true);
    uint8_t c = s_prefs.getUChar("fchan", 0);
    s_prefs.end();
    return c >= 1 && c <= 13 ? c : 0;
}

bool id_chan_put(uint8_t ch)
{
    if (ch < 1 || ch > 13) return false;
    NvsLock lk;
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.getUChar("fchan", 0) == ch || s_prefs.putUChar("fchan", ch) == 1;
    s_prefs.end();
    return ok;
}

bool id_hotspot_set(const char *ssid, const char *pass)
{
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl > 32 || !printable(ssid) || !printable(pass)) return false;
    if (sl && pl && (pl < 8 || pl > 63)) return false;
    NvsLock lk;
    if (!id_configured()) return false;
    memset(s_fleet.hs_ssid, 0, sizeof(s_fleet.hs_ssid));
    memset(s_fleet.hs_pass, 0, sizeof(s_fleet.hs_pass));
    memcpy(s_fleet.hs_ssid, ssid, sl);
    if (sl) memcpy(s_fleet.hs_pass, pass, pl);
    s_fleet.cfg_ver++;
    s_prefs.begin("ofw", false);
    s_prefs.putBytes("fleet", &s_fleet, sizeof(s_fleet));
    s_prefs.end();
    return true;
}

bool id_blob_put(const char *key, const void *d, size_t n)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.putBytes(key, d, n) == n;
    s_prefs.end();
    return ok;
}

bool id_blob_get(const char *key, void *d, size_t n)
{
    NvsLock lk;
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength(key) == n && s_prefs.getBytes(key, d, n) == n;
    s_prefs.end();
    return ok;
}

void id_blob_del(const char *key)
{
    NvsLock lk;
    s_prefs.begin("ofw", false);
    if (s_prefs.isKey(key)) s_prefs.remove(key);
    s_prefs.end();
}

bool id_hotspot_get(char ssid[33], char pass[64])
{
    NvsLock lk;
    if (!id_configured() || !s_fleet.hs_ssid[0]) {
        ssid[0] = pass[0] = 0;
        return false;
    }
    memcpy(ssid, s_fleet.hs_ssid, 33);
    memcpy(pass, s_fleet.hs_pass, 64);
    ssid[32] = pass[63] = 0;
    return true;
}

bool id_kent_get(KeyEnt *e)
{
    NvsLock lk;
    memset(e, 0, sizeof(*e));
    s_prefs.begin("ofw", true);
    bool ok = s_prefs.getBytesLength("fkent") == sizeof(*e) && s_prefs.getBytes("fkent", e, sizeof(*e)) == sizeof(*e);
    s_prefs.end();
    return ok;
}

bool id_kent_put(const KeyEnt *e)
{
    NvsLock lk;
    if (!id_configured()) return false;
    s_prefs.begin("ofw", false);
    bool ok = s_prefs.putBytes("fkent", e, sizeof(*e)) == sizeof(*e);
    s_prefs.end();
    return ok;
}
