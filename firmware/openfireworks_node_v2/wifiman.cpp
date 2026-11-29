// WiFi primitives for the fleet channel and the hotspot (see wifiman.h, docs/FLEET_DESIGN.md section 12e).
#include "board.h"
#if OFW_SHOW
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <mdns.h>
#include "wifiman.h"
#include "identity.h"
#include "safety.h"

static WmAp s_ap[WM_MAXAP];   // collected by the running job
static int s_nap = 0;
static WmAp s_res[WM_MAXAP];  // last finished job
static int s_nres = 0;
static uint32_t s_jobs = 0;
static struct {
    bool active, running;
    uint16_t mask, dwell, gap;
    uint8_t ch;               // channel scanned now / last
    uint32_t t_next, t_start;
    char exact[33];
    char prefix[12];
} s_job;
static bool s_sta_on = false;
// NVS, not RTC memory: a fleet update restarts into another build, whose RTC variables sit elsewhere.
void wm_planned_restart(void)
{
    uint8_t v = 1;
    if (!safety_nvs_begin()) return;  // (reboot_step runs only when not armed / arming: always true there)
    id_blob_put("planned", &v, 1);
    safety_nvs_end();
}
bool wm_take_planned(void)
{
    uint8_t v = 0;
    bool p = id_blob_get("planned", &v, 1) && v == 1;
    if (p && safety_nvs_begin()) {
        id_blob_del("planned");
        safety_nvs_end();
    }
    return p;
}
uint32_t wm_boot_ms[2];
int wm_boot_n[2] = {-9, -9};

// Scans go straight to the IDF (esp_wifi_scan_start + own SCAN_DONE handler), not through the Arduino WiFiScan class:
// that class sets its "scanning" bit only AFTER esp_wifi_scan_start, so a scan that ends at once (nothing to probe on
// that channel) delivers its SCAN_DONE before the bit is set, the event is dropped, and the caller waits for the
// whole scan timeout (measured: 60 s at boot with the default timeout, ~0.5 s per channel with 1 s).
static volatile bool s_scan_done = false;
static volatile bool s_scanning = false;
static bool s_handler = false;
static void on_scan_done(void *, esp_event_base_t, int32_t, void *) { s_scan_done = true; }

static bool scan_start(uint8_t ch, uint16_t dwell)
{
    if (!s_handler) s_handler = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, on_scan_done, nullptr) == ESP_OK;
    if (!s_handler) return false;
    wifi_scan_config_t c = {};
    c.channel = ch;
    c.show_hidden = true;
    c.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    c.scan_time.active.min = dwell;
    c.scan_time.active.max = dwell;
    s_scan_done = false;
    s_scanning = esp_wifi_scan_start(&c, false) == ESP_OK;
    return s_scanning;
}

static void scan_stop(void)
{
    if (!s_scanning) return;
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    s_scanning = false;
}

// results of the finished scan -> s_ap (dedup by BSSID, strongest RSSI); returns the number of records
static int collect(const char *exact, const char *prefix)
{
    s_scanning = false;
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (!n) {
        esp_wifi_clear_ap_list();
        return 0;
    }
    if (n > 24) n = 24;
    wifi_ap_record_t *rec = (wifi_ap_record_t *)malloc(sizeof(wifi_ap_record_t) * n);
    if (!rec) {
        esp_wifi_clear_ap_list();
        return 0;
    }
    if (esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) n = 0;
    esp_wifi_clear_ap_list();
    for (int i = 0; i < n; ++i) {
        const wifi_ap_record_t *r = &rec[i];
        if (r->primary < 1 || r->primary > 14) continue;
        uint8_t mark = 0;
        const char *ss = (const char *)r->ssid;
        if (exact && exact[0] && !strncmp(ss, exact, 33)) mark |= WM_EXACT;
        if (prefix && prefix[0] && !strncmp(ss, prefix, strlen(prefix))) mark |= WM_PREFIX;
        WmAp *a = nullptr;
        for (int k = 0; k < s_nap; ++k)
            if (!memcmp(s_ap[k].bssid, r->bssid, 6)) a = &s_ap[k];
        if (!a) {
            if (s_nap >= WM_MAXAP) continue;  // (40 APs per job are plenty for a channel choice)
            a = &s_ap[s_nap++];
            memcpy(a->bssid, r->bssid, 6);
            a->rssi = -128;
        }
        a->ch = r->primary;
        if (r->rssi > a->rssi) a->rssi = r->rssi;
        a->mark = mark;
    }
    free(rec);
    return n;
}

static int scan_blocking(uint8_t ch, uint16_t dwell, const char *exact, const char *prefix)  // boot only
{
    if (!scan_start(ch, dwell)) return -1;
    uint32_t t0 = millis();
    while (!s_scan_done && millis() - t0 < (uint32_t)dwell + 400) delay(2);
    if (!s_scan_done) {
        scan_stop();
        return -2;
    }
    return collect(exact, prefix);
}

uint8_t wm_boot_channel(uint8_t stored, const char *exact, const char *prefix, int *found)
{
    if (stored < 1 || stored > 13) stored = 1;
    *found = 0;
    WiFi.mode(WIFI_STA);
    s_nap = 0;
    uint32_t t0 = millis();
    int n = scan_blocking(stored, 120, exact, prefix);
    wm_boot_ms[0] = millis() - t0;
    wm_boot_n[0] = n;
    int cnt[15] = {};
    for (int k = 0; k < s_nap; ++k)
        if (s_ap[k].mark) cnt[s_ap[k].ch]++;
    if (cnt[stored]) {
        *found = cnt[stored];
    } else {
        s_nap = 0;
        t0 = millis();  // every other channel, one at a time (~13 x 90 ms; no AP up yet: nothing to disturb)
        int tot = 0;
        for (uint8_t c = 1; c <= 13; ++c) {
            if (c == stored) continue;
            n = scan_blocking(c, 90, exact, prefix);
            if (n > 0) tot += n;
        }
        wm_boot_ms[1] = millis() - t0;
        wm_boot_n[1] = tot;
        memset(cnt, 0, sizeof(cnt));
        for (int k = 0; k < s_nap; ++k)
            if (s_ap[k].mark && s_ap[k].ch <= 13) cnt[s_ap[k].ch]++;
        uint8_t best = stored;
        for (int c = 1; c <= 13; ++c)
            if (cnt[c] > cnt[best]) best = c;
        *found = cnt[best];
        stored = best;
    }
    memcpy(s_res, s_ap, sizeof(WmAp) * s_nap);
    s_nres = s_nap;
    return stored;
}

bool wm_scan_begin(uint16_t chmask, uint16_t dwell_ms, uint16_t gap_ms, const char *exact, const char *prefix)
{
    if (s_job.active || !(chmask & 0x3FFE)) return false;
    memset(&s_job, 0, sizeof(s_job));
    s_job.active = true;
    s_job.mask = chmask & 0x3FFE;
    s_job.dwell = dwell_ms < 30 ? 30 : dwell_ms > 300 ? 300 : dwell_ms;
    s_job.gap = gap_ms;
    snprintf(s_job.exact, sizeof(s_job.exact), "%s", exact ? exact : "");
    snprintf(s_job.prefix, sizeof(s_job.prefix), "%s", prefix ? prefix : "");
    s_job.t_next = millis();
    s_nap = 0;
    return true;
}

static void job_stop_scan(void)
{
    if (!s_job.running) return;
    scan_stop();
    s_job.running = false;
}

int wm_scan_step(void)
{
    if (!s_job.active) return -1;
    uint32_t now = millis();
    if (s_job.running) {
        if (!s_scan_done) {
            if (now - s_job.t_start > (uint32_t)s_job.dwell + 1000) {  // never stay away from the home channel
                job_stop_scan();
                s_job.t_next = now + s_job.gap;
            }
            return 0;
        }
        collect(s_job.exact, s_job.prefix);
        s_job.running = false;
        s_job.t_next = now + s_job.gap;
        return 0;
    }
    if ((int32_t)(now - s_job.t_next) < 0) return 0;
    uint8_t c = s_job.ch + 1;
    while (c <= 13 && !(s_job.mask & (1u << c))) c++;
    if (c > 13) {  // done
        memcpy(s_res, s_ap, sizeof(WmAp) * s_nap);
        s_nres = s_nap;
        s_job.active = false;
        s_jobs++;
        return 1;
    }
    s_job.ch = c;
    if (scan_start(c, s_job.dwell)) {
        s_job.running = true;
        s_job.t_start = now;
    } else {
        s_job.t_next = now + s_job.gap;  // refused (station connecting?): next channel
    }
    return 0;
}

int wm_scan_results(const WmAp **list)
{
    *list = s_res;
    return s_nres;
}

bool wm_scan_busy(void) { return s_job.active; }

void wm_scan_cancel(void)
{
    job_stop_scan();
    s_job.active = false;
}

uint32_t wm_scan_count(void) { return s_jobs; }

uint8_t wm_channel(void)
{
    uint8_t p = 0;
    wifi_second_chan_t s;
    if (esp_wifi_get_channel(&p, &s) != ESP_OK) return 0;
    return p;
}

bool wm_set_channel(uint8_t ch)
{
    if (ch < 1 || ch > 13) return false;
    if (s_job.running) {
        job_stop_scan();
        s_job.t_next = millis() + s_job.gap;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.primary != ch) return false;  // the station holds the channel
    if (wm_channel() == ch) return true;
    // The AP restarts on ch. Its phones / PCs are told first (deauthentication): they look for the fleet SSID again at
    // once instead of noticing the silence after ~20 s. (esp_wifi_set_channel would announce the switch (CSA) instead,
    // but in AP+STA mode -- this firmware's mode -- it left the AP without data traffic: no DHCP / ping after the
    // switch, measured; the IDF documents it as not allowed with connected stations in AP+STA mode.)
    wifi_sta_list_t sl = {};
    if (esp_wifi_ap_get_sta_list(&sl) == ESP_OK && sl.num) esp_wifi_deauth_sta(0);
    wifi_config_t wc = {};
    if (esp_wifi_get_config(WIFI_IF_AP, &wc) != ESP_OK) return false;
    wc.ap.channel = ch;
    if (esp_wifi_set_config(WIFI_IF_AP, &wc) != ESP_OK) return false;
    return wm_channel() == ch;
}

bool wm_sta_begin(const char *ssid, const char *pass, uint8_t ch, const uint8_t bssid[6])
{
    wm_scan_cancel();
    WiFi.setAutoReconnect(false);  // reconnects are planned by the mesh task (a lost hotspot must not scan all channels)
    wl_status_t st = WiFi.begin(ssid, pass && pass[0] ? pass : nullptr, ch, bssid, true);
    s_sta_on = st != WL_CONNECT_FAILED;
    return s_sta_on;
}

void wm_sta_end(void)
{
    if (!s_sta_on) return;
    esp_wifi_disconnect();  // (not WiFi.disconnect(): that may switch the station interface off)
    s_sta_on = false;
}

uint8_t wm_sta_state(uint32_t *ip, int8_t *rssi, uint8_t *ch)
{
    *ip = 0;
    *rssi = 0;
    *ch = 0;
    if (!s_sta_on) return WS_OFF;
    if (WiFi.status() == WL_CONNECTED) {
        uint32_t a = (uint32_t)WiFi.localIP();
        if (a) {
            *ip = a;
            *rssi = (int8_t)WiFi.RSSI();
            *ch = (uint8_t)WiFi.channel();
            return WS_UP;
        }
    }
    return WS_CONNECTING;
}

void wm_mdns_fleet(uint32_t ip)
{
    static uint32_t cur = 0;
    if (ip == cur) return;
    if (cur) mdns_delegate_hostname_remove("nodes");
    cur = 0;
    if (!ip) return;
    mdns_ip_addr_t a = {};
    a.addr.type = ESP_IPADDR_TYPE_V4;
    a.addr.u_addr.ip4.addr = ip;
    a.next = nullptr;
    if (mdns_delegate_hostname_add("nodes", &a) == ESP_OK) {
        cur = ip;
        mdns_service_add_for_host(nullptr, "_https", "_tcp", "nodes", 443, nullptr, 0);
    }
}
#endif  // OFW_SHOW
