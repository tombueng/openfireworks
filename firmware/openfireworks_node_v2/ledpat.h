// Status LED scheme of the two head LEDs (D49 = head 0, D50 = head 1; docs/FLEET_DESIGN.md section 12f).
//
// ONE place decides what the heads show, for the real LEDs AND for the UI mirror:
//   * led_codes() turns the node state into pattern codes (head 0, head 1, overlay flags). The safety task calls it
//     for its LEDs and publishes the same codes; the mesh reports them in STATUS -> FLEET -> /api/fleet "led".
//   * The pattern table OFW_LED_PATTERNS and the overlay table OFW_LED_FLASHES below are copied into the web page
//     by firmware/tools/gen_webui.py (it parses the X(...) / F(...) rows), and the page's ledEval() is the
//     JavaScript twin of ledpat_rgb() / ledpat_head1(): the mirror and the LEDs use the same codes and the same
//     table, so they cannot disagree on colour or rhythm.
// Pure code (no hardware, no FreeRTOS): safe to call from any task.
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum LedShape : uint8_t {
    LS_STEADY = 0,  // colour A
    LS_ALT = 1,     // A for a_ms, then B for the rest of the period
    LS_RAMP = 2,    // A, brightness rising 0 -> 1 over the period (a "running" light on one LED)
    LS_TRI = 3,     // A, brightness 0.1 -> 1 -> 0.1 over the period (slow pulse)
    LS_NUMBER = 4,  // the node number: tens long, ones short (ledpat_number)
};

// X(id, name, shape, period_ms, a_ms, A r, g, b, B r, g, b)   -- values are raw LED levels (0..255, before the cap)
// Head 0 = safety (unchanged colours) + battery too low to arm. Head 1 = fleet / radio.
// Rhythms differ, not only colours: steady / 4 Hz / 2 Hz / 1 Hz / 8 Hz alternation / ramp / slow pulse / number.
#define OFW_LED_PATTERNS(X)                                                  \
    X(LP_OFF, "off", LS_STEADY, 0, 0, 0, 0, 0, 0, 0, 0)                      \
    X(LP_BOOT, "boot", LS_STEADY, 0, 0, 0, 0, 16, 0, 0, 0)                   \
    X(LP_SAFE, "safe", LS_STEADY, 0, 0, 0, 16, 0, 0, 0, 0)                   \
    X(LP_SELFTEST_FAIL, "self-test failed", LS_STEADY, 0, 0, 16, 16, 0, 0, 0, 0) \
    X(LP_BUSY, "busy", LS_STEADY, 0, 0, 0, 8, 16, 0, 0, 0)                   \
    X(LP_ARM_PENDING, "press BOOT to arm", LS_ALT, 125, 62, 48, 0, 0, 16, 16, 16) \
    X(LP_ARMED, "ARMED", LS_ALT, 500, 250, 48, 0, 0, 4, 0, 0)                \
    X(LP_FAULT, "FAULT", LS_ALT, 500, 250, 16, 0, 16, 0, 0, 0)               \
    X(LP_BATT_LOW, "battery too low to arm", LS_ALT, 1000, 500, 24, 6, 0, 0, 16, 0) \
    X(LP_FRESET, "factory reset countdown", LS_ALT, 500, 250, 16, 16, 16, 0, 0, 0) \
    X(LP_SETUP, "setup mode", LS_TRI, 3000, 0, 16, 16, 16, 0, 0, 0)          \
    X(LP_MEMBER, "member, good link", LS_STEADY, 0, 0, 0, 16, 0, 0, 0, 0)    \
    X(LP_MASTER, "master", LS_STEADY, 0, 0, 0, 0, 16, 0, 0, 0)               \
    X(LP_WEAK, "weak link", LS_ALT, 1000, 500, 16, 16, 0, 0, 0, 0)           \
    X(LP_ALONE, "alone: fleet not found", LS_ALT, 250, 125, 24, 0, 0, 0, 0, 0) \
    X(LP_OTA, "firmware update", LS_RAMP, 500, 0, 16, 0, 16, 0, 0, 0)        \
    X(LP_NUMBER, "node number", LS_NUMBER, 0, 0, 16, 16, 16, 0, 0, 0)

enum LedPat : uint8_t {
#define OFW_LP_ENUM(id, ...) id,
    OFW_LED_PATTERNS(OFW_LP_ENUM)
#undef OFW_LP_ENUM
        LP_N
};

// Overlay flags (LedCodes.f)
enum : uint8_t {
    LF_SYNC = 1,    // short white flash every 2 s on the fleet clock (all nodes in step)
    LF_MASTER = 2,  // second white flash at +250 ms (master)
    LF_CLIENT = 4,  // cyan double flash at +500 / +700 ms: a phone / PC is connected to this node
    LF_IDENT = 8,   // identify: head 1 blinks white (250 ms on / 250 ms off)
    LF_IDENT_ALL = 16,  // ... and head 0 + the channel LEDs too (identify while nothing is live)
};
// F(start_ms, len_ms, r, g, b, flag): flashes on the 2 s grid (fleet time when synced, else the node's own clock)
#define OFW_LED_FLASHES(F)                 \
    F(0, 60, 40, 40, 40, LF_SYNC)          \
    F(250, 60, 40, 40, 40, LF_MASTER)      \
    F(500, 60, 0, 24, 24, LF_CLIENT)       \
    F(700, 60, 0, 24, 24, LF_CLIENT)
static const uint32_t LED_GRID_MS = 2000;
static const uint32_t LED_IDENT_HALF_MS = 250;
static const uint32_t LED_IDENT_MS = 10000;  // identify duration

struct LedRgb {
    uint8_t r, g, b;
};
struct LedCodes {
    uint8_t h0, h1, f, num;
};

// Everything led_codes() looks at. Safety part from the safety task, fleet part from the mesh task (led_mesh_word).
struct LedIn {
    uint8_t state;        // 0 BOOT, 1 SAFE, 2 ARMED, 3 FAULT
    bool arm_pending, busy, selftest_ok, batt_low, freset;
    bool live;            // armed / arming / waiting for BOOT / sequence running: identify keeps off the channels
    uint8_t mode;         // 0 no mesh (bring-up build / not started), 1 setup mode, 2 fleet member
    bool alone, master, weak, ota, synced, client;
    uint8_t num;          // node number (0 = none)
    bool number_now;      // power-up number blink running
    bool identify;
};

// THE decision (one function for the LEDs and the mirror).
static inline LedCodes led_codes(const LedIn &in)
{
    LedCodes c = {LP_OFF, LP_OFF, 0, in.num};
    switch (in.state) {
        case 0: c.h0 = LP_BOOT; break;
        case 1:
            c.h0 = in.arm_pending ? LP_ARM_PENDING
                   : in.busy      ? LP_BUSY
                   : !in.selftest_ok ? LP_SELFTEST_FAIL
                   : in.batt_low  ? LP_BATT_LOW
                                  : LP_SAFE;
            break;
        case 2: c.h0 = LP_ARMED; break;
        default: c.h0 = LP_FAULT; break;
    }
    if (in.freset) c.h0 = LP_FRESET;
    if (in.freset) {
        c.h1 = LP_FRESET;
    } else if (in.ota) {
        c.h1 = LP_OTA;
    } else if (in.number_now && in.num) {
        c.h1 = LP_NUMBER;
    } else if (in.mode == 1) {
        c.h1 = LP_SETUP;
    } else if (in.mode == 2) {
        c.h1 = in.alone ? LP_ALONE : in.master ? LP_MASTER : in.weak ? LP_WEAK : LP_MEMBER;
        if (in.synced) c.f |= LF_SYNC;
        if (in.synced && in.master && !in.alone) c.f |= LF_MASTER;
    }
    if (in.client && in.mode && !in.freset && c.h1 != LP_NUMBER) c.f |= LF_CLIENT;
    if (in.identify && !in.freset) c.f |= in.live ? LF_IDENT : LF_IDENT | LF_IDENT_ALL;
    return c;
}

// Node number on one LED: 500 ms dark, tens x (700 on + 300 off), 400 ms dark, ones x (150 on + 350 off).
static inline uint32_t ledpat_number_ms(uint8_t num) { return 500 + (num / 10) * 1000u + 400 + (num % 10) * 500u; }
static inline bool ledpat_number_on(uint8_t num, uint32_t t)
{
    if (t < 500) return false;
    t -= 500;
    uint32_t tens = num / 10, ones = num % 10;
    if (t < tens * 1000u) return t % 1000u < 700;
    t -= tens * 1000u;
    if (t < 400) return false;
    t -= 400;
    if (t < ones * 500u) return t % 500u < 150;
    return false;
}

struct LedPatRow {
    uint8_t shape;
    uint16_t period_ms, a_ms;
    LedRgb a, b;
};
static const LedPatRow LEDPAT_ROWS[LP_N] = {
#define OFW_LP_ROW(id, name, shape, per, a_ms, ar, ag, ab, br, bg, bb) {shape, per, a_ms, {ar, ag, ab}, {br, bg, bb}},
    OFW_LED_PATTERNS(OFW_LP_ROW)
#undef OFW_LP_ROW
};
static const char *const LEDPAT_NAMES[LP_N] = {
#define OFW_LP_NAME(id, name, ...) name,
    OFW_LED_PATTERNS(OFW_LP_NAME)
#undef OFW_LP_NAME
};

static inline LedRgb ledpat_scale(LedRgb c, uint32_t num, uint32_t den)
{
    return LedRgb{(uint8_t)(c.r * num / den), (uint8_t)(c.g * num / den), (uint8_t)(c.b * num / den)};
}

// Colour of pattern p at time t_ms (any clock; num / t_num_ms only for LP_NUMBER: time since the blink started)
static inline LedRgb ledpat_rgb(uint8_t p, uint32_t t_ms, uint8_t num = 0, uint32_t t_num_ms = 0)
{
    if (p >= LP_N) p = LP_OFF;
    const LedPatRow &r = LEDPAT_ROWS[p];
    uint32_t x = r.period_ms ? t_ms % r.period_ms : 0;
    switch (r.shape) {
        case LS_ALT: return x < r.a_ms ? r.a : r.b;
        case LS_RAMP: return ledpat_scale(r.a, x, r.period_ms);
        case LS_TRI: {
            uint32_t h = r.period_ms / 2, lv = x < h ? x : r.period_ms - x;  // 0..h
            return ledpat_scale(r.a, 100 + 900 * lv / h, 1000);
        }
        case LS_NUMBER: return ledpat_number_on(num, t_num_ms) ? r.a : LedRgb{0, 0, 0};
        default: return r.a;
    }
}

// Head 1 with its overlays. grid_ms: fleet time when synced (all nodes in step), else the node's clock.
static inline LedRgb ledpat_head1(const LedCodes &c, uint32_t grid_ms, uint32_t t_num_ms)
{
    if (c.f & LF_IDENT) return (grid_ms / LED_IDENT_HALF_MS) & 1 ? LedRgb{0, 0, 0} : LedRgb{32, 32, 32};
    uint32_t g = grid_ms % LED_GRID_MS;
#define OFW_LF_CHECK(st, len, r_, g_, b_, flag) \
    if ((c.f & (flag)) && (uint32_t)(g - (st)) < (uint32_t)(len)) return LedRgb{r_, g_, b_};
    OFW_LED_FLASHES(OFW_LF_CHECK)
#undef OFW_LF_CHECK
    return ledpat_rgb(c.h1, grid_ms, c.num, t_num_ms);
}

// Head 0: the safety pattern; identify (not live) alternates it with white (the safety colour stays visible every 0.5 s).
static inline LedRgb ledpat_head0(const LedCodes &c, uint32_t t_ms, uint32_t grid_ms)
{
    if ((c.f & LF_IDENT_ALL) && !((grid_ms / LED_IDENT_HALF_MS) & 1) && c.h0 != LP_ARMED && c.h0 != LP_ARM_PENDING)
        return LedRgb{32, 32, 32};
    return ledpat_rgb(c.h0, t_ms);
}
