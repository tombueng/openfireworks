// WiFi primitives for the fleet channel and the hotspot (phase 6b, docs/FLEET_DESIGN.md section 12e): AP channel,
// channel-by-channel background scans, the hotspot station (STA) and the mDNS name nodes.local. No fleet logic here:
// mesh.cpp decides. All functions except wm_boot_channel() are called from the mesh task only (one caller: no lock).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "board.h"

#if OFW_SHOW
struct WmAp {             // one access point seen by the last scan job (deduplicated by BSSID, strongest RSSI)
    uint8_t bssid[6];
    uint8_t ch;           // its primary channel
    int8_t rssi;
    uint8_t mark;         // WM_EXACT: SSID == the job's exact SSID; WM_PREFIX: SSID starts with the job's prefix
};
static const uint8_t WM_EXACT = 1, WM_PREFIX = 2;
static const int WM_MAXAP = 40;

// Boot (net_start, before the AP starts, STA mode): where is the fleet? Scans the stored channel first (one channel,
// ~120 ms); if no AP with the SSID `exact` (or, unconfigured, with the prefix) is there, every channel 1-13 (~1.5 s).
// Returns the channel with the most such APs (ties: `stored`, then the lower one), `stored` if none is found.
// found: number of matching APs on the returned channel.
uint8_t wm_boot_channel(uint8_t stored, const char *exact, const char *prefix, int *found);
// A planned restart (fleet update, rotation restart, web update: safety reboot_step) brings the whole fleet up together
// on its stored channel: the next boot skips the scan. Marker in NVS (safety reboot_step: never while armed).
void wm_planned_restart(void);
bool wm_take_planned(void);             // net_start: was the last reset planned? (clears the marker)
extern uint32_t wm_boot_ms[2];           // last boot scan: duration of the stored-channel / other-channel part
extern int wm_boot_n[2];                 // ... APs seen (-9 = not run)

// Background scan job: one channel at a time (bit c of chmask = channel c), `dwell_ms` active scan per channel, then
// `gap_ms` back on the home channel (the mesh and the AP keep running between the channels).
bool wm_scan_begin(uint16_t chmask, uint16_t dwell_ms, uint16_t gap_ms, const char *exact, const char *prefix);
int wm_scan_step(void);                 // call every loop: 1 = finished now (results ready), 0 = running, -1 = idle
int wm_scan_results(const WmAp **list); // results of the last finished job
bool wm_scan_busy(void);
void wm_scan_cancel(void);
uint32_t wm_scan_count(void);           // scan jobs finished since boot

uint8_t wm_channel(void);               // channel of the fleet AP now
// Move the fleet AP (and with it ESP-NOW) to channel ch: the AP restarts there, its clients reconnect. A running scan
// is stopped first. Refused while the station is connected on another channel.
bool wm_set_channel(uint8_t ch);

// Hotspot station (master only). ssid / pass as stored (pass "" = open network); ch + bssid from a scan.
enum : uint8_t { WS_OFF = 0, WS_CONNECTING, WS_UP };
bool wm_sta_begin(const char *ssid, const char *pass, uint8_t ch, const uint8_t bssid[6]);
void wm_sta_end(void);
uint8_t wm_sta_state(uint32_t *ip, int8_t *rssi, uint8_t *ch);   // ip in network order
// mDNS: answer nodes.local with this address (the hotspot address of the master); 0 = stop answering it.
void wm_mdns_fleet(uint32_t ip);
#endif
