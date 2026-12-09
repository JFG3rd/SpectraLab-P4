/* Display UI manager.
 *
 * Owns the hardware init (delegated to display_init.c), screen creation,
 * and the 33 ms LVGL timer that pulls spectrum data from the DSP engine. */

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_chip_info.h"
#include "bsp/esp32_p4_function_ev_board.h"
#include "lvgl.h"

#include "dsp_engine.h"
#include "audio_source.h"
#include "settings_mgr.h"
#include "agc.h"
#include "touch_feedback.h"
#include "panel_button.h"
#include "net_mgr.h"
#include "display_ui.h"
#include "display_init.h"
#include "screen_spectrum.h"
#include "screen_settings.h"
#include "screen_splash.h"
#include "screen_wifi.h"
#include "screenshot.h"
#include "ui_widgets.h"
#include "ui_theme.h"

static const char *TAG = "display_ui";

/* ── pending spectrum data (written by DSP consumer cb) ──────── */
#define MAX_BINS (16384 / 2)

static float   *s_pending_mag    = NULL;
static float   *s_timer_scratch  = NULL;  /* PSRAM scratch for timer; avoids stack overflow */
static uint16_t s_pending_bins   = 0;
static uint32_t s_pending_rate   = 48000;
static float    s_pending_spl    = 0.0f;
static float    s_pending_peak   = -120.0f;
static bool     s_data_pending   = false;
static SemaphoreHandle_t s_pend_mutex;

static bool         s_initialized    = false;
static dsp_config_t s_last_dsp_cfg;
static int          s_last_gain_db    = 6;
static color_scheme_t s_last_scheme   = COLOR_SCHEME_DARK;
static bool         s_last_ambient    = false;
static bool         s_last_peak_hold  = false;
static float        s_last_bar_decay  = 0.0f;
static float        s_last_peak_decay = 0.25f;
static bool         s_last_max_hold   = false;
static int          s_last_brightness = 100;
static int          s_last_db_range   = 120;
static int          s_last_disp_mode  = DISPLAY_MODE_BARS;
static float        s_last_amb_margin = 1.5f;
static int          s_last_usb_policy = SETTINGS_USB_STEREO_POLICY_SUM;
static bool         s_last_cal_enabled = false;
static char         s_last_cal_file[32] = "";
static char         s_last_profile[SETTINGS_NAME_MAX] = "";
static char         s_last_timezone[40] = SETTINGS_TZ_DEFAULT;
static int          s_last_splash_s   = 5;
static bool         s_last_agc_enabled = false;
static int          s_last_agc_target  = -12;
static int          s_last_agc_speed   = AGC_SPEED_SLOW;
static bool         s_last_touch_click_enabled = true;
static int          s_last_touch_click_style   = SETTINGS_TOUCH_CLICK_CLASSIC;
static int          s_last_touch_click_volume  = 70;
static bool         s_last_rotate_180          = false;

/* Posted by the panel buttons (their own timer task), consumed in LVGL context
 * by spectrum_timer_cb. See display_ui_panel_next_display_mode(). */
static volatile bool s_panel_mode_request  = false;
static volatile bool s_panel_theme_request = false;
static volatile bool s_panel_shot_request  = false;

/* Screenshot result, posted by the capture worker task and rendered as a toast
 * in LVGL context (same reason: the worker must not touch LVGL). */
static char          s_shot_toast[48];
static volatile bool s_shot_toast_ok      = false;
static volatile bool s_shot_toast_pending = false;

/* Panel LED colours. Full-scale RGB; panel_button_set_rgb() scales them to the
 * configured brightness. Chosen to stay apart from each other on a small
 * diffused cap — that is the whole point of an at-a-glance indicator. */
static const uint8_t s_scheme_rgb[COLOR_SCHEME_COUNT][3] = {
    [COLOR_SCHEME_DARK]          = {   0, 170, 255 },  /* cyan            */
    [COLOR_SCHEME_CLASSIC]       = {   0, 255,  70 },  /* phosphor green  */
    [COLOR_SCHEME_HIGH_CONTRAST] = { 255, 255, 255 },  /* white           */
    [COLOR_SCHEME_AMBER]         = { 255, 140,   0 },  /* amber           */
    [COLOR_SCHEME_BLUE_NEON]     = {  40,  60, 255 },  /* blue            */
    [COLOR_SCHEME_MATRIX]        = { 150, 255,   0 },  /* yellow-green    */
    [COLOR_SCHEME_RED_NEON]      = { 255,   0,  40 },  /* red             */
    [COLOR_SCHEME_RAINBOW]       = { 255,   0, 200 },  /* magenta         */
};

/* Rainbow order, so stepping through the modes reads as a progression. */
static const uint8_t s_mode_rgb[DISPLAY_MODE_COUNT][3] = {
    [DISPLAY_MODE_BARS]      = { 255,   0,   0 },  /* red     */
    [DISPLAY_MODE_LINE]      = { 255, 110,   0 },  /* orange  */
    [DISPLAY_MODE_RTA]       = { 255, 210,   0 },  /* yellow  */
    [DISPLAY_MODE_PERSIST]   = {   0, 255,   0 },  /* green   */
    [DISPLAY_MODE_WATERFALL] = {   0, 210, 255 },  /* cyan    */
    [DISPLAY_MODE_SCOPE]     = {  50,  70, 255 },  /* blue    */
    [DISPLAY_MODE_VU]        = { 255,   0, 170 },  /* magenta */
    [DISPLAY_MODE_MIRROR]    = { 255, 255, 255 },  /* white   */
};

/* Key 0 doubles as the QR-scan abort key: while a scan owns it, its LED is
 * reporting scan state and must not be repainted with the theme colour. */
static void panel_led_show_scheme(void)
{
    if (screen_wifi_qr_active()) return;
    if ((unsigned)s_last_scheme >= COLOR_SCHEME_COUNT) return;
    const uint8_t *c = s_scheme_rgb[s_last_scheme];
    panel_button_set_rgb(PANEL_KEY_ABORT, c[0], c[1], c[2]);
}

static void panel_led_show_mode(void)
{
    if ((unsigned)s_last_disp_mode >= DISPLAY_MODE_COUNT) return;
    const uint8_t *c = s_mode_rgb[s_last_disp_mode];
    panel_button_set_rgb(PANEL_KEY_MODE, c[0], c[1], c[2]);
}

/* Persist the full current settings snapshot. Every s_last_* field is
 * captured here so no auto-save site can zero-clobber another's value —
 * new persisted settings only need to be added in this one place. */
static void save_current_settings(void)
{
    settings_t s = { .dsp = s_last_dsp_cfg, .mic_gain_db = s_last_gain_db,
                     .color_scheme = s_last_scheme,
                     .ambient_noise_enabled   = s_last_ambient,
                     .peak_hold_enabled       = s_last_peak_hold,
                     .bar_decay_db_per_frame  = s_last_bar_decay,
                     .peak_decay_db_per_frame = s_last_peak_decay,
                     .max_hold_enabled        = s_last_max_hold,
                     .screen_brightness       = s_last_brightness,
                     .db_range                = s_last_db_range,
                     .display_mode            = s_last_disp_mode,
                     .ambient_margin          = s_last_amb_margin,
                     .usb_stereo_policy       = s_last_usb_policy,
                     .cal_enabled             = s_last_cal_enabled,
                     .agc_enabled             = s_last_agc_enabled,
                     .agc_target_dbfs         = s_last_agc_target,
                     .agc_speed               = s_last_agc_speed,
                     .splash_seconds          = s_last_splash_s,
                     .touch_click_enabled     = s_last_touch_click_enabled,
                     .touch_click_style       = s_last_touch_click_style,
                     .touch_click_volume      = s_last_touch_click_volume,
                     .display_rotate_180      = s_last_rotate_180 };
    strlcpy(s.cal_file, s_last_cal_file, sizeof(s.cal_file));
    strlcpy(s.active_profile, s_last_profile, sizeof(s.active_profile));
    strlcpy(s.timezone, s_last_timezone, sizeof(s.timezone));
    settings_mgr_save(&s);
}

/* ── settings change handler ──────────────────────────────────── */
static void on_settings_changed(const dsp_config_t *new_cfg, void *ctx)
{
    (void)ctx;
    esp_err_t ret = dsp_engine_set_config(new_cfg);
    if (ret != ESP_OK)
        ESP_LOGW(TAG, "dsp_engine_set_config: %s", esp_err_to_name(ret));
    s_last_dsp_cfg = *new_cfg;
    screen_spectrum_set_dsp_info(&s_last_dsp_cfg, s_last_gain_db);
    save_current_settings();
}

static void on_mic_gain_changed(int gain_db, void *ctx)
{
    (void)ctx;
    esp_err_t ret = audio_source_set_mic_gain_db(gain_db);
    if (ret != ESP_OK)
        ESP_LOGW(TAG, "audio_source_set_mic_gain_db: %s", esp_err_to_name(ret));
    s_last_gain_db = gain_db;

    /* Manual override: a hand-set gain turns the AGC off immediately and
     * makes this the new baseline. Reflect the off-state in the UI. */
    agc_notify_manual_gain(gain_db);
    if (s_last_agc_enabled) {
        s_last_agc_enabled = false;
        screen_spectrum_set_agc(false);
    }

    screen_spectrum_set_dsp_info(&s_last_dsp_cfg, s_last_gain_db);
    save_current_settings();
}

static void on_usb_policy_changed(audio_usb_stereo_policy_t policy, void *ctx)
{
    (void)ctx;
    esp_err_t ret = audio_source_set_usb_stereo_policy(policy);
    if (ret != ESP_OK)
        ESP_LOGW(TAG, "audio_source_set_usb_stereo_policy: %s", esp_err_to_name(ret));
    s_last_usb_policy = (int)policy;
    save_current_settings();
}

/* AGC on/off + behavior, applied from the Settings screen. */
static void on_agc_changed(bool enabled, int target_dbfs, int speed, void *ctx)
{
    (void)ctx;
    s_last_agc_enabled = enabled;
    s_last_agc_target  = target_dbfs;
    s_last_agc_speed   = speed;
    agc_configure(target_dbfs, speed);
    agc_set_enabled(enabled);
    screen_spectrum_set_agc(enabled);
    save_current_settings();
}

/* Update ambient noise indicator on the spectrum screen (called from main.c
 * at boot to restore persisted state, and from ambient_switch_cb on toggle). */
void display_ui_set_ambient_status(bool active)
{
    s_last_ambient = active;
    screen_spectrum_set_ambient_status(active);
}

/* Audio source hot-swap indicator + analog gain lockout. */
void display_ui_set_source_status(bool usb_active)
{
    screen_spectrum_set_source_status(usb_active);
    screen_settings_set_usb_active(usb_active);
}

/* Restore peak hold visual state at boot. */
void display_ui_set_peak_hold(bool enabled)
{
    s_last_peak_hold = enabled;
    screen_spectrum_set_peak_hold(enabled);
}

void display_ui_sync_settings(const settings_t *cfg)
{
    if (!cfg) return;
    s_last_usb_policy  = cfg->usb_stereo_policy;
    s_last_agc_enabled = cfg->agc_enabled;
    s_last_agc_target  = cfg->agc_target_dbfs;
    s_last_agc_speed   = cfg->agc_speed;
    strlcpy(s_last_profile, cfg->active_profile, sizeof(s_last_profile));
    strlcpy(s_last_timezone, cfg->timezone, sizeof(s_last_timezone));
    s_last_splash_s    = cfg->splash_seconds;
    screen_settings_sync_from(cfg);
}

void display_ui_set_timezone(const char *tz)
{
    if (!tz || !tz[0]) return;
    if (strcmp(tz, s_last_timezone) == 0) return;   /* nothing to do */
    strlcpy(s_last_timezone, tz, sizeof(s_last_timezone));
    net_mgr_apply_timezone(s_last_timezone);
    save_current_settings();
}

void display_ui_set_active_profile(const char *name)
{
    strlcpy(s_last_profile, name ? name : "", sizeof(s_last_profile));
    save_current_settings();
    screen_settings_sync_profile(s_last_profile);
}

const char *display_ui_get_active_profile(void)
{
    return s_last_profile;
}

/* AGC on-screen button (spectrum status bar) toggled by the user. */
static void on_agc_button(bool enabled)
{
    s_last_agc_enabled = enabled;
    agc_set_enabled(enabled);
    screen_settings_sync_agc(enabled, s_last_agc_target, s_last_agc_speed);
    save_current_settings();
}

/* Restore/apply AGC state at boot (and configure the controller). Assumes
 * s_last_agc_target / s_last_agc_speed are already synced. */
void display_ui_set_agc(bool enabled)
{
    s_last_agc_enabled = enabled;
    agc_configure(s_last_agc_target, s_last_agc_speed);
    agc_set_enabled(enabled);
    screen_spectrum_set_agc(enabled);
}

void display_ui_get_settings(settings_t *out)
{
    if (!out) return;
    screen_settings_collect(out);
}

void display_ui_apply_settings(const settings_t *cfg)
{
    if (!cfg) return;
    s_last_usb_policy = cfg->usb_stereo_policy;
    /* Rotation is a mounting property, so screen_settings_apply_loaded() (also
     * the preset-load path) leaves it alone; this REST path applies it here. */
    display_ui_set_rotate_180(cfg->display_rotate_180);
    screen_settings_apply_loaded(cfg);   /* syncs widgets, restores cal, fires apply + auto-save */
}

void display_ui_set_rotate_180(bool on)
{
    if (on == s_last_rotate_180) return;   /* nothing to flip or persist */
    if (display_hw_set_rotate_180(on) != ESP_OK) return;
    s_last_rotate_180 = on;
    screen_settings_sync_rotate_180(on);
    save_current_settings();
}

bool display_ui_get_rotate_180(void)
{
    return s_last_rotate_180;
}

void display_ui_set_db_range(int range_db)
{
    if (range_db < 60)  range_db = 60;
    if (range_db > 120) range_db = 120;
    s_last_db_range = range_db;
    screen_spectrum_set_db_range(range_db);
}

void display_ui_set_cal_enabled(bool enabled)
{
    s_last_cal_enabled = enabled;
    dsp_engine_set_cal_enabled(enabled);
}

void display_ui_set_cal_file(const char *name)
{
    strlcpy(s_last_cal_file, name ? name : "", sizeof(s_last_cal_file));
}

void display_ui_apply_cal_file(const char *name)
{
    screen_settings_set_cal_file(name);   /* updates UI, enables, persists */
}

void display_ui_set_touch_click_enabled(bool enabled)
{
    s_last_touch_click_enabled = enabled;
    touch_feedback_set_enabled(enabled);
}

void display_ui_set_touch_click_style(int style)
{
    if (style < 0 || style >= SETTINGS_TOUCH_CLICK_COUNT) style = SETTINGS_TOUCH_CLICK_CLASSIC;
    s_last_touch_click_style = style;
    touch_feedback_set_style((touch_click_style_t)style);
}

void display_ui_set_touch_click_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    s_last_touch_click_volume = volume;
    audio_source_set_speaker_volume(volume);
}

void display_ui_set_ambient_margin(float margin)
{
    if (margin < 1.0f) margin = 1.0f;
    if (margin > 4.0f) margin = 4.0f;
    s_last_amb_margin = margin;
    dsp_engine_set_ambient_margin(margin);
}

void display_ui_set_display_mode(int mode)
{
    if (mode < 0 || mode >= DISPLAY_MODE_COUNT) mode = DISPLAY_MODE_BARS;
    s_last_disp_mode = mode;
    screen_spectrum_set_mode(mode);
    /* Here rather than only in the panel path, so the key 2 LED tracks the
     * mode however it was changed — Settings dropdown, preset load or boot. */
    panel_led_show_mode();
}

/* Forward raw audio to the scope view. Called from the audio reader task;
 * screen_spectrum guards the copy with its own mutex and early-outs when
 * the scope mode isn't active. */
void display_ui_push_waveform(const int16_t *samples, size_t count)
{
    screen_spectrum_push_waveform(samples, count);
}

void display_ui_set_bar_decay(float rate)
{
    s_last_bar_decay = rate;
    screen_spectrum_set_bar_decay(rate);
}

void display_ui_set_peak_decay(float rate)
{
    s_last_peak_decay = rate;
    screen_spectrum_set_peak_decay(rate);
}

void display_ui_set_max_hold(bool enabled)
{
    s_last_max_hold = enabled;
    screen_spectrum_set_max_hold(enabled);
}

void display_ui_set_brightness(int percent)
{
    if (percent < 10)  percent = 10;   /* never fully dark — screen stays usable */
    if (percent > 100) percent = 100;
    s_last_brightness = percent;
    bsp_display_brightness_set(percent);
    screen_settings_sync_brightness(percent);   /* keep slider widget in sync */
}

/* Panel-button bridge. Deliberately does NOT take display_ui_lock(): the
 * request is a single flag write that the LVGL timer consumes, so this stays
 * callable from the button's own task even while the UI is busy. */
bool display_ui_panel_abort(void)
{
    if (!screen_wifi_qr_active()) {
        return false;
    }
    screen_wifi_qr_abort();
    return true;
}

bool display_ui_qr_scan_active(void)
{
    return screen_wifi_qr_active();
}

void display_ui_panel_cycle_color_scheme(void)
{
    s_panel_theme_request = true;   /* flag only — see the note below */
}

void display_ui_panel_refresh_leds(void)
{
    /* Called once after panel_button_init(), which runs late in boot: the
     * restore path already set the mode and theme while the LEDs did not yet
     * exist, so without this they would sit at the generic idle colour. */
    panel_led_show_scheme();
    panel_led_show_mode();
}

/* ── global screenshot button + toast (LVGL top layer) ────────────
 *
 * Both live on lv_layer_top(), which is drawn above whatever screen is loaded
 * and survives lv_screen_load(). That is what makes the button available on
 * every screen from one object, rather than one copy per screen that each
 * needs its own placement and wiring.
 *
 * The layer itself is made non-clickable and transparent so it only consumes
 * touches that actually land on the button; LVGL still hit-tests children of a
 * non-clickable parent, so the button works while the rest of the screen
 * underneath stays fully interactive. */

static lv_obj_t   *s_toast;
static lv_timer_t *s_toast_timer;

#define TOAST_MS 2500

static void toast_hide_cb(lv_timer_t *t)
{
    (void)t;
    if (s_toast) lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    s_toast_timer = NULL;   /* a one-shot lv_timer deletes itself after firing */
}

void display_ui_toast(const char *msg, bool ok)
{
    if (!s_toast || !msg) return;

    /* Colours come from the palette rather than a fixed dark green/red, which
     * was unreadable on the light HIGH CONTRAST scheme: the panel colour is
     * always a legible ground for that scheme's own accents. */
    const ui_palette_t *pal = ui_theme_palette();
    lv_label_set_text(lv_obj_get_child(s_toast, 0), msg);
    lv_obj_set_style_bg_color(s_toast, lv_color_hex(pal->panel), 0);
    lv_obj_set_style_border_color(s_toast,
                                  lv_color_hex(ok ? ui_theme_ok_color() : ui_theme_err_color()), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_toast, 0),
                                lv_color_hex(ok ? ui_theme_ok_color() : ui_theme_err_color()), 0);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    /* Restart rather than stack: back-to-back captures should not queue up a
     * pile of timers that each hide the (still current) message. */
    if (s_toast_timer) lv_timer_delete(s_toast_timer);
    s_toast_timer = lv_timer_create(toast_hide_cb, TOAST_MS, NULL);
    lv_timer_set_repeat_count(s_toast_timer, 1);
}

static void global_shot_btn_cb(lv_event_t *e)
{
    (void)e;
    /* LVGL context. screenshot_capture() only snapshots the framebuffer here —
     * the encode and SD write run on its own task — so this never blocks. */
    esp_err_t err = screenshot_capture(s_last_disp_mode, s_last_scheme, NULL, 0);
    if (err == ESP_ERR_NOT_FOUND)          display_ui_toast("No SD card", false);
    else if (err == ESP_ERR_INVALID_STATE) display_ui_toast("Capture already running", false);
    else if (err != ESP_OK)                display_ui_toast("Screenshot failed", false);
    else                                   display_ui_toast("Saving screenshot...", true);
}

static void create_global_overlay(void)
{
    lv_obj_t *top = lv_layer_top();
    lv_obj_remove_flag(top, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_set_style_border_width(top, 0, 0);

    /* Slot 1 of the status row — immediately left of the settings gear, and
     * built by the same factory as every other button in that row, so size,
     * spacing and colour cannot drift from it. `in_status_bar = false` because
     * the top layer has no padding, unlike the status bar.
     *
     * Slot 1 is clear on every screen: Settings' nearest item at this height
     * is at x 540, the Wi-Fi screen's buttons start at y 72, and the file
     * dialogs' lists at y 50. */
    ui_status_btn_create(top, 1, false, LV_SYMBOL_IMAGE, global_shot_btn_cb, NULL);

    s_toast = lv_obj_create(top);
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(s_toast, 10, 0);
    /* A border rather than none: on the light scheme the panel fill is close
     * to the page, so the accent outline is what makes the toast read as an
     * overlay. Its colour is set per message in display_ui_toast(). */
    lv_obj_set_style_border_width(s_toast, 2, 0);
    lv_obj_set_style_radius(s_toast, 6, 0);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *tl = lv_label_create(s_toast);
    lv_label_set_text(tl, "");
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_14, 0);
}

void display_ui_panel_screenshot(void)
{
    /* Flag only, same reasoning as the mode key below: this is reached from the
     * panel button's shared timer task, where blocking would also cost the
     * long-press restart. */
    s_panel_shot_request = true;
}

esp_err_t display_ui_take_screenshot(char *path_out, size_t path_len)
{
    return screenshot_capture(s_last_disp_mode, s_last_scheme, path_out, path_len);
}

void display_ui_notify_screenshot(const char *path, bool ok)
{
    /* Runs on the screenshot worker task, so it may not touch LVGL directly. */
    if (ok && path) {
        const char *base = strrchr(path, '/');
        strlcpy(s_shot_toast, base ? base + 1 : path, sizeof(s_shot_toast));
    } else {
        strlcpy(s_shot_toast, "Screenshot failed", sizeof(s_shot_toast));
    }
    s_shot_toast_ok      = ok;
    s_shot_toast_pending = true;
}

void display_ui_panel_next_display_mode(void)
{
    /* Flag only. Cycling the mode touches LVGL objects, so it has to happen in
     * LVGL context — but taking display_ui_lock() here would be a trap: it
     * waits with portMAX_DELAY, so a wedged LVGL task would park the panel
     * button's shared timer task forever and key 0's long-press restart could
     * never be detected again. That escape hatch has to survive everything. */
    s_panel_mode_request = true;
}

/* Advance the spectrum display mode by one, wrapping. Runs in LVGL context
 * (drained by spectrum_timer_cb). */
static void panel_apply_next_display_mode(void)
{
    int mode = (s_last_disp_mode + 1) % DISPLAY_MODE_COUNT;

    display_ui_set_display_mode(mode);
    /* Keep the Settings dropdown honest — it would otherwise still show the
     * mode that was selected the last time the screen was used. */
    screen_settings_sync_display_mode(mode);
    /* display_ui_set_display_mode() deliberately does not persist (the
     * Settings screen saves on Back), so the panel path must do it. */
    save_current_settings();
    ESP_LOGI(TAG, "panel key: display mode -> %d", mode);
}

/* Advance the colour theme by one, wrapping. Runs in LVGL context. */
static void panel_apply_next_color_scheme(void)
{
    color_scheme_t scheme = (color_scheme_t)((s_last_scheme + 1) % COLOR_SCHEME_COUNT);

    /* Applies the palette, repaints the key 1 LED and persists, all in one. */
    display_ui_notify_color_scheme(scheme);
    screen_settings_sync_color_scheme((int)scheme);
    ESP_LOGI(TAG, "panel key: colour theme -> %d", (int)scheme);
}

/* Apply a color scheme — can be called from main.c (initial load) or
 * from screen_settings.c (user change). Always applies visually and saves. */
void display_ui_notify_color_scheme(color_scheme_t scheme)
{
    s_last_scheme = scheme;
    screen_spectrum_set_color_scheme(scheme);  /* update palette + invalidate */
    panel_led_show_scheme();                   /* key 1 LED shows the theme */
    save_current_settings();
}

/* ── LVGL timer: pull pending data and update spectrum screen ─── */
static void spectrum_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    /* Drain panel-button requests first: this must run even when no spectrum
     * frame is pending (silent input, paused source), which the early return
     * below would otherwise skip. */
    if (s_panel_mode_request) {
        s_panel_mode_request = false;
        panel_apply_next_display_mode();
    }
    if (s_panel_theme_request) {
        s_panel_theme_request = false;
        panel_apply_next_color_scheme();
    }
    if (s_panel_shot_request) {
        s_panel_shot_request = false;
        char path[SETTINGS_PATH_MAX];
        esp_err_t err = screenshot_capture(s_last_disp_mode, s_last_scheme, path, sizeof(path));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "screenshot: %s", esp_err_to_name(err));
            display_ui_notify_screenshot(NULL, false);
        }
    }
    if (s_shot_toast_pending) {
        s_shot_toast_pending = false;
        display_ui_toast(s_shot_toast, s_shot_toast_ok);
    }

    if (!s_data_pending) return;
    if (xSemaphoreTake(s_pend_mutex, 0) != pdTRUE) return;

    uint16_t bins = s_pending_bins;
    uint32_t rate = s_pending_rate;
    float    spl  = s_pending_spl;
    float    peak = s_pending_peak;

    if (bins > MAX_BINS) bins = MAX_BINS;
    /* Copy to PSRAM scratch buffer — avoids a 32 KB stack allocation that would
     * overflow the LVGL port task (typical stack: 6 KB). */
    memcpy(s_timer_scratch, s_pending_mag, bins * sizeof(float));
    s_data_pending = false;

    xSemaphoreGive(s_pend_mutex);

    screen_spectrum_update(s_timer_scratch, bins, rate, spl, peak);
}

/* ── public API ───────────────────────────────────────────────── */

void display_ui_lock(void)   { bsp_display_lock(0); }
void display_ui_unlock(void) { bsp_display_unlock(); }

const char *display_ui_board_name(void)
{
    /* esp_chip_info() reports the revision as major*100 + minor. The two
     * boards this project supports are distinguished by exactly that: the
     * P4X (EV board v1.6) carries rev-3 silicon, the older v1.5.2 rev-1.
     * Cached because the answer cannot change while we are running. */
    static const char *s_name;
    if (!s_name) {
        esp_chip_info_t info;
        esp_chip_info(&info);
        s_name = (info.revision / 100) >= 3 ? "SpectraLab-P4X" : "SpectraLab-P4";
        ESP_LOGI(TAG, "board: %s (chip rev v%d.%d)", s_name,
                 info.revision / 100, info.revision % 100);
    }
    return s_name;
}

void display_ui_preconfigure(const settings_t *cfg)
{
    if (!cfg) return;
    screen_splash_set_seconds(cfg->splash_seconds);
    s_last_splash_s = cfg->splash_seconds;
    s_last_scheme   = cfg->color_scheme;
    s_last_rotate_180 = cfg->display_rotate_180;   /* applied in display_ui_init */

    /* Styles first, then the palette: ui_theme_apply() is a no-op on the
     * styles until they exist. Both run before any screen is built, so every
     * widget comes up in the right colours instead of flashing the default. */
    ui_theme_init();
    ui_theme_apply(cfg->color_scheme);
}

void display_ui_set_splash_seconds(int seconds)
{
    if (seconds < 0)  seconds = 0;
    if (seconds > 15) seconds = 15;
    if (seconds == s_last_splash_s) return;   /* nothing to persist */
    s_last_splash_s = seconds;
    save_current_settings();
}

esp_err_t display_ui_init(void)
{
    ESP_RETURN_ON_FALSE(!s_initialized, ESP_ERR_INVALID_STATE, TAG, "already initialized");

    s_last_dsp_cfg = dsp_config_default;

    /* Allocate pending buffers in PSRAM */
    s_pending_mag   = heap_caps_malloc(MAX_BINS * sizeof(float), MALLOC_CAP_SPIRAM);
    s_timer_scratch = heap_caps_malloc(MAX_BINS * sizeof(float), MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(s_pending_mag != NULL && s_timer_scratch != NULL,
                        ESP_ERR_NO_MEM, TAG, "pending buffers alloc failed");

    s_pend_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_pend_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    /* Initialise LCD hardware and LVGL port */
    ESP_RETURN_ON_ERROR(display_hw_init(NULL), TAG, "display_hw_init failed");

    /* Create screens — must hold LVGL lock */
    bsp_display_lock(0);
    /* Before the splash: a rotated install must never flash upside-down. */
    if (s_last_rotate_180) display_hw_set_rotate_180(true);
    /* Before the first screen exists: the theme hook only reaches objects
     * created after it is installed. */
    ui_theme_attach_display();
    ESP_RETURN_ON_ERROR(screen_spectrum_create(), TAG, "spectrum screen create failed");
    screen_spectrum_set_agc_cb(on_agc_button);
    ESP_RETURN_ON_ERROR(screen_settings_create(on_settings_changed, NULL,
                                               on_mic_gain_changed, NULL,
                                               on_usb_policy_changed, NULL,
                                               on_agc_changed, NULL),
                        TAG, "settings screen create failed");
    screen_settings_sync_rotate_180(s_last_rotate_180);
    screen_splash_show();   /* fades into the spectrum screen after ~2.5 s */
    screen_spectrum_set_dsp_info(&s_last_dsp_cfg, s_last_gain_db);

    /* Screenshot button + toast on the top layer, so they are present on every
     * screen rather than only the spectrum view. */
    create_global_overlay();

    /* 33 ms timer → ~30 fps UI updates */
    lv_timer_create(spectrum_timer_cb, 33, NULL);

    bsp_display_unlock();

    s_initialized = true;
    ESP_LOGI(TAG, "display_ui initialized");
    return ESP_OK;
}

esp_err_t display_ui_push_spectrum(const dsp_result_t *result)
{
    if (!s_initialized || result == NULL) return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_pend_mutex, pdMS_TO_TICKS(5)) != pdTRUE) return ESP_ERR_TIMEOUT;

    uint16_t bins = result->bin_count;
    if (bins > MAX_BINS) bins = MAX_BINS;
    memcpy(s_pending_mag, result->magnitude_db, bins * sizeof(float));
    s_pending_bins    = bins;
    s_pending_rate    = result->sample_rate;
    s_pending_spl     = result->spl_db;
    s_pending_peak    = result->peak_db;
    s_data_pending    = true;

    xSemaphoreGive(s_pend_mutex);
    return ESP_OK;
}


void display_ui_deinit(void)
{
    if (!s_initialized) return;
    if (s_pending_mag)    { heap_caps_free(s_pending_mag);    s_pending_mag    = NULL; }
    if (s_timer_scratch)  { heap_caps_free(s_timer_scratch);  s_timer_scratch  = NULL; }
    if (s_pend_mutex)  { vSemaphoreDelete(s_pend_mutex); s_pend_mutex = NULL; }
    s_initialized = false;
}
