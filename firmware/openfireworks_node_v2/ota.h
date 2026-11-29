// Firmware update over the web (signed images) and app rollback. Image format: firmware/sign_fw.py.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

static const size_t OTA_HDR_LEN = 128;

void ota_print_status(void);           // USB "ota": running slot, state, version, build hash, next slot
bool ota_pending_verify(void);         // running a new image that is not confirmed yet
void ota_mark_valid(void);             // network up: confirm the running image (cancels the rollback)
void ota_boot_failed(const char *why); // new image could not start its network: reboot -> rollback

// Streaming update (httpd task). begin() takes the 128-byte header, write() the app bytes, finish()
// checks length + ECDSA-P256 signature over SHA-256(app) + the IDF image check, then sets the boot slot.
// Every call returns false with err filled on failure; abort() cleans up.
bool ota_begin(const uint8_t *hdr, size_t total_len, char *err, size_t errlen);
bool ota_write(const uint8_t *b, size_t n, char *err, size_t errlen);
bool ota_finish(char *err, size_t errlen);
void ota_abort(void);
#include "esp_partition.h"
// Fleet update (mesh.cpp): finish without switching the boot slot (staged), read back what is staged, switch
// to it later. ota_verify_partition: receivers check an image written chunk by chunk (header, signature,
// image structure); yield() is called between blocks (watchdog).
bool ota_finish_ex(char *err, size_t errlen, bool set_boot);
bool ota_staged(const esp_partition_t **part, uint8_t hdr[OTA_HDR_LEN], uint32_t *len);
bool ota_commit_staged(void);
bool ota_busy(void);                   // a web upload is being written
int ota_progress_pct(void);            // web upload written so far, 0..100 (-1 = none; status LEDs)
bool ota_verify_partition(const esp_partition_t *part, const uint8_t hdr[OTA_HDR_LEN], uint32_t len, char *err,
                          size_t errlen, void (*yield)(void));
