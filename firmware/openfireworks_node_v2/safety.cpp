// OpenFireworks v2 respin 3 -- safety task.
//
// The ONLY task that touches the chain, the barriers, the RMT and the LEDs. Runs the boot checks,
// the self-tests T0-T5, the live continuity monitor, supervision, and (OFW_ARMING builds) arming,
// firing, cue sequences and the bench tests. The web server and the USB console only post commands
// (queue) or raise the STOP flag; they never drive hardware.
//
// Binding rules: docs/RESPIN3_BUILD_AND_FIRMWARE.md section 6. Comments "6/..." point there.
#include <Arduino.h>
#include <math.h>
#include <stdarg.h>
#include <atomic>
#include "board.h"
#include "hw.h"
#include "adcmon.h"
#include "leds.h"
#include "olog.h"
#include "stacks.h"
#include "model.h"
#include "identity.h"
#include "net.h"
#include "ota.h"
#include "bb.h"
#include "wifiman.h"
#include "mesh.h"
#include "ledpat.h"
#include "safety.h"
#include "dmx.h"

#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_attr.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/temperature_sensor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

// =============================================================================================
// State
// =============================================================================================
enum State { ST_BOOT = 0, ST_SAFE = 1, ST_ARMED = 2, ST_FAULT = 3 };
static const char *STATE_NAME[] = {"BOOT", "SAFE (disarmed)", "ARMED", "FAULT"};
static volatile State s_state = ST_BOOT;
static char s_fault[120] = "";
static const char *CLS_NAME[] = {"?", "SHORT", "MATCH", "OPEN", "NOPLUG"};

static ChanInfo s_ch[NCH];
static uint8_t s_cls_pending[NCH];      // monitor hysteresis: a class change needs 2 sweeps
static SelfTest s_st;
static BattInfo s_bt;
static float s_temp_c = NAN;
static temperature_sensor_handle_t s_tsens = nullptr;

static bool s_boot_ok = false;
static bool s_oe_phase = false;         // inside an FW_OE-on phase (barrier check suspended)
static bool s_led_auto = true;          // supervisor refreshes the status LEDs
static bool s_stream = false;           // keep LED frames streaming (T0/T4)
static bool s_busy = false;             // a command is running (monitor paused, status LED)
static int64_t s_last_pulse_end_us = -1000000000LL;
static int64_t s_disarm_at_us = -1000000000LL;
static float s_rest_v = 0.0f;           // resting VSYS, ~100 ms filter
static bool s_rest_valid = false;

// Other tasks writing NVS (httpd, mesh): a counter, so two concurrent writers cannot clear each other's
// claim. Atomic (several tasks); no arming while > 0.
static std::atomic<int> s_nvs_busy{0};
static volatile bool s_arming = false;     // arm sequence in progress
static volatile bool s_net_ready = false;  // network start finished (self-test waits for it)
static volatile int64_t s_reboot_at_us = 0;  // safety_request_reboot(): reboot due (0 = none)
static const char *volatile s_reboot_why = "";
static bool s_reboot_wait_logged = false;
// Physical factory reset: BOOT held >= 10 s, press starting within 120 s after power-on / reset.
static const int64_t FR_WINDOW_US = 120000000LL, FR_HOLD_US = 10000000LL;
static int64_t s_fr_low_since = 0;      // BOOT press being counted (0 = none)
static int64_t s_fr_high_since = 0;     // release glitch filter (a release counts after 50 ms)
static bool s_fr_logged = false;
static volatile bool s_fr_due = false;  // 10 s reached: reset at the next top-level loop pass
static const uint32_t MIN_PULSE_GAP_US = 20000;  // >= 20 ms between pulses (hold-up recharge)
static bool s_leds_ok = false;
static volatile bool s_stop_req = false;
static char s_stop_who[24] = "";
static TaskHandle_t s_safety_th = nullptr;      // the safety task (STOP wakes it)
static volatile bool s_in_cue_wait = false;     // blocked in the cue wait: safety_stop() / the wake timer notify it
static uint32_t s_stop_gen = 0;

#if OFW_ARMING
static int64_t s_armed_at_us = 0;
static float s_armed_rest_v = 0.0f;     // resting VSYS when armed (pulse clamp)
static bool s_arm_pending = false;      // web arm request waiting for the BOOT button
static int64_t s_arm_deadline_us = 0;
static int64_t s_arm_req_us = 0;        // when the pending web arm request was made
static int64_t s_btn_low_since = 0;
static int64_t s_btn_high_since = 0;   // release seen before the press counts (review 2 #2)
static int64_t s_btn_held_since = 0;
static bool s_btn_deb_low = false;      // debounced BOOT level
static int64_t s_btn_raw_since = 0;
static bool s_seq_running = false;
static Cue s_seq[MAX_CUES];
static int s_seq_n = 0, s_seq_idx = 0;
static int64_t s_seq_t0 = 0;
// fleet-synchronous start (FLEET_DESIGN 12f): the list runs on the fleet clock from fleet time T
static bool s_seq_fleet = false;
static int64_t s_seq_T_fus = 0;
static bool s_seq_started = false;   // T reached
struct CueLog {                      // last cue executions (USB "seq log")
    uint16_t idx;
    uint8_t ch, sim;
    int64_t fleet_us;                // fleet time of the execution (0 = not a fleet start: local time)
    int32_t late_us;                 // vs the due time (T + t_cue)
    int32_t gap_us;                  // time since the previous seq_step call (a late cue: what held the task)
};
static int64_t s_seq_prev_call_us = 0;
static int32_t s_prof_max[4];          // loop profile while a list runs: queue wait, command, supervise, seq + rest
static uint32_t s_prof_n = 0, s_prof_slow = 0;
static CueLog s_cuelog[16];
static int s_cuelog_i = 0, s_cuelog_n = 0;
#endif
#if OFW_BENCH
// Simulated arming (bench build ONLY, USB / fleet command "bench simarm <s>"): a cue list can be started and runs
// with its exact timing, but every cue is only logged -- nothing is driven (no barrier, chain, RMT or LED change),
// the state stays as it is (also FAULT). For timing tests of the fleet start without a firing board. Ends after its
// window (<= 600 s), at the end of the list, by STOP or disarm, and never coexists with a real arming.
static int64_t s_sim_until_us = 0;           // safety task only
static volatile uint32_t s_sim_until_ms = 0;  // the same for other tasks (32 bit: no torn read), 0 = off
static void sim_set(int64_t until_us)
{
    s_sim_until_us = until_us;
    s_sim_until_ms = until_us ? (uint32_t)(until_us / 1000) | 1u : 0;
}
static bool sim_on(void) { return s_sim_until_us && esp_timer_get_time() < s_sim_until_us && s_state != ST_ARMED; }
static bool s_sim_on_flag(void) { return s_sim_until_us != 0; }  // a window is set (expired or not)
static bool sim_on_any_task(void)
{
    uint32_t u = s_sim_until_ms;
    return u && (int32_t)(u - (uint32_t)(esp_timer_get_time() / 1000)) > 0;
}
static int64_t sim_left_ms(void) { return sim_on() ? (s_sim_until_us - esp_timer_get_time()) / 1000 : 0; }
#else
static inline bool sim_on(void) { return false; }
static inline bool sim_on_any_task(void) { return false; }
static inline bool s_sim_on_flag(void) { return false; }
static inline int64_t sim_left_ms(void) { return 0; }
#endif
// Show start record for the fleet STATUS (safety_show_info)
static portMUX_TYPE s_show_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_show_st = 0;
static int32_t s_show_first_us = INT32_MIN, s_show_max_us = 0;
static uint32_t s_show_T_ms = 0;
[[maybe_unused]] static void show_set(uint8_t st)
{
    portENTER_CRITICAL(&s_show_mux);
    s_show_st = st;
    if (st == SHOW_REFUSED || st == SHOW_NOLIST) {  // a start that did not happen: no lateness to show
        s_show_first_us = INT32_MIN;
        s_show_max_us = 0;
        s_show_T_ms = 0;
    }
    portEXIT_CRITICAL(&s_show_mux);
}
[[maybe_unused]] static Cue s_seq_upl[MAX_CUES];         // uploaded cue list (web), guarded by s_seq_mtx
[[maybe_unused]] static int s_seq_upl_n = 0;
static volatile bool s_seq_ended = false;  // the loaded list ran (completed or stopped): no longer "live"
static SemaphoreHandle_t s_seq_mtx = nullptr;

static QueueHandle_t s_cmdq = nullptr;
struct Cmd {
    char line[100];
    uint32_t gen;    // STOP generation at enqueue time (review 2 #1)
    int64_t t_us;    // enqueue time
    uint32_t tag;    // fleet command id (0 = none): result kept for safety_cmd_result()
};
// Results of tagged (fleet) commands: the events the command produced.
struct CmdRes {
    uint32_t tag;
    char msg[100];
};
static CmdRes s_res[4];
static int s_res_i = 0;
static portMUX_TYPE s_res_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_ev_total = 0;      // events logged since boot (result capture)
static volatile int64_t s_stop_done_us = 0;   // last STOP handled (fleet STOP latency)
static volatile int64_t s_remote_press_us = 0;  // BOOT press on another node (flooded)
static portMUX_TYPE s_press_mux = portMUX_INITIALIZER_UNLOCKED;  // (64-bit value between two tasks)

static SemaphoreHandle_t s_snap_mtx = nullptr;
static DevInfo s_snap_dev;
static ChanInfo s_snap_ch[NCH];

static portMUX_TYPE s_ev_mux = portMUX_INITIALIZER_UNLOCKED;
static Event s_ev[NEVENTS];
static int s_ev_head = 0, s_ev_count = 0;

static inline int64_t now_us(void) { return esp_timer_get_time(); }
static inline uint32_t up_ms(void) { return (uint32_t)(now_us() / 1000); }

// =============================================================================================
// Events (RAM ring, also echoed to the USB log)
// =============================================================================================
static volatile uint32_t s_anom_count = 0;  // "ANOMALY ..." events since boot (RDM PYRO_STATUS)
uint32_t model_anomaly_count(void) { return s_anom_count; }

void model_event(const char *fmt, ...)
{
    char m[sizeof(((Event *)0)->msg)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    uint32_t t = up_ms();
    portENTER_CRITICAL(&s_ev_mux);
    if (!strncmp(m, "ANOMALY", 7)) s_anom_count = s_anom_count + 1;
    Event &e = s_ev[s_ev_head];
    e.t_ms = t;
    memcpy(e.msg, m, sizeof(m));
    s_ev_head = (s_ev_head + 1) % NEVENTS;
    if (s_ev_count < NEVENTS) s_ev_count++;
    s_ev_total = s_ev_total + 1;
    portEXIT_CRITICAL(&s_ev_mux);
    olog("[%lu.%03lu] %s\n", (unsigned long)(t / 1000), (unsigned long)(t % 1000), m);
    bb_event(m);  // black box (RAM ring; flash only while disarmed)
}

int model_events(Event *out, int max)
{
    int n = 0;
    portENTER_CRITICAL(&s_ev_mux);
    for (int i = 0; i < s_ev_count && n < max; ++i) {
        int k = (s_ev_head - 1 - i + NEVENTS) % NEVENTS;
        out[n++] = s_ev[k];
    }
    portEXIT_CRITICAL(&s_ev_mux);
    return n;
}

// =============================================================================================
// Basic helpers
// =============================================================================================
static void supervise(void);
static void factory_reset_now(const char *who);
static void disarm_internal(const char *why, bool fault_after);
static void publish(void);

static void enter_fault(const char *why)
{
    // Channel off first, rail second (6/firing 6). If FW_OE is on (an OE phase or a pulse), the shift
    // registers hold a zero-gate word: latch it first so the gates are driven low (review 1 #4).
    if (hw_fw_oe_cmd() || hw_fw_oe_pad()) {
        hw_chain_latch();
        esp_rom_delay_us(OE_OFF_WAIT_US);
    }
    hw_fire_rmt_stop();
    hw_fw_oe(false);
    hw_fw_arm(false);
    s_oe_phase = false;
    s_stream = false;
    s_led_auto = true;
    hw_wdt_set_timeout(WDT_DISARMED_MS);  // before any WiFi call (review 2 #15)
#if OFW_ARMING
    if (s_seq_running) show_set(SHOW_STOPPED);
    s_seq_running = false;
    s_arm_pending = false;
    net_armed_txpower(false);
#endif
#if OFW_BENCH
    sim_set(0);
#endif
    if (s_state != ST_FAULT) {
        snprintf(s_fault, sizeof(s_fault), "%s", why);
        model_event("FAULT: %s (reset required)", why);
    }
    s_state = ST_FAULT;
    hw_chain_apply(w_idle(MUX_PARK), nullptr);  // best effort; FW_OE is low now
}

static void wait_ms(uint32_t ms)
{
    int64_t end = now_us() + (int64_t)ms * 1000;
    while (now_us() < end) {
        supervise();
        if (s_stream) leds_stream_kick();
        vTaskDelay(1);
    }
    supervise();
}

static float rail_avg_v(AdcIdx i, uint32_t ms)
{
    AdcAcc a0, a1;
    adc_acc(&a0);
    wait_ms(ms);
    adc_acc(&a1);
    float mv = adc_window_pin_mv(&a0, &a1, i, nullptr);
    return mv < 0 ? -1.0f : mv * DIV_GAIN / 1000.0f;
}

static float window_mux_v(const AdcAcc *a0, const AdcAcc *a1, bool *sat)
{
    float raw = 0;
    float mv = adc_window_pin_mv(a0, a1, AI_MUX, &raw);
    bool s = raw >= 4080.0f || mv >= ADC_SAT_PIN_MV;
    if (sat) *sat = s;
    if (mv < 0) return -1.0f;
    return s ? 3.30f : mv / 1000.0f;  // saturated = "no plug"
}

// MUX_ADC in pin volts over a window; saturated reads are returned as 3.30 V.
static float mux_read_pin_v(uint32_t ms, bool *sat)
{
    AdcAcc a0, a1;
    adc_acc(&a0);
    wait_ms(ms);
    adc_acc(&a1);
    return window_mux_v(&a0, &a1, sat);
}

static uint8_t classify(float v)
{
    if (v < 0) return C_UNK;
    if (v < CONT_SHORT_MAX_PIN_V) return C_SHORT;
    if (v < CONT_MATCH_MAX_PIN_V) return C_MATCH;
    if (v < CONT_OPEN_MAX_PIN_V) return C_OPEN;
    return C_NOPLUG;
}

// Coarse e-match resistance from the continuity divider (docs section 5 step 8 model):
// +3V3 -100k- MUX_ADC -mux- 47k tap - CHn -[Rm || 100k plug-detect]- VFIRE -(47k || 320k = 41k)- GND
// V/3.3 = (88k + Rx) / (188k + Rx). One ADC LSB is ~90 Ohm here, and +3V3 is assumed, so values below
// a few hundred ohms (every real e-match) cannot be resolved: the UI shows "< 0.5 kOhm".
static float r_estimate(float v)
{
    if (v <= 0 || v >= 3.25f) return -1.0f;
    float k = v / 3.30f;
    float rx = (188000.0f * k - 88000.0f) / (1.0f - k);
    if (rx < 0) rx = 0;
    if (rx >= 99000.0f) return -1.0f;           // only the plug-detect resistor: open match
    return rx * 100000.0f / (100000.0f - rx);   // remove the 100k plug-detect in parallel
}

static void set_channel_reading(int ch, float v)
{
    ChanInfo &c = s_ch[ch];
    uint8_t prev = c.cls;
    c.v_pin = v;
    c.r_est_ohm = r_estimate(v);
    c.meas_ms = up_ms();
    c.cls = classify(v);
    s_cls_pending[ch] = c.cls;
    // only a plugged -> unplugged transition clears fired/override (review 2 #7)
    if (c.cls == C_NOPLUG && prev != C_NOPLUG && prev != C_UNK && (c.fired || c.override_fire)) {
        // a plug removed: the next match is a new decision
        c.fired = false;
        c.override_fire = false;
        c.fire_res = FR_NONE;
        model_event("CH%d plug removed: fired/override cleared", ch);
    }
}

static bool chain_apply_or_fault(uint32_t w)
{
    const char *why = "";
    if (hw_chain_apply(w, &why)) return true;
    char msg[96];
    snprintf(msg, sizeof(msg), "chain apply 0x%08lx failed: %s", (unsigned long)w, why);
    enter_fault(msg);
    return false;
}

static bool mux_select(int ch) { return chain_apply_or_fault(w_idle(ch)); }

// Mux channel in the latched word (-1: parked). Decodes w_mux_for(): lo = bits 0-2, hi = bits 3-5, hi 3 = park.
static int latched_mux_ch(void)
{
    uint32_t w = hw_chain_latched();
    int lo = (int)(w & 7u), hi = (int)((w >> 3) & 7u);
    return hi < 3 ? hi * 8 + lo : -1;
}
// A channel that is not known to be empty can carry continuity current into VFIRE (VFIRE_SENSE_LIFT_V).
static bool ch_may_lift(int ch) { return ch >= 0 && ch < NCH && s_ch[ch].cls != C_NOPLUG; }
static bool any_may_lift(void)
{
    for (int ch = 0; ch < NCH; ++ch)
        if (ch_may_lift(ch)) return true;
    return false;
}
// "Rail dead" limit for a self-test peak window: raised only if a channel that may carry continuity current into
// the rail is selected in it (or was selected just before it: the sense node lags, tau 0.69 ms). A peak < 0 means
// no ADC frame arrived in the window: that is a failure, never a pass.
static float vfire_dead_limit(bool lift) { return lift ? VFIRE_DEAD_V + VFIRE_SENSE_LIFT_V : VFIRE_DEAD_V; }
static bool vfire_peak_ok(float pk, bool lift) { return pk >= 0.0f && pk <= vfire_dead_limit(lift); }
// LED-stream windows (T0 stream phase, T4): the LED PWM current steps VSYS (only ~50 uF on VSYS) and the step couples
// capacitively into the dead rail through C69 (VSYS-ARM_GATE) and C70 (ARM_GATE-VFIRE), decaying with 41k * 10 nF.
// Board 1: VSYS frame means 5.6 .. 6.4 V, VFIRE peak 0.35 V with Q27 off (ratio ~0.4-0.5 of the swing). Allowance:
// half the VSYS swing measured in the same window, capped at VFIRE_STREAM_ALLOW_MAX_V, so a partial Q27 turn-on or
// a glitch cannot hide under a large swing (weak cells). Not stacked on the continuity lift: the larger one counts.
static float stream_allow_v(void)
{
    const float lo = adc_low_rail_v(AI_VBAT), hi = adc_peak_rail_v(AI_VBAT);
    float a = (lo >= 0.0f && hi > lo) ? 0.5f * (hi - lo) : 0.0f;
    return a > VFIRE_STREAM_ALLOW_MAX_V ? VFIRE_STREAM_ALLOW_MAX_V : a;
}

// 6/self-test: every OE-on phase starts with a verified word latched while FW_OE was low and
// ends by latching zeros while FW_OE is still on, >= 5 us, then FW_OE off.
static bool oe_phase_begin(void)
{
    s_oe_phase = true;
    hw_fw_oe(true);
    if (!hw_oe_rb_wait(false, OE_RB_TIMEOUT_US)) {
        olog("   OE_RB did not go to 0 within 10 us of FW_OE on\n");
        return false;
    }
    return true;
}

static bool oe_phase_end(void)
{
    hw_chain_latch();  // the shift register holds a zero-gate word: gates driven low via 150R
    esp_rom_delay_us(OE_OFF_WAIT_US);
    hw_fw_oe(false);
    bool ok = hw_oe_rb_wait(true, OE_RB_TIMEOUT_US);
    s_oe_phase = false;
    if (!ok) olog("   OE_RB did not return to 1 within 10 us of FW_OE off\n");
    return ok;
}

[[maybe_unused]] static float lag_correct(float sensed, float before, float t_us)
{
    if (t_us <= 0) return sensed;
    float e = expf(-t_us / SENSE_TAU_US);
    if (e > 0.95f) return sensed;  // too early to correct meaningfully
    return (sensed - before * e) / (1.0f - e);
}

// =============================================================================================
// LEDs (colour code: README.md "LED colour code")
// =============================================================================================
static const uint8_t LV = 16;
static Rgb rgb(uint8_t r, uint8_t g, uint8_t b) { return Rgb{r, g, b}; }

#if OFW_ARMING
static bool ch_eligible(int ch, const char **why);
#endif

static void led_channels(bool blink)
{
    for (int ch = 0; ch < NCH; ++ch) {
        const ChanInfo &c = s_ch[ch];
        Rgb col = rgb(0, 0, 0);
        if (s_state == ST_ARMED) {
#if OFW_ARMING
            if (c.fire_res == FR_ABORT || c.fire_res == FR_ERROR) {
                col = blink ? rgb(LV, 0, 0) : rgb(0, 0, 0);
            } else if (c.fired && !c.override_fire) {
                col = rgb(LV / 2, LV / 2, LV / 2);  // fired: dim white
            } else if (ch_eligible(ch, nullptr)) {
                col = c.override_fire ? rgb(32, 0, 16) : rgb(32, 0, 0);  // will fire: red (pink = override)
            }
#endif
        } else if (c.fired && c.cls != C_NOPLUG) {
            col = rgb(LV / 2, LV / 2, LV / 2);  // fired, plug still in: dim white
        } else {
            switch (c.cls) {
                case C_MATCH: col = c.override_fire ? rgb(0, LV, LV) : rgb(0, LV, 0); break;
                case C_OPEN: col = c.override_fire ? rgb(0, LV, LV) : rgb(LV, LV / 2, 0); break;
                case C_SHORT: col = rgb(LV, 0, 0); break;
                case C_UNK: col = rgb(0, 0, 4); break;
                default: break;  // no plug: off
            }
        }
        leds_set_ch(ch, col);
    }
}

// Status display (ledpat.h, FLEET_DESIGN 12f): head 0 = safety, head 1 = fleet / radio, both from led_codes() --
// the same codes go to the mesh STATUS record (UI mirror). Evaluated every 10 ms; a frame is sent only when a colour
// changed (or every 200 ms) and never in the 5 ms before a due cue (leds_show waits for a previous frame still on the
// wire, <= 1.1 ms; the inputs from other tasks are lock-free).
static int64_t s_num_t0 = 0;           // power-up number blink: local start time (0 = not started yet)
static int64_t s_led_next = 0;         // next evaluation (local time): on the fleet 10 ms grid when synced
static int64_t s_led_shown_us = 0;     // last frame sent
static uint32_t s_ledmon_last = 0xFFFFFFFFu;
#if OFW_ARMING
static int64_t s_seq_next_us = 0;      // local time of the next due cue while a sequence runs (0 = none)
#endif

static bool any_plug(void)
{
    for (int ch = 0; ch < NCH; ++ch)
        if (s_ch[ch].cls == C_MATCH || s_ch[ch].cls == C_OPEN || s_ch[ch].cls == C_SHORT) return true;
    return false;
}

static void led_status(bool force = true)
{
    int64_t t = now_us();
    uint32_t tl = (uint32_t)(t / 1000);
    bool blink = ((t / 250000) & 1) != 0;
    uint32_t mw = led_mesh_word();
    int64_t fus = 0;
    bool fsync = (mw & LMW_SYNC) && mesh_fleet_us(&fus);
    uint32_t grid = fsync ? (uint32_t)(fus / 1000) : tl;  // all synced nodes: the same phase
    int64_t fr = s_fr_low_since ? t - s_fr_low_since : 0;
    uint8_t lf = safety_live_flags();
    LedIn in = {};
    in.state = (uint8_t)s_state;
#if OFW_ARMING
    in.arm_pending = s_arm_pending;
#endif
    in.busy = s_busy;
    in.selftest_ok = s_st.overall == TR_PASS;
    in.batt_low = s_rest_valid && s_rest_v >= VSYS_PRESENT_V && s_rest_v < ARM_MIN_REST_V;
    in.freset = fr >= 1000000 || s_fr_due;
    in.live = (lf & (LIVE_ARMED | LIVE_ARMING | LIVE_PENDING | LIVE_SEQ_RUN)) != 0;
    in.mode = (uint8_t)(mw & 3);
    in.alone = mw & LMW_ALONE;
    in.master = mw & LMW_MASTER;
    in.weak = mw & LMW_WEAK;
    in.ota = mw & LMW_OTA;
    in.synced = fsync;
    in.client = mw & LMW_CLIENT;
    in.num = (uint8_t)(mw >> 8);
    if (led_number_restart_take()) s_num_t0 = 0;                                // USB "lednum": once more
    if (!s_num_t0 && in.num && in.mode == 2 && !in.live) s_num_t0 = t ? t : 1;  // once per boot
    uint32_t tnum = s_num_t0 ? (uint32_t)((t - s_num_t0) / 1000) : 0;
    in.number_now = s_num_t0 && tnum < ledpat_number_ms(in.num) && !in.live;
    in.identify = led_identify_active();
    LedCodes c = led_codes(in);
    led_codes_publish((uint32_t)c.h0 | (uint32_t)c.h1 << 8 | (uint32_t)c.f << 16 | (uint32_t)c.num << 24);
    LedRgb a = ledpat_head0(c, tl, grid), b = ledpat_head1(c, grid, tnum);
    leds_set_head(0, rgb(a.r, a.g, a.b));
    leds_set_head(1, rgb(b.r, b.g, b.b));
    int pct = (int)((mw >> 16) & 0xFF) - 1;
    if (c.f & LF_IDENT_ALL) {  // identify, nothing live: the channel LEDs blink with head 1
        for (int ch = 0; ch < NCH; ++ch) leds_set_ch(ch, rgb(b.r, b.g, b.b));
    } else if (pct >= 0 && !in.live && s_state != ST_ARMED && !s_arming && !any_plug()) {
        int k = (pct * NCH + 50) / 100;  // update progress bar (only when no channel needs its diagnosis colour)
        for (int ch = 0; ch < NCH; ++ch) leds_set_ch(ch, ch < k ? rgb(8, 0, 8) : rgb(0, 0, 0));
    } else {
        led_channels(blink);
    }
    if (in.freset) {  // factory-reset countdown: channels fill up
        int k = s_fr_due ? NCH : (int)(fr * NCH / FR_HOLD_US);
        for (int ch = 0; ch < NCH; ++ch) leds_set_ch(ch, ch < k ? rgb(LV, LV, LV) : rgb(0, 0, 0));
    }
    // next evaluation on the fleet 10 ms grid: every synced node changes its heads at the same fleet instants
    s_led_next = t + (fsync ? 10000 - (fus % 10000 + 10000) % 10000 : 10000);
    uint32_t h = leds_logical_hash();  // (compared with the last frame anyone sent: tests write frames too)
    if (force || h != leds_sent_hash() || t - s_led_shown_us >= 200000) {
        if (leds_show()) s_led_shown_us = t;
    }
    if (led_monitor_active()) {  // USB "ledmon": every change of the heads, with the fleet time
        Rgb c0 = {0, 0, 0};
        int nlit = leds_ch_lit(&c0);
        uint32_t m = (uint32_t)a.r | (uint32_t)a.g << 8 | (uint32_t)a.b << 16;
        m = m * 31u + ((uint32_t)b.r | (uint32_t)b.g << 8 | (uint32_t)b.b << 16) + c.f * 7u + c.h0 * 131u + c.h1 * 1031u;
        m = m * 33u + (uint32_t)nlit * 977u + c0.r + c0.g * 3u + c0.b * 5u;
        if (m != s_ledmon_last) {
            s_ledmon_last = m;
            olog("ledmon %s %lu.%03lu h0 %s (%u,%u,%u) | h1 %s%s%s%s%s (%u,%u,%u) | ch %d lit (%u,%u,%u)\n", fsync ? "F" : "L",
                 (unsigned long)(grid / 1000), (unsigned long)(grid % 1000), LEDPAT_NAMES[c.h0], a.r, a.g, a.b, LEDPAT_NAMES[c.h1],
                 c.f & LF_SYNC ? " +sync" : "", c.f & LF_MASTER ? " +master" : "", c.f & LF_CLIENT ? " +client" : "",
                 c.f & LF_IDENT ? " +IDENTIFY" : "", b.r, b.g, b.b, nlit, c0.r, c0.g, c0.b);
        }
    } else {
        s_ledmon_last = 0xFFFFFFFFu;
    }
}

// BOOT held >= 10 s, press started within the first 120 s after power-on / reset, any state except
// ARMED / arming / a pending web arm request (that one wants a short BOOT press: a press > 3 s is ignored
// there, so the two never meet). A release shorter than 50 ms (bounce) does not cancel. The reset itself
// runs from the safety task's top level (factory_reset_now), not inside a test or command.
static void factory_btn_step(int64_t t)
{
    if (s_fr_due) return;
    bool low = gpio_get_level((gpio_num_t)PIN_BOOT_BTN) == 0;
#if OFW_ARMING
    bool blocked = s_state == ST_ARMED || s_arming || s_arm_pending;
#else
    bool blocked = s_state == ST_ARMED || s_arming;
#endif
    if (blocked) {
        s_fr_low_since = 0;
        return;
    }
    if (low) {
        s_fr_high_since = 0;
        if (!s_fr_low_since && t < FR_WINDOW_US) {
            s_fr_low_since = t;
            s_fr_logged = false;
        }
    } else if (s_fr_low_since) {
        if (!s_fr_high_since) s_fr_high_since = t;
        if (t - s_fr_high_since > 50000) {
            if (s_fr_logged) model_event("factory reset cancelled (BOOT released)");
            s_fr_low_since = 0;
        }
        return;
    }
    if (!s_fr_low_since) return;
    int64_t held = t - s_fr_low_since;
    if (held >= 1000000 && !s_fr_logged) {
        s_fr_logged = true;
        model_event("BOOT held: factory reset in 9 s -- release to cancel");
    }
    if (held >= FR_HOLD_US) {
        s_fr_due = true;
        model_event("BOOT held 10 s: factory reset");
    }
}

// =============================================================================================
// Snapshot for the web server
// =============================================================================================
static void publish(void)
{
    if (!s_snap_mtx || xSemaphoreTake(s_snap_mtx, 0) != pdTRUE) return;  // never block the safety task
    AdcFrame f;
    adc_frame(&f);
    DevInfo &d = s_snap_dev;
    d.state = (uint8_t)s_state;
    snprintf(d.fault, sizeof(d.fault), "%s", s_fault);
    d.vsys = adc_frame_rail_v(&f, AI_VBAT);
    d.vsys_rest = s_rest_v;
    d.vfire = adc_frame_rail_v(&f, AI_VFIRE);
    d.v5led_est = d.vsys_rest > 5.3f ? 5.0f : (d.vsys_rest > 0.5f ? d.vsys_rest - 0.3f : 0.0f);
    d.temp_c = s_temp_c;
    d.oe_rb = hw_oe_rb();
    d.fw_oe = hw_fw_oe_cmd();
    d.oe_pad = hw_fw_oe_pad();
    d.fw_arm = hw_fw_arm_cmd();
    d.latched = hw_chain_latched();
    d.uptime_ms = up_ms();
    d.wdt_ms = hw_wdt_timeout_ms();
    d.st = s_st;
    d.batt = s_bt;
    d.pulse_ms = id_settings()->pulse_ms10 / 10.0f;
    d.arm_button_required = id_settings()->arm_button != 0;
    d.arm_timeout_s = ARM_TIMEOUT_MS / 1000;
    d.arming_built = OFW_ARMING;
    d.bench_built = OFW_BENCH;
#if OFW_ARMING
    d.armed_ms = s_state == ST_ARMED ? (uint32_t)(s_armed_at_us / 1000) : 0;
    d.arm_pending = s_arm_pending;
    d.arm_pending_left_ms = s_arm_pending ? (uint32_t)((s_arm_deadline_us - now_us()) / 1000) : 0;
    d.seq_running = s_seq_running;
    d.seq_idx = s_seq_idx;
    d.seq_n = s_seq_running ? s_seq_n : s_seq_upl_n;
    d.seq_t_ms = s_seq_running && now_us() > s_seq_t0 ? (uint32_t)((now_us() - s_seq_t0) / 1000) : 0;
    for (int ch = 0; ch < NCH; ++ch) s_ch[ch].eligible = ch_eligible(ch, nullptr);
#endif
    memcpy(s_snap_ch, s_ch, sizeof(s_snap_ch));
    xSemaphoreGive(s_snap_mtx);
}

bool model_snapshot(DevInfo *d, ChanInfo ch[NCH], int timeout_ms)
{
    if (!s_snap_mtx || xSemaphoreTake(s_snap_mtx, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return false;
    *d = s_snap_dev;
    if (ch) memcpy(ch, s_snap_ch, sizeof(s_snap_ch));
    xSemaphoreGive(s_snap_mtx);
    return true;
}

int model_ch_classes(uint8_t cls[NCH])
{
    if (!s_snap_mtx || xSemaphoreTake(s_snap_mtx, pdMS_TO_TICKS(5)) != pdTRUE) return 0;
    for (int i = 0; i < NCH; ++i) cls[i] = s_snap_ch[i].cls;
    xSemaphoreGive(s_snap_mtx);
    return NCH;
}

// =============================================================================================
// Supervisor: called about every millisecond from the safety task (also inside every wait).
// The only place that feeds the RTC watchdog (besides the bounded fire/arm busy loops).
// =============================================================================================
static uint32_t s_last_seq = 0;
static int64_t s_last_frame_us = 0;
static int64_t s_last_frame_seen_us = 0;
[[maybe_unused]] static int64_t s_vsys_low_since = 0;
[[maybe_unused]] static int64_t s_ratio_low_since = 0;
static int64_t s_hot_since = 0;
static int64_t s_lift_until_us = 0;   // raised hot-rail limit until then (continuity lift, see board.h)
static int64_t s_adc_restart_us = 0;  // last ADC conversion restart request (stall recovery, any state)
static int64_t s_adc_rs_win_us = 0;   // start of the current restart-counting window
static int s_adc_rs_n = 0;            // restart requests in that window
// Field policy (owner, 2026-12-07): a hobby show device. Measurements are recorded for the analysis afterwards
// ("why did J7 not go off, was its match odd?"); they never disarm the node. Only faults that could make the NEXT
// pulse hit a different channel than commanded (post-pulse chain readback, failed re-park, barrier 2 / OE_RB) and
// operator actions (STOP, disarm, arm timeout, end of the cue list) still disarm. A pre-pulse pattern mismatch only
// refuses that pulse. note_anomaly() rate-limits one event per kind to once per 10 s.
enum Anom { AN_VSYS_LOSS = 0, AN_RATIO, AN_REST, AN_ADC, AN_ADC_MANY, AN_N };
static int64_t s_anom_next_us[AN_N];
static void note_anomaly(Anom k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note_anomaly(Anom k, const char *fmt, ...)
{
    int64_t t = now_us();
    if (t < s_anom_next_us[k]) return;
    s_anom_next_us[k] = t + 10000000LL;
    char m[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    model_event("ANOMALY%s: %s", s_state == ST_ARMED ? " (armed, kept)" : "", m);
}
static int64_t s_oe_bad_since = 0;
static int64_t s_pub_next = 0;
static int32_t s_temp_read_max_us = 0;  // longest temperature sensor read (USB "seq log")
static int64_t s_temp_next = 0;

static void handle_stop(void)
{
    if (!s_stop_req) return;
    s_stop_req = false;
    s_stop_gen++;
    bb_stop(s_stop_who);
    if (s_cmdq) xQueueReset(s_cmdq);  // nothing queued before the STOP may run after it (review 2 #1)
    s_stop_done_us = now_us();
#if OFW_ARMING
    bool was_seq = s_seq_running, was_pending = s_arm_pending;
    if (was_seq) {
        s_seq_ended = true;
        show_set(SHOW_STOPPED);
    }
#if OFW_BENCH
    if (s_sim_until_us) model_event("STOP (%s): simulated arming ended", s_stop_who);
    sim_set(0);
#endif
    s_seq_running = false;
    s_arm_pending = false;
    if (s_state == ST_ARMED) {
        char why[48];
        snprintf(why, sizeof(why), "STOP (%s)", s_stop_who);
        disarm_internal(why, false);
    } else if (was_seq || was_pending) {
        model_event("STOP (%s): sequence/arm request cancelled", s_stop_who);
    }
#endif
}

static void supervise(void)
{
    hw_wdt_feed();
    handle_stop();
    int64_t t = now_us();
    // Checks that need no ADC data run on every pass, also while the conversion is stopped (review 2026-12-07):
    // barrier 2 (OE_RB must read 1 while FW_OE is low) and the arm timeout.
    if (s_state == ST_ARMED) {
#if OFW_ARMING
        if (!s_oe_phase && !hw_oe_rb()) {
            if (!s_oe_bad_since) s_oe_bad_since = t;
            if (t - s_oe_bad_since > 1000) {  // > 1 ms (t in us)
                disarm_internal("OE_RB low while armed (barrier 2 lost)", true);
                return;
            }
        } else {
            s_oe_bad_since = 0;
        }
        if (t - s_armed_at_us > (int64_t)ARM_TIMEOUT_MS * 1000) {
            disarm_internal("arm timeout", false);
            return;
        }
#endif
    } else if (!s_oe_phase && !hw_fw_oe_cmd() && !hw_oe_rb() && s_state != ST_FAULT && s_boot_ok) {
        if (!s_oe_bad_since) s_oe_bad_since = t;  // disarmed, FW_OE low -> GATE_OE_N must be high
        if (t - s_oe_bad_since > 5000) enter_fault("OE_RB low with FW_OE off (GATE_OE_N stuck low)");
    } else {
        s_oe_bad_since = 0;
    }
    AdcFrame f;
    adc_frame(&f);
    if (f.seq != s_last_seq) {
        if (s_last_frame_seen_us && s_state != ST_ARMED && t - s_last_frame_seen_us > (int64_t)ADC_STALL_MS * 1000)
            olog("no new ADC frame seen for %ld ms\n", (long)((t - s_last_frame_seen_us) / 1000));
        s_last_frame_seen_us = t;
        float dt = s_last_frame_us ? (float)(f.t_mid_us - s_last_frame_us) : 0.0f;
        s_last_seq = f.seq;
        s_last_frame_us = f.t_mid_us;
        float vs = adc_frame_rail_v(&f, AI_VBAT);
        float vf = adc_frame_rail_v(&f, AI_VFIRE);
        // resting VSYS: first-order filter, tau 100 ms, frozen during and 20 ms after a pulse
        if (t - s_last_pulse_end_us > (int64_t)POST_PULSE_HOLDOFF_US) {
            if (!s_rest_valid) {
                s_rest_v = vs;
                s_rest_valid = true;
            } else if (dt > 0) {
                float k = dt / (100000.0f + dt);
                s_rest_v += k * (vs - s_rest_v);
            }
        }
        if (s_state == ST_ARMED) {
#if OFW_ARMING
            if (t - s_last_pulse_end_us >= (int64_t)POST_PULSE_HOLDOFF_US) {
                if (vs < VSYS_LOSS_V) {  // loss of power: VSYS < 3.5 V for > 2 ms
                    if (!s_vsys_low_since) s_vsys_low_since = t;
                    if (t - s_vsys_low_since > (int64_t)VSYS_LOSS_US)
                        note_anomaly(AN_VSYS_LOSS, "VSYS %.2f V < 3.5 V > 2 ms", vs);
                } else {
                    s_vsys_low_since = 0;
                }
                if (vs > VSYS_PRESENT_V && vf < ARMED_MIN_RATIO * vs) {  // the rail must follow VSYS
                    if (!s_ratio_low_since) s_ratio_low_since = t;
                    if (t - s_ratio_low_since > 2000)
                        note_anomaly(AN_RATIO, "VFIRE %.2f < 0.8 x VSYS %.2f V", vf, vs);
                } else {
                    s_ratio_low_since = 0;
                }
                if (s_rest_valid && s_rest_v < REST_DISARM_V)
                    note_anomaly(AN_REST, "rest VSYS %.2f V < 4.0 V (weak cells)", s_rest_v);
            }
#endif
        } else {
            // Disarmed: the rail must be dead (VFIRE_SNS detects a silently hot rail). While the mux is (or was
            // VFIRE_LIFT_HOLD_US ago) on a channel with a plug, continuity current lifts the rail: raised limit.
            if (ch_may_lift(latched_mux_ch())) s_lift_until_us = t + (int64_t)VFIRE_LIFT_HOLD_US;
            float hot_v = t < s_lift_until_us ? VFIRE_HOT_ALARM_V + VFIRE_SENSE_LIFT_V : VFIRE_HOT_ALARM_V;
            if (t - s_disarm_at_us > 30000 && vf > hot_v) {
                if (!s_hot_since) s_hot_since = t;
                if (t - s_hot_since > 50000 && s_state != ST_FAULT) {
                    char m[80];
                    snprintf(m, sizeof(m), "VFIRE %.2f V while disarmed (hot rail)", vf);
                    enter_fault(m);
                }
            } else {
                s_hot_since = 0;
            }
        }
    } else if (s_boot_ok && s_last_frame_seen_us && s_state != ST_FAULT &&
               t - s_last_frame_seen_us > (int64_t)ADC_STALL_MS * 1000) {
        // ADC frames stopped (radio PHY / flash activity, see board.h): restart the conversion and record it. Never
        // disarms or faults (field policy above); a self-test or pre-arm window without frames fails on its own.
        if (!s_adc_restart_us || t - s_adc_restart_us > (int64_t)ADC_RESTART_GAP_MS * 1000) {
            s_adc_restart_us = t;
            if (!s_adc_rs_win_us || t - s_adc_rs_win_us > (int64_t)ADC_RESTART_WINDOW_MS * 1000) {
                s_adc_rs_win_us = t;
                s_adc_rs_n = 0;
            }
            if (++s_adc_rs_n > ADC_RESTART_MAX)
                note_anomaly(AN_ADC_MANY, "ADC keeps stopping (%d restarts / %lu s)", s_adc_rs_n,
                             (unsigned long)(ADC_RESTART_WINDOW_MS / 1000));
            adc_request_restart();  // done by adcmon's own "adc" task (owner of the driver's ADC lock)
            // A single stop while disarmed (typically at radio start, ~2/6.5/8 s after boot) is routine: console
            // line only. Armed, it is an anomaly event for the post-show analysis.
            if (s_state == ST_ARMED)
                note_anomaly(AN_ADC, "ADC stopped %ld ms, restarted", (long)((t - s_last_frame_seen_us) / 1000));
            else
                olog("ADC stopped %ld ms, restarted\n", (long)((t - s_last_frame_seen_us) / 1000));
        }
    }
    factory_btn_step(t);
#if OFW_ARMING
    if (s_state == ST_SAFE && !s_fr_low_since && gpio_get_level((gpio_num_t)PIN_BOOT_BTN) == 0) {
        if (!s_btn_held_since) s_btn_held_since = t;
        if (t - s_btn_held_since > 10000000) {
            model_event("WARNING: BOOT button held > 10 s (stuck or pressed by the lid?)");
            s_btn_held_since = t + 600000000LL;  // repeat after 10 min
        }
    } else if (s_btn_held_since && s_btn_held_since < t) {
        s_btn_held_since = 0;
    }
#endif
#if OFW_ARMING
    bool seq_run = s_seq_running;
#else
    bool seq_run = false;
#endif
    // (the sensor read holds this task up to ~0.45 ms (measured): not while armed and not while a cue list runs)
    if (s_tsens && s_state != ST_ARMED && !seq_run && t >= s_temp_next) {
        s_temp_next = t + 5000000;
        float c;
        int64_t t0 = now_us();
        if (temperature_sensor_get_celsius(s_tsens, &c) == ESP_OK) s_temp_c = c;
        int32_t d = (int32_t)(now_us() - t0);
        if (d > s_temp_read_max_us) s_temp_read_max_us = d;
    }
    if (s_led_auto && !s_stream && t >= s_led_next) {
        s_led_next = t + 10000;  // (led_status aligns it to the fleet grid)
#if OFW_ARMING
        bool hold = s_seq_running && s_seq_next_us && s_seq_next_us - t < 5000;  // keep the RMT free for a due cue
#else
        bool hold = false;
#endif
        if (!hold) led_status(false);
    }
    if (t >= s_pub_next) {
        s_pub_next = t + 100000;
        publish();
    }
}

// =============================================================================================
// Live continuity monitor (disarmed, idle only): one channel per ~10 ms, a sweep every second.
// =============================================================================================
static int s_mon_phase = 0, s_mon_ch = 0;
static bool s_bb_cont_after = false;  // black box: log the continuity of the first sweep after a disarm
static void bb_cont_now(uint8_t when)  // the channel classes as they are now -> black box
{
    uint8_t cls[NCH];
    for (int i = 0; i < NCH; ++i) cls[i] = s_ch[i].cls;
    bb_cont(when, cls);
}
static int64_t s_mon_t = 0, s_mon_next_sweep = 0;
static AdcAcc s_mon_a0;

static void monitor_step(void)
{
    bool allowed = s_state == ST_SAFE && !s_busy && !s_oe_phase && s_boot_ok;
#if OFW_ARMING
    allowed = allowed && !s_seq_running;
#endif
    if (!allowed) {
        if (s_mon_phase != 0 && s_state == ST_SAFE && !s_oe_phase) mux_select(MUX_PARK);
        s_mon_phase = 0;
        return;
    }
    int64_t t = now_us();
    switch (s_mon_phase) {
        case 0:
            if (t < s_mon_next_sweep) return;
            s_mon_ch = 0;
            s_mon_phase = 1;
            // fall through
        case 1:
            if (!mux_select(s_mon_ch)) return;
            s_mon_t = t;
            s_mon_phase = 2;
            return;
        case 2:
            if (t - s_mon_t < (int64_t)MUX_SETTLE_MS * 1000) return;
            adc_acc(&s_mon_a0);
            s_mon_t = t;
            s_mon_phase = 3;
            return;
        case 3: {
            if (t - s_mon_t < (int64_t)ADC_AVG_MS * 1000) return;
            AdcAcc a1;
            adc_acc(&a1);
            float v = window_mux_v(&s_mon_a0, &a1, nullptr);
            uint8_t cls = classify(v);
            ChanInfo &c = s_ch[s_mon_ch];
            if (cls != c.cls) {
                if (s_cls_pending[s_mon_ch] == cls) {  // seen twice in a row: accept
                    model_event("CH%d %s -> %s (%.2f V)", s_mon_ch, CLS_NAME[c.cls], CLS_NAME[cls], v);
                    set_channel_reading(s_mon_ch, v);
                } else {
                    s_cls_pending[s_mon_ch] = cls;
                    c.v_pin = v;
                    c.meas_ms = up_ms();
                }
            } else {
                set_channel_reading(s_mon_ch, v);
            }
            if (++s_mon_ch >= NCH) {
                mux_select(MUX_PARK);
                s_mon_phase = 0;
                if (s_bb_cont_after) {
                    s_bb_cont_after = false;
                    bb_cont_now(2);
                }
                s_mon_next_sweep = t + (int64_t)MONITOR_SWEEP_MS * 1000;
            } else {
                s_mon_phase = 1;
            }
            return;
        }
    }
}

// =============================================================================================
// Self-tests (6/power-up self-test). FW_ARM is low throughout.
// =============================================================================================
static bool t0_rail_dead_inner(void);
static bool t0_rail_dead(void)
{
    bool ok = t0_rail_dead_inner();
    if (s_stream) {
        s_stream = false;
        leds_wait_idle(20);
    }
    if (hw_fw_oe_cmd() == false) {
        hw_pin_force(PIN_SCK, false);
        hw_pin_force(PIN_MOSI, false);
        hw_pin_force(PIN_RCLK, false);
    }
    leds_release_data();
    s_led_auto = true;  // every return path restores the status display (review 2 #3)
    return ok;
}

static bool t0_rail_dead_inner(void)
{
    olog("T0 rail dead (all mux codes, SCK/MOSI/RCLK/RGB_DATA held high, LED stream)\n");
    bool ok = true;
    const bool lift = any_may_lift();  // stepping crosses every channel (classes unknown before the first scan)
    adc_peak_reset();
    for (int code = -1; code < NCH && ok; ++code) {
        if (!mux_select(code)) return false;
        wait_ms(2);
    }
    float pk = adc_peak_rail_v(AI_VFIRE);
    olog("   mux stepping: VFIRE peak %.2f V (limit %.2f V)\n", pk, vfire_dead_limit(lift));
    if (!vfire_peak_ok(pk, lift)) {
        olog("   FAIL: VFIRE peak %.2f V while stepping the mux codes (limit %.2f V)\n", pk, vfire_dead_limit(lift));
        ok = false;
    }
    const struct {
        int pin;
        const char *name;
    } held[] = {{PIN_RGB, "RGB_DATA"}, {PIN_MOSI, "MOSI"}, {PIN_SCK, "SCK"}, {PIN_RCLK, "RCLK"}};
    s_led_auto = false;
    // park first (the stepping ended on CH23): the held-pin and stream phases then see no continuity lift
    if (!mux_select(MUX_PARK)) return false;
    wait_ms(5);
    for (auto &h : held) {
        if (h.pin == PIN_RCLK) {
            // SCK high clocked one bit into the chain: re-shift IDLE before RCLK latches it.
            if (!mux_select(MUX_PARK)) return false;
        }
        adc_peak_reset();
        if (h.pin == PIN_RGB) {
            leds_hold_data(true);
        } else {
            hw_pin_force(h.pin, true);
        }
        wait_ms(5);
        if (h.pin == PIN_RGB) {
            leds_release_data();
        } else {
            hw_pin_force(h.pin, false);
        }
        pk = adc_peak_rail_v(AI_VFIRE);
        olog("   %s held high: VFIRE peak %.2f V\n", h.name, pk);
        if (!vfire_peak_ok(pk, false)) {
            olog("   FAIL: VFIRE peak %.2f V with %s held high\n", pk, h.name);
            ok = false;
        }
    }
    if (!mux_select(MUX_PARK)) return false;
    leds_set_all(rgb(255, 255, 255));  // a full frame (capped to ~0.28 A), streamed back to back
    leds_show();
    s_led_auto = false;
    adc_peak_reset();
    s_stream = true;
    wait_ms(50);
    s_stream = false;
    leds_wait_idle(20);
    s_led_auto = true;
    pk = adc_peak_rail_v(AI_VFIRE);
    const float stream_lim = VFIRE_DEAD_V + stream_allow_v();
    olog("   LED stream: VFIRE peak %.2f V, VSYS %.2f .. %.2f V (frame means), limit %.2f V\n", pk,
         adc_low_rail_v(AI_VBAT), adc_peak_rail_v(AI_VBAT), stream_lim);
    if (pk < 0.0f || pk > stream_lim) {
        olog("   FAIL: VFIRE peak %.2f V while streaming LED frames\n", pk);
        ok = false;
    }
    olog("   T0 %s\n", ok ? "pass" : "FAIL");
    return ok;
}

static bool t1_chain(void)
{
    olog("T1 chain readback (IDLE, ones, zeros, 0xAA.., 0x55.., walking 1, walking 0)\n");
    bool ok = true;
    uint32_t pats[6] = {w_idle(MUX_PARK), 0xFFFFFFFFu, 0x00000000u, 0xAAAAAAAAu, 0x55555555u, 0x0F0F0F0Fu};
    for (uint32_t p : pats) {
        if (!hw_chain_load(p)) {
            olog("   FAIL: pattern 0x%08lx\n", (unsigned long)p);
            ok = false;
        }
    }
    for (int b = 0; b < 32 && ok; ++b) {
        if (!hw_chain_load(1u << b)) {
            olog("   FAIL: walking one bit %d\n", b);
            ok = false;
        }
        if (!hw_chain_load(~(1u << b))) {
            olog("   FAIL: walking zero bit %d\n", b);
            ok = false;
        }
    }
    // Nothing above was latched; put a zero-gate word back into the shift register and latch it.
    if (!chain_apply_or_fault(hw_chain_latched() & ~W_GATE_MASK)) return false;
    olog("   T1 %s\n", ok ? "pass" : "FAIL");
    return ok;
}

static bool scan_channels(bool print)
{
    if (s_state == ST_ARMED) {
        olog("never measure continuity while armed\n");
        return false;
    }
    for (int ch = 0; ch < NCH; ++ch) {
        if (!mux_select(ch)) return false;
        wait_ms(MUX_SETTLE_MS);
        set_channel_reading(ch, mux_read_pin_v(ADC_AVG_MS, nullptr));
    }
    if (!mux_select(MUX_PARK)) return false;
    if (print) {
        int nshort = 0, nplug = 0;
        olog("continuity (MUX_ADC pin volts; short<%.2f match<%.2f open<%.2f, else no plug)\n",
             CONT_SHORT_MAX_PIN_V, CONT_MATCH_MAX_PIN_V, CONT_OPEN_MAX_PIN_V);
        for (int ch = 0; ch < NCH; ++ch) {
            const ChanInfo &c = s_ch[ch];
            char r[16] = "";
            if (c.cls == C_MATCH || c.cls == C_SHORT) {
                snprintf(r, sizeof(r), "<0.5k");
            } else if (c.r_est_ohm >= 0) {
                snprintf(r, sizeof(r), "~%.0fk", c.r_est_ohm / 1000.0f);
            }
            olog("   CH%-2d J%-2d %5.3f V  %-6s %s%s\n", ch, ch + 1, c.v_pin, CLS_NAME[c.cls], r,
                 c.fired ? " fired" : "");
            if (c.cls == C_SHORT) nshort++;
            if (c.cls != C_NOPLUG) nplug++;
        }
        if (nshort > 1 && nshort >= nplug - 1) {
            olog("   NOTE: %d channels read SHORT. One shorted plug/lead pulls the shared VFIRE down,\n"
                 "         so this is most likely ONE shorted channel or lead, not %d faults.\n",
                 nshort, nshort);
        }
    }
    return true;
}

static uint32_t noplug_mask(void)
{
    uint32_t m = 0;
    for (int ch = 0; ch < NCH; ++ch)
        if (s_ch[ch].cls == C_NOPLUG) m |= 1u << ch;
    return m;
}

static void ch_fault(int ch, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ch_fault(int ch, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_ch[ch].fault, sizeof(s_ch[ch].fault), fmt, ap);
    va_end(ap);
}

// T2: FW_OE OFF, gate register latched with a one (only channels without a plug, one bit at a time):
// the channel may not read lower than its baseline (finds an output enable stuck on).
static bool t2_oe_off_ones(uint32_t mask)
{
    olog("T2 FW_OE off, one gate latched at a time on %d no-plug channel(s)\n", __builtin_popcount(mask));
    for (int ch = 0; ch < NCH; ++ch) s_ch[ch].t2 = (mask & (1u << ch)) ? TR_NOTRUN : TR_SKIP;
    if (!mask) {
        olog("   T2 skipped (no free channel)\n");
        return true;
    }
    if (!hw_oe_rb()) {
        olog("   FAIL: OE_RB is 0 before T2\n");
        return false;
    }
    bool ok = true;
    for (int ch = 0; ch < NCH && ok; ++ch) {
        if (!(mask & (1u << ch))) continue;
        if (!chain_apply_or_fault(w_idle(ch) | w_gate(ch))) return false;
        wait_ms(MUX_SETTLE_MS);
        float v = mux_read_pin_v(ADC_AVG_MS, nullptr);
        if (v < s_ch[ch].v_pin - T2_DROP_MAX_PIN_V || v < CONT_SHORT_MAX_PIN_V) {
            olog("   FAIL: CH%d reads %.3f V (baseline %.3f V): output enable stuck on?\n", ch, v, s_ch[ch].v_pin);
            ch_fault(ch, "T2: %.2f V with FW_OE off", v);
            s_ch[ch].t2 = TR_FAIL;
            ok = false;
        } else {
            s_ch[ch].t2 = TR_PASS;
        }
    }
    if (!mux_select(MUX_PARK)) return false;
    olog("   T2 %s\n", ok ? "pass" : "FAIL");
    return ok;
}

// T5: walking one with FW_OE on (no-plug channels only): the commanded channel reads ~1.05 V,
// VFIRE_SNS stays 0, the channel returns to its baseline afterwards.
static bool t5_walking_one(uint32_t mask)
{
    olog("T5 walking one with FW_OE on, %d no-plug channel(s)\n", __builtin_popcount(mask));
    for (int ch = 0; ch < NCH; ++ch) s_ch[ch].t5 = (mask & (1u << ch)) ? TR_NOTRUN : TR_SKIP;
    if (!mask) {
        olog("   T5 skipped (no free channel)\n");
        return true;
    }
    bool ok = true;
    // Every channel is tested even after a failure, so one self-test run reports all bad channels.
    for (int ch = 0; ch < NCH; ++ch) {
        if (!(mask & (1u << ch))) continue;
        if (!chain_apply_or_fault(w_idle(ch) | w_gate(ch))) return false;  // FW_OE low, OE_RB 1
        if (!hw_chain_load(w_idle(ch))) {                                  // pre-load zeros
            enter_fault("T5: pre-load of IDLE failed");
            return false;
        }
        adc_peak_reset();
        bool b = oe_phase_begin();
        wait_ms(MUX_SETTLE_MS);
        float v = mux_read_pin_v(ADC_AVG_MS, nullptr);
        bool e = oe_phase_end();
        float pk = adc_peak_rail_v(AI_VFIRE);
        wait_ms(MUX_SETTLE_MS);
        float v2 = mux_read_pin_v(ADC_AVG_MS, nullptr);
        // T5 selects no-plug channels only: no continuity lift, strict limit
        bool rail_ok = vfire_peak_ok(pk, false);
        bool this_ok = b && e && v >= T5_ON_MIN_PIN_V && v <= T5_ON_MAX_PIN_V && rail_ok &&
                       v2 >= CONT_SHORT_MAX_PIN_V;
        s_ch[ch].t5 = this_ok ? TR_PASS : TR_FAIL;
        if (!this_ok) {
            olog("   FAIL: CH%d on=%.3f V (want %.2f..%.2f) after=%.3f V VFIRE peak %.2f V oe=%d/%d\n", ch, v,
                 T5_ON_MIN_PIN_V, T5_ON_MAX_PIN_V, v2, pk, b, e);
            ch_fault(ch, "T5: gate on reads %.2f V", v);
            ok = false;
        }
        // keep testing the next channel only after a plain channel-voltage failure; anything at rail or barrier
        // level (FAULT, VFIRE peak, OE_RB not following FW_OE) ends the test at once
        if (s_state == ST_FAULT || !b || !e || !rail_ok) {
            ok = false;
            break;
        }
    }
    if (!mux_select(MUX_PARK)) return false;
    olog("   T5 %s\n", ok ? "pass" : "FAIL");
    return ok;
}

// T3: FW_OE ON with all gates zero (driven low): every channel >= ~1.35 V. Runs last.
// allow_short: channels that may read SHORT (bench jack test with a shorted plug only).
static bool t3_oe_on_zeros(bool streaming, uint32_t allow_short)
{
    olog("%s FW_OE on, all gates 0, scan 24 channels%s\n", streaming ? "T4" : "T3",
         streaming ? " while streaming LED frames" : "");
    bool ok = true;
    int nshort = 0;
    if (streaming) {
        leds_set_all(rgb(255, 255, 255));  // full frame, capped to ~0.28 A
        leds_show();
        s_led_auto = false;
        s_stream = true;
        // let the LED load step settle first: its VSYS step otherwise falls before CH0's window (no allowance
        // measured there) while its coupling into VFIRE still shows in CH0's peak (board 1: 0.33-0.36 V)
        wait_ms(20);
    }
    int prev_sel = latched_mux_ch();
    for (int ch = 0; ch < NCH; ++ch) {
        const bool lift = ch_may_lift(ch) || ch_may_lift(prev_sel);  // this channel, or the lag of the one before
        prev_sel = ch;
        if (!mux_select(ch)) {
            s_stream = false;
            s_led_auto = true;
            return false;
        }
        adc_peak_reset();
        bool b = oe_phase_begin();
        wait_ms(MUX_SETTLE_MS);
        float v = mux_read_pin_v(ADC_AVG_MS, nullptr);
        bool e = oe_phase_end();
        float pk = adc_peak_rail_v(AI_VFIRE);
        bool low = v < CONT_SHORT_MAX_PIN_V && !(allow_short & (1u << ch));
        if (low) nshort++;
        // T4 streams LED frames: allowance for the VSYS-step coupling (stream_allow_v), not added to the lift
        float lim = vfire_dead_limit(lift);
        if (streaming) {
            const float ls = VFIRE_DEAD_V + stream_allow_v();
            if (ls > lim) lim = ls;
        }
        bool this_ok = b && e && !low && pk >= 0.0f && pk <= lim;
        if (!streaming) s_ch[ch].t3 = this_ok ? TR_PASS : TR_FAIL;
        if (!this_ok) {
            olog("   FAIL: CH%d %.3f V (min %.2f) VFIRE peak %.2f V (limit %.2f V) oe=%d/%d\n", ch, v, CONT_SHORT_MAX_PIN_V,
                 pk, lim, b, e);
            ch_fault(ch, "%s: %.2f V with gates driven low", streaming ? "T4" : "T3", v);
            ok = false;
        }
    }
    if (streaming) {
        s_stream = false;
        leds_wait_idle(20);
        s_led_auto = true;
    }
    if (nshort > 1) olog("   NOTE: %d channels low -- likely ONE shorted channel/lead pulling VFIRE down\n", nshort);
    if (!mux_select(MUX_PARK)) return false;
    olog("   %s %s\n", streaming ? "T4" : "T3", ok ? "pass" : "FAIL");
    return ok;
}

static uint8_t tr(bool ok) { return ok ? TR_PASS : TR_FAIL; }

static bool power_up_selftest(void)
{
    const uint32_t rs0 = adc_restart_count();  // a restart inside a peak window could hide part of it
    olog("== power-up self-test (FW_ARM low throughout) ==\n");
    s_busy = true;
    for (int ch = 0; ch < NCH; ++ch) s_ch[ch].fault[0] = 0;
    bool t0 = t0_rail_dead();
    bool t1 = t1_chain();
    bool sc = scan_channels(true);
    uint32_t m = noplug_mask();
    bool rb = hw_oe_rb();
    bool t2 = (t0 && rb && sc) ? t2_oe_off_ones(m) : false;
    if (!(t0 && rb)) olog("T2 not run: needs T0 pass and OE_RB == 1\n");
    bool t5 = (t0 && t2) ? t5_walking_one(m) : false;
    bool t4 = (t0 && t2) ? t3_oe_on_zeros(true, 0) : false;
    bool t3 = (t0 && t2) ? t3_oe_on_zeros(false, 0) : false;  // T3 runs last
    bool ok = t0 && t1 && sc && rb && t2 && t5 && t4 && t3 && s_state != ST_FAULT;
    if (adc_restart_count() != rs0) {
        olog("   ADC conversion was restarted during the self-test: result not valid, run it again\n");
        ok = false;
    }
    s_st.t0 = tr(t0);
    s_st.t1 = tr(t1);
    s_st.scan = tr(sc);
    s_st.oe_rb = tr(rb);
    s_st.t2 = (t0 && rb && sc) ? (m ? tr(t2) : (uint8_t)TR_SKIP) : (uint8_t)TR_NOTRUN;
    s_st.t5 = (t0 && t2) ? (m ? tr(t5) : (uint8_t)TR_SKIP) : (uint8_t)TR_NOTRUN;
    s_st.t4 = (t0 && t2) ? tr(t4) : (uint8_t)TR_NOTRUN;
    s_st.t3 = (t0 && t2) ? tr(t3) : (uint8_t)TR_NOTRUN;
    s_st.overall = tr(ok);
    s_st.at_ms = up_ms();
    s_busy = false;
    model_event("self-test %s (T0 %d T1 %d scan %d OE_RB %d T2 %d T5 %d T4 %d T3 %d)", ok ? "PASSED" : "FAILED",
                t0, t1, sc, rb, t2, t5, t4, t3);
    if (!ok) olog("   arming is refused until a self-test passes\n");
    publish();
    return ok;
}

// =============================================================================================
// Battery: resting VSYS and internal resistance under a known LED load (6/before every arming)
// =============================================================================================
static bool battery_check(bool print)
{
    BattInfo b = {};
    s_led_auto = false;
    leds_wait_idle(20);
    leds_clear();
    leds_show();
    wait_ms(150);
    b.rest_v = rail_avg_v(AI_VBAT, 100);
    leds_set_all(rgb(LED_BATT_TEST_LEVEL, LED_BATT_TEST_LEVEL, LED_BATT_TEST_LEVEL));
    leds_show();
    leds_wait_idle(20);
    b.load_ma = leds_est_ma(LED_MA_PER_COLOUR_MIN) - (float)leds_count() * LED_IDLE_MA;
    wait_ms(50);
    b.load_v = rail_avg_v(AI_VBAT, 100);
    leds_clear();
    leds_show();
    s_led_auto = true;
    float dv = b.rest_v - b.load_v;
    b.r_ohm = (b.load_ma > 1.0f && dv > 0) ? dv / (b.load_ma / 1000.0f) : 0.0f;
    b.i_pred_a = b.rest_v > 0 ? b.rest_v / (b.r_ohm + FIRE_LOAD_OHM + FIRE_BOARD_OHM) : 0.0f;
    bool ok = b.rest_v >= ARM_MIN_REST_V && b.i_pred_a >= FIRE_MIN_CURRENT_A;
    b.ok = tr(ok);
    b.at_ms = up_ms();
    s_bt = b;
    if (print) {
        olog("battery: rest %.2f V, under LED load (%.0f mA, low estimate) %.2f V -> R_int %.2f Ohm\n", b.rest_v,
             b.load_ma, b.load_v, b.r_ohm);
        olog("         predicted fire current into 1.5+1.0 Ohm: %.2f A (min %.1f A); arm needs rest >= %.1f V\n",
             b.i_pred_a, FIRE_MIN_CURRENT_A, ARM_MIN_REST_V);
        if (b.rest_v < VSYS_PRESENT_V) olog("         VSYS dead (USB only / SW1 off)\n");
    }
    return ok;
}

// =============================================================================================
// Disarm (all builds: called by the supervisor only while armed, which needs OFW_ARMING)
// =============================================================================================
static void disarm_internal(const char *why, bool fault_after)
{
#if OFW_ARMING
    // Normal disarm: FW_OE is already low (outside a pulse). Rail off, then prove it is dead.
    if (hw_fw_oe_cmd() || hw_fw_oe_pad()) {
        hw_chain_latch();
        esp_rom_delay_us(OE_OFF_WAIT_US);
        hw_fire_rmt_stop();
    }
    hw_fw_arm(false);
    // Park the mux (FW_OE is low here): after a fire it still selects the fired channel, whose plug (open or intact
    // match) would feed continuity current into the rail and hold it at ~0.5-0.8 V, above VFIRE_DEAD_V.
    if (!hw_chain_apply(w_idle(MUX_PARK), nullptr)) olog("disarm: parking the mux failed (chain)\n");
    s_disarm_at_us = now_us();
    State prev = s_state;
    if (s_state == ST_ARMED) s_state = ST_SAFE;
    if (s_seq_running) show_set(SHOW_STOPPED);
    s_seq_running = false;
#if OFW_BENCH
    sim_set(0);
#endif
    int64_t t0 = now_us();
    bool dead = false, fresh = false;
    while (now_us() - t0 < (int64_t)DISARM_TIMEOUT_US + 2000) {
        hw_wdt_feed();
        AdcFrame f;
        adc_frame(&f);
        if (f.t_mid_us > t0 + 1000) {
            fresh = true;
            if (adc_frame_rail_v(&f, AI_VFIRE) < VFIRE_DEAD_V) {
                dead = true;
                break;
            }
        }
    }
    hw_wdt_set_timeout(WDT_DISARMED_MS);
    net_armed_txpower(false);
    if (prev == ST_ARMED) {
        model_event("DISARMED: %s (%.1f ms to VFIRE < %.1f V)", why, (now_us() - t0) / 1000.0f, VFIRE_DEAD_V);
    }
    if (!dead && !fresh) {
        // ADC conversion stopped: the rail could not be measured (FW_ARM is low, the bleed discharges it). Field
        // policy: record it, no FAULT; the supervisor restarts the conversion and the hot-rail watch resumes.
        model_event("ANOMALY: rail not verified after disarm (no ADC data)");
        if (fault_after) enter_fault(why);
    } else if (!dead) {
        enter_fault("VFIRE not < 0.3 V within 20 ms after FW_ARM low");
    } else if (fault_after) {
        enter_fault(why);
    }
    s_mon_next_sweep = 0;  // re-measure continuity right away
    s_bb_cont_after = prev == ST_ARMED;  // black box: continuity after the show (first full sweep)
    publish();
#else
    hw_fw_arm(false);
    if (fault_after) enter_fault(why);
#endif
}

// =============================================================================================
// Arming / firing / sequences -- OFW_ARMING builds only
// =============================================================================================
#if OFW_ARMING
static bool ch_eligible(int ch, const char **why)
{
    const ChanInfo &c = s_ch[ch];
    const char *w = nullptr;
    if (s_state != ST_ARMED) {
        w = "not armed";
    } else if (c.override_fire) {
        w = nullptr;  // operator override: fire regardless of plug/continuity/fired
    } else if (c.fired) {
        w = "already fired (override to refire)";
    } else if (c.cls != C_MATCH) {
        w = "no plug with continuity OK at arming (override to force)";
    }
    if (why) *why = w;
    return w == nullptr;
}

static bool prearm_checks(uint32_t allow_short, bool require_others_noplug)
{
    if (s_state != ST_SAFE) {
        model_event("arm refused: state is %s", STATE_NAME[s_state]);
        return false;
    }
    if (mesh_fota_busy()) {  // the origin of a fleet update holds no flash lock while it sends (review 2026-11-29)
        model_event("arm refused: a fleet firmware update runs");
        return false;
    }
    if (!s_boot_ok || s_st.overall != TR_PASS) {
        model_event("arm refused: boot checks %s, power-up self-test %s", s_boot_ok ? "ok" : "FAILED",
                    s_st.overall == TR_PASS ? "ok" : (s_st.overall == TR_FAIL ? "FAILED" : "not run"));
        return false;
    }
    olog("== pre-arm checks ==\n");
    for (int ch = 0; ch < NCH; ++ch) s_ch[ch].fault[0] = 0;
    bool t0 = t0_rail_dead();
    bool t1 = t1_chain();
    bool sc = scan_channels(true);
    if (!(t0 && t1 && sc)) {
        model_event("arm refused: T0 %d T1 %d scan %d", t0, t1, sc);
        return false;
    }
    for (int ch = 0; ch < NCH; ++ch) {
        if (require_others_noplug && (allow_short & (1u << ch)) == 0 && s_ch[ch].cls != C_NOPLUG) {
            model_event("arm refused: CH%d must be empty for this bench test (%s)", ch, CLS_NAME[s_ch[ch].cls]);
            return false;
        }
        if (s_ch[ch].cls == C_SHORT && !(allow_short & (1u << ch))) {
            model_event("arm refused: CH%d reads SHORT (%.2f V)", ch, s_ch[ch].v_pin);
            ch_fault(ch, "SHORT at pre-arm (%.2f V)", s_ch[ch].v_pin);
            return false;
        }
    }
    if (!hw_oe_rb()) {
        model_event("arm refused: OE_RB is 0");
        return false;
    }
    uint32_t m = noplug_mask();
    if (!t2_oe_off_ones(m) || !t5_walking_one(m) || !t3_oe_on_zeros(false, allow_short)) {  // T3 last
        model_event("arm refused: T2/T5/T3 failed");
        return false;
    }
    if (!hw_oe_rb()) {
        model_event("arm refused: OE_RB is 0 after the tests");
        return false;
    }
    if (!battery_check(true)) {
        model_event("arm refused: battery (rest %.2f V, predicted %.2f A, R_int %.2f Ohm)", s_bt.rest_v,
                    s_bt.i_pred_a, s_bt.r_ohm);
        return false;
    }
    return s_state == ST_SAFE;
}

// 6/arming: gates held actively low while the rail comes up.
static bool do_arm(uint32_t allow_short, bool require_others_noplug)
{
    uint32_t gen = s_stop_gen;
    if (s_seq_running || s_sim_on_flag()) {  // a (simulated) list runs: it must never become a real show
        model_event("arm refused: a cue list runs / simulated arming is on (stop it first)");
        return false;
    }
    if (!s_leds_ok) {
        model_event("arm refused: LEDs failed at boot (the armed state could not be shown)");
        return false;
    }
    if (!s_net_ready) {  // first boot writes the TLS key to NVS meanwhile (review 3 #F)
        model_event("arm refused: start-up not finished");
        return false;
    }
    s_arming = true;
    if (s_nvs_busy.load() > 0) {
        s_arming = false;
        model_event("arm refused: settings are being written, try again");
        return false;
    }
    struct ClearArming {
        ~ClearArming() { s_arming = false; }
    } clear_arming;
    s_busy = true;
    bool pre = prearm_checks(allow_short, require_others_noplug);
    s_busy = false;
    if (!pre) return false;
    if (gen != s_stop_gen || s_stop_req) {
        model_event("arm cancelled by STOP");
        return false;
    }
    s_stream = false;
    s_led_auto = true;  // the armed state must be visible (review 2 #3)
    leds_wait_idle(20);
    if (!chain_apply_or_fault(w_idle(MUX_PARK))) return false;
    if (!oe_phase_begin()) {
        oe_phase_end();
        enter_fault("arming: OE_RB did not follow FW_OE");
        return false;
    }
    net_armed_txpower(true);         // WiFi TX power at minimum BEFORE the rail comes up (review 1 #6)
    hw_wdt_set_timeout(WDT_ARMED_MS);  // and the short watchdog (review 1 #5)
    hw_wdt_feed();
    int64_t t0 = now_us();
    hw_fw_arm(true);
    bool ramp_checked = false;
    float ramp_ratio = 0, final_ratio = 0;
    uint32_t seq = 0;
    while (true) {
        hw_wdt_feed();
        int64_t t = now_us();
        AdcFrame f;
        adc_frame(&f);
        if (f.seq == seq) {
            if (t - t0 > (int64_t)ARM_FINAL_US + 5000) break;
            continue;
        }
        seq = f.seq;
        float vs = adc_frame_rail_v(&f, AI_VBAT);
        float vf = adc_frame_rail_v(&f, AI_VFIRE);
        float ts = (float)(f.t_mid_us - t0);
        if (!ramp_checked && ts >= ARM_RAMP_CHECK_US) {
            float vfc = lag_correct(vf, 0.0f, ts);
            ramp_ratio = vs > 0.1f ? vfc / vs : 0.0f;
            ramp_checked = true;
            if (ramp_ratio < ARM_RAMP_MIN_RATIO) break;  // dead short on VFIRE: disarm at once
        }
        if (ramp_checked && ts >= ARM_FINAL_US) {
            final_ratio = vs > 0.1f ? vf / vs : 0.0f;
            break;
        }
    }
    bool ok = ramp_checked && ramp_ratio >= ARM_RAMP_MIN_RATIO && final_ratio >= ARM_FINAL_MIN_RATIO;
    if (!ok) {
        hw_fw_arm(false);  // gates are already driven low (zeros latched, FW_OE on)
        oe_phase_end();
        s_disarm_at_us = now_us();
        model_event("ARM FAILED: VFIRE/VSYS %.2f at 1.5 ms (min %.2f), %.2f at 25 ms (min %.2f)", ramp_ratio,
                    ARM_RAMP_MIN_RATIO, final_ratio, ARM_FINAL_MIN_RATIO);
        s_state = ST_ARMED;  // let disarm_internal run its full dead-rail proof
        disarm_internal("arming ramp check failed", true);
        return false;
    }
    if (!oe_phase_end()) {  // zeros latched, 5 us, FW_OE off, OE_RB back to 1
        s_state = ST_ARMED;
        disarm_internal("OE_RB not back to 1 after arming", true);
        return false;
    }
    s_state = ST_ARMED;
    s_armed_at_us = now_us();
    s_armed_rest_v = s_bt.rest_v;
    s_vsys_low_since = s_ratio_low_since = s_oe_bad_since = 0;
    int n = 0;
    for (int ch = 0; ch < NCH; ++ch) n += ch_eligible(ch, nullptr) ? 1 : 0;
    model_event("ARMED: %d channel(s) ready; VFIRE/VSYS %.2f at 1.5 ms, %.2f at 25 ms; rest %.2f V", n, ramp_ratio,
                final_ratio, s_bt.rest_v);
    bb_cont_now(1);
    publish();
    return true;
}

struct FireReport {
    bool started, aborted, bridge_open, hw_fault;
    uint32_t pulse_us, cmd_us, rmt_us;
    float vfire_before, vsys_before, vfire_1p5, vsys_min;
    const char *end_reason;
};

static bool seq_sleep_us(int64_t d);  // (cue wait section)

// 6/firing: one channel, hardware-timed one-shot on FW_OE.
static bool do_fire(int ch, uint32_t cmd_us, FireReport *r)
{
    memset(r, 0, sizeof(*r));
    r->end_reason = "refused";
    // 1. preconditions
    if (s_state != ST_ARMED || ch < 0 || ch >= NCH) return false;
    AdcFrame f;
    adc_frame(&f);
    float vs0 = adc_frame_rail_v(&f, AI_VBAT), vf0 = adc_frame_rail_v(&f, AI_VFIRE);
    if (vs0 < VSYS_PRESENT_V) {
        r->end_reason = "refused: no VSYS";
        return false;
    }
    if (!hw_oe_rb() || hw_fw_oe_cmd() || hw_fw_oe_pad()) {  // this pulse only; a lasting OE_RB fault disarms (supervise)
        r->end_reason = "refused: OE_RB/FW_OE";
        return false;
    }
    if (!leds_wait_idle(5)) {
        r->end_reason = "refused: LED transmission busy";
        return false;
    }
    // hold-up recharge gap: slept (the lower tasks run, so a STOP is received meanwhile), the last ~0.2 ms busy; a STOP
    // raised meanwhile refuses this pulse (review 2026-11-29: the gap was busy for up to 20 ms, a STOP waited behind it
    // and one more cue fired)
    for (int64_t left; !s_stop_req && (left = (int64_t)MIN_PULSE_GAP_US - (now_us() - s_last_pulse_end_us)) > 400;) {
        if (!seq_sleep_us(left - 200)) break;
        hw_wdt_feed();
    }
    while (!s_stop_req && now_us() - s_last_pulse_end_us < (int64_t)MIN_PULSE_GAP_US) {
        hw_wdt_feed();
    }
    if (s_stop_req || s_state != ST_ARMED) {
        r->end_reason = "refused: STOP";
        return false;
    }
    uint32_t limit = (s_armed_rest_v < LOW_REST_FOR_8MS_V || s_rest_v < LOW_REST_FOR_8MS_V) ? FIRE_MAX_LOW_US
                                                                                            : FIRE_MAX_US;
    if (cmd_us > limit) cmd_us = limit;
    if (cmd_us < 500) cmd_us = 500;
    uint32_t rmt_us = cmd_us + FIRE_SW_MARGIN_US;
    if (rmt_us > limit) rmt_us = limit;
    uint32_t sw_end = rmt_us - FIRE_SW_MARGIN_US;
    r->cmd_us = sw_end;
    r->rmt_us = rmt_us;
    r->vfire_before = vf0;
    r->vsys_before = vs0;
    r->vsys_min = vs0;

    // 2. shift W, shift W again with readback, OE_RB == 1, RCLK (FW_OE still low)
    uint32_t W = w_idle(ch) | w_gate(ch);
    const char *why = "";
    if (!hw_chain_apply(W, &why)) {
        olog("fire: %s\n", why);  // nothing was latched (apply verifies before RCLK): this pulse only
        // but W is left in the shift register: put a verified park word back (both registers), else disarm
        if (!hw_chain_apply(w_idle(MUX_PARK), nullptr)) disarm_internal("fire: pattern refused and park failed", true);
        r->end_reason = "refused: pattern not verified";
        return false;
    }
    // 3. pre-load IDLE (outputs unchanged) and verify
    if (!hw_chain_load(w_idle(ch))) {
        // the gate pattern is latched (FW_OE low): back to IDLE; only if that cannot be verified either, the next
        // pulse could hit this channel -> disarm
        if (!hw_chain_apply(w_idle(MUX_PARK), nullptr)) disarm_internal("fire: IDLE pre-load and park failed", true);
        r->end_reason = "refused: IDLE pre-load";
        return false;
    }
    // 4. RMT one-shot (a STOP raised during the chain steps above still wins)
    if (s_stop_req) {
        hw_chain_apply(w_idle(MUX_PARK), nullptr);
        r->end_reason = "refused: STOP";
        return false;
    }
    hw_wdt_feed();
    s_oe_phase = true;
    int64_t tcall = now_us();
    bool abort = false;
    if (!hw_fire_rmt_start(rmt_us)) {
        r->end_reason = "RMT start failed";
        abort = r->hw_fault = true;
    }
    int64_t t0 = 0;
    if (!abort) {
        while (!hw_fw_oe_pad() && now_us() - tcall <= 200) {
        }
        if (!hw_fw_oe_pad()) {
            r->end_reason = "pulse did not start";
            abort = r->hw_fault = true;
        } else {
            t0 = now_us();
            r->started = true;
            // 5. OE_RB == 0 within 10 us
            if (!hw_oe_rb_wait(false, OE_RB_TIMEOUT_US)) {
                r->end_reason = "OE_RB stayed 1 in the pulse";
                abort = r->hw_fault = true;
            }
        }
    }
    bool checked = false, sag = false, backstop = false, any_frame = false;
    uint32_t seq = 0;
    while (!abort) {
        int64_t t = now_us();
        if (t - t0 >= (int64_t)sw_end) {
            // no ADC frame inside the pulse (conversion stopped): no short check, no bridge detection -> say so
            r->end_reason = any_frame ? "time" : "time (no ADC data)";
            break;
        }
        if (!hw_fw_oe_pad()) {
            r->end_reason = "RMT backstop ended the pulse";
            backstop = true;
            break;
        }
        adc_frame(&f);
        if (f.seq == seq) continue;
        seq = f.seq;
        float ts = (float)(f.t_mid_us - t0);
        if (ts <= 0) continue;
        any_frame = true;
        float vs = adc_frame_rail_v(&f, AI_VBAT);
        float vf = adc_frame_rail_v(&f, AI_VFIRE);
        if (vs < r->vsys_min) r->vsys_min = vs;
        if (vs < 0.92f * vs0) sag = true;
        if (!checked && ts >= ABORT_CHECK_US) {
            checked = true;
            r->vfire_1p5 = lag_correct(vf, vf0, ts);
            if (r->vfire_1p5 < ABORT_VFIRE_V) {
                r->end_reason = "ABORT: VFIRE < 1.5 V at 1.5 ms (short)";
                abort = true;
                break;
            }
        }
        if (checked && sag && vs >= 0.97f * vs0) {  // VSYS recovered: bridge open -> END
            r->bridge_open = true;
            r->end_reason = "VSYS recovered (bridge open)";
            break;
        }
    }
    // 6. END / ABORT: latch the pre-loaded IDLE (gates driven low), FW_OE plain low, OE_RB back to 1
    // within 10 us (polled right away, review 1 #10), then stop the RMT
    hw_chain_latch();
    esp_rom_delay_us(OE_OFF_WAIT_US);
    hw_fire_rmt_release();
    int64_t tend = now_us();
    bool oe_back = hw_oe_rb_wait(true, OE_RB_TIMEOUT_US);
    hw_fire_rmt_halt();
    s_oe_phase = false;
    s_last_pulse_end_us = now_us();
    r->pulse_us = r->started ? (uint32_t)(tend - t0) : 0;
    r->aborted = abort;
    // abort (short): only this pulse ends, the node stays armed (field policy); a hardware fault still disarms
    if (abort && r->hw_fault) disarm_internal(r->end_reason, true);
    if (s_state == ST_FAULT) return false;
    if (!oe_back) {
        disarm_internal("OE_RB not 1 within 10 us after the pulse", true);  // review 2 #4
        return false;
    }
    uint32_t rb = 0;
    // after a disarm, disarm_internal parked the mux: the shift register holds the park word, not w_idle(ch)
    const uint32_t want = s_state == ST_ARMED ? w_idle(ch) : w_idle(MUX_PARK);
    if (!hw_chain_shift_rb(want, &rb) || rb != want) {
        disarm_internal("IDLE readback after the pulse failed", true);
        return false;
    }
    if (backstop) model_event("ERROR: RMT backstop ended the CH%d pulse (safety loop late)", ch);
    hw_chain_latch();
    s_led_next = 0;  // status display at the next supervisor pass (with the hold before a due cue)
    return !abort;
}

// Fire one channel with the per-channel rules; records the result. bypass_checks = bench jack only.
static bool fire_channel(int ch, uint32_t pulse_us, const char *src, bool bypass_checks)
{
    const char *why = nullptr;
    if (!bypass_checks && !ch_eligible(ch, &why)) {
        model_event("fire CH%d (%s) refused: %s", ch, src, why);
        return false;
    }
    FireReport r;
    ChanInfo &c = s_ch[ch];
    const uint8_t cls0 = c.cls;  // continuity before the pulse, for the record
    const float vpin0 = c.v_pin;
    bool ok = do_fire(ch, pulse_us, &r);
    if (r.started) {
        c.fired = true;
        c.fired_ms = up_ms();
        c.fire_ms = r.pulse_us / 1000.0f;
        c.fire_vsys_min = r.vsys_min;
        c.fire_res = r.aborted ? (r.hw_fault ? FR_ERROR : FR_ABORT) : (r.bridge_open ? FR_OK_BRIDGE : FR_OK_TIME);
        if (c.override_fire && !r.aborted) c.override_fire = false;  // one override = one shot
        if (r.aborted) ch_fault(ch, "%s", r.end_reason);
    }
    // one event line (Event.msg is 72 bytes): result, pulse, VSYS before > min, VFIRE at 1.5 ms, continuity before
    static const char *const RES[] = {"-", "time", "bridge", "ABORT", "ERROR"};  // FireRes order
    const char *res = !r.started ? "refused" : (c.fire_res < 5 ? RES[c.fire_res] : "?");
    model_event("FIRE CH%d J%d %.6s: %s %.1fms V%.2f>%.2f F%.1f pre %s %.2f", ch, ch + 1, src, res,
                r.pulse_us / 1000.0f, r.vsys_before, r.vsys_min, r.vfire_1p5, CLS_NAME[cls0], vpin0);
    if (!r.started || r.aborted || strstr(r.end_reason, "no ADC"))
        model_event("J%d: %s", ch + 1, r.end_reason);  // the full reason when it is not a plain end
    if (r.started) bb_pulse((uint8_t)ch, c.fire_res, r.pulse_us, r.vsys_before, r.vsys_min, src, r.end_reason);
    publish();
    return ok;
}

static uint32_t pulse_us_setting(void) { return (uint32_t)id_settings()->pulse_ms10 * 100u; }

static void request_arm(bool from_web)
{
    if (s_state != ST_SAFE) {
        model_event("arm refused: state %s", STATE_NAME[s_state]);
        return;
    }
    if (from_web && id_settings()->arm_button) {
        if (gpio_get_level((gpio_num_t)PIN_BOOT_BTN) == 0) {
            model_event("arm refused: BOOT button reads pressed - release it (stuck? lid?)");
            return;
        }
        s_btn_high_since = now_us();  // verified released at the request
        s_btn_deb_low = false;
        s_btn_raw_since = 0;
        s_arm_pending = true;
        s_arm_req_us = now_us();
        safety_remote_press(0);  // only a press after this request counts (sets 1: older than the request)
        s_arm_deadline_us = now_us() + (int64_t)ARM_BUTTON_WINDOW_MS * 1000;
        s_btn_low_since = 0;
        model_event("arm requested (web): press BOOT on the node within %lu s",
                    (unsigned long)(ARM_BUTTON_WINDOW_MS / 1000));
        return;
    }
    do_arm(0, false);
}

static void arm_pending_step(void)
{
    if (!s_arm_pending) return;
    int64_t t = now_us();
    if (s_state != ST_SAFE) {
        s_arm_pending = false;
        return;
    }
    if (t > s_arm_deadline_us) {
        s_arm_pending = false;
        model_event("arm request expired (BOOT not pressed)");
        return;
    }
    // BOOT pressed on another node of the fleet (design section 7): the pressing node applied the same
    // press rules (debounce, released before, 50 ms .. 3 s); it counts only inside this pending window.
    {
        portENTER_CRITICAL(&s_press_mux);
        int64_t rp = s_remote_press_us;
        s_remote_press_us = 0;
        portEXIT_CRITICAL(&s_press_mux);
        if (rp) {
            if (rp > s_arm_req_us && rp <= t) {
                s_arm_pending = false;
                model_event("BOOT pressed on another fleet node: arming");
                do_arm(0, false);
                return;
            }
        }
    }
    // Debounce first (a level counts after 20 ms stable, review 3 #B), then: a press counts only after
    // the button was released for >= 100 ms; it must last 50 ms .. 3 s and is taken on release.
    bool raw_low = gpio_get_level((gpio_num_t)PIN_BOOT_BTN) == 0;
    if (raw_low != s_btn_deb_low) {
        if (!s_btn_raw_since) s_btn_raw_since = t;
        if (t - s_btn_raw_since < 20000) return;
        int64_t t_edge = s_btn_raw_since;
        s_btn_raw_since = 0;
        s_btn_deb_low = raw_low;
        if (raw_low) {
            s_btn_low_since = t_edge;
        } else {
            int64_t len = s_btn_low_since ? t_edge - s_btn_low_since : 0;
            bool released_before = s_btn_high_since && s_btn_low_since - s_btn_high_since >= 100000;
            s_btn_high_since = t_edge;
            if (!s_btn_low_since) return;
            s_btn_low_since = 0;
            if (!released_before) {
                model_event("BOOT press ignored: pressed too soon after the request / last press");
            } else if (len < 50000 || len > 3000000) {
                model_event("BOOT press ignored: %.2f s (needs 0.05 .. 3 s)", len / 1e6);
            } else {
                s_arm_pending = false;
                model_event("BOOT pressed: arming");
                do_arm(0, false);
            }
        }
    } else {
        s_btn_raw_since = 0;
    }
}

// A list started under the bench simulation stays simulated to its end (latched: it can never fire, and it ends if the
// node gets armed meanwhile -- arming is refused while it runs anyway).
static bool s_seq_sim = false;
static bool seq_armed_ok(void) { return s_seq_sim ? sim_on() : s_state == ST_ARMED; }

// The task loop runs every 1-2 ms (a 1-tick queue wait ends after 1 or 2 ticks: measured gaps up to 2.0 ms), so a cue
// due within 3 ms is waited for here, exact to a few us. The wait sleeps (the lower tasks -- mesh, WiFi, web -- run, so a
// STOP is received and handled at once: safety_stop() wakes this task) until SEQ_WAKE_EARLY_US before the due time (a
// one-shot hardware timer interrupt wakes it), and only that last part is busy (the old wait was busy for up to 3.5 ms:
// a STOP arriving meanwhile waited for it, and a dense list starved the WiFi task).
static const int64_t SEQ_SPIN_US = 3000;
static const int64_t SEQ_WAKE_EARLY_US = 250;
static gptimer_handle_t s_wake_tmr = nullptr;
static int32_t s_wait_wake_late_max = 0;  // timer wake after the planned instant (USB "seq log")
static int32_t s_wait_busy_max = 0;       // longest busy part of one wait
static uint32_t s_wait_sleeps = 0, s_wait_late_cues = 0;

static bool IRAM_ATTR wake_tmr_isr(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *arg)
{
    (void)t;
    (void)e;
    (void)arg;
    BaseType_t hp = pdFALSE;
    if (s_in_cue_wait && s_safety_th) vTaskNotifyGiveFromISR(s_safety_th, &hp);
    return hp == pdTRUE;
}

static void wake_tmr_init(void)
{
    gptimer_config_t c = {};
    c.clk_src = GPTIMER_CLK_SRC_DEFAULT;
    c.direction = GPTIMER_COUNT_UP;
    c.resolution_hz = 1000000;
    c.intr_priority = 3;  // above the WiFi interrupts (level 1)
    gptimer_handle_t t = nullptr;
    if (gptimer_new_timer(&c, &t) != ESP_OK) return;
    gptimer_event_callbacks_t cb = {};
    cb.on_alarm = wake_tmr_isr;
    if (gptimer_register_event_callbacks(t, &cb, nullptr) != ESP_OK || gptimer_enable(t) != ESP_OK) {
        gptimer_del_timer(t);
        return;  // without the timer the wait stays busy (the old behaviour)
    }
    s_wake_tmr = t;
}

// us since the start of the running list: fleet clock for a fleet start (*sy = synced), else local
static int64_t seq_elapsed(bool *sy)
{
    if (!s_seq_fleet) {
        *sy = true;
        return now_us() - s_seq_t0;
    }
    int64_t f = 0;
    *sy = mesh_fleet_us(&f);
    return f - s_seq_T_fus;
}

// Sleep for d us (or until a STOP). Lower tasks run meanwhile. Returns false if it could not sleep.
static bool seq_sleep_us(int64_t d)
{
    if (!s_wake_tmr || d <= 0) return false;
    gptimer_alarm_config_t a = {};
    a.alarm_count = (uint64_t)d;
    if (gptimer_set_raw_count(s_wake_tmr, 0) != ESP_OK || gptimer_set_alarm_action(s_wake_tmr, &a) != ESP_OK) return false;
    ulTaskNotifyTake(pdTRUE, 0);  // nothing stale
    int64_t t0 = now_us();
    s_in_cue_wait = true;  // before the STOP check: safety_stop() sets the flag first, then looks at this one
    if (s_stop_req || gptimer_start(s_wake_tmr) != ESP_OK) {
        s_in_cue_wait = false;
        return false;
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));  // timer, STOP, or (bounded) 4-5 ms
    s_in_cue_wait = false;
    gptimer_stop(s_wake_tmr);
    ulTaskNotifyTake(pdTRUE, 0);  // a timer interrupt that raced the STOP leaves nothing behind
    int32_t late = (int32_t)(now_us() - t0 - d);
    if (!s_stop_req && late > s_wait_wake_late_max) s_wait_wake_late_max = late;
    s_wait_sleeps++;
    return true;
}

// Wait until the list's own clock (the fleet clock for a fleet start) reaches `due` -- on that clock, not on a local
// deadline: the two differ by a few us, and a wait that ended 1 us early made the cue a whole loop pass (~1 ms) late
// (found in the bench test). Bounded (SEQ_SPIN_US + 0.5 ms per call), ends at a STOP. Returns the elapsed time reached.
static int64_t seq_spin_until(int64_t due, int64_t t_start_local)
{
    bool sy, slept = false;
    int64_t t = seq_elapsed(&sy);
    for (int i = 0; i < 4 && !s_stop_req && due - t > SEQ_WAKE_EARLY_US + 50 && now_us() - t_start_local < SEQ_SPIN_US; ++i) {
        if (!seq_sleep_us(due - t - SEQ_WAKE_EARLY_US)) break;
        slept = true;
        hw_wdt_feed();
        t = seq_elapsed(&sy);
    }
    if (slept && t > due + 20 && !s_stop_req) s_wait_late_cues++;  // the wake came too late for this cue (> 20 us)
    int64_t b0 = now_us();
    while (t < due && !s_stop_req && now_us() - t_start_local < SEQ_SPIN_US + 500) {
        hw_wdt_feed();
        t = seq_elapsed(&sy);
    }
    int32_t busy = (int32_t)(now_us() - b0);
    if (busy > s_wait_busy_max) s_wait_busy_max = busy;
    return t;
}

static void seq_end(uint8_t show, const char *msg)
{
    s_seq_running = false;
    s_seq_ended = true;
    s_seq_next_us = 0;
    show_set(show);
    if (msg) model_event("%s", msg);
}

static void seq_step(void)
{
    if (!s_seq_running) {
        s_seq_prev_call_us = 0;
        return;
    }
    int64_t gap = s_seq_prev_call_us ? now_us() - s_seq_prev_call_us : 0;
    s_seq_prev_call_us = now_us();
    bool before = s_seq_fleet && !s_seq_started;
    if (!seq_armed_ok()) {
        seq_end(before ? SHOW_REFUSED : SHOW_STOPPED, before ? "show NOT started: not armed at the start time" : "sequence stopped: not armed");
        return;
    }
    bool sy;
    int64_t tl = now_us();
    int64_t t = seq_elapsed(&sy);
    if (before && !sy) {  // field policy (2026-12-08): start anyway on the last fleet offset, record it once
        static int64_t s_nosync_noted_T = -1;
        if (s_nosync_noted_T != s_seq_T_fus) {
            s_nosync_noted_T = s_seq_T_fus;
            model_event("ANOMALY: fleet clock lost before the start time, starting on the last offset");
        }
    }
    int64_t spin_t0 = tl;  // one wait budget per call (start + first cue together <= SEQ_SPIN_US + 0.5 ms)
    if (before && t >= -SEQ_SPIN_US && t < 0) {  // the start is close: wait for it here (a STOP still wins)
        t = seq_spin_until(0, spin_t0);
        if (s_stop_req) return;
        tl = now_us();
    }
    if (before && t >= 0) {
        s_seq_started = true;
        show_set(SHOW_RUNNING);
    }
    if (s_seq_fleet && !s_seq_started) {
        s_seq_next_us = tl - t + (s_seq_n ? (int64_t)s_seq[0].t_ms * 1000 : 0);
        return;
    }
    while (s_seq_idx < s_seq_n && t - (int64_t)s_seq[s_seq_idx].t_ms * 1000 > 2000000) {  // > 2 s late: skip
        model_event("cue %d (J%d) SKIPPED: %lld ms late", s_seq_idx + 1, s_seq[s_seq_idx].ch + 1,
                    (long long)((t - (int64_t)s_seq[s_seq_idx].t_ms * 1000) / 1000));
        s_seq_idx++;
    }
    if (s_seq_idx < s_seq_n) {
        int64_t due = (int64_t)s_seq[s_seq_idx].t_ms * 1000;
        if (due - t > 0 && due - t <= SEQ_SPIN_US) {  // close: wait the last microseconds here, exact to a few us
            t = seq_spin_until(due, spin_t0);
            if (s_stop_req) return;
            tl = now_us();
        }
        s_seq_next_us = tl + (due > t ? due - t : 0);
        if (due <= t) {
            const Cue &c = s_seq[s_seq_idx++];
            int32_t late = (int32_t)(t - due > INT32_MAX ? INT32_MAX : t - due);
            int64_t at_f = s_seq_fleet ? s_seq_T_fus + t : 0;
            CueLog &L = s_cuelog[s_cuelog_i];
            L.idx = (uint16_t)s_seq_idx;
            L.ch = c.ch;
            L.sim = s_seq_sim;
            L.fleet_us = at_f;
            L.late_us = late;
            L.gap_us = (int32_t)(gap > INT32_MAX ? INT32_MAX : gap);
            s_cuelog_i = (s_cuelog_i + 1) % 16;
            if (s_cuelog_n < 16) s_cuelog_n++;
            portENTER_CRITICAL(&s_show_mux);
            if (s_show_first_us == INT32_MIN) s_show_first_us = late;
            int32_t al = late < 0 ? -late : late;
            if (al > s_show_max_us) s_show_max_us = al;
            portEXIT_CRITICAL(&s_show_mux);
            if (L.sim) {  // bench simulation: only the record, nothing is driven
                model_event("SIM cue %d J%d at %s %lld.%06lld s, late %ld us, gap %ld us", s_seq_idx, c.ch + 1, at_f ? "F" : "T+",
                            (long long)((at_f ? at_f : t) / 1000000), (long long)((at_f ? at_f : t) % 1000000), (long)late,
                            (long)L.gap_us);
            } else {
                char src[48];
                int64_t late_ms = late / 1000;
                if (late_ms > 100) {
                    snprintf(src, sizeof(src), "cue %d, %lld ms late", s_seq_idx, (long long)late_ms);
                } else {
                    snprintf(src, sizeof(src), "cue %d", s_seq_idx);
                }
                fire_channel(c.ch, pulse_us_setting(), src, false);
                if (at_f) model_event("cue %d J%d at F %lld.%06lld s, late %ld us", s_seq_idx, c.ch + 1, (long long)(at_f / 1000000),
                                      (long long)(at_f % 1000000), (long)late);
            }
        }
    }
    if (s_seq_idx >= s_seq_n && s_seq_running) {
        char m[48];
        snprintf(m, sizeof(m), "sequence complete (%d cues)", s_seq_n);
        seq_end(SHOW_DONE, m);
        if (s_state == ST_ARMED) disarm_internal("sequence complete", false);
#if OFW_BENCH
        if (s_sim_until_us) model_event("simulated arming ended (list done)");
        sim_set(0);
#endif
    }
}
#endif  // OFW_ARMING

// =============================================================================================
// Thread-safe entry points for the web server / console
// =============================================================================================
void safety_stop(const char *who)
{
    snprintf(s_stop_who, sizeof(s_stop_who), "%s", who ? who : "?");
    s_stop_req = true;
    // A cue wait ends now (the safety task has the highest priority: it runs before this call returns, skips the cue and
    // blocks in its queue wait again, so the caller's flood goes out next); handle_stop() runs at its next pass (<= 2 ms)
    // or at once after safety_stop_kick().
    if (s_in_cue_wait && s_safety_th) xTaskNotifyGive(s_safety_th);
}

// After the STOP flood went out (not before: a disarm waits for the rail, up to ~20 ms): wake the safety task out of its
// 1-tick queue wait, so it handles the STOP at once. An empty line only wakes it (handle_stop() runs first, empties the
// queue). Any task but the safety task itself.
void safety_stop_kick(void)
{
    if (!s_stop_req || !s_cmdq || !s_safety_th || xTaskGetCurrentTaskHandle() == s_safety_th) return;
    Cmd w = {};
    w.gen = s_stop_gen;
    xQueueSendToFront(s_cmdq, &w, 0);
}

void safety_net_ready(void) { s_net_ready = true; }

uint8_t safety_live_flags(void)
{
    uint8_t f = 0;
    if (s_state == ST_ARMED) f |= LIVE_ARMED;
    if (s_arming) f |= LIVE_ARMING;
#if OFW_ARMING
    if (s_arm_pending) f |= LIVE_PENDING;
    if (s_seq_running) f |= LIVE_SEQ_RUN;
#endif
    if (s_seq_upl_n > 0 && !s_seq_ended) f |= LIVE_SEQ_LOADED;
    return f;
}

void safety_remote_press(int64_t press_local_us)
{
    portENTER_CRITICAL(&s_press_mux);
    s_remote_press_us = press_local_us ? press_local_us : 1;
    portEXIT_CRITICAL(&s_press_mux);
}

int64_t safety_stop_done_us(void) { return s_stop_done_us; }

void safety_show_info(uint8_t *st, int32_t *first_us, int32_t *max_us, uint32_t *t_ms)
{
    portENTER_CRITICAL(&s_show_mux);
    *st = s_show_st;
    *first_us = s_show_first_us;
    *max_us = s_show_max_us;
    *t_ms = s_show_T_ms;
    portEXIT_CRITICAL(&s_show_mux);
}

bool safety_cmd_result(uint32_t tag, char *msg, size_t n)
{
    bool ok = false;
    portENTER_CRITICAL(&s_res_mux);
    for (auto &r : s_res)
        if (tag && r.tag == tag) {
            snprintf(msg, n, "%s", r.msg);
            ok = true;
        }
    portEXIT_CRITICAL(&s_res_mux);
    return ok;
}

static void cmd_result(uint32_t tag, uint32_t ev0, const char *dropped)
{
    if (!tag) return;
    CmdRes r = {};
    r.tag = tag;
    if (dropped) {
        snprintf(r.msg, sizeof(r.msg), "%s", dropped);
    } else {
        // the events logged while the command ran (oldest first, at most 3)
        Event ev[3];
        uint32_t k = s_ev_total - ev0;
        int n = model_events(ev, k > 3 ? 3 : (int)k);
        size_t o = 0;
        for (int i = n - 1; i >= 0 && o < sizeof(r.msg) - 1; --i)
            o += snprintf(r.msg + o, sizeof(r.msg) - o, "%s%s", o ? " | " : "", ev[i].msg);
        if (!n) snprintf(r.msg, sizeof(r.msg), "done");
    }
    portENTER_CRITICAL(&s_res_mux);
    s_res[s_res_i] = r;
    s_res_i = (s_res_i + 1) % 4;
    portEXIT_CRITICAL(&s_res_mux);
}

uint8_t safety_state_now(void) { return (uint8_t)s_state; }
bool safety_live_now(void) { return s_state == ST_ARMED || s_arming; }

void safety_request_reboot(uint32_t delay_ms, const char *why)
{
    s_reboot_why = why ? why : "";
    int64_t at = now_us() + (int64_t)delay_ms * 1000;
    s_reboot_at_us = at ? at : 1;
}

// Another task wants to write NVS (flash writes stall the CPU): only while disarmed and not arming.
bool safety_nvs_begin(void)
{
    s_nvs_busy.fetch_add(1);
    // (a bench-simulated arming counts as armed: its timing test must see the same CPU as a real show)
    if (s_state == ST_ARMED || s_arming || sim_on_any_task()) {
        s_nvs_busy.fetch_sub(1);
        return false;
    }
    return true;
}

void safety_nvs_end(void) { s_nvs_busy.fetch_sub(1); }

bool safety_seq_upload(const Cue *cues, int n, char *err, int errlen)
{
#if OFW_ARMING
    if (n < 0 || n > MAX_CUES) {
        snprintf(err, errlen, "1..%d cues", MAX_CUES);
        return false;
    }
    for (int i = 0; i < n; ++i) {
        if (cues[i].ch >= NCH || (i && cues[i].t_ms < cues[i - 1].t_ms) || cues[i].t_ms > 3600000u) {
            snprintf(err, errlen, "cue %d: channel 0-23, times ascending, <= 1 h", i + 1);
            return false;
        }
    }
    if (s_seq_running || s_state == ST_ARMED) {
        snprintf(err, errlen, "not while armed");
        return false;
    }
    if (xSemaphoreTake(s_seq_mtx, pdMS_TO_TICKS(50)) != pdTRUE) {
        snprintf(err, errlen, "busy");
        return false;
    }
    memcpy(s_seq_upl, cues, sizeof(Cue) * n);
    s_seq_upl_n = n;
    s_seq_ended = false;
    xSemaphoreGive(s_seq_mtx);
    model_event("cue list loaded: %d cue(s)", n);
    return true;
#else
    (void)cues;
    (void)n;
    snprintf(err, errlen, "no arming code in this build");
    return false;
#endif
}

// =============================================================================================
// Boot (6/boot 4-6)
// =============================================================================================
static RTC_NOINIT_ATTR uint32_t s_rr_hist[2];  // magic, reset reason of the last boot

static const char *rr_name(unsigned rr)
{
    switch (rr) {
        case 0x01: return "power-on / brown-out";
        case 0x03: return "software";
        case 0x09: return "RTC watchdog, core";
        case 0x0F: return "brown-out";
        case 0x10: return "RTC watchdog, whole chip";
        case 0x15: return "USB serial (host)";
        case 0x16: return "USB JTAG";
        default: return "other";
    }
}

void safety_boot(void)
{
    // hw_early_pin_init() already ran from a constructor (boot steps 1-2).
    hw_install_panic_hook();
    hw_brownout_config();
    hw_wdt_start(WDT_DISARMED_MS);
    s_snap_mtx = xSemaphoreCreateMutex();
    s_seq_mtx = xSemaphoreCreateMutex();
    for (int ch = 0; ch < NCH; ++ch) {
        memset(&s_ch[ch], 0, sizeof(ChanInfo));
        s_ch[ch].v_pin = -1;
        s_ch[ch].r_est_ohm = -1;
    }
    olog("\nOpenFireworks v2 r3 firing node -- firmware %s, %s build\n", OFW_FW_VERSION,
         OFW_BENCH ? "BENCH" : (OFW_SHOW ? "SHOW" : "bring-up (no arming code)"));
    {
        // Reset reason of this boot and of the boot before (RTC no-init memory survives every reset except
        // power loss): opening the USB port resets the chip (0x15), which would hide e.g. a watchdog reset.
        unsigned rr = (unsigned)esp_rom_get_reset_reason(0);
        bool have_prev = s_rr_hist[0] == 0x52524831u;
        unsigned prev = have_prev ? s_rr_hist[1] : 0;
        s_rr_hist[0] = 0x52524831u;
        s_rr_hist[1] = rr;
        if (have_prev) {
            olog("boot: reset reason 0x%02x (%s); boot before: 0x%02x (%s)\n", rr, rr_name(rr), prev, rr_name(prev));
        } else {
            olog("boot: reset reason 0x%02x (%s)\n", rr, rr_name(rr));
        }
    }
    bool ok = true;

    // 4. shift IDLE, latch, shift IDLE again and compare the readback
    uint32_t idle = w_idle(MUX_PARK), rb = 0;
    bool c1 = hw_chain_shift_rb(idle, nullptr);
    if (c1) hw_chain_latch();
    bool c2 = hw_chain_shift_rb(idle, &rb);
    bool chain_ok = c1 && c2 && rb == idle;
    if (chain_ok) hw_chain_apply(idle, nullptr);  // sets the latched shadow
    olog("boot: IDLE shift/latch/readback %s (read 0x%08lx, want 0x%08lx)\n", chain_ok ? "ok" : "FAIL",
         (unsigned long)rb, (unsigned long)idle);
    ok &= chain_ok;

    bool adc_ok = adc_start();
    olog("boot: ADC1 continuous %s\n", adc_ok ? "running" : "FAILED");
    ok &= adc_ok;
    vTaskDelay(pdMS_TO_TICKS(20));

    // 5. OE_RB == 1, then the pulldown tests (only after IDLE is verified)
    bool rb1 = hw_oe_rb();
    olog("boot: OE_RB = %d (want 1)\n", rb1);
    ok &= rb1;
    if (chain_ok && rb1) {
        bool p_oe = hw_pulldown_test_fw_oe();
        adc_peak_reset();
        bool p_arm = hw_pulldown_test_fw_arm();
        vTaskDelay(pdMS_TO_TICKS(6));
        float pk = adc_peak_rail_v(AI_VFIRE);
        olog("boot: pulldown FW_OE %s, FW_ARM %s, VFIRE peak %.2f V\n", p_oe ? "ok" : "FAIL", p_arm ? "ok" : "FAIL",
             pk);
        ok &= p_oe && p_arm && vfire_peak_ok(pk, false);  // no frame in the window is a failure
    } else {
        olog("boot: pulldown test skipped (needs verified IDLE and OE_RB == 1)\n");
        ok = false;
    }

    // RMT: the FW_OE one-shot channel BEFORE the LED channel.
    bool r1 = hw_fire_rmt_init();
    bool r2 = leds_init();
    s_leds_ok = r2;
    olog("boot: RMT fire one-shot %s, LEDs %s (%d in chain)\n", r1 ? "ok" : "FAIL", r2 ? "ok" : "FAIL",
         leds_count());
    ok &= r1;  // LED failure alone does not block (display only), but is reported

    // BOOT button (module, GPIO9): local arm confirmation. Input, internal pull-up.
    gpio_config_t bc = {};
    bc.pin_bit_mask = BIT64(PIN_BOOT_BTN);
    bc.mode = GPIO_MODE_INPUT;
    bc.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&bc);

    // Chip temperature (read only while disarmed; see README [verify] note on the ADC).
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&tc, &s_tsens) != ESP_OK || temperature_sensor_enable(s_tsens) != ESP_OK) {
        s_tsens = nullptr;
    }

    AdcFrame f;
    adc_frame(&f);
    float vf = adc_frame_rail_v(&f, AI_VFIRE), vs = adc_frame_rail_v(&f, AI_VBAT);
    olog("boot: VSYS %.2f V, VFIRE %.2f V\n", vs, vf);
    if (vf > VFIRE_DEAD_V) {
        olog("boot: VFIRE not dead\n");
        ok = false;
    }
    s_boot_ok = ok;
    s_st.boot = tr(ok);
    s_disarm_at_us = now_us();
    if (ok) {
        s_state = ST_SAFE;
        model_event("boot checks passed");
    } else {
        enter_fault("boot checks failed");
    }
    publish();
}

// =============================================================================================
// Commands. Lines from the web server start with "@web " (fewer rights than USB, see README).
// =============================================================================================
static void cmd_help(void)
{
    olog("commands (USB):\n"
         "  status | info | events | adc [n] | scan | selftest | t0 | chain | batt\n"
         "  mux <0-23|park>      select a channel on the continuity mux (stays there for a meter)\n"
         "  led test|off|status  LED check (current-capped)\n"
         "  ledmon <s>           log every head LED change (pattern + colour, fleet time) for s seconds\n"
         "  identify             all LEDs of this node blink white for 10 s (also the module LED)\n"
         "  lednum               blink the node number on head 1 again (as at power-up)\n"
         "  bench ledstep [period_ms] [cycles]   U11 load step 0 -> ~0.28 A via the LEDs\n"
         "  wifi                 WiFi mode (setup / fleet AP), SSID, password, URL (show builds)\n"
         "  resetpw              new random admin password, printed once (also in FAULT)\n"
         "  factoryreset YES     erase password, fleet identity, WiFi credentials, settings; reboot to setup\n"
         "  ota                  firmware slot, state (rollback), version, build hash\n"
         "  birthtime <epoch_ms> | name <text>\n"
         "  reboot               safe outputs, then full system reset via the RTC watchdog\n");
#if OFW_ARMING
    olog("  arm YES              pre-arm checks + arming (USB needs no BOOT press)\n"
         "  disarm | stop        disarm / hard stop (also cancels a sequence)\n"
         "  fire <ch> [ms]       one pulse on one channel (armed; plug + continuity OK or override)\n"
         "  override <ch> on|off allow firing a channel without plug/continuity or refire (disarmed)\n"
         "  pulse <ms>           default pulse length (2..15, clamped to 8 below 5 V rest)\n"
#if OFW_SHOW
         "  dmx [on|off|universe <artnet> <sacn>|addr <n>]  DMX/RDM over the network (master; see README)\n"
#endif
         "  armbutton on|off     web arming needs a BOOT press on the node (default off)\n"
         "  setpw [password]     set the admin password; none = no sign-in (USB only, not armed)\n"
         "  wifiap <name> <pw>   this node's WiFi: name 1..15, password 8..23 (WPA2); reboots (USB only, not armed)\n"
         "  hotspot <ssid> [pw]  external WiFi / phone hotspot the master joins; hotspot clear\n"
         "  seq show | seq start | seq clear | seq log\n"
         "  seq start @<fleet ms> start the loaded list at that fleet time (what the fleet Start sends)\n");
#endif
#if OFW_BENCH
    olog("  bench armedge <n> [hold_ms]      arm/disarm cycles for the Vgs scope test\n"
         "  bench jack <ch> <n> [ms] YES     n x pulse into a SHORTED plug on <ch> (others empty)\n"
         "  bench wdtstall YES               stall the safety task (disarmed): RTC watchdog reset test\n"
         "  bench simarm <s>                 SIMULATED arming for s s (0 = off): a list runs, cues only logged\n");
#endif
}

static void cmd_status(void)
{
    AdcFrame f;
    adc_frame(&f);
    olog("state %s%s%s | boot %s | self-test %s | serial %s\n", STATE_NAME[s_state], s_state == ST_FAULT ? ": " : "",
         s_state == ST_FAULT ? s_fault : "", s_boot_ok ? "ok" : "FAIL",
         s_st.overall == TR_PASS ? "passed" : (s_st.overall == TR_FAIL ? "FAILED" : "not run"), id_serial_str());
    olog("VSYS %.2f V (rest %.2f) | VFIRE %.2f V | MUX_ADC %.0f mV | OE_RB %d | FW_OE %d/%d | FW_ARM %d | "
         "latched 0x%08lx | WDT %lu ms | temp %.1f C | log drops %u\n",
         adc_frame_rail_v(&f, AI_VBAT), s_rest_v, adc_frame_rail_v(&f, AI_VFIRE),
         adc_raw_to_pin_mv(AI_MUX, f.raw[AI_MUX]), hw_oe_rb(), hw_fw_oe_cmd(), hw_fw_oe_pad(), hw_fw_arm_cmd(),
         (unsigned long)hw_chain_latched(), (unsigned long)hw_wdt_timeout_ms(), s_temp_c, olog_dropped());
}

static void cmd_info(void)
{
    olog("OpenFireworks v2 r3, firmware %s (%s), %s build, ADC frame %lu us\n", OFW_FW_VERSION, OFW_BUILD_HASH,
         OFW_BENCH ? "BENCH" : (OFW_SHOW ? "SHOW" : "bring-up"), (unsigned long)adc_frame_us());
    olog("serial %s, name \"%s\"\n", id_serial_str(), id_settings()->name);
    olog("pins: GPIO0 MUX_ADC, 1 VBAT_DIV, 2 OE_RB, 3 VFIRE_SNS, 4 FW_OE, 5 SCK, 6 MOSI, 7 RCLK, 9 BOOT, 10 RGB, "
         "20 FW_ARM, 21 SR_RB\n");
    olog("chain: bits 0-5 mux sel (U1 QA-QF), bit 6 marker, bits 8-31 gates CH0-23 (U2-U4)\n");
}

static void cmd_events(void)
{
    Event ev[NEVENTS];
    int n = model_events(ev, NEVENTS);
    for (int i = n - 1; i >= 0; --i)
        olog("  [%lu.%03lu] %s\n", (unsigned long)(ev[i].t_ms / 1000), (unsigned long)(ev[i].t_ms % 1000),
             ev[i].msg);
}

static void cmd_adc(int n)
{
    if (n < 1) n = 1;
    if (n > 200) n = 200;
    for (int i = 0; i < n; ++i) {
        AdcFrame f;
        adc_frame(&f);
        olog("VBAT_DIV %4.0f raw %6.1f mV -> VSYS %.3f V | VFIRE_SNS %4.0f raw %6.1f mV -> VFIRE %.3f V | MUX_ADC %4.0f "
             "raw %6.1f mV | OE_RB %d\n",
             f.raw[AI_VBAT], adc_raw_to_pin_mv(AI_VBAT, f.raw[AI_VBAT]), adc_frame_rail_v(&f, AI_VBAT),
             f.raw[AI_VFIRE], adc_raw_to_pin_mv(AI_VFIRE, f.raw[AI_VFIRE]), adc_frame_rail_v(&f, AI_VFIRE),
             f.raw[AI_MUX], adc_raw_to_pin_mv(AI_MUX, f.raw[AI_MUX]), hw_oe_rb());
        if (i + 1 < n) wait_ms(100);
    }
}

static void cmd_led(const char *arg)
{
    if (!strcmp(arg, "test")) {
        s_led_auto = false;
        const Rgb cols[] = {rgb(LV, 0, 0), rgb(0, LV, 0), rgb(0, 0, LV), rgb(LV, LV, LV)};
        for (const Rgb &c : cols) {
            leds_set_all(c);
            leds_show();
            wait_ms(600);
        }
        for (int i = 0; i < NLED_MAX; ++i) {  // chase: shows the chain order and missing LEDs
            leds_clear();
            if (i < 2) {
                leds_set_head(i, rgb(LV, LV, LV));
            } else {
                leds_set_ch(i - 2, rgb(LV, LV, LV));
            }
            leds_show();
            wait_ms(120);
        }
        leds_clear();
        s_led_auto = true;
        olog("led test done (%d LEDs in the chain)\n", leds_count());
    } else if (!strcmp(arg, "off")) {
        s_led_auto = false;
        leds_clear();
        leds_show();
        olog("LEDs off (\"led status\" resumes the status display)\n");
    } else {
        s_led_auto = true;
        olog("LED status display on\n");
    }
}

static void cmd_ledstep(int period_ms, int cycles)
{
    if (s_state == ST_ARMED) {
        olog("refused while armed\n");
        return;
    }
    if (period_ms < 2) period_ms = 10;
    if (cycles < 1) cycles = 100;
    s_led_auto = false;
    leds_set_all(rgb(255, 255, 255));  // capped to ~0.28 A by leds_show()
    leds_show();
    leds_wait_idle(20);
    float hi = leds_est_ma(LED_MA_PER_COLOUR_MAX);
    olog("bench ledstep: %d cycles, %d ms on / %d ms off, V5_LED load 0 -> ~%.0f mA (estimate). Scope V5_LED "
         "and VSYS.\n         U9 (+3V3) needs an external 300 mA load step; the MCU cannot draw it.\n",
         cycles, period_ms, period_ms, hi);
    for (int i = 0; i < cycles; ++i) {
        leds_set_all(rgb(255, 255, 255));
        leds_show();
        wait_ms(period_ms);
        leds_clear();
        leds_show();
        wait_ms(period_ms);
    }
    s_led_auto = true;
    olog("bench ledstep done\n");
}

static void handle_command(char *line)
{
    bool web = false;
    if (!strncmp(line, "@web ", 5)) {
        web = true;
        line += 5;
    }
    char *argv[6] = {};
    int argc = 0;
    for (char *tok = strtok(line, " \t"); tok && argc < 6; tok = strtok(nullptr, " \t")) argv[argc++] = tok;
    if (!argc) return;
    const char *c = argv[0];
    bool armed = s_state == ST_ARMED;
#if OFW_ARMING
    bool seq = s_seq_running;
#else
    bool seq = false;
#endif
    // While armed or during a sequence only short commands run (review 1 #2): nothing may block the
    // sequence or the supervision.
    if ((armed || seq) && !(!strcmp(c, "help") || !strcmp(c, "?") || !strcmp(c, "status") ||
                            !strcmp(c, "info") || !strcmp(c, "events") || !strcmp(c, "stop") ||
                            !strcmp(c, "disarm") || !strcmp(c, "fire") || !strcmp(c, "seq") ||
                            (!strcmp(c, "adc") && argc < 2))) {
        if (web) {
            model_event("web \"%s\" refused while %s", c, seq ? "a sequence runs" : "armed");
        } else {
            olog("\"%s\" refused while %s (stop/disarm first)\n", c, seq ? "a sequence runs" : "armed");
        }
        return;
    }
    s_busy = true;
    // ---- always allowed ----
    if (!strcmp(c, "help") || !strcmp(c, "?")) {
        cmd_help();
    } else if (!strcmp(c, "status")) {
        cmd_status();
    } else if (!strcmp(c, "info")) {
        cmd_info();
    } else if (!strcmp(c, "events")) {
        cmd_events();
    } else if (!strcmp(c, "adc")) {
        cmd_adc(argc > 1 ? atoi(argv[1]) : 1);
    } else if (!strcmp(c, "stop") || !strcmp(c, "disarm")) {
        safety_stop(web ? "web" : "usb");
        handle_stop();
    } else if (!strcmp(c, "reboot") && !web) {
        olog("rebooting (RTC watchdog system reset)\n");
        stacks_sample();
        wait_ms(100);
        hw_safe_reboot();
    } else if (!strcmp(c, "wifi") && !web) {
        net_print_credentials();
    } else if (!strcmp(c, "ota") && !web) {
        ota_print_status();
        // ---- access recovery: not firing actions, so also allowed in FAULT (never while armed) ----
    } else if (!strcmp(c, "resetpw") && !web) {
        if (armed) {
            olog("not while armed\n");
        } else if (!id_configured()) {
            olog("not set up yet: join the WiFi %s with a phone and choose the password there\n", id_ap_ssid());
        } else if (id_pw_reset_random()) {
            net_revoke_sessions();
            model_event("admin password reset over USB (all web sessions ended)");
        }
#if OFW_SHOW
    } else if (!strcmp(c, "hotspot") && !web) {  // USB: the external WiFi / phone hotspot the master joins (as the UI)
        bool clr = argc > 1 && !strcmp(argv[1], "clear");
        const char *ss = clr ? "" : (argc > 1 ? argv[1] : "");
        const char *pw = clr ? "" : (argc > 2 ? argv[2] : "");
        if (armed) {
            olog("not while armed\n");
        } else if (!clr && (!ss[0] || strlen(ss) > 32 || (pw[0] && (strlen(pw) < 8 || strlen(pw) > 63)))) {
            olog("usage: hotspot <ssid> [password 8..63]  |  hotspot clear   (no spaces; open network: no password)\n");
        } else if (!safety_nvs_begin()) {
            olog("not now (armed / settings being written)\n");
        } else {
            bool ok = id_hotspot_set(ss, pw);
            safety_nvs_end();
            if (ok) {
                mesh_cfg_changed();
                model_event("usb: hotspot %s%s", clr ? "cleared" : "set to ", ss);
            } else {
                olog("hotspot: invalid characters\n");
            }
        }
#endif
    } else if (!strcmp(c, "setpw") && !web) {  // USB = physical access, as resetpw: choose the admin password
        if (armed) {
            olog("not while armed\n");
        } else if (!id_configured()) {
            olog("not set up yet: join the WiFi %s with a phone and choose the password there\n", id_ap_ssid());
        } else if (argc >= 2 && strlen(argv[1]) > 64) {
            olog("usage: setpw [password, up to 64 characters, no spaces]   (no password: the web UI needs no sign-in)\n");
        } else if (id_pw_set(argc >= 2 ? argv[1] : "")) {
            net_revoke_sessions();
            model_event(argc >= 2 ? "admin password set over USB (all web sessions ended)"
                                  : "admin password cleared over USB: the web UI needs no sign-in");
        } else {
            olog("setpw failed\n");
        }
    } else if (!strcmp(c, "wifiap") && !web) {  // USB = physical access: the fleet AP's name and password
        if (armed) {
            olog("not while armed\n");
        } else if (argc != 3 || !id_ap_set(argv[1], argv[2])) {
            olog("usage: wifiap <name 1..15> <password 8..23>   (WPA2 needs at least 8; no spaces)\n");
        } else {
            model_event("WiFi name set over USB: %s (every node of a fleet needs the same; reboot)", argv[1]);
            wait_ms(300);
            hw_safe_reboot();
        }
    } else if (!strcmp(c, "factoryreset") && !web) {
        if (armed) {
            olog("not while armed\n");
        } else if (argc < 2 || strcmp(argv[1], "YES")) {
            olog("factoryreset YES: erases the admin password, fleet identity, WiFi/hotspot credentials and "
                 "settings (keeps the birth serial and the TLS certificate), then reboots into setup mode\n");
        } else {
            factory_reset_now("USB");
        }
#if OFW_BENCH
    } else if (!strcmp(c, "bench") && argc > 2 && !strcmp(argv[1], "wdtstall") && !strcmp(argv[2], "YES") && !web) {
        // Watchdog test (also in FAULT; armed it is refused above): stall the safety task so the RTC
        // watchdog trips. The armed 60 ms stage uses the identical code path (hw_wdt_set_timeout, RESET_RTC).
        olog("bench wdtstall: safety task stops feeding the RTC watchdog (%lu ms) -- the chip must reset and boot "
             "cleanly (boot log: reset reason 0x10)\n",
             (unsigned long)hw_wdt_timeout_ms());
        int64_t t_end = now_us() + 10000000LL;
        while (now_us() < t_end) {  // no supervise(), no feed; yield so the log reaches USB
            vTaskDelay(1);
        }
        olog("bench wdtstall: FAILED -- no watchdog reset within 10 s\n");
    } else if (!strcmp(c, "bench") && argc > 2 && !strcmp(argv[1], "simarm")) {
        // bench build only (see s_sim_until_us): also as a fleet command, also in FAULT; never while armed (refused
        // above), arming or waiting for BOOT
        int sec = atoi(argv[2]);
        if (s_arming || s_arm_pending || s_state == ST_ARMED || s_seq_running) {
            model_event("simulated arming refused: arming / armed / a sequence runs");
        } else if (sec <= 0) {
            sim_set(0);
            model_event("simulated arming off");
        } else {
            if (sec > 600) sec = 600;
            sim_set(now_us() + (int64_t)sec * 1000000);
            model_event("SIMULATED arming for %d s (bench: cues only logged)", sec);
        }
#endif
    } else if (s_state == ST_FAULT && strcmp(c, "batt") != 0 && strcmp(c, "name") != 0 &&
               !(!strcmp(c, "seq") && argc > 1 && (strcmp(argv[1], "start") != 0 || sim_on()))) {
        // (name and seq clear/show/log are harmless in FAULT: a loaded cue list must be clearable, it holds the
        // fleet live lock; seq start only under the bench build's simulated arming, which drives nothing)
        if (!strcmp(c, "seq") && argc > 2 && !strcmp(argv[1], "start")) show_set(SHOW_REFUSED);  // fleet start: "not started"
        if (web) {
            model_event("web \"%s\" refused: FAULT latched", c);
        } else {
            olog("FAULT latched (%s): only status/info/events/adc/batt/reboot/wifi/resetpw/factoryreset\n", s_fault);
        }
        // ---- settings (never while armed: NVS writes stall the CPU) ----
    } else if (!strcmp(c, "birthtime") && argc > 1) {
        bool ok = !armed && id_set_birth_time(strtoull(argv[1], nullptr, 10));
        model_event("birth time %s", ok ? "set" : "refused (already known, zero, or armed)");
    } else if (!strcmp(c, "name") && argc > 1) {
        if (!armed) {
            Settings s = *id_settings();
            snprintf(s.name, sizeof(s.name), "%s", argv[1]);
            id_settings_save(&s);
            model_event("name set to \"%s\"", s.name);
        }
    } else if (!strcmp(c, "batt")) {
        battery_check(true);
        if (web)
            model_event("battery test: rest %.2f V, loaded %.2f V, predicted %.2f A (%s)", s_bt.rest_v, s_bt.load_v,
                        s_bt.i_pred_a, s_bt.ok == TR_PASS ? "ok" : "not ok");
        publish();
    } else if (!strcmp(c, "led")) {
        cmd_led(argc > 1 ? argv[1] : "status");
        // ---- disarmed-only diagnostics ----
    } else if (!strcmp(c, "scan") || !strcmp(c, "selftest") || !strcmp(c, "t0") || !strcmp(c, "chain") ||
               !strcmp(c, "mux") || (!strcmp(c, "bench") && argc > 1 && !strcmp(argv[1], "ledstep"))) {
        if (s_state != ST_SAFE) {
            if (web) {
                model_event("web \"%s\" refused: state %s", c, STATE_NAME[s_state]);
            } else {
                olog("refused: state %s\n", STATE_NAME[s_state]);
            }
        } else if (!strcmp(c, "scan")) {
            scan_channels(true);
            bb_cont_now(0);
        } else if (!strcmp(c, "selftest")) {
            power_up_selftest();
        } else if (!strcmp(c, "t0")) {
            t0_rail_dead();
        } else if (!strcmp(c, "chain")) {
            t1_chain();
        } else if (!strcmp(c, "mux") && argc > 1 && !web) {
            int ch = !strcmp(argv[1], "park") ? MUX_PARK : atoi(argv[1]);
            if (ch < MUX_PARK || ch >= NCH) ch = MUX_PARK;
            if (mux_select(ch)) {
                wait_ms(MUX_SETTLE_MS);
                bool sat = false;
                float v = mux_read_pin_v(20, &sat);
                olog("mux %s: MUX_ADC %.3f V%s -> %s (stays selected until the next command)\n",
                     ch < 0 ? "park" : argv[1], v, sat ? " (saturated)" : "", CLS_NAME[classify(v)]);
                s_mon_next_sweep = now_us() + 60000000LL;  // keep the monitor off it for a minute
            }
        } else if (!strcmp(c, "bench") && !web) {
            cmd_ledstep(argc > 2 ? atoi(argv[2]) : 10, argc > 3 ? atoi(argv[3]) : 100);
        }
#if OFW_ARMING
    } else if (!strcmp(c, "arm")) {
        if (!web && (argc < 2 || strcmp(argv[1], "YES"))) {
            olog("type \"arm YES\"\n");
        } else if (s_seq_running || s_sim_on_flag()) {
            model_event("arm refused: a cue list runs / simulated arming is on (stop it first)");
        } else {
            request_arm(web);
        }
    } else if (!strcmp(c, "fire") && argc > 1) {
        int ch = atoi(argv[1]);
        float ms = argc > 2 ? atof(argv[2]) : id_settings()->pulse_ms10 / 10.0f;
        if (web) ms = id_settings()->pulse_ms10 / 10.0f;  // the web UI cannot choose the pulse length
        if (ch < 0 || ch >= NCH || ms < 0.5f || ms > 15.0f) {
            olog("usage: fire <0-23> [ms 0.5..15]\n");
        } else if (s_seq_running) {
            model_event("fire CH%d refused: sequence running", ch);
        } else {
            fire_channel(ch, (uint32_t)(ms * 1000.0f), web ? "web" : "usb", false);
        }
#if OFW_SHOW
    } else if (!strcmp(c, "dmxfire") && argc > 1) {
        // DMX (dmx.cpp): fleet-wide "dmxfire <node>:<hex mask> ..." from the master; fires this node's bits
        const FleetIdentity *fi = id_fleet();
        uint32_t mask = 0;
        for (int i = 1; i < argc && fi; ++i) {
            uint8_t n;
            uint32_t m;
            if (dmx_fire_token(argv[i], &n, &m) && n == fi->node_num) mask |= m;
        }
        if (mask && s_seq_running) {
            model_event("DMX fire refused: a cue list runs (mask %06lx)", (unsigned long)mask);
        } else {
            for (int ch = 0; ch < NCH; ++ch)
                if (mask & (1UL << ch)) fire_channel(ch, id_settings()->pulse_ms10 * 100UL, "dmx", false);
        }
    } else if (!strcmp(c, "dmx")) {
        static char m[480];
        if (argc == 1) {
            dmx_status(m, sizeof(m));
            for (char *l = m, *e; l && *l; l = e ? e + 1 : nullptr) {  // olog keeps 200 characters per call
                e = strchr(l, '\n');
                olog("%.*s\n", e ? (int)(e - l) : (int)strlen(l), l);
            }
        } else {
            char t[48] = "";
            for (int i = 1; i < argc; ++i) {
                if (i > 1) strncat(t, " ", sizeof(t) - strlen(t) - 1);
                strncat(t, argv[i], sizeof(t) - strlen(t) - 1);
            }
            if (armed && strcmp(t, "on") && strcmp(t, "off"))
                model_event("dmx %s refused: armed (the address / universe must not move during a show)", t);
            else if (dmx_cfg_apply(t, m, sizeof(m))) model_event("%s (%s)", m, web ? "web" : "usb");
            else olog("%s\n", m);
        }
#endif
    } else if (!strcmp(c, "override") && argc > 2) {
        int ch = atoi(argv[1]);
        bool on = !strcmp(argv[2], "on");
        if (armed || ch < 0 || ch >= NCH) {
            model_event("override refused (%s)", armed ? "armed" : "channel");
        } else {
            s_ch[ch].override_fire = on;
            model_event("CH%d override %s (%s)", ch, on ? "ON: fires without continuity check / refires" : "off",
                        web ? "web" : "usb");
            publish();
        }
    } else if (!strcmp(c, "pulse") && argc > 1) {
        float ms = atof(argv[1]);
        if (armed || ms < 2.0f || ms > 15.0f) {
            model_event("pulse refused (2..15 ms, disarmed only)");
        } else {
            Settings s = *id_settings();
            s.pulse_ms10 = (uint16_t)(ms * 10.0f + 0.5f);
            id_settings_save(&s);
            model_event("default pulse %.1f ms", ms);
        }
    } else if (!strcmp(c, "armbutton") && argc > 1 && !web) {
        if (!armed) {
            Settings s = *id_settings();
            s.arm_button = !strcmp(argv[1], "on") ? 1 : 0;
            id_settings_save(&s);
            model_event("web arming %s the BOOT button", s.arm_button ? "needs" : "does NOT need");
        }
    } else if (!strcmp(c, "seq") && argc > 1) {
        if (!strcmp(argv[1], "start")) {
            // "seq start" = now; "seq start @<fleet ms>" = fleet-synchronous start at that fleet time (the master
            // picks it, FLEET_DESIGN 12f): refused unless synced and the time is 20 ms .. 10 s ahead.
            long long T_ms = -1;
            if (argc > 2) {
                char *e = nullptr;
                T_ms = argv[2][0] == '@' ? strtoll(argv[2] + 1, &e, 10) : -1;
                if (T_ms < 0 || T_ms > (1LL << 40) || !e || *e || !isdigit((unsigned char)argv[2][1])) T_ms = -2;
            }
            bool sim = sim_on();
            if (T_ms == -2) {
                model_event("sequence refused: bad start time");
            } else if ((s_state != ST_ARMED && !sim) || s_seq_running || (sim && (s_arm_pending || s_arming))) {
                model_event("%s refused: %s", T_ms >= 0 ? "show start" : "sequence", s_seq_running ? "already running" : "not armed");
                if (T_ms >= 0 && !s_seq_running) show_set(SHOW_REFUSED);
            } else if (xSemaphoreTake(s_seq_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
                memcpy(s_seq, s_seq_upl, sizeof(Cue) * s_seq_upl_n);
                s_seq_n = s_seq_upl_n;
                xSemaphoreGive(s_seq_mtx);
                int64_t left_ms = sim ? sim_left_ms() : (int64_t)ARM_TIMEOUT_MS - (now_us() - s_armed_at_us) / 1000;
                int64_t fnow = 0, lead_us = 0;
                bool fsy = false;
                if (T_ms >= 0) {
                    fsy = mesh_fleet_us(&fnow);
                    lead_us = (int64_t)T_ms * 1000 - fnow;
                }
                const char *what = T_ms >= 0 ? "show start" : "sequence";
                bool ok = false;
                if (s_seq_n == 0) {
                    model_event("%s refused: no cues loaded", what);
                    if (T_ms >= 0) show_set(SHOW_NOLIST);  // (not an error for a node without cues in this show)
                } else if (T_ms >= 0 && !fsy) {
                    model_event("show start refused: not synced to the fleet clock");
                } else if (T_ms >= 0 && lead_us < 20000) {
                    model_event("show start refused: start time passed (%lld ms late)", (long long)(-lead_us / 1000));
                } else if (T_ms >= 0 && lead_us > 10000000) {
                    model_event("show start refused: start time %lld ms ahead (> 10 s)", (long long)(lead_us / 1000));
                } else if ((int64_t)s_seq[s_seq_n - 1].t_ms + 5000 + lead_us / 1000 > left_ms) {
                    model_event("%s refused: last cue at %.0f s, arm time left %.0f s (re-arm first)", what,
                                s_seq[s_seq_n - 1].t_ms / 1000.0, left_ms / 1000.0);
                } else {
                    ok = true;
                }
                if (!ok) {
                    if (T_ms >= 0 && s_seq_n) show_set(SHOW_REFUSED);
                    s_seq_n = 0;
                } else {
                    s_seq_idx = 0;
                    s_seq_fleet = T_ms >= 0;
                    s_seq_T_fus = (int64_t)T_ms * 1000;
                    s_seq_started = false;
                    s_seq_sim = sim;
                    s_seq_t0 = now_us() + lead_us;
                    s_seq_next_us = 0;
                    portENTER_CRITICAL(&s_show_mux);
                    s_show_first_us = INT32_MIN;
                    s_show_max_us = 0;
                    s_show_T_ms = T_ms >= 0 ? (uint32_t)T_ms : 0;
                    portEXIT_CRITICAL(&s_show_mux);
                    show_set(T_ms >= 0 ? SHOW_SCHEDULED : SHOW_RUNNING);
                    s_seq_running = true;
                    if (T_ms >= 0) {
                        model_event("show start at fleet %lld.%03lld s (in %lld ms, %d cues%s)", T_ms / 1000, T_ms % 1000,
                                    (long long)(lead_us / 1000), s_seq_n, sim ? ", SIMULATED" : "");
                    } else {
                        model_event("sequence started (%d cues, %s%s)", s_seq_n, web ? "web" : "usb", sim ? ", SIMULATED" : "");
                    }
                }
            }
        } else if (!strcmp(argv[1], "log")) {
            for (int i = 0; i < s_cuelog_n; ++i) {
                const CueLog &L = s_cuelog[(s_cuelog_i - s_cuelog_n + i + 16) % 16];
                olog("  cue %u J%u%s at %s %lld.%06lld s, late %ld us (task gap before it %ld us)\n", L.idx, L.ch + 1,
                     L.sim ? " (sim)" : "", L.fleet_us ? "fleet" : "local", (long long)(L.fleet_us / 1000000),
                     (long long)(L.fleet_us % 1000000), (long)L.late_us, (long)L.gap_us);
            }
            if (!s_cuelog_n) olog("  no cue executed since boot\n");
            olog("  longest temperature sensor read %ld us\n", (long)s_temp_read_max_us);
            olog("  cue wait: %s, %lu sleeps, timer wake late max %ld us, busy part max %ld us, cues late by a wake %lu\n",
                 s_wake_tmr ? "sleep + busy" : "busy only (no timer)", (unsigned long)s_wait_sleeps, (long)s_wait_wake_late_max,
                 (long)s_wait_busy_max, (unsigned long)s_wait_late_cues);
            olog("  loop while a list ran: %lu passes, %lu > 1.5 ms; longest queue wait %ld us, command %ld us, supervise %ld us, "
                 "seq + rest %ld us\n", (unsigned long)s_prof_n, (unsigned long)s_prof_slow, (long)s_prof_max[0], (long)s_prof_max[1],
                 (long)s_prof_max[2], (long)s_prof_max[3]);
        } else if (!strcmp(argv[1], "clear") && !s_seq_running && !armed) {
            if (xSemaphoreTake(s_seq_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
                s_seq_upl_n = 0;
                xSemaphoreGive(s_seq_mtx);
                model_event("cue list cleared");
            }
        } else if (!strcmp(argv[1], "show")) {
            for (int i = 0; i < s_seq_upl_n; ++i)
                olog("  cue %d: t=%lu ms CH%d\n", i + 1, (unsigned long)s_seq_upl[i].t_ms, s_seq_upl[i].ch);
        }
#endif
#if OFW_BENCH
    } else if (!strcmp(c, "bench") && argc > 2 && !strcmp(argv[1], "armedge") && !web) {
        int n = atoi(argv[2]);
        int hold = argc > 3 ? atoi(argv[3]) : 200;
        if (n < 1 || n > 100) n = 1;
        if (hold < 30) hold = 30;
        olog("bench armedge: %d cycle(s). Scope: one channel's Vgs (trigger on VFIRE rising), must stay < 0.3 V "
             "with 1.5 Ohm dummies on all 24 channels at 7.5 V.\n",
             n);
        for (int i = 0; i < n && s_state != ST_FAULT; ++i) {
            olog("-- cycle %d/%d\n", i + 1, n);
            if (!do_arm(0, false)) break;
            wait_ms(hold);
            if (s_state == ST_ARMED) disarm_internal("armedge cycle", false);
            wait_ms(1000);
        }
    } else if (!strcmp(c, "bench") && argc > 3 && !strcmp(argv[1], "jack") && !web) {
        int ch = atoi(argv[2]);
        int n = atoi(argv[3]);
        float ms = (argc > 4 && strcmp(argv[4], "YES")) ? atof(argv[4]) : 5.0f;
        bool yes = !strcmp(argv[argc - 1], "YES");
        if (!yes || ch < 0 || ch >= NCH || n < 1 || n > 50 || ms <= 0 || ms > 8) {
            olog("usage: bench jack <ch> <n<=50> [ms<=8, default 5] YES  -- shorted TS plug in <ch>, all other "
                 "jacks empty, supply set for ~8 A\n");
        } else if (do_arm(1u << ch, true)) {
            int done = 0, aborted = 0;
            for (int i = 0; i < n && s_state == ST_ARMED; ++i) {
                bool ok = fire_channel(ch, (uint32_t)(ms * 1000.0f), "jack test", true);
                done++;
                if (!ok) {
                    aborted++;
                    break;
                }
                wait_ms(2000);
            }
            if (s_state == ST_ARMED) disarm_internal("jack test done", false);
            olog("bench jack: %d pulse(s), %d aborted. Now re-measure the jack contact resistance.\n", done,
                 aborted);
        }
#endif
    } else {
        if (web) {
            model_event("web \"%s\": unknown or not allowed", c);
        } else {
            olog("unknown or not allowed: \"%s\" (help)\n", c);
        }
    }
    s_busy = false;
    publish();
}

// =============================================================================================
// Task
// =============================================================================================
// Factory reset (USB "factoryreset YES" or BOOT 10 s): wipe the fleet identity, admin hash, AP/hotspot
// credentials and settings (birth serial + TLS certificate stay), then reboot into setup mode.
static void factory_reset_now(const char *who)
{
    model_event("FACTORY RESET (%s): admin password, fleet identity, WiFi credentials and settings erased; "
                "rebooting into setup mode",
                who);
    olog("FACTORY RESET (%s): rebooting into setup mode (open WiFi %s-setup)\n", who, id_node_name());
    id_factory_reset();
    if (s_leds_ok) {
        leds_set_all(rgb(LV, LV, LV));
        leds_show();
    }
    stacks_sample();
    wait_ms(300);  // the log reaches the USB host
    hw_safe_reboot();
}

// Top level of the safety task (no test or command running): due reboot / factory reset.
static void reboot_step(void)
{
    bool live = s_state == ST_ARMED || s_arming;
    if (s_fr_due && !live) factory_reset_now("BOOT button");
    int64_t at = s_reboot_at_us;
    if (!at || now_us() < at) return;
    if (live) {
        if (!s_reboot_wait_logged) model_event("reboot (%s) waits until disarmed", s_reboot_why);
        s_reboot_wait_logged = true;
        return;
    }
    olog("rebooting (%s)\n", s_reboot_why);
    stacks_sample();  // (12i) the marks of this boot into the record that outlives the reset
#if OFW_SHOW
    wm_planned_restart();  // phase 6b: the fleet restarts together on its channel (no boot scan)
#endif
    wait_ms(100);
    hw_safe_reboot();
}

static void safety_task(void *arg)
{
    (void)arg;
    // Wait for the network start (WiFi start-up current and RF must not fall into the self-test).
    int64_t t_wait = now_us();
    while (!s_net_ready && now_us() - t_wait < 20000000LL) {
        supervise();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
#if OFW_AUTO_SELFTEST
    if (s_state == ST_SAFE) power_up_selftest();
#endif
    for (;;) {
        Cmd c;
        [[maybe_unused]] int64_t p0 = now_us();
        bool got = xQueueReceive(s_cmdq, &c, pdMS_TO_TICKS(1)) == pdTRUE;
        [[maybe_unused]] int64_t p1 = now_us();
        if (got) {
            handle_stop();  // a STOP raised before this command was taken wins (review 3 #C)
            c.line[sizeof(c.line) - 1] = 0;
            if (!c.line[0]) continue;  // the STOP wake-up (safety_stop): nothing to run
            const char *k = !strncmp(c.line, "@web ", 5) ? c.line + 5 : c.line;
            bool critical = !strncmp(k, "arm", 3) || !strncmp(k, "fire", 4) || !strncmp(k, "seq start", 9) ||
                            !strncmp(k, "dmxfire", 7);
            if (c.gen != s_stop_gen || (critical && now_us() - c.t_us > 2000000)) {
                model_event("dropped stale command \"%s\" (queued before a STOP or > 2 s old)", k);
                cmd_result(c.tag, 0, "dropped: queued before a STOP or > 2 s old");
            } else {
                uint32_t ev0 = s_ev_total;
                handle_command(c.line);
                cmd_result(c.tag, ev0, nullptr);
            }
        }
        [[maybe_unused]] int64_t p2 = now_us();
        supervise();
        [[maybe_unused]] int64_t p3 = now_us();
#if OFW_ARMING
        arm_pending_step();
        seq_step();
#endif
        monitor_step();
        reboot_step();
#if OFW_ARMING
        if (s_seq_running) {  // loop profile while a list runs (USB "seq log")
            int64_t p4 = now_us();
            int32_t d[4] = {(int32_t)(p1 - p0), (int32_t)(p2 - p1), (int32_t)(p3 - p2), (int32_t)(p4 - p3)};
            for (int i = 0; i < 4; ++i)
                if (d[i] > s_prof_max[i]) s_prof_max[i] = d[i];
            if (p4 - p0 > 1500) s_prof_slow++;
            s_prof_n++;
        }
#endif
    }
}

void safety_start_task(void)
{
    s_cmdq = xQueueCreate(6, sizeof(Cmd));
    // Highest priority: above the IDF WiFi task (23), so nothing preempts the pulse loop (review 1 #1).
#if OFW_ARMING
    wake_tmr_init();  // (the cue / pulse-gap wake timer exists in the arming builds only)
#endif
    xTaskCreate(safety_task, "safety", 8192, nullptr, configMAX_PRIORITIES - 1, &s_safety_th);
}

bool safety_post_command_tag(const char *line, uint32_t tag)
{
    if (!s_cmdq) return false;
    Cmd c;
    strncpy(c.line, line, sizeof(c.line) - 1);
    c.line[sizeof(c.line) - 1] = 0;
    c.gen = s_stop_gen;
    c.t_us = now_us();
    c.tag = tag;
    return xQueueSend(s_cmdq, &c, 0) == pdTRUE;
}

bool safety_post_command(const char *line) { return safety_post_command_tag(line, 0); }
