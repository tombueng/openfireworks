// Signed firmware update + app rollback (see ota.h). Bootloader rollback is enabled in the Arduino core
// (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE): a new image boots as "pending verify"; the show build confirms
// it only after its network is up (net.cpp -> ota_mark_valid). If it crashes or resets before that, the
// bootloader starts the previous image on the next boot.
#include <Arduino.h>
#include <string.h>
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_partition.h"
#include "mbedtls/sha256.h"
#include "mbedtls/pk.h"
#include "board.h"
#include "build_info.h"
#include "ota.h"
#include "ota_pubkey.h"
#include "olog.h"
#include "model.h"
#include "safety.h"

#if OFW_SHOW
// The core must not confirm a new image by itself during init: net.cpp does it after the network is up.
extern "C" bool verifyRollbackLater() { return true; }
#endif

static const char *state_name(esp_ota_img_states_t s)
{
    switch (s) {
        case ESP_OTA_IMG_NEW: return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending verify";
        case ESP_OTA_IMG_VALID: return "valid";
        case ESP_OTA_IMG_INVALID: return "invalid";
        case ESP_OTA_IMG_ABORTED: return "aborted";
        default: return "undefined";
    }
}

void ota_print_status(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &st);
    olog("ota: running %s (%s) | firmware %s build %s | boot slot %s | next update -> %s (%lu kB)\n",
         run ? run->label : "?", state_name(st), OFW_FW_VERSION, OFW_BUILD_HASH, boot ? boot->label : "?",
         next ? next->label : "-", next ? (unsigned long)(next->size / 1024) : 0UL);
}

bool ota_pending_verify(void)
{
    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
}

void ota_mark_valid(void)
{
    if (!ota_pending_verify()) return;
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        model_event("new firmware %s confirmed (network up): rollback cancelled", OFW_BUILD_HASH);
    }
}

void ota_boot_failed(const char *why)
{
    if (!ota_pending_verify()) return;
    model_event("new firmware failed to start (%s): rebooting into the previous firmware", why);
    safety_request_reboot(1000, "rollback");  // the bootloader marks this image aborted and boots the old one
}

// ---------------------------------------------------------------------------------------------
// streaming update
// ---------------------------------------------------------------------------------------------
static esp_ota_handle_t s_h = 0;
static const esp_partition_t *s_part = nullptr;
static mbedtls_sha256_context s_sha;
static uint32_t s_len = 0, s_got = 0;
static uint8_t s_sig[72];
static size_t s_sig_len = 0;
static bool s_active = false;
static uint8_t s_hdr[OTA_HDR_LEN];          // header of the last begun image (fleet update: sent along)
static const esp_partition_t *s_staged = nullptr;  // verified image waiting for ota_commit_staged()
static uint32_t s_staged_len = 0;

static bool fail(char *err, size_t errlen, const char *m)
{
    snprintf(err, errlen, "%s", m);
    ota_abort();
    return false;
}

bool ota_begin(const uint8_t *hdr, size_t total_len, char *err, size_t errlen)
{
    ota_abort();
    if (memcmp(hdr, "OFWOTA01", 8)) return fail(err, errlen, "not a signed OpenFireworks image");
    uint32_t len;
    memcpy(&len, hdr + 8, 4);
    s_sig_len = hdr[12];
    s_part = esp_ota_get_next_update_partition(nullptr);
    if (!s_part) return fail(err, errlen, "no update slot");
    if (s_sig_len < 8 || s_sig_len > 72) return fail(err, errlen, "bad signature length");
    if (len < 1024 || len > s_part->size || total_len != OTA_HDR_LEN + len) return fail(err, errlen, "bad length");
    memcpy(s_sig, hdr + 16, s_sig_len);
    memcpy(s_hdr, hdr, OTA_HDR_LEN);
    s_staged = nullptr;
    if (esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_h) != ESP_OK) return fail(err, errlen, "ota begin");
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    s_len = len;
    s_got = 0;
    s_active = true;
    return true;
}

bool ota_write(const uint8_t *b, size_t n, char *err, size_t errlen)
{
    if (!s_active) return fail(err, errlen, "not started");
    if (s_got + n > s_len) return fail(err, errlen, "too long");
    if (s_got == 0 && n && b[0] != 0xE9) return fail(err, errlen, "not an app image");
    mbedtls_sha256_update(&s_sha, b, n);
    if (esp_ota_write(s_h, b, n) != ESP_OK) return fail(err, errlen, "flash write");
    s_got += n;
    return true;
}

static bool sig_ok_with(const uint8_t hash[32], const uint8_t *sig, size_t sig_len)
{
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    bool ok = mbedtls_pk_parse_public_key(&pk, OTA_PUBKEY_DER, sizeof(OTA_PUBKEY_DER)) == 0 &&
              mbedtls_pk_can_do(&pk, MBEDTLS_PK_ECDSA) &&
              mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, 32, sig, sig_len) == 0;
    mbedtls_pk_free(&pk);
    return ok;
}

static bool sig_ok(const uint8_t hash[32]) { return sig_ok_with(hash, s_sig, s_sig_len); }

bool ota_finish(char *err, size_t errlen) { return ota_finish_ex(err, errlen, true); }

bool ota_finish_ex(char *err, size_t errlen, bool set_boot)
{
    if (!s_active) return fail(err, errlen, "not started");
    if (s_got != s_len) return fail(err, errlen, "incomplete");
    uint8_t hash[32];
    mbedtls_sha256_finish(&s_sha, hash);
    mbedtls_sha256_free(&s_sha);
    if (!sig_ok(hash)) return fail(err, errlen, "signature invalid");  // before anything can boot it
    esp_err_t e = esp_ota_end(s_h);  // IDF image check (segments, checksum, SHA-256 appended by the build)
    s_h = 0;
    s_active = false;
    if (e != ESP_OK) return fail(err, errlen, "image check failed");
    if (!set_boot) {  // fleet update: staged, the boot slot changes at the common switch time
        s_staged = s_part;
        s_staged_len = s_len;
        return true;
    }
    if (esp_ota_set_boot_partition(s_part) != ESP_OK) return fail(err, errlen, "set boot slot");
    return true;
}

bool ota_staged(const esp_partition_t **part, uint8_t hdr[OTA_HDR_LEN], uint32_t *len)
{
    if (!s_staged) return false;
    *part = s_staged;
    memcpy(hdr, s_hdr, OTA_HDR_LEN);
    *len = s_staged_len;
    return true;
}

bool ota_commit_staged(void)
{
    const esp_partition_t *p = s_staged;
    s_staged = nullptr;
    return p && esp_ota_set_boot_partition(p) == ESP_OK;
}

bool ota_busy(void) { return s_active; }
int ota_progress_pct(void) { return s_active && s_len ? (int)((uint64_t)s_got * 100 / s_len) : -1; }

// Fleet update receiver: the image was written into `part` chunk by chunk (any order). Check the header,
// the SHA-256 over the written app against the ECDSA signature, and the IDF image structure.
bool ota_verify_partition(const esp_partition_t *part, const uint8_t hdr[OTA_HDR_LEN], uint32_t len, char *err,
                          size_t errlen, void (*yield)(void))
{
    uint8_t sl = hdr[12];
    uint32_t hl;
    memcpy(&hl, hdr + 8, 4);
    if (memcmp(hdr, "OFWOTA01", 8) || sl < 8 || sl > 72 || hl != len || len > part->size || len < 1024) {
        snprintf(err, errlen, "bad header");
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc(4096);  // only during the check (no 4 kB static)
    if (!buf) {
        snprintf(err, errlen, "out of memory");
        return false;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    bool ok = true;
    for (uint32_t off = 0; off < len && ok; off += 4096) {
        uint32_t n = len - off > 4096 ? 4096 : len - off;
        ok = esp_partition_read(part, off, buf, n) == ESP_OK && (off || buf[0] == 0xE9);
        if (ok) mbedtls_sha256_update(&sha, buf, n);
        if (yield && (off & 0xFFFF) == 0) yield();
    }
    free(buf);
    uint8_t hash[32];
    mbedtls_sha256_finish(&sha, hash);
    mbedtls_sha256_free(&sha);
    if (!ok) {
        snprintf(err, errlen, "read / not an app image");
        return false;
    }
    if (!sig_ok_with(hash, hdr + 16, sl)) {
        snprintf(err, errlen, "signature invalid");
        return false;
    }
    esp_partition_pos_t pos = {part->address, part->size};
    esp_image_metadata_t md = {};
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &md) != ESP_OK) {
        snprintf(err, errlen, "image check failed");
        return false;
    }
    return true;
}

void ota_abort(void)
{
    if (s_active && s_h) esp_ota_abort(s_h);
    if (s_active) mbedtls_sha256_free(&s_sha);
    s_h = 0;
    s_active = false;
}
