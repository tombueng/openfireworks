// Fleet mesh over ESP-NOW (docs/FLEET_DESIGN.md sections 3-8; phases 2-4): framing with AES-128-GCM under
// K_mesh = HKDF-SHA256(fleet secret, "mesh"), replay window per source, HELLO link measurement (RSSI EWMA +
// delivery ratio), LSA flood (full link matrix on every node), join of new nodes (X25519 + encrypted fleet
// bundle), replicated config (cfg_ver: roster, admin password hash, hotspot credentials). Phase 4: master
// election from both link directions + live lock, routed unicast with up to 2 relays, 2-way fleet time,
// STOP flood, BOOT press flood, remote commands through the master, fleet state record (/api/fleet),
// fleet session clock, node keys + fleet key rotation, replay protection across reboots.
//
// Own FreeRTOS task (priority 6: below the safety task (24) and the WiFi task (23), above the web server (5)). The ESP-NOW
// callbacks only queue. The mesh never drives hardware and never blocks the safety task; it writes NVS only
// through safety_nvs_begin() (never while armed or arming).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "board.h"

#if OFW_SHOW
#include <Arduino.h>
#include "model.h"
// net_start(): AP is up. Returns false when the mesh did not start (the network then confirms the
// firmware itself); true = the mesh task confirms a new firmware after it ran MESH_VALID_MS.
bool mesh_start(void);
void mesh_join_code(char *out, size_t n);     // setup mode: "abcd-ef01" (fingerprint of the join key)

// JSON for the web API (httpd task; read-only snapshots under the mesh mutex). No secrets.
void mesh_json_diag(String &j);               // counters, neighbours, heard fleets, join state
void mesh_json_mesh(String &j);               // self, master, nodes, link matrix, roster
void mesh_json_candidates(String &j);         // unconfigured nodes heard (JOIN_REQ)

// Admin actions (httpd task, session + CSRF checked by the caller). Executed by the mesh task: on the
// master directly, otherwise forwarded to the master. Return false + err on an invalid request.
bool mesh_join(const char *serial, uint32_t epoch_s, char *err, size_t errlen);
// phase 5: with the join code the admin read on the new node's setup page (must match the candidate's key)
bool mesh_join2(const char *serial, const char *code, uint32_t epoch_s, char *err, size_t errlen);
bool mesh_remove(int num, char *err, size_t errlen);
// Radio test controls, RAM only (a reboot restores the defaults). lr_rx / lr_tx: -1 = unchanged;
// hello: 0 = pause HELLO/LSA, 1 = run, -1 = unchanged; revert_s > 0: back to the defaults after that time.
// fleet: also send it to every node (one hop).
bool mesh_ctl(int lr_rx, int lr_tx, int hello, uint32_t revert_s, bool fleet);
struct MeshCtl {              // the same with the phase-4 receive drop test; node: only that node (0 = here)
    int lr_rx = -1, lr_tx = -1, hello = -1, rxdrop = -1;
    uint32_t rxmask = 0;      // rxdrop only for frames from these numbers (bit n = #n; 0 = all)
    uint32_t revert_s = 0;
    bool fleet = false;
    int node = 0;
};
bool mesh_ctl2(const MeshCtl &c);
// Fleet firmware update (design section 9a): after ota_finish_ex(set_boot = false) on this node, stream the
// staged image to every member; all switch at one fleet time. Status: mesh_json_fota (/api/ota/status).
bool mesh_fota_start(char *err, size_t errlen);
// phase 5: only node `target` (repair / retry of a node left out); via != 0: through that relay (a present
// neighbour on this build: it receives the image first and sends it on itself)
bool mesh_fota_start2(int target, int via, char *err, size_t errlen);
bool mesh_fota_busy(void);                    // receiving / sending a fleet update (no web upload meanwhile)
void mesh_json_fota(String &j);
void mesh_cfg_changed(void);                  // a replicated item changed locally (password: id_pw_set bumped cfg_ver)

// ---- phase 4 ----
void mesh_stop_flood(const char *who);        // any task, after safety_stop(): STOP to every node ("usb"/"web")
void mesh_json_fleet(String &j);              // GET /api/fleet: every node + alarms (from the FLEET record)
void mesh_json_fleet2(String &j, bool lite);  // phase 6a: lite = without the alarm history (most WebSocket pushes)
void mesh_json_cmd(String &j);                // GET /api/cmd: results of the last remote commands
// Remote command through the master (design section 7): target 1..99, 0 = every present node. text: one of
// mesh_cmd_valid() (posted as "@web <text>" on the target), or cues != nullptr: a cue list (one node, <= 30
// cues). rid: the id under which the result shows in mesh_json_cmd.
bool mesh_cmd_valid(const char *text);
bool mesh_cmd(int target, const char *text, const Cue *cues, int ncues, uint32_t *rid, char *err, size_t errlen);
bool mesh_rekey(char *err, size_t errlen);   // rotate the fleet key now (master only)
uint8_t mesh_kver(void);                      // fleet key version in use
// Fleet session clock for the stateless web tokens: era (random per fleet start, kept across master
// changes) + seconds. false = not known yet (member before the first FLEET record).
bool mesh_session_clock(uint32_t *era, uint32_t *sec);

// ---- phase 5 ----
bool mesh_alarm_ack(int id);                  // 0 = all; acknowledged on this node
uint32_t mesh_push_sig(void);                 // changes when the shown fleet state / alarms change (push now)
// One page of another node's black box over the mesh (non-blocking, call again): 0 = done (JSON in j),
// 1 = pending, 2 = another fetch runs, -1 = not possible, -2 = no answer.
int mesh_bb_fetch(int node, uint32_t from, String &j);
uint32_t mesh_bb_stats(uint32_t *frames);     // black box pages served to other nodes (+ frames)

// ---- phase 6a (FLEET_DESIGN 12d) ----
// Removal / rotation with the browser's clock (epoch_s: UTC; the rotated fleet certificate is valid from that
// day). A removal always rotates the fleet key + WiFi password + TLS key; mesh_rekey2(access = true) does too.
bool mesh_remove2(int num, uint32_t epoch_s, char *err, size_t errlen);
bool mesh_rekey2(bool access, uint32_t epoch_s, char *err, size_t errlen);
// Access version this node holds (newer than what the WiFi/TLS run on = restart pending); restart_ms: time
// to the coordinated restart (-1 = none planned)
uint8_t mesh_access_aid(int32_t *restart_ms);
bool mesh_rotation_busy(void);

// ---- phase 6b (FLEET_DESIGN 12e): fleet channel + hotspot ----
void mesh_chan_boot(bool moved);              // net_start: the boot scan moved this node to its fleet's channel
bool mesh_chan_eval(char *err, size_t errlen);  // re-evaluate the fleet channel (forwarded to the master)
bool mesh_chan_set(int ch, char *err, size_t errlen);  // move the fleet to channel ch now (manual; 0 = evaluate)
#endif
// Fleet time in ms (any task); false = not synced (the value is then the local estimate)
#if OFW_SHOW
bool mesh_fleet_ms(int32_t *ms);
bool mesh_fleet_us(int64_t *us);  // the same in us, 64 bit, always a value (safety task: fleet show start, LED grid)
bool mesh_running(void);
bool mesh_fleet_live_now(void);  // any present node armed / arming / waiting for BOOT / running or holding a show
#else
static inline bool mesh_fleet_ms(int32_t *) { return false; }
static inline bool mesh_fleet_us(int64_t *) { return false; }
static inline bool mesh_running(void) { return false; }
static inline bool mesh_fleet_live_now(void) { return false; }
#endif
#if !OFW_SHOW
static inline bool mesh_start(void) { return false; }
static inline bool mesh_fota_busy(void) { return false; }
static inline void mesh_stop_flood(const char *) {}
#endif
