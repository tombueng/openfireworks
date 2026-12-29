// Device identity and persistent settings (NVS): birth serial, fleet identity, admin password hash,
// AP / hotspot credentials, operator settings. The armed state is NEVER stored (rule 6/boot 7).
//
// Onboarding (docs/FLEET_DESIGN.md sections 3, 4): a node without an admin password is UNCONFIGURED and
// opens the open setup AP "node-XXXX-setup". The setup page (net.cpp) calls id_setup(), which creates the
// fleet identity (fleet id, fleet secret, node number 1, AP SSID "nodes-XXXX" + generated WPA2 password)
// and stores the admin hash. Phase 1 is a fleet of one; the FleetIdentity record already carries what the
// mesh phases need (secret, number, config version). Factory reset (USB "factoryreset YES" or BOOT held
// 10 s right after power-on) removes everything except the birth serial and the TLS certificate.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <Arduino.h>

struct DeviceSerial {      // 20 bytes, fixed layout (format of the v1 node, docs/SECURITY.md of v1 section 11)
    uint8_t ver;           // 1
    uint8_t flags;         // bit0 = birth time unknown
    uint64_t birth_ms;     // UTC ms at first use, 0 while unknown
    uint8_t chipid[6];     // factory eFuse MAC
    uint32_t rnd;          // esp_random() at birth
} __attribute__((packed));

struct Settings {
    uint8_t arm_button;    // 1 = arming needs a press of the module BOOT button (GPIO9) -- default 1
    uint16_t pulse_ms10;   // default fire pulse in 0.1 ms (clamped by the safety rules)
    char name[24];         // free text shown in the UI
};

// Fleet identity, NVS blob "fleet" (layout versioned by .ver). Replicated to members in phase 3.
struct FleetIdentity {
    uint8_t ver;           // FLEET_VER
    uint8_t node_num;      // 1..99, kept for life (1 = the node that created the fleet)
    uint16_t rsv;
    uint32_t fleet_id;     // random, != 0
    uint32_t cfg_ver;      // replicated-config version counter (phase 3)
    uint8_t secret[32];    // fleet secret K (HKDF root for K_mesh / K_tok in phase 2)
    char ap_ssid[16];      // "nodes-XXXX" (XXXX = low 16 bits of fleet_id)
    char ap_pass[24];      // WPA2 passphrase (generated, unambiguous charset)
    char hs_ssid[33];      // optional phone hotspot (used from phase 6), "" = none
    char hs_pass[64];
} __attribute__((packed));

// Fleet roster (design section 3): number -> serial, joined, removed. Replicated with the config version.
// Removed entries stay so a number is never used twice. last-seen is RAM only (mesh.cpp).
static const int ROSTER_MAX = 24;
static const uint8_t ROSTER_REMOVED = 1;
struct RosterEntry {
    uint8_t num;
    uint8_t flags;         // ROSTER_REMOVED
    DeviceSerial sn;       // birth serial of the node
    uint32_t joined;       // UTC seconds of the join (from the browser clock), 0 = unknown
} __attribute__((packed));

// Replicated fleet config (design section 3), versioned by cfg_ver. Serialised as is, but only the
// first n roster entries are sent (cfg_wire_len). Admin salt + hash: one password for the whole fleet.
struct CfgBlob {
    uint32_t cfg_ver;
    uint16_t pw_ver;       // admin password version (+1 per change): a merge keeps the newer password
    uint8_t pw_salt[16];
    uint8_t pw_hash[32];
    char hs_ssid[33];
    char hs_pass[64];
    uint8_t next_num;      // next never-used node number
    uint8_t n;
    RosterEntry e[ROSTER_MAX];
} __attribute__((packed));
static inline size_t cfg_wire_len(const CfgBlob *c) { return offsetof(CfgBlob, e) + (size_t)c->n * sizeof(RosterEntry); }

void id_init(void);                       // load or create serial; load the fleet identity and settings
const char *id_serial_str(void);
const DeviceSerial *id_serial(void);
bool id_set_birth_time(uint64_t epoch_ms);   // only while unknown
uint16_t id_short(void);                  // low 16 bits of the chip MAC
const char *id_node_name(void);           // "node-XXXX" (TLS certificate CN/SAN, mDNS name)

bool id_configured(void);                 // admin password + fleet identity present
const FleetIdentity *id_fleet(void);      // nullptr while unconfigured
const char *id_ap_ssid(void);             // setup mode: "node-XXXX-setup", configured: fleet SSID
const char *id_ap_pass(void);             // setup mode: "" (open AP), configured: fleet WPA2 password

// Setup (from the setup page; caller holds safety_nvs_begin()). pw: 0..64 chars (empty = no sign-in). hs_*: may be "".
// Returns false (and stores nothing) when already configured or an argument is invalid.
bool id_setup(const char *pw, const char *hs_ssid, const char *hs_pass);
// Wipes admin hash, fleet identity, AP/hotspot credentials, settings (back to defaults); keeps the birth
// serial and the TLS certificate. The caller reboots afterwards.
void id_factory_reset(void);

// Same physical node (chip id + birth random; the birth time may be set later).
bool id_sn_same(const DeviceSerial *a, const DeviceSerial *b);
void id_sn_format(const DeviceSerial *sn, char *out, size_t n);   // "OF1-...", n >= 48

// Replicated config. id_cfg_get: current state (configured only). id_cfg_check: plausibility of a
// received blob. id_cfg_merge / id_join_store write NVS: the caller holds safety_nvs_begin().
bool id_cfg_get(CfgBlob *c);
bool id_cfg_check(const CfgBlob *c, size_t len);
// Merge a config into the own one, under the lock (never "replace"): roster union by number (REMOVED stays
// set), highest next_num, the password with the higher pw_ver (tie: the larger hash), hotspot credentials
// of the higher version. If the result equals `in`, it takes in's version, else max(versions) + 1 (so the
// fleet adopts the merge). Returns 1 = stored, 0 = nothing to do, -1 = invalid / not configured.
int id_cfg_merge(const CfgBlob *in);
// Join (unconfigured node only): store the fleet bundle as a member. cert/key: PEM text (no NUL needed).
bool id_join_store(const FleetIdentity *f, const Settings *set, const CfgBlob *c, const char *cert, size_t cert_len,
                   const char *key, size_t key_len, uint8_t kver);
// Fleet TLS certificate (one for all members, NVS "ftlscert"/"ftlskey"; removed by a factory reset).
bool id_fleet_tls_get(String *cert, String *key);
bool id_fleet_tls_put(const char *cert, const char *key);
// Mesh nonce epoch: incremented at every boot (NVS "mboot"); the caller holds safety_nvs_begin().
uint32_t id_mesh_boot_epoch(void);

// ---- phase 4 (fleet key rotation, replay after reboot; docs/FLEET_DESIGN.md section 12) ----
// Fleet key version (NVS "kver", 0 = the founding key); carried in every mesh frame header (flags).
uint8_t id_kver(void);
bool id_fleet_secret(uint8_t out[32]);   // copy of the current fleet secret (under the identity lock)
// Key rotation: the current secret becomes the previous one (NVS "ksold" + its version), `secret` is the
// new current one with version kv. Caller holds safety_nvs_begin().
bool id_rekey_store(const uint8_t secret[32], uint8_t kv);
bool id_oldkey(uint8_t secret[32], uint8_t *kv);  // previous secret (after a rotation)
// Long-term node key (X25519, NVS "nodekey": private + public): created at the first configured boot, or the
// join key pair (its fingerprint was the join code the admin checked). Caller holds safety_nvs_begin() for put.
bool id_nodekey_get(uint8_t priv[32], uint8_t pub[32]);
bool id_nodekey_put(const uint8_t priv[32], const uint8_t pub[32]);
// Pinned public node keys of the other members (NVS "nkpin", first seen = pinned, never replaced except by
// a factory reset). get: false if none. put: 1 stored, 0 already the same, -1 a different key is pinned
// (refused), -2 table full / NVS. Caller holds safety_nvs_begin() for put.
bool id_pin_get(uint8_t num, uint8_t pub[32]);
int id_pin_put(uint8_t num, const uint8_t pub[32]);
// Highest mesh boot epoch seen per sender (NVS "rxep": replays of an older boot are refused after a
// reboot of this node). load: n entries into num[]/ep[]; store: the whole table.
int id_rxep_load(uint8_t *num, uint32_t *ep, int max);
bool id_rxep_store(const uint8_t *num, const uint32_t *ep, int n);

// ---- phase 6a: fleet access secrets (WiFi password + TLS key), rotated with a removal (FLEET_DESIGN 12d) ----
// The fleet WiFi password and the fleet TLS key + certificate are derived from a 32-byte access seed that
// travels only wrapped for each member's node key (rotation, catch-up, join bundle). aid = access version
// (0 = never rotated: the founder's random password + certificate stay), day = UTC day the certificate
// validity starts from (the rotation's browser clock). applied = the aid the stored WiFi password + TLS
// material were derived from: a node applies a newer record at its next boot (net_start).
struct FleetAccess {
    uint8_t ver;           // 1
    uint8_t aid;
    uint16_t day;
    uint8_t seed[32];
    uint8_t applied;
    uint8_t rsv[3];
} __attribute__((packed));
bool id_access_get(FleetAccess *a);              // false (and a zeroed) when none was ever stored
bool id_access_put(const FleetAccess *a);        // caller holds safety_nvs_begin()
// Derived WiFi password (12 chars of the WiFi charset): HKDF-SHA256(seed, "ofw-ap-v1")
void id_access_wifi_pass(const uint8_t seed[32], char out[13]);
// Boot (net_start): store the derived WiFi password + TLS PEMs as the fleet's and mark aid applied.
bool id_access_apply(uint8_t aid, const char *ap_pass, const char *cert, const char *key);
// Key entitlement (NVS "fkent", written with each fleet key): which numbers may get this key version from a
// member (help after a missed rotation, catch-up): the active members when the master rotated (bit n = #n) and
// every number >= nn (joined later; numbers are never reused). A removed number is in neither -- this holds even
// on a member whose roster is not up to date yet (it was off during the removal).
struct KeyEnt {
    uint8_t kv;
    uint8_t nn;
    uint8_t bits[13];
} __attribute__((packed));
bool id_kent_get(KeyEnt *e);                     // false if none stored
bool id_kent_put(const KeyEnt *e);               // caller holds safety_nvs_begin()
// Forget the previous fleet key (NVS "ksold"): after a catch-up the previous key is one a node removed meanwhile may
// hold -- nothing may be accepted under it after the next boot. Caller holds safety_nvs_begin().
bool id_oldkey_drop(void);

// ---- phase 6b: fleet radio channel + hotspot (FLEET_DESIGN 12e) ----
uint8_t id_chan_get(void);                       // fleet channel stored (NVS "fchan", 1..13), 0 = none
bool id_chan_put(uint8_t ch);                    // caller holds safety_nvs_begin()
// Phone hotspot / external WiFi used by the master (replicated with the config: cfg_ver + 1). ssid "" = none;
// ssid 1..32 printable characters, pass "" (open network) or 8..63 printable characters. Caller holds
// safety_nvs_begin(). false = invalid or not configured.
bool id_hotspot_set(const char *ssid, const char *pass);
bool id_hotspot_get(char ssid[33], char pass[64]);  // false = none set
// Small records that must survive a reboot into ANOTHER build (RTC memory does not: its layout moves between builds):
// "fotalast" (result of the last fleet update, origin), "planned" (the last restart was planned). Caller holds
// safety_nvs_begin() for put / del (not needed for get).
bool id_blob_put(const char *key, const void *d, size_t n);
bool id_blob_get(const char *key, void *d, size_t n);   // false unless exactly n bytes are stored
void id_blob_del(const char *key);

static const int ID_PW_MIN = 0;  // owner 2026-12-29: no rules; an empty password = no sign-in
bool id_pw_verify(const char *pw);
bool id_pw_set(const char *pw);           // 0..64 chars (empty = no sign-in); configured: also cfg_ver + 1 (replicated)
bool id_pw_is_empty(void);                // the admin password is empty (web UI without sign-in); cached
bool id_ap_set(const char *ssid, const char *pass);  // this node's fleet AP: name 1..15, WPA2 password 8..23
bool id_pw_reset_random(void);            // configured only: new random password, printed once on USB

const Settings *id_settings(void);
void id_settings_save(const Settings *s);

void id_random_bytes(uint8_t *b, size_t n);
void id_to_hex(const uint8_t *b, size_t n, char *out);
bool id_ct_eq(const uint8_t *a, const uint8_t *b, size_t n);
