// Task stack high-water marks (FLEET_DESIGN 12i): the lowest free stack of every task, kept in RTC memory across
// resets (planned reboots, watchdog, panic) for as long as this build runs since power-on, so an operation that ends
// in a reboot (fleet update, WiFi + certificate rotation, join) is still seen after it.
#pragma once
#include <Arduino.h>

void stacks_boot(void);    // first thing in setup(): check / start the record (power-on or another build: new record)
void stacks_sample(void);  // take the current marks of the known tasks into the record (any task, preemptible)
struct xTASK_STATUS;
void stacks_fold(const struct xTASK_STATUS *ts, int n);  // an enumeration (uxTaskGetSystemState) into the record
void stacks_tick(void);    // console task, every pass of loop(): a sample every 5 s while not live
void stacks_clear(void);   // start the record again (USB "stacks clear")
// ,"tasksWorst":{...},"stackSizes":{...} for /api/diag after stacks_fold (j ends with a value; appends, no closing brace)
void stacks_json(String &j);
void stacks_print(void);   // USB "stacks": now / lowest on this build, per task (console task only)
