// Task stack high-water marks across resets (FLEET_DESIGN 12i), see stacks.h.
//
// FreeRTOS keeps per task the lowest free stack since the task started (it scans the unused fill pattern). That mark
// is lost at every reset, and several operations end in one (fleet update, WiFi + certificate rotation, join, setup).
// This record keeps, per task name, the lowest mark seen on this build since power-on in RTC memory (kept over
// software and watchdog resets, lost at power-off): sampled every 5 s by the console task while not live, at every
// /api/diag and USB "stacks", and right before every planned reboot (safety task). A task that overflows would panic:
// the record then shows its last sample (<= 5 s old).
// The periodic sample reads the known tasks one by one (uxTaskGetStackHighWaterMark: a scan of the unused stack that any
// higher task preempts); the enumeration of all tasks (uxTaskGetSystemState) suspends the scheduler for the scan of every
// stack (~3.7 ms measured) and runs only on request (/api/diag, USB "stacks"). None of our tasks is ever deleted (no
// stale handle).
#include "stacks.h"
#include <esp_attr.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include "build_info.h"
#include "safety.h"

namespace {
const uint32_t MAGIC = 0x53544b31;  // "STK1"
const int SLOTS = 16;               // 12 tasks in the show build (setup mode: the port-80 server's "httpd" merges)
struct Slot {
    char name[configMAX_TASK_NAME_LEN];
    uint32_t min;  // bytes never used, lowest seen
};
struct Rec {
    uint32_t magic;
    char build[16];  // OFW_BUILD_HASH: another build starts a new record
    uint32_t boots;  // boots of this build since power-on (this one included)
    uint32_t samples;
    uint8_t n;
    Slot s[SLOTS];
    uint32_t sum;
};
const int TS_MAX = SLOTS + 2;
// the tasks of the show build (the bring-up build has fewer; a name not found is looked up again at the next sample)
const char *const KNOWN[] = {"loopTask", "safety", "mesh", "httpd", "arduino_events", "esp_timer",
                             "wifi",     "tiT",    "sys_evt", "mdns", "Tmr Svc", "IDLE"};
const int NKNOWN = sizeof(KNOWN) / sizeof(KNOWN[0]);
}  // namespace

static RTC_NOINIT_ATTR Rec s_rec;
// the record of the build that ran before this one (since power-on), up to its last reset: a fleet update ends in a
// reboot into another build, and the update's receive / verify / send ran on the old one
static RTC_NOINIT_ATTR Rec s_prev;
static TaskHandle_t s_h[NKNOWN];  // handles of the known tasks (found lazily)
static SemaphoreHandle_t s_mx = nullptr;
static uint32_t s_last_ms = 0, s_us_max = 0;

static uint32_t rec_sum(const Rec &r)
{
    const uint8_t *p = (const uint8_t *)&r;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(Rec, sum); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void rec_new(void)
{
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.magic = MAGIC;
    strncpy(s_rec.build, OFW_BUILD_HASH, sizeof(s_rec.build) - 1);
    s_rec.boots = 1;
    s_rec.sum = rec_sum(s_rec);
}

static bool rec_ok(const Rec &r) { return r.magic == MAGIC && r.sum == rec_sum(r) && r.n <= SLOTS; }

void stacks_boot(void)
{
    s_mx = xSemaphoreCreateMutex();
    bool pon = esp_reset_reason() == ESP_RST_POWERON;
    if (pon || !rec_ok(s_rec)) {  // power-on (RTC memory is random) or no record: a new one, no previous build
        s_prev.magic = 0;
        rec_new();
    } else if (strncmp(s_rec.build, OFW_BUILD_HASH, sizeof(s_rec.build))) {  // another build: keep its record
        s_prev = s_rec;
        rec_new();
    } else {
        s_rec.boots++;
        s_rec.sum = rec_sum(s_rec);
    }
}

static Slot *slot_for(const char *name)
{
    for (int i = 0; i < s_rec.n; ++i)
        if (!strncmp(s_rec.s[i].name, name, configMAX_TASK_NAME_LEN)) return &s_rec.s[i];
    if (s_rec.n >= SLOTS) return nullptr;
    Slot *v = &s_rec.s[s_rec.n++];
    strncpy(v->name, name, configMAX_TASK_NAME_LEN - 1);
    v->name[configMAX_TASK_NAME_LEN - 1] = 0;
    v->min = UINT32_MAX;
    return v;
}

static void take(const char *name, uint32_t free_b)  // (s_mx held)
{
    Slot *v = slot_for(name);
    if (v && free_b < v->min) v->min = free_b;
}

void stacks_sample(void)
{
    if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < NKNOWN; ++i) {
        if (!s_h[i]) s_h[i] = xTaskGetHandle(KNOWN[i]);
        if (s_h[i]) take(KNOWN[i], uxTaskGetStackHighWaterMark(s_h[i]));
    }
    s_rec.samples++;
    s_rec.sum = rec_sum(s_rec);
    uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
    if (dt > s_us_max) s_us_max = dt;
    xSemaphoreGive(s_mx);
}

void stacks_fold(const TaskStatus_t *ts, int n)
{
    if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    for (int i = 0; i < n; ++i) take(ts[i].pcTaskName, ts[i].usStackHighWaterMark);
    s_rec.sum = rec_sum(s_rec);
    xSemaphoreGive(s_mx);
}

void stacks_tick(void)
{
    uint32_t now = millis();
    if (now - s_last_ms < 5000) return;
    s_last_ms = now;
    // never while armed, arming or a sequence runs; and at the lowest priority: the scans (a few ms of CPU in all) must
    // not hold the mesh, WiFi or web tasks (this console task runs at 23, above them)
    if (safety_live_flags() & (LIVE_ARMED | LIVE_ARMING | LIVE_PENDING | LIVE_SEQ_RUN)) return;
    UBaseType_t pr = uxTaskPriorityGet(nullptr);
    vTaskPrioritySet(nullptr, 1);
    stacks_sample();
    vTaskPrioritySet(nullptr, pr);
}

void stacks_clear(void)
{
    if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(200)) != pdTRUE) return;
    uint32_t b = s_rec.boots;
    rec_new();
    s_rec.boots = b;
    s_rec.sum = rec_sum(s_rec);
    xSemaphoreGive(s_mx);
}

// configured stack sizes of our own tasks (bytes; the others are fixed in the precompiled IDF)
static const struct {
    const char *n;
    uint32_t sz;
} SIZES[] = {{"loopTask", 7168}, {"safety", 8192}, {"mesh", 8192}, {"httpd", 8192}, {"arduino_events", 3072}};

void stacks_json(String &j)
{
    if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(200)) != pdTRUE) return;
    j += ",\"tasksWorst\":{\"boots\":" + String((unsigned long)s_rec.boots) + ",\"samples\":" +
         String((unsigned long)s_rec.samples) + ",\"sampleUsMax\":" + String((unsigned long)s_us_max) + ",\"list\":[";
    for (int i = 0; i < s_rec.n; ++i) {
        j += i ? ",[\"" : "[\"";
        j += s_rec.s[i].name;
        j += "\"," + String((unsigned long)s_rec.s[i].min) + "]";
    }
    j += "]}";
    if (rec_ok(s_prev)) {
        char bh[sizeof(s_prev.build) + 1] = {};
        memcpy(bh, s_prev.build, sizeof(s_prev.build));
        j += ",\"tasksPrevBuild\":{\"build\":\"" + String(bh) + "\",\"boots\":" + String((unsigned long)s_prev.boots) + ",\"list\":[";
        for (int i = 0; i < s_prev.n; ++i) {
            j += i ? ",[\"" : "[\"";
            j += s_prev.s[i].name;
            j += "\"," + String((unsigned long)s_prev.s[i].min) + "]";
        }
        j += "]}";
    }
    xSemaphoreGive(s_mx);
    j += ",\"stackSizes\":{";
    for (size_t i = 0; i < sizeof(SIZES) / sizeof(SIZES[0]); ++i)
        j += String(i ? ",\"" : "\"") + SIZES[i].n + "\":" + String((unsigned long)SIZES[i].sz);
    j += '}';
}

void stacks_print(void)
{
    TaskStatus_t *ts = (TaskStatus_t *)malloc(TS_MAX * sizeof(TaskStatus_t));
    UBaseType_t n = ts ? uxTaskGetSystemState(ts, TS_MAX, nullptr) : 0;
    stacks_fold(ts, n);
    if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(200)) != pdTRUE) {
        free(ts);
        return;
    }
    Serial.printf("stacks (bytes never used): build %s, boot %lu of this build since power-on, %lu samples (<= %lu us)\n",
                  s_rec.build, (unsigned long)s_rec.boots, (unsigned long)s_rec.samples, (unsigned long)s_us_max);
    Serial.printf("  %-16s %4s %6s %8s %6s\n", "task", "prio", "size", "now", "lowest");
    for (int i = 0; i < s_rec.n; ++i) {
        long now = -1;
        unsigned prio = 0;
        for (UBaseType_t k = 0; k < n; ++k)
            if (!strncmp(ts[k].pcTaskName, s_rec.s[i].name, configMAX_TASK_NAME_LEN)) {
                if (now < 0 || (long)ts[k].usStackHighWaterMark < now) now = ts[k].usStackHighWaterMark;
                prio = ts[k].uxCurrentPriority;
            }
        uint32_t sz = 0;
        for (auto &x : SIZES)
            if (!strcmp(x.n, s_rec.s[i].name)) sz = x.sz;
        char szs[12] = "-", nows[12] = "gone";
        if (sz) snprintf(szs, sizeof(szs), "%lu", (unsigned long)sz);
        if (now >= 0) snprintf(nows, sizeof(nows), "%ld", now);
        Serial.printf("  %-16s %4u %6s %8s %6lu\n", s_rec.s[i].name, prio, szs, nows, (unsigned long)s_rec.s[i].min);
    }
    if (rec_ok(s_prev)) {
        Serial.printf("previous build %.16s (%lu boots), lowest:", s_prev.build, (unsigned long)s_prev.boots);
        for (int i = 0; i < s_prev.n; ++i) Serial.printf(" %s %lu", s_prev.s[i].name, (unsigned long)s_prev.s[i].min);
        Serial.printf("\n");
    }
    xSemaphoreGive(s_mx);
    free(ts);
}
