/*
 * OpenFireworks v2 -- respin 3 firing node, bring-up firmware (ESP32-C3 SuperMini).
 *
 * Implements docs/RESPIN3_BUILD_AND_FIRMWARE.md section 6 (firmware safety rules, binding) for:
 *   - safe boot (barrier pins held low from the first code, IDLE latched and read back, OE readback,
 *     pulldown test, RTC watchdog, brown-out threshold, panic hook)
 *   - hardware self-test T0-T5 and the continuity scan over the USB console
 *   - SHOW/BENCH builds: arming sequence, firing (RMT one-shot on FW_OE), sequences, web UI;
 *     BENCH adds the arm-edge and jack-pulse bench tests (section 5)
 * Show build: + live channel monitor, SoftAP (setup mode with captive portal, then the fleet AP) with the
 * HTTPS web UI, cue sequences.
 * Build and command reference: README.md in this folder.
 *
 * Files: board.h (pins, chain layout, constants) - hw.* (pins, chain, barriers, RMT one-shot, WDT,
 * panic hook) - adcmon.* (ADC1 continuous) - leds.* (WS2812B, 0.3 A cap) - safety.* (state machine,
 * tests, arming/firing, commands) - olog.* (non-blocking log ring) - this file (USB console).
 */
#include "dmx.h"
#include "tlsdyn.h"
#include "heapwatch.h"
#include "esp_heap_caps.h"
#include <Arduino.h>
#include "board.h"
#include "safety.h"
#include "olog.h"
#include "adcmon.h"
#include "stacks.h"
#include "identity.h"
#include "net.h"
#include "mesh.h"
#include "bb.h"
#include "leds.h"
#include "ledpat.h"

// The console must be the USB-Serial-JTAG port. With "USB CDC On Boot" disabled, Serial would be
// UART0 on GPIO20/21 -- and a UART transmitter must never drive GPIO20 (FW_ARM) or GPIO4 (FW_OE).
#if !ARDUINO_USB_CDC_ON_BOOT
#error "Build with USB CDC On Boot enabled (FQBN option CDCOnBoot=cdc), see README.md"
#endif

// web capacity (FLEET_DESIGN 12h): this task (setup() + the console) used 3.3 kB of its 8 kB stack in normal boots and
// ~5 kB when setup() generates or derives the TLS certificate (first boot, fleet access rotation; bench "tlstest":
// 4.9 kB below the console loop); 7 kB keeps ~2 kB of margin there
SET_LOOP_TASK_STACK_SIZE(7168);

static char s_line[100];
static size_t s_len = 0;

static void console_drain(void)  // the log ring to the console (only while a host is connected)
{
    char buf[256];
    size_t n;
    while (Serial && (n = olog_read(buf, sizeof(buf))) > 0) Serial.write((const uint8_t *)buf, n);
}

void setup()
{
    heapwatch_start();
    // Pins are already safe (constructor). NVS identity first: it may run PBKDF2 and flash writes,
    // which must not happen under the started watchdog (review 1 #18).
    boot_heap_mark(BH_SETUP);
    stacks_boot();  // task stack high-water marks kept over resets (FLEET_DESIGN 12i)
    bb_init();      // black box: RAM ring in RTC memory (records of a reset before its flush are kept), flash ring
    id_init();      // serial number, fleet identity, password hash, settings (NVS)
    boot_heap_mark(BH_ID);
    safety_boot();  // the boot safety sequence, starts the RTC watchdog
    Serial.setTxTimeoutMs(20);  // never block long when no host is reading
    Serial.begin(115200);
    safety_start_task();
    boot_heap_mark(BH_SAFETY);
    net_start();    // show/bench builds: SoftAP (setup / fleet) + HTTPS UI (no-op in the bring-up build)
    safety_net_ready();  // the power-up self-test waits for this
    dmx_init();          // show/bench builds: Art-Net / sACN + RDM on the fleet master (off until "dmx on")
#if !OFW_SHOW
    bb_boot_record(0, 0);  // the show build writes it when the mesh knows its boot epoch
#endif
}

void loop()
{
    while (Serial.available()) {
        int c = Serial.read();
        if (c == '\r' || c == '\n') {
            if (s_len) {
                s_line[s_len] = 0;
                if (!strncmp(s_line, "setpw ", 6)) {
                    olog("> setpw ********\n");  // never echo the password
                } else if (!strncmp(s_line, "wifiap ", 7) && strchr(s_line + 7, ' ')) {
                    olog("> wifiap %.*s ********\n", (int)(strchr(s_line + 7, ' ') - (s_line + 7)), s_line + 7);
                } else if (!strncmp(s_line, "hotspot ", 8) && strchr(s_line + 8, ' ')) {
                    olog("> hotspot %.*s ********\n", (int)(strchr(s_line + 8, ' ') - (s_line + 8)), s_line + 8);
                } else {
                    olog("> %s\n", s_line);
                }
                // task stacks (FLEET_DESIGN 12i): now and the lowest on this build since power-on (kept over resets)
                if (!strcmp(s_line, "stacks") || !strcmp(s_line, "stacks clear")) {
                    if (s_line[6]) {
                        stacks_clear();
                        olog("stacks: record cleared\n");
                    } else {
                        console_drain();
                        stacks_print();
                    }
                    s_len = 0;
                    continue;
                }
#if OFW_SHOW
                // mesh diagnostics / radio test controls: this console task, never the safety task
                int a1, a2, a3, a4, a5 = 0;
                if (sscanf(s_line, "meshctl %d %d %d %d %d", &a1, &a2, &a3, &a4, &a5) >= 4) {
                    olog("meshctl: %s\n", mesh_ctl(a1, a2, a3, a4 < 0 ? 0 : (uint32_t)a4, a5 == 1) ? "ok" : "mesh not running");
                    s_len = 0;
                    continue;
                }
                // meshdrop <pct> <mask hex> <revert_s> [node]: receive drop test (0 = off)
                unsigned int dmask = 0;
                if (sscanf(s_line, "meshdrop %d %x %d %d", &a1, &dmask, &a3, &a4) >= 3) {
                    MeshCtl c;
                    c.rxdrop = a1;
                    c.rxmask = dmask;
                    c.revert_s = a3 < 0 ? 0 : (uint32_t)a3;
                    if (sscanf(s_line, "meshdrop %d %x %d %d", &a1, &dmask, &a3, &a4) == 4) c.node = a4;
                    olog("meshdrop: %s\n", mesh_ctl2(c) ? "ok" : "mesh not running");
                    s_len = 0;
                    continue;
                }
                // cmd <n|all> <command...>: remote command through the master (results: "cmdres")
                if (!strncmp(s_line, "cmd ", 4)) {
                    char who[8] = "";
                    int off = 0;
                    if (sscanf(s_line + 4, "%7s %n", who, &off) == 1 && off) {
                        int node = strcmp(who, "all") ? atoi(who) : 0;
                        uint32_t rid = 0;
                        char err[48] = "";
                        if (mesh_cmd(node, s_line + 4 + off, nullptr, 0, &rid, err, sizeof(err))) {
                            olog("cmd: rid %08lx\n", (unsigned long)rid);
                        } else {
                            olog("cmd refused: %s\n", err);
                        }
                    }
                    s_len = 0;
                    continue;
                }
#if OFW_BENCH
                if (!strcmp(s_line, "tlstest")) {  // bench: stack depth of the certificate work in this task (12h)
                    net_bench_tls_stack();
                    s_len = 0;
                    continue;
                }
#endif
                if (!strcmp(s_line, "heap") || !strcmp(s_line, "heap clear")) {  // bench: who allocates when low
                    if (s_line[4]) heapwatch_clear(); else heapwatch_print();
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "tls clear")) {
                    tlsdyn_low_reset();
                    olog("tls: lowest-heap marks cleared\n");
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "tls")) {  // HTTPS sessions: why a new connection is refused
                    TlsDynStats t;
                    tlsdyn_stats(&t);
                    olog("tls: open %lu (max 8), accepted %lu, handshakes ok %lu / failed %lu, freed %lu\n",
                         (unsigned long)t.open, (unsigned long)t.sessions, (unsigned long)t.hs_ok, (unsigned long)t.hs_fail,
                         (unsigned long)t.freed);
                    olog("tls: refused %lu (too many open %lu), admission needs %lu B free, heap %lu (largest %lu), "
                         "alloc fails %lu\n",
                         (unsigned long)t.refused, (unsigned long)t.refused_count, (unsigned long)tlsdyn_admit_free(),
                         (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                         (unsigned long)t.alloc_fail);
                    olog("tls: handshake heap (mbedtls own) last %lu, max %lu B; lowest free heap in one %lu\n",
                         (unsigned long)t.hs_use_last, (unsigned long)t.hs_use_max, (unsigned long)t.hs_low_min);
                    uint32_t lm[TLM_N];
                    tlsdyn_lm(lm);
                    olog("tls: lowest free heap since boot %lu; new lows set in: request %lu, push %lu, ws %lu, handshake %lu, "
                         "conn setup %lu\n",
                         (unsigned long)esp_get_minimum_free_heap_size(), (unsigned long)lm[TLM_REQ], (unsigned long)lm[TLM_PUSH],
                         (unsigned long)lm[TLM_WS], (unsigned long)lm[TLM_HS], (unsigned long)lm[TLM_PRE]);
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "rekey")) {
                    char err[48] = "";
                    olog("rekey: %s\n", mesh_rekey(err, sizeof(err)) ? "started" : err);
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "mesh") || !strcmp(s_line, "meshm") || !strcmp(s_line, "fleet") ||
                    !strcmp(s_line, "cmdres")) {
                    String j;
                    if (s_line[0] == 'f') {
                        mesh_json_fleet(j);
                    } else if (s_line[0] == 'c') {
                        mesh_json_cmd(j);
                    } else if (s_line[4]) {
                        mesh_json_mesh(j);
                    } else {
                        mesh_json_diag(j);
                    }
                    // straight to the console (this is the console task; a 7 kB dump would not fit the 4 kB log
                    // ring): what is in the ring first, so the order stays
                    console_drain();
                    if (Serial) {
                        Serial.write((const uint8_t *)j.c_str(), j.length());
                        Serial.write('\n');
                    }
                    s_len = 0;
                    continue;
                }
#endif
                // status LED scheme (FLEET_DESIGN 12f): display only, this console task (never the safety queue)
                int lm = 0;
                if (sscanf(s_line, "ledmon %d", &lm) == 1) {  // log every head colour change for lm seconds (0 = off)
                    if (lm > 600) lm = 600;
                    led_monitor_start(lm > 0 ? (uint32_t)lm * 1000 : 0);
                    olog("ledmon: %d s (F = fleet time, L = local time; one line per change of a head)\n", lm);
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "lednum")) {
                    led_number_restart();
                    olog("lednum: head 1 blinks the node number once more (tens long, ones short)\n");
                    s_len = 0;
                    continue;
                }
                if (!strcmp(s_line, "identify")) {
                    led_identify_start(LED_IDENT_MS);
                    olog("identify: all LEDs blink white for %lu s\n", (unsigned long)(LED_IDENT_MS / 1000));
                    s_len = 0;
                    continue;
                }
                // stop/disarm act at once (flag), not behind a long command in the queue (review 3 #A)
                if (!strcmp(s_line, "stop") || !strcmp(s_line, "disarm")) {
                    safety_stop("usb");
                    if (!strcmp(s_line, "stop")) mesh_stop_flood("usb");  // STOP: every node of the fleet
                    safety_stop_kick();
                }
                if (!safety_post_command(s_line)) olog("busy: command queue full\n");
                s_len = 0;
            }
        } else if (c >= 32 && c < 127 && s_len < sizeof(s_line) - 1) {
            s_line[s_len++] = (char)c;
        }
    }
    stacks_tick();  // a stack sample every 5 s (not while live)
    dmx_poll();     // DMX receiver on/off, stream timeout, fire commands (no own task)
    if (!mesh_running()) bb_service();  // black box flush (the mesh task does it when it runs)
    // Drain the log only while a host is connected, so a once-only print (resetpw) is not lost.
    char buf[256];
    size_t n = Serial ? olog_read(buf, sizeof(buf)) : 0;
    if (n) {
        Serial.write((const uint8_t *)buf, n);
    } else {
        delay(5);
    }
}
