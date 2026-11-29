// Black box (docs/FLEET_DESIGN.md sections 9a, 12c): persistent log in the flash partition "blackbox"
// (data, subtype 0x99, 512 kB) as a ring of records. Any task may add a record: it goes into a RAM ring in
// RTC memory (survives a reset, not a power loss) and bb_service() moves it to flash only while
// safety_nvs_begin() allows it (never while armed or arming; flash writes stall the CPU). Records of a
// reset before the flush are written at the next boot.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "board.h"

enum : uint8_t {
    BB_BOOT = 1,    // reset reason, build, slot, mesh boot epoch, node number
    BB_EVENT = 2,   // event text (model_event) with a category
    BB_PULSE = 3,   // one firing pulse: channel, result, length, VSYS before / minimum (sag), end reason
    BB_STOP = 4,    // STOP with its origin
    BB_CONT = 5,    // continuity of all 24 channels (scan, at arming, after disarming)
    BB_LINK = 6,    // periodic: links to the neighbours (both directions), clock, master, battery, temperature
    BB_MASTER = 7,  // master change (new, old, epoch, reason)
    BB_ALARM = 8,   // fleet alarm raised / cleared
    BB_ERA = 9,     // fleet session clock era (identifies one fleet run: fleet time restarts with it)
};
// event categories (BB_EVENT)
enum : uint8_t { BC_OTHER = 0, BC_ARM, BC_DISARM, BC_STOP, BC_FIRE, BC_SELFTEST, BC_BATT, BC_FAULT, BC_FLEET, BC_OTA, BC_WEB, BC_CONT };

static const size_t BB_REC_MAX = 112;  // largest record (header included)

struct BbHdr {
    uint8_t len;       // whole record, multiple of 4 (16..112); 0xFF = erased flash
    uint8_t type;
    uint16_t crc;      // CRC-16 over bytes 4..len
    uint32_t seq;      // per node, never repeats (continues across boots)
    uint32_t up_ms;    // uptime of this node
    int32_t fleet_ms;  // fleet time (ms) when synced, else INT32_MIN
} __attribute__((packed));

struct BbLinkN {
    uint8_t num;
    uint8_t dr_in;   // delivery ratio neighbour -> this node, x100
    uint8_t dr_out;  // this node -> neighbour (the neighbour's report), x100 (255 = unknown)
    int8_t rssi;     // at this node
} __attribute__((packed));
static const int BB_LINK_MAXN = 12;

void bb_init(void);          // setup(), before the tasks start: finds the ring, keeps unflushed RTC records
void bb_boot_record(uint32_t mesh_boot, uint8_t node_num);  // once the mesh boot epoch is known
void bb_event(const char *msg);  // any task (model_event)
void bb_pulse(uint8_t ch, uint8_t res, uint32_t pulse_us, float v_before, float v_min, const char *src, const char *why);
void bb_stop(const char *who);
void bb_cont(uint8_t when, const uint8_t cls[NCH]);  // when: 0 scan, 1 at arming, 2 after disarming
void bb_link(uint8_t master, uint8_t synced, int32_t resid_us, uint16_t rtt_us, uint16_t vrest_mv, int8_t temp,
             const BbLinkN *n, int cnt, bool live);
void bb_master(uint8_t master, uint8_t prev, uint32_t epoch, const char *why);
void bb_alarm(bool on, uint8_t node, uint16_t id, const char *text);
void bb_era(uint32_t era, uint32_t fsec);
void bb_service(void);       // mesh task (or the console loop without a mesh): flush to flash when allowed
uint32_t bb_last_seq(void);  // newest seq written (RAM ring included)

#if OFW_SHOW
#include <Arduino.h>
// Read records with seq >= from in order (flash, then the RAM ring), whole records only, up to max bytes.
// *next = the seq to ask for next (0 when the end was reached); returns the bytes copied.
size_t bb_read(uint32_t from, uint8_t *out, size_t max, uint32_t *next);
void bb_rec_json(String &j, const uint8_t *rec);  // one record as a JSON object
void bb_json_info(String &j);                     // "bb":{...} summary (no trailing comma)
bool bb_valid(const uint8_t *rec, size_t avail);  // record header + length + CRC
#endif
