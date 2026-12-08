// WS2812B output on RMT (10 MHz), GRB order, current-capped to <= 0.3 A (rule: U11 dissipation).
#include <Arduino.h>
#include <atomic>
#include "leds.h"
#include "board.h"

#include "driver/rmt_tx.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_sig_map.h"

#define OUT_SEL_REG(p) (GPIO_FUNC0_OUT_SEL_CFG_REG + 4u * (p))

static rmt_channel_handle_t s_ch = nullptr;
static rmt_encoder_handle_t s_bytes = nullptr;
static rmt_encoder_handle_t s_copy = nullptr;
static uint32_t s_sig = 0;
static bool s_ok = false;

static Rgb s_logical[NLED_MAX];        // [0..1] heads, [2..25] channels 0..23
static uint8_t s_tx[NLED_MAX * 3];     // bytes on the wire (only fitted LEDs), stable while in flight
static size_t s_tx_len = 0;
static rmt_symbol_word_t s_reset_sym;
static std::atomic<int> s_inflight{0};    // queued RMT transactions not yet done (2 per frame)
static uint32_t s_sent_hash = 0;       // logical hash of the last frame sent  // 300 us low = WS2812 latch gap

int leds_count(void) { return 2 + __builtin_popcount(LED_CH_POPULATED & 0xFFFFFFu); }

static bool IRAM_ATTR on_done(rmt_channel_handle_t, const rmt_tx_done_event_data_t *, void *)
{
    s_inflight.fetch_sub(1);
    return false;
}

bool leds_init(void)
{
    rmt_tx_channel_config_t c = {};
    c.gpio_num = (gpio_num_t)PIN_RGB;
    c.clk_src = RMT_CLK_SRC_DEFAULT;
    c.resolution_hz = 10000000;
    c.mem_block_symbols = 48;
    c.trans_queue_depth = 4;
    c.flags.init_level = 0;
    if (rmt_new_tx_channel(&c, &s_ch) != ESP_OK) return false;
    s_sig = REG_READ(OUT_SEL_REG(PIN_RGB)) & 0xFFu;
    gpio_set_drive_capability((gpio_num_t)PIN_RGB, GPIO_DRIVE_CAP_0);

    rmt_bytes_encoder_config_t bc = {};
    bc.bit0.level0 = 1;  // T0H 0.4 us, T0L 0.85 us
    bc.bit0.duration0 = 4;
    bc.bit0.level1 = 0;
    bc.bit0.duration1 = 9;
    bc.bit1.level0 = 1;  // T1H 0.8 us, T1L 0.45 us
    bc.bit1.duration0 = 8;
    bc.bit1.level1 = 0;
    bc.bit1.duration1 = 5;
    bc.flags.msb_first = 1;
    if (rmt_new_bytes_encoder(&bc, &s_bytes) != ESP_OK) return false;
    rmt_copy_encoder_config_t cc = {};
    if (rmt_new_copy_encoder(&cc, &s_copy) != ESP_OK) return false;
    s_reset_sym.level0 = 0;
    s_reset_sym.duration0 = 3000;
    s_reset_sym.level1 = 0;
    s_reset_sym.duration1 = 1;
    rmt_tx_event_callbacks_t cbs = {};
    cbs.on_trans_done = on_done;
    if (rmt_tx_register_event_callbacks(s_ch, &cbs, nullptr) != ESP_OK) return false;
    if (rmt_enable(s_ch) != ESP_OK) return false;
    s_ok = true;
    leds_clear();
    return true;
}

uint32_t leds_logical_hash(void)
{
    uint32_t h = 2166136261u;  // FNV-1a
    const uint8_t *p = (const uint8_t *)s_logical;
    for (size_t i = 0; i < sizeof(s_logical); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

int leds_ch_lit(Rgb *first)
{
    int n = 0;
    for (int i = 2; i < NLED_MAX; ++i)
        if (s_logical[i].r | s_logical[i].g | s_logical[i].b) {
            if (!n && first) *first = s_logical[i];
            n++;
        }
    return n;
}

uint32_t leds_sent_hash(void) { return s_sent_hash; }

// Web UI channel view: the colour the channel LEDs show (the logical buffer the safety task wrote, raw levels before
// the current cap; a bridged channel without a fitted LED reads black). Read without a lock from the web task: a torn
// read can only mix two consecutive colours of one LED for one poll.
void leds_ch_hex(char *out)
{
    static const char H[] = "0123456789abcdef";
    for (int ch = 0; ch < NCH; ++ch) {
        Rgb c = ((LED_CH_POPULATED >> ch) & 1u) ? s_logical[2 + ch] : Rgb{0, 0, 0};
        const uint8_t v[3] = {c.r, c.g, c.b};
        for (int k = 0; k < 3; ++k) {
            *out++ = H[v[k] >> 4];
            *out++ = H[v[k] & 15];
        }
    }
    *out = 0;
}

void leds_clear(void) { memset(s_logical, 0, sizeof(s_logical)); }

void leds_set_head(int head, Rgb c)
{
    if (head == 0 || head == 1) s_logical[head] = c;
}

void leds_set_ch(int ch, Rgb c)
{
    if (ch >= 0 && ch < NCH) s_logical[2 + ch] = c;
}

void leds_set_all(Rgb c)
{
    for (int i = 0; i < NLED_MAX; ++i) s_logical[i] = c;
}

static float sum_bytes(void)
{
    float s = 0;
    for (size_t i = 0; i < s_tx_len; ++i) s += s_tx[i];
    return s;
}

float leds_est_ma(float ma_per_colour)
{
    return (float)leds_count() * LED_IDLE_MA + sum_bytes() * ma_per_colour / 255.0f;
}

static void build_tx(void)
{
    size_t n = 0;
    for (int i = 0; i < NLED_MAX; ++i) {
        if (i >= 2 && !((LED_CH_POPULATED >> (i - 2)) & 1u)) continue;  // bridged: no slot
        s_tx[n++] = s_logical[i].g;
        s_tx[n++] = s_logical[i].r;
        s_tx[n++] = s_logical[i].b;
    }
    s_tx_len = n;
    // Current cap (estimate with the datasheet maximum per colour).
    float ma = leds_est_ma(LED_MA_PER_COLOUR_MAX);
    if (ma > LED_CAP_MA) {
        float idle = (float)leds_count() * LED_IDLE_MA;
        float k = (LED_CAP_MA - idle) / (ma - idle);
        for (size_t i = 0; i < n; ++i) s_tx[i] = (uint8_t)((float)s_tx[i] * k);
    }
}

bool leds_wait_idle(int timeout_ms)
{
    if (!s_ok) return true;
    return rmt_tx_wait_all_done(s_ch, timeout_ms) == ESP_OK;
}

static bool queue_frame(bool nonblocking)
{
    rmt_transmit_config_t tc = {};
    tc.loop_count = 0;
    tc.flags.eot_level = 0;
    tc.flags.queue_nonblocking = nonblocking ? 1 : 0;
    // A frame is two transactions (data + latch gap). Queue depth 4 holds two frames: the streaming path
    // only adds one while there is room, so the driver never logs "no free transaction descriptor".
    if (nonblocking && s_inflight.load() > 2) return false;
    s_inflight.fetch_add(1);  // count before queueing: the done callback may run before rmt_transmit returns
    if (rmt_transmit(s_ch, s_bytes, s_tx, s_tx_len, &tc) != ESP_OK) {
        s_inflight.fetch_sub(1);
        return false;
    }
    s_inflight.fetch_add(1);
    if (rmt_transmit(s_ch, s_copy, &s_reset_sym, sizeof(s_reset_sym), &tc) != ESP_OK) {
        s_inflight.fetch_sub(1);
        return false;
    }
    return true;
}

bool leds_show(void)
{
    if (!s_ok) return false;
    if (!leds_wait_idle(10)) return false;  // never rewrite the buffer while it is on the wire
    build_tx();
    s_sent_hash = leds_logical_hash();
    return queue_frame(false);
}

void leds_stream_kick(void)
{
    if (!s_ok) return;
    queue_frame(true);  // queue full -> returns at once; frames stay back to back
}

void leds_hold_data(bool level)
{
    if (!s_ok) return;
    leds_wait_idle(10);
    if (level) {
        REG_WRITE(GPIO_OUT_W1TS_REG, 1u << PIN_RGB);
    } else {
        REG_WRITE(GPIO_OUT_W1TC_REG, 1u << PIN_RGB);
    }
    REG_WRITE(OUT_SEL_REG(PIN_RGB), SIG_GPIO_OUT_IDX | GPIO_FUNC0_OEN_SEL);
    REG_WRITE(GPIO_ENABLE_W1TS_REG, 1u << PIN_RGB);
}

void leds_release_data(void)
{
    if (!s_ok) return;
    REG_WRITE(GPIO_OUT_W1TC_REG, 1u << PIN_RGB);
    REG_WRITE(OUT_SEL_REG(PIN_RGB), s_sig | GPIO_FUNC0_OEN_SEL);
}

// ---- status LED scheme state (lock-free between the mesh, web, console and safety tasks) ----
static std::atomic<uint32_t> s_mesh_word{0};
static std::atomic<uint32_t> s_ident_until{0};  // millis() deadline, 0 = off
static std::atomic<uint32_t> s_codes{0};
static std::atomic<uint32_t> s_mon_until{0};

void led_mesh_publish(uint32_t w) { s_mesh_word.store(w); }
uint32_t led_mesh_word(void) { return s_mesh_word.load(); }
void led_identify_start(uint32_t ms) { s_ident_until.store((millis() + ms) | 1u); }
bool led_identify_active(void)
{
    uint32_t u = s_ident_until.load();
    return u && (int32_t)(u - millis()) > 0;
}
void led_codes_publish(uint32_t packed) { s_codes.store(packed); }
uint32_t led_codes_packed(void) { return s_codes.load(); }
void led_monitor_start(uint32_t ms) { s_mon_until.store(ms ? (millis() + ms) | 1u : 0); }
bool led_monitor_active(void)
{
    uint32_t u = s_mon_until.load();
    return u && (int32_t)(u - millis()) > 0;
}
static std::atomic<bool> s_num_again{false};
void led_number_restart(void) { s_num_again.store(true); }
bool led_number_restart_take(void) { return s_num_again.exchange(false); }
