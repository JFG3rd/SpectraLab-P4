/*
 * cp_ota.c — one-shot update of the on-board ESP32-C6 co-processor firmware.
 *
 * The C6 runs ESP-Hosted co-processor firmware; the P4 talks to it over SDIO.
 * When the host library is upgraded the C6 must follow (host 3.x runs a 2.x
 * C6 only in a back-compat mode). ESP-Hosted can push a new image over the
 * existing SDIO link: begin -> write (chunks) -> end -> activate. The C6
 * writes it to its inactive OTA slot and only switches once the image has
 * been received and validated, so a failed transfer leaves the old firmware
 * running.
 *
 * Trigger: a file SETTINGS_ROOT_DIR "/" CP_OTA_FILE on the SD card. After an
 * attempt the file is renamed (".done" / ".failed") so a bad image cannot
 * put the board into an update-on-every-boot loop.
 *
 * Runs from net_mgr_init(), after esp_hosted_init() and before esp_wifi_init(),
 * i.e. while nothing else uses the RPC link. Blocks for the transfer (~1 MB at
 * 1400 B per RPC — tens of seconds) and then restarts the P4 on success.
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_app_format.h"

#include "esp_hosted.h"
#include "esp_hosted_ota.h"
#include "esp_hosted_api_types.h"
#include "esp_hosted_host_fw_ver.h"

#include "settings_mgr.h"
#include "cp_ota.h"

static const char *TAG = "cp_ota";

#define CP_OTA_FILE    "c6-firmware.bin"
#define CP_OTA_PATH    SETTINGS_ROOT_DIR "/" CP_OTA_FILE
/* 1400 B keeps one chunk + the RPC envelope under the transport's payload
 * limit; it is what ESP-Hosted's own OTA examples use. */
#define CP_OTA_CHUNK   1400
/* The C6's OTA slots are 0x1C0000-0x1E0000 B; anything bigger is not ours. */
#define CP_OTA_MAX_IMG (0x1E0000)

static void retire_file(const char *suffix)
{
    char to[sizeof(CP_OTA_PATH) + 8];
    snprintf(to, sizeof(to), "%s%s", CP_OTA_PATH, suffix);
    remove(to);   /* rename() will not overwrite on FATFS */
    if (rename(CP_OTA_PATH, to) != 0)
        ESP_LOGW(TAG, "could not rename %s -> %s", CP_OTA_PATH, to);
}

/* Sanity-check the image before handing the C6 anything: an ESP app image
 * built for the ESP32-C6, of plausible size. */
static esp_err_t check_image(FILE *f, long size)
{
    if (size < (long)sizeof(esp_image_header_t) || size > CP_OTA_MAX_IMG) {
        ESP_LOGE(TAG, "image size %ld out of range", size);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_image_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) return ESP_FAIL;
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        ESP_LOGE(TAG, "not an ESP app image (magic 0x%02x)", hdr.magic);
        return ESP_ERR_INVALID_ARG;
    }
    if (hdr.chip_id != ESP_CHIP_ID_ESP32C6) {
        ESP_LOGE(TAG, "image is for chip id 0x%04x, not the ESP32-C6", hdr.chip_id);
        return ESP_ERR_INVALID_ARG;
    }
    return fseek(f, 0, SEEK_SET) == 0 ? ESP_OK : ESP_FAIL;
}

void cp_ota_check_and_run(void)
{
    FILE *f = fopen(CP_OTA_PATH, "rb");
    if (!f) return;   /* the normal case: no update staged (or no SD card) */

    esp_hosted_coprocessor_fwver_t cur = {0};
    if (esp_hosted_get_coprocessor_fwversion(&cur) == ESP_OK) {
        ESP_LOGI(TAG, "C6 runs %" PRIu32 ".%" PRIu32 ".%" PRIu32 ", host is %d.%d.%d",
                 cur.major1, cur.minor1, cur.patch1, ESP_HOSTED_VERSION_MAJOR_1,
                 ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        if (cur.major1 == ESP_HOSTED_VERSION_MAJOR_1 &&
            cur.minor1 == ESP_HOSTED_VERSION_MINOR_1 &&
            cur.patch1 == ESP_HOSTED_VERSION_PATCH_1) {
            ESP_LOGI(TAG, "C6 already matches the host — no update needed");
            fclose(f);
            retire_file(".done");
            return;
        }
    } else {
        ESP_LOGW(TAG, "could not read the C6 firmware version — updating anyway");
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    uint8_t *chunk = malloc(CP_OTA_CHUNK);
    esp_err_t err = chunk ? check_image(f, size) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) goto fail;

    ESP_LOGW(TAG, "updating C6 firmware from %s (%ld bytes) — do not power off",
             CP_OTA_PATH, size);
    err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota_begin: %s", esp_err_to_name(err));
        goto fail;
    }

    long sent = 0;
    int last_pct = -1;
    size_t n;
    while ((n = fread(chunk, 1, CP_OTA_CHUNK, f)) > 0) {
        err = esp_hosted_slave_ota_write(chunk, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota_write at %ld: %s", sent, esp_err_to_name(err));
            esp_hosted_slave_ota_end();   /* release the C6's OTA session */
            goto fail;
        }
        sent += n;
        int pct = (int)(sent * 100 / size);
        if (pct / 10 != last_pct / 10) {
            ESP_LOGI(TAG, "  %3d%%", pct);
            last_pct = pct;
        }
    }
    if (sent != size) {
        ESP_LOGE(TAG, "SD read stopped at %ld of %ld bytes", sent, size);
        esp_hosted_slave_ota_end();
        err = ESP_FAIL;
        goto fail;
    }

    err = esp_hosted_slave_ota_end();   /* C6 validates the image here */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota_end (image rejected?): %s", esp_err_to_name(err));
        goto fail;
    }
    /* activate exists on C6 firmware >= 2.6.0 — older firmware switches the
     * boot slot in ota_end already. */
    if (cur.major1 > 2 || (cur.major1 == 2 && cur.minor1 > 5) || cur.major1 == 0) {
        err = esp_hosted_slave_ota_activate();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota_activate: %s", esp_err_to_name(err));
            goto fail;
        }
    }

    fclose(f);
    free(chunk);
    retire_file(".done");
    ESP_LOGW(TAG, "C6 firmware updated — restarting to resync with it");
    esp_hosted_deinit();
    /* Must outlast the C6's own activate-restart plus its boot (~600 ms):
     * resetting it inside the pending-verify window lets its bootloader roll
     * the update back. */
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

fail:
    ESP_LOGE(TAG, "C6 update failed (%s) — the C6 keeps its current firmware; "
             "file renamed to " CP_OTA_FILE ".failed", esp_err_to_name(err));
    fclose(f);
    free(chunk);
    retire_file(".failed");
}
