#pragma once

/* If SETTINGS_ROOT_DIR/c6-firmware.bin exists on the SD card, push it to the
 * on-board ESP32-C6 over ESP-Hosted OTA and restart. Call after
 * esp_hosted_init() and before esp_wifi_init(). Returns only when there was
 * nothing to do or the update failed (the C6 then keeps its old firmware). */
void cp_ota_check_and_run(void);
