// Non-blocking log ring. The safety task never writes to the USB console itself (a USB write can
// block when no host reads); the console task drains this ring.
#pragma once
#include <stddef.h>
#include <stdint.h>

void olog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
size_t olog_read(char *dst, size_t max);   // console task: take up to max bytes
unsigned olog_dropped(void);
// free heap at boot milestones (diagnostics: where the RAM goes; /api/diag "bootHeap")
enum { BH_SETUP, BH_ID, BH_SAFETY, BH_WIFI, BH_AP, BH_TLS, BH_HTTPD, BH_MDNS, BH_MESH, BH_N };
void boot_heap_mark(int i);
const uint32_t *boot_heap_marks(void);
