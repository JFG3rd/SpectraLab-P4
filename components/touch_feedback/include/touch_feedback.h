#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOUCH_CLICK_STYLE_CLASSIC = 0,   /* short crisp mechanical-style click */
    TOUCH_CLICK_STYLE_SOFT_TAP,      /* muted, low-frequency tap           */
    TOUCH_CLICK_STYLE_MARIMBA_POP,   /* short musical pop with overtones   */
    TOUCH_CLICK_STYLE_DIGITAL_BLIP,  /* retro frequency-swept chirp        */
    TOUCH_CLICK_STYLE_COUNT,
} touch_click_style_t;

/* Creates the feedback task + queue. Safe to call before audio_source is
 * started — playback is looked up lazily on each event, so touches that
 * land before the audio codec is ready simply produce no sound. */
esp_err_t touch_feedback_init(void);

void touch_feedback_set_enabled(bool enabled);
void touch_feedback_set_style(touch_click_style_t style);

/* Hot-path call from the touch-read callback (runs every LVGL refresh
 * tick) — never blocks, drops the event if the queue is full. */
void touch_feedback_trigger(void);

/* Plays a specific style immediately, regardless of the current
 * enabled/style setting — used for live preview while choosing a style. */
void touch_feedback_preview(touch_click_style_t style);

#ifdef __cplusplus
}
#endif
