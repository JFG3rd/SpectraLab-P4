#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_check.h"
#include "sdkconfig.h"
#include "touch_feedback.h"
#include "click_tones.h"
#include "audio_source.h"

static const char *TAG = "touch_fb";

typedef struct {
    touch_click_style_t style;
    bool                forced; /* preview: play regardless of s_enabled */
} fb_event_t;

static QueueHandle_t         s_evt_q   = NULL;
static volatile bool         s_enabled = true;
static volatile touch_click_style_t s_style = TOUCH_CLICK_STYLE_CLASSIC;

static void feedback_task(void *arg)
{
    fb_event_t evt;
    while (1) {
        if (xQueueReceive(s_evt_q, &evt, portMAX_DELAY) != pdTRUE) continue;
        if (!evt.forced && !s_enabled) continue;
        if (!audio_source_playback_ready()) continue;
        if (evt.style >= TOUCH_CLICK_STYLE_COUNT) continue;

        const click_tone_t *tone = &click_tones[evt.style];
        esp_err_t err = audio_source_play_pcm(tone->samples, tone->frames);
        if (err != ESP_OK)
            ESP_LOGW(TAG, "click playback failed: %s", esp_err_to_name(err));
    }
}

esp_err_t touch_feedback_init(void)
{
    s_evt_q = xQueueCreate(CONFIG_TOUCH_FEEDBACK_QUEUE_DEPTH, sizeof(fb_event_t));
    ESP_RETURN_ON_FALSE(s_evt_q != NULL, ESP_ERR_NO_MEM, TAG, "queue create failed");

    BaseType_t rc = xTaskCreatePinnedToCore(
        feedback_task, "touch_fb",
        CONFIG_TOUCH_FEEDBACK_TASK_STACK,
        NULL,
        CONFIG_TOUCH_FEEDBACK_TASK_PRIORITY,
        NULL,
        CONFIG_TOUCH_FEEDBACK_TASK_CORE);
    ESP_RETURN_ON_FALSE(rc == pdPASS, ESP_FAIL, TAG, "task create failed");

    return ESP_OK;
}

void touch_feedback_set_enabled(bool enabled) { s_enabled = enabled; }
void touch_feedback_set_style(touch_click_style_t style)
{
    if (style < TOUCH_CLICK_STYLE_COUNT) s_style = style;
}

void touch_feedback_trigger(void)
{
    if (!s_evt_q) return;
    fb_event_t evt = { .style = s_style, .forced = false };
    xQueueSend(s_evt_q, &evt, 0); /* zero timeout — drop rather than block */
}

void touch_feedback_preview(touch_click_style_t style)
{
    if (!s_evt_q || style >= TOUCH_CLICK_STYLE_COUNT) return;
    fb_event_t evt = { .style = style, .forced = true };
    xQueueSend(s_evt_q, &evt, 0);
}
