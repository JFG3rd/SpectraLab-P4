#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "bsp/esp32_p4_function_ev_board.h"
#include "sdkconfig.h"
#include "audio_source.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"

static const char *TAG = "audio_i2s";

/* ── ES8311 codec control ────────────────────────────────────────
 *
 * Uses esp_codec_dev's ES8311 driver for CONTROL only (register setup, clock
 * dividers, mic gain, DAC volume/mute); the I2S data path below stays ours.
 * The older espressif/es8311 component only speaks the legacy I2C driver,
 * while BSP 5 owns the board bus with the new i2c_master driver — so the
 * codec now runs on the BSP's bus handle like the touch controller does.
 *
 * (History: a hand-rolled register implementation before either driver
 * mismapped several ES8311 registers and left the ADC path dead.) */

/* esp_codec_dev takes the 8-bit (write) address; Kconfig holds the 7-bit. */
#define ES8311_ADDR_8BIT   ((uint8_t)(CONFIG_AUDIO_SOURCE_ES8311_I2C_ADDR << 1))
#define ES8311_REG_DAC_VOL 0x32   /* DAC volume, 0.5 dB/step, 0xBF = 0 dB */

static const audio_codec_ctrl_if_t *s_codec_ctrl;
static const audio_codec_gpio_if_t *s_codec_gpio;
static const audio_codec_if_t      *s_codec;

/* Same percent -> register curve as the espressif/es8311 driver this
 * replaces, so existing click-volume settings sound the same. */
static int volume_pct_to_reg(int pct)
{
    if (pct <= 0)  return 0;
    if (pct > 100) pct = 100;
    return pct * 256 / 100 - 1;
}

/* ES8311 is the I2S slave: it takes MCLK/BCLK/LRCK from the ESP32-P4 and uses
 * them to clock its ADC/DAC. MCLK = 256 x fs (mclk_div default), matching
 * I2S_MCLK_MULTIPLE_256 on the I2S side. */
static esp_err_t es8311_init_i2s_slave(uint32_t sample_rate)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "board I2C bus not up");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port       = BSP_I2C_NUM,
        .addr       = ES8311_ADDR_8BIT,
        .bus_handle = bus,
    };
    s_codec_ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    s_codec_gpio = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(s_codec_ctrl && s_codec_gpio, ESP_ERR_NO_MEM, TAG,
                        "codec ctrl/gpio interface alloc failed");

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if     = s_codec_ctrl,
        .gpio_if     = s_codec_gpio,
        .codec_mode  = ESP_CODEC_DEV_WORK_MODE_BOTH,   /* mic ADC + speaker DAC */
        .pa_pin      = -1,       /* NS4150B enable is driven by speaker_amp_enable() */
        .master_mode = false,    /* codec is I2S slave */
        .use_mclk    = true,
        .digital_mic = false,    /* analog mic */
    };
    s_codec = es8311_codec_new(&es_cfg);
    ESP_RETURN_ON_FALSE(s_codec != NULL, ESP_FAIL, TAG, "es8311_codec_new failed");

    esp_codec_dev_sample_info_t fs = {
        .sample_rate     = sample_rate,
        .channel         = 2,
        .bits_per_sample = 16,
    };
    ESP_RETURN_ON_FALSE(s_codec->set_fs(s_codec, &fs) == ESP_CODEC_DEV_OK, ESP_FAIL,
                        TAG, "ES8311 set_fs failed");
    ESP_RETURN_ON_FALSE(s_codec->enable(s_codec, true) == ESP_CODEC_DEV_OK, ESP_FAIL,
                        TAG, "ES8311 enable failed");

    /* Default gain 6 dB (lowest practical hardware step) — conservative
     * starting point; the settings screen / AGC raise it as needed. */
    s_codec->set_mic_gain(s_codec, 6.0f);

    /* DAC/speaker-out path, for touch click feedback. Conservative default —
     * the NS4150B amp downstream is rated for a real 3 W speaker. */
    s_codec->set_reg(s_codec, ES8311_REG_DAC_VOL,
                     volume_pct_to_reg(CONFIG_AUDIO_SOURCE_I2S_INITIAL_VOICE_VOLUME));
    s_codec->mute(s_codec, false);

    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "ES8311 ready (I2S slave, %lu Hz, 16-bit)", sample_rate);
    return ESP_OK;
}

/* ── I2S reader task ──────────────────────────────────────────── */

#define READER_FRAMES    CONFIG_AUDIO_SOURCE_DMA_BUF_FRAMES  /* frames per read */

static i2s_chan_handle_t s_rx_chan  = NULL;
static i2s_chan_handle_t s_tx_chan  = NULL;
static audio_data_cb_t  s_data_cb  = NULL;
static void            *s_cb_ctx   = NULL;
static uint32_t         s_rate     = 0;
static bool             s_started  = false;
static TaskHandle_t     s_reader_task;

static void i2s_reader_task(void *arg)
{
    const size_t stereo_bytes = READER_FRAMES * 2 * sizeof(int16_t);
    int16_t *stereo_buf = heap_caps_malloc(stereo_bytes, MALLOC_CAP_INTERNAL);
    int16_t *mono_buf   = heap_caps_malloc(READER_FRAMES * sizeof(int16_t),
                                            MALLOC_CAP_INTERNAL);
    configASSERT(stereo_buf && mono_buf);

    ESP_LOGI(TAG, "reader task started, %d frames/read", READER_FRAMES);

    while (s_started) {
        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(s_rx_chan, stereo_buf, stereo_bytes,
                                          &bytes_read, portMAX_DELAY);
        if (err != ESP_OK || bytes_read == 0) continue;

        /* Extract left channel (mono mic data) from interleaved stereo */
        size_t stereo_frames = bytes_read / (2 * sizeof(int16_t));
        for (size_t i = 0; i < stereo_frames; i++)
            mono_buf[i] = stereo_buf[i * 2];

        s_data_cb(mono_buf, stereo_frames, s_cb_ctx);
    }

    heap_caps_free(stereo_buf);
    heap_caps_free(mono_buf);
    vTaskDelete(NULL);
}

/* The onboard speaker path is ES8311 -> NS4150B Class-D amp -> JST speaker
 * connector; the NS4150B is rated to drive a 4 Ω / 3 W speaker directly, so
 * no external amp is needed. Its shutdown/enable pin is GPIO 53 — separate
 * from the codec, so this is a plain GPIO write, not an I2C register. Driving
 * it low (the reset default) silences the speaker even though the codec's
 * own DAC/mute/volume registers all read back correctly, which is what made
 * the touch-click feature initially appear broken. */
static void speaker_amp_enable(void)
{
    gpio_config_t io_cfg = {
        .pin_bit_mask = 1ULL << CONFIG_AUDIO_SOURCE_SPEAKER_AMP_ENABLE_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_cfg);
    gpio_set_level(CONFIG_AUDIO_SOURCE_SPEAKER_AMP_ENABLE_GPIO, 1);
}

/* ── public init/control ──────────────────────────────────────── */

esp_err_t audio_i2s_init(const audio_source_config_t *cfg,
                          audio_data_cb_t cb, void *cb_ctx)
{
    s_data_cb = cb;
    s_cb_ctx  = cb_ctx;
    s_rate    = cfg->sample_rate;

    /* Init I2C for ES8311 control (BSP may have already done this for touch) */
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "bsp_i2c_init: %s", esp_err_to_name(err));
        return err;
    }

    /* Configure ES8311 codec */
    ESP_RETURN_ON_ERROR(es8311_init_i2s_slave(cfg->sample_rate), TAG, "ES8311 init failed");
    speaker_amp_enable();

    /* Create I2S channel (master mode: ESP32-P4 generates all clocks).
     * Full duplex: RX for mic capture, TX for touch-click playback through
     * the codec's DAC/speaker-out — both share one controller's clocks. */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    /* Without this, once a click's PCM finishes streaming out, the TX DMA
     * buffer still holds its last-written samples and the peripheral keeps
     * repeating them on every subsequent frame — heard as the click looping
     * indefinitely instead of playing once. This makes I2S emit silence
     * automatically whenever there is no new data to send. */
    chan_cfg.auto_clear_after_cb = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan),
                        TAG, "i2s_new_channel failed");

    /* Standard I2S mode configuration */
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(cfg->sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                         I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = CONFIG_AUDIO_SOURCE_I2S_MCLK_GPIO,
            .bclk = CONFIG_AUDIO_SOURCE_I2S_BCLK_GPIO,
            .ws   = CONFIG_AUDIO_SOURCE_I2S_WS_GPIO,
            .dout = CONFIG_AUDIO_SOURCE_I2S_DOUT_GPIO,
            .din  = CONFIG_AUDIO_SOURCE_I2S_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    /* Ensure MCLK = 256 × fs (overrides macro default in case it differs) */
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg),
                        TAG, "i2s_channel_init_std_mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg),
                        TAG, "i2s_channel_init_std_mode (tx) failed");

    ESP_LOGI(TAG, "I2S channel ready: %lu Hz, GPIO MCLK=%d BCLK=%d WS=%d DIN=%d DOUT=%d",
             cfg->sample_rate,
             CONFIG_AUDIO_SOURCE_I2S_MCLK_GPIO,
             CONFIG_AUDIO_SOURCE_I2S_BCLK_GPIO,
             CONFIG_AUDIO_SOURCE_I2S_WS_GPIO,
             CONFIG_AUDIO_SOURCE_I2S_DIN_GPIO,
             CONFIG_AUDIO_SOURCE_I2S_DOUT_GPIO);
    return ESP_OK;
}

esp_err_t audio_i2s_start(void)
{
    ESP_RETURN_ON_FALSE(s_rx_chan != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "enable failed");
    if (s_tx_chan) i2s_channel_enable(s_tx_chan);

    s_started = true;
    BaseType_t rc = xTaskCreatePinnedToCore(
        i2s_reader_task, "i2s_reader",
        CONFIG_AUDIO_SOURCE_READER_TASK_STACK,
        NULL,
        CONFIG_AUDIO_SOURCE_READER_TASK_PRIORITY,
        &s_reader_task,
        CONFIG_AUDIO_SOURCE_READER_TASK_CORE);

    ESP_RETURN_ON_FALSE(rc == pdPASS, ESP_FAIL, TAG, "reader task create failed");
    return ESP_OK;
}

esp_err_t audio_i2s_stop(void)
{
    /* RX only — the TX (playback) channel stays enabled independent of
     * capture, so touch clicks keep working while switched to a USB mic. */
    s_started = false;
    if (s_rx_chan) i2s_channel_disable(s_rx_chan);
    vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

uint32_t audio_i2s_get_sample_rate(void) { return s_rate; }
bool     audio_i2s_is_connected(void)    { return s_rx_chan != NULL; }

esp_err_t audio_i2s_set_speaker_volume(int volume_pct)
{
    ESP_RETURN_ON_FALSE(s_codec != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    return s_codec->set_reg(s_codec, ES8311_REG_DAC_VOL, volume_pct_to_reg(volume_pct))
               == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t audio_i2s_set_mic_gain_db(int gain_db)
{
    ESP_RETURN_ON_FALSE(s_codec != NULL, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    /* The PGA has 6 dB steps 0..42; the driver rounds down to a step, which
     * matches the old enum mapping for every value the UI and AGC send.
     * Out-of-range values keep the old fallback of 36 dB. */
    if (gain_db < 0 || gain_db > 42 || gain_db % 6) gain_db = 36;
    return s_codec->set_mic_gain(s_codec, (float)gain_db) == ESP_CODEC_DEV_OK
               ? ESP_OK : ESP_FAIL;
}

bool audio_i2s_playback_ready(void) { return s_tx_chan != NULL; }

esp_err_t audio_i2s_write_pcm(const int16_t *mono, size_t frames, TickType_t timeout)
{
    ESP_RETURN_ON_FALSE(s_tx_chan != NULL, ESP_ERR_INVALID_STATE, TAG, "tx not initialized");

    /* Interleave mono samples into stereo (duplicate L/R) — mirror of the
     * de-interleave the reader task does on capture. Frames are small
     * (touch-click clips), so a stack buffer is fine. */
    int16_t stereo_buf[128];
    size_t remaining = frames;
    const int16_t *src = mono;

    while (remaining > 0) {
        size_t chunk = remaining < (sizeof(stereo_buf) / (2 * sizeof(int16_t)))
                       ? remaining : (sizeof(stereo_buf) / (2 * sizeof(int16_t)));
        for (size_t i = 0; i < chunk; i++) {
            stereo_buf[i * 2]     = src[i];
            stereo_buf[i * 2 + 1] = src[i];
        }
        size_t bytes_written = 0;
        esp_err_t err = i2s_channel_write(s_tx_chan, stereo_buf,
                                          chunk * 2 * sizeof(int16_t),
                                          &bytes_written, timeout);
        if (err != ESP_OK) return err;
        src       += chunk;
        remaining -= chunk;
    }
    return ESP_OK;
}

void audio_i2s_deinit(void)
{
    audio_i2s_stop();
    if (s_rx_chan) {
        i2s_del_channel(s_rx_chan);
        s_rx_chan = NULL;
    }
    if (s_tx_chan) {
        i2s_channel_disable(s_tx_chan);
        i2s_del_channel(s_tx_chan);
        s_tx_chan = NULL;
    }
    if (s_codec) {
        s_codec->close(s_codec);
        audio_codec_delete_codec_if(s_codec);
        s_codec = NULL;
    }
    if (s_codec_ctrl) { audio_codec_delete_ctrl_if(s_codec_ctrl); s_codec_ctrl = NULL; }
    if (s_codec_gpio) { audio_codec_delete_gpio_if(s_codec_gpio); s_codec_gpio = NULL; }
}
