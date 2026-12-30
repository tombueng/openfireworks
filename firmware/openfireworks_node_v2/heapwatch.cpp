// Bench diagnostics (2026-12-30): who allocates while the free heap is low. build.sh wraps malloc, calloc, realloc,
// heap_caps_malloc and heap_caps_calloc for the bench build only (OFW_HEAPWATCH); every allocation made while the free
// internal heap is below HW_LOW is counted per (task, caller): USB "heap" lists them, "heap clear" starts again.
// The caller is the return address into the code that called the allocator (firmware/tools: addr2line -e the .elf).
#include "heapwatch.h"
#if OFW_HEAPWATCH
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <string.h>
#include "olog.h"

extern "C" {
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void *__real_heap_caps_malloc(size_t, uint32_t);
void *__real_heap_caps_calloc(size_t, size_t, uint32_t);
}

static const uint32_t HW_LOW = 20000;
static const int HW_N = 24;
struct HwE {
    void *caller;
    char task[8];
    uint32_t n, bytes, size_max, free_min;
};
static HwE s_e[HW_N];
static uint32_t s_low_allocs = 0, s_dropped = 0, s_free_min = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_on = false;  // off until the scheduler runs (task names)

static void note(void *caller, size_t size)
{
    if (!s_on || xPortInIsrContext()) return;
    uint32_t f = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (f >= HW_LOW) return;
    const char *tn = pcTaskGetName(nullptr);
    portENTER_CRITICAL(&s_mux);
    s_low_allocs++;
    if (!s_free_min || f < s_free_min) s_free_min = f;
    HwE *e = nullptr;
    for (auto &x : s_e) {
        if (x.caller == caller && !strncmp(x.task, tn, sizeof(x.task))) { e = &x; break; }
        if (!x.caller) { e = &x; e->caller = caller; strncpy(e->task, tn, sizeof(e->task)); break; }
    }
    if (e) {
        e->n++;
        e->bytes += size;
        if (size > e->size_max) e->size_max = size;
        if (!e->free_min || f < e->free_min) e->free_min = f;
    } else {
        s_dropped++;
    }
    portEXIT_CRITICAL(&s_mux);
}

extern "C" {
void *__wrap_malloc(size_t n) { void *p = __real_malloc(n); note(__builtin_return_address(0), n); return p; }
void *__wrap_calloc(size_t a, size_t b) { void *p = __real_calloc(a, b); note(__builtin_return_address(0), a * b); return p; }
void *__wrap_realloc(void *o, size_t n) { void *p = __real_realloc(o, n); note(__builtin_return_address(0), n); return p; }
void *__wrap_heap_caps_malloc(size_t n, uint32_t c) { void *p = __real_heap_caps_malloc(n, c); note(__builtin_return_address(0), n); return p; }
void *__wrap_heap_caps_calloc(size_t a, size_t b, uint32_t c) { void *p = __real_heap_caps_calloc(a, b, c); note(__builtin_return_address(0), a * b); return p; }
}

void heapwatch_start(void) { s_on = true; }
void heapwatch_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    memset(s_e, 0, sizeof(s_e));
    s_low_allocs = s_dropped = s_free_min = 0;
    portEXIT_CRITICAL(&s_mux);
}
void heapwatch_print(void)
{
    HwE c[HW_N];
    uint32_t la, dr, fm;
    portENTER_CRITICAL(&s_mux);
    memcpy(c, s_e, sizeof(c));
    la = s_low_allocs; dr = s_dropped; fm = s_free_min;
    portEXIT_CRITICAL(&s_mux);
    olog("heap: allocations below %lu B free: %lu (lowest free %lu, not listed %lu)\n", (unsigned long)HW_LOW,
         (unsigned long)la, (unsigned long)fm, (unsigned long)dr);
    for (auto &e : c) {
        if (!e.caller) continue;
        olog("heap:  %-8.8s caller 0x%08lx n %lu bytes %lu max %lu lowest free %lu\n", e.task, (unsigned long)e.caller,
             (unsigned long)e.n, (unsigned long)e.bytes, (unsigned long)e.size_max, (unsigned long)e.free_min);
    }
}
#else
void heapwatch_start(void) {}
void heapwatch_clear(void) {}
void heapwatch_print(void) { olog("heap: only in the bench build\n"); }
#endif
