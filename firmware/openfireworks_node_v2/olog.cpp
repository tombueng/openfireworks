#include <Arduino.h>
#include <stdarg.h>
#include "olog.h"

// 5 kB (was 12 kB: web capacity, FLEET_DESIGN 12h): the largest burst of one task without a pause is the event list
// (40 events, up to ~3.5 kB, printed by the safety task); the big JSON dumps of the console commands are written by the
// console task directly, not through here. What does not fit is counted (olog_dropped).
static const size_t RING = 5120;
static char s_ring[RING];
static size_t s_head = 0, s_tail = 0;  // head = write, tail = read
static unsigned s_dropped = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

void olog(const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = sizeof(buf) - 1;
    portENTER_CRITICAL(&s_mux);
    size_t used = (s_head + RING - s_tail) % RING;
    if (used + (size_t)n >= RING - 1) {
        s_dropped++;
    } else {
        for (int i = 0; i < n; ++i) {
            s_ring[s_head] = buf[i];
            s_head = (s_head + 1) % RING;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

size_t olog_read(char *dst, size_t max)
{
    size_t n = 0;
    portENTER_CRITICAL(&s_mux);
    while (s_tail != s_head && n < max) {
        dst[n++] = s_ring[s_tail];
        s_tail = (s_tail + 1) % RING;
    }
    portEXIT_CRITICAL(&s_mux);
    return n;
}

unsigned olog_dropped(void) { return s_dropped; }

static uint32_t s_bh[BH_N];
void boot_heap_mark(int i)
{
    if (i >= 0 && i < BH_N) s_bh[i] = esp_get_free_heap_size();
}
const uint32_t *boot_heap_marks(void) { return s_bh; }
