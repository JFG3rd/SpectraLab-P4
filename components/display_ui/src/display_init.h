#pragma once
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "lvgl.h"

/* Initialise LCD hardware and LVGL port; returns the lv_display_t* via disp_out. */
esp_err_t display_hw_init(lv_display_t **disp_out);

/* The live DSI panel, or NULL before display_hw_init().
 *
 * Needed by the screenshot path, which reads the DPI scan-out framebuffer
 * directly: LVGL renders into a 50-line partial draw buffer (direct_mode and
 * full_refresh are both off), so it never holds a full-screen image to copy.
 *
 * Unrotated, the framebuffer matches what is on screen: it needs no un-mirroring.
 * With display_hw_get_rotate_180() true it holds the image rotated 180 degrees
 * — the rotation is applied in software on the way into the framebuffer — so
 * a consumer must un-rotate it. */
esp_lcd_panel_handle_t display_hw_get_panel(void);

/* Rotate the whole display (and touch mapping) by 180 degrees, or back.
 * Call with the LVGL lock held. Safe at runtime; triggers a full repaint. */
esp_err_t display_hw_set_rotate_180(bool on);
bool      display_hw_get_rotate_180(void);
