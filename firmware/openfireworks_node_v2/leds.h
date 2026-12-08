// WS2812B chain (2 status heads + up to 24 channel LEDs) on RMT, with a 0.3 A current cap.
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct Rgb {
    uint8_t r, g, b;
};

bool leds_init(void);               // after hw_fire_rmt_init() (that channel must be allocated first)
void leds_clear(void);
void leds_set_head(int head, Rgb c);   // head 0 = D49, head 1 = D50
void leds_set_ch(int ch, Rgb c);       // ignored for channels whose LED is not fitted
void leds_set_all(Rgb c);
bool leds_show(void);               // one frame + reset gap; waits for the previous frame first
bool leds_wait_idle(int timeout_ms);
void leds_stream_kick(void);        // keep frames queued back to back (call often while streaming)
void leds_hold_data(bool level);    // T0: RGB_DATA as a plain GPIO at a level (waits for idle)
void leds_release_data(void);       // RGB_DATA back to the RMT
int  leds_count(void);              // LEDs physically in the chain
uint32_t leds_logical_hash(void);   // hash of the logical buffer (send a frame only when it changed)
uint32_t leds_sent_hash(void);      // the logical hash of the last frame sent (by anyone)
int leds_ch_lit(Rgb *first);        // channel LEDs set non-black (and the colour of the first one)
void leds_ch_hex(char *out);        // web mirror: every channel LED's logical colour, 6 hex digits each (out: NCH*6+1)
float leds_est_ma(float ma_per_colour);  // estimated chain current for the current buffer

// ---- status LED scheme state shared between tasks (lock-free; ledpat.h, FLEET_DESIGN 12f) ----
// Fleet part of the head-1 input, published by the mesh task every 250 ms (0 = no mesh):
// bits 0-1 mode (1 setup, 2 fleet), 2 alone, 3 master, 4 weak link, 5 firmware update, 6 synced, 7 client,
// 8-15 node number, 16-23 update progress + 1 (0 = none).
enum : uint32_t { LMW_SETUP = 1, LMW_FLEET = 2, LMW_ALONE = 4, LMW_MASTER = 8, LMW_WEAK = 16, LMW_OTA = 32, LMW_SYNC = 64,
                  LMW_CLIENT = 128 };
void led_mesh_publish(uint32_t w);
uint32_t led_mesh_word(void);
void led_identify_start(uint32_t ms);  // any task: blink every LED of this node white for ms (also the module LED)
bool led_identify_active(void);
void led_codes_publish(uint32_t packed);  // safety task: the codes it shows (h0 | h1 << 8 | f << 16 | num << 24)
uint32_t led_codes_packed(void);          // mesh task (STATUS) and the console
void led_monitor_start(uint32_t ms);      // USB "ledmon": the safety task logs every head colour change for ms
bool led_monitor_active(void);
void led_number_restart(void);            // USB "lednum": blink the node number on head 1 once more
bool led_number_restart_take(void);       // safety task
