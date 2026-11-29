// Safety task: owns every output that matters (chain, barriers, RMT, LEDs) and runs all tests.
#pragma once
#include <stdbool.h>
#include <stdint.h>

void safety_boot(void);                 // called first thing in setup()
void safety_start_task(void);
bool safety_post_command(const char *line);  // from the console task; false if the queue is full
void safety_net_ready(void);            // setup(): network start finished (or not built)
bool safety_nvs_begin(void);            // other tasks: may I write NVS now? (false while armed/arming)
void safety_nvs_end(void);
uint8_t safety_state_now(void);        // any task, lock-free: 0 BOOT, 1 SAFE, 2 ARMED, 3 FAULT
bool safety_live_now(void);            // any task, lock-free: armed or arming
void safety_stop(const char *who);      // hard STOP flag, any task (also declared in model.h)
void safety_stop_kick(void);            // after the STOP flood: the safety task handles the STOP now (not at its next pass)
// Any task: reboot after delay_ms, done by the safety task between commands and never while armed or
// arming (then it waits until disarmed).
void safety_request_reboot(uint32_t delay_ms, const char *why);

// ---- fleet (mesh.cpp, docs/FLEET_DESIGN.md sections 6 + 7) ----
// Live flags (lock-free, any task): the master live lock and the STATUS record.
enum : uint8_t { LIVE_ARMED = 1, LIVE_ARMING = 2, LIVE_PENDING = 4, LIVE_SEQ_RUN = 8, LIVE_SEQ_LOADED = 16 };
uint8_t safety_live_flags(void);
// A command with a tag (!= 0): its result (the events it produced, or why it was dropped) is kept in a
// small ring; safety_cmd_result() returns true once the command finished.
bool safety_post_command_tag(const char *line, uint32_t tag);
bool safety_cmd_result(uint32_t tag, char *msg, size_t n);
// A valid BOOT press on another node of the fleet (flooded, design section 7), as local esp_timer time.
// Counts only for an arm request that is pending now and was made before the press.
void safety_remote_press(int64_t press_local_us);
int64_t safety_stop_done_us(void);      // local time (esp_timer) the last STOP was handled, 0 = none

// ---- phase 7 (FLEET_DESIGN 12f): fleet-synchronous show start ----
enum : uint8_t { SHOW_NONE = 0, SHOW_SCHEDULED, SHOW_RUNNING, SHOW_DONE, SHOW_REFUSED, SHOW_STOPPED, SHOW_NOLIST };
// Last show start of this node (any task): state, lateness of the first cue (INT32_MIN = none yet), largest |lateness|
// of any cue so far (us, on the fleet clock), fleet start time T (ms, low 32 bits; 0 = a local start)
void safety_show_info(uint8_t *st, int32_t *first_us, int32_t *max_us, uint32_t *t_ms);
