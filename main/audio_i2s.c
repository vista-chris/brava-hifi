/**
 * @file audio_i2s.c
 * @brief I2S master output for the ADAU1401 (ESP-IDF esp_driver_i2s).
 */

#include "audio_i2s.h"

#include <inttypes.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "brava_pins.h"

static const char *TAG = "audio_i2s";

/* Underrun reporting. A short write means the DMA asked for samples the decoder
 * could not supply in time - the audible version of that is a click or a gap.
 * Isolated short writes are normal at stream start; a burst of more than ten
 * inside five seconds is a real starvation and is reported to the panel. */
#define UNDERRUN_WINDOW_MS 5000
#define UNDERRUN_BURST     10

static i2s_chan_handle_t s_tx = NULL;
static uint32_t s_rate = 0;
static uint32_t s_short_writes = 0;

/* Written from whichever task owns the audio path, read and cleared by the main
 * loop, so the burst counters and the alarm share one spinlock. */
static portMUX_TYPE s_underrun_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_burst_start_ms = 0;
static uint32_t s_burst_writes = 0;
static bool s_underrun_alarm = false;

static void note_short_write(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    portENTER_CRITICAL(&s_underrun_lock);
    if (s_burst_writes == 0 ||
        (uint32_t)(now - s_burst_start_ms) >= UNDERRUN_WINDOW_MS) {
        s_burst_start_ms = now;
        s_burst_writes = 0;
    }
    s_burst_writes++;
    if (s_burst_writes > UNDERRUN_BURST) {
        s_underrun_alarm = true;
    }
    portEXIT_CRITICAL(&s_underrun_lock);
}

esp_err_t audio_i2s_init(uint32_t sample_rate)
{
    if (s_tx != NULL) {
        return ESP_OK;
    }
    if (sample_rate == 0) {
        sample_rate = 44100;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* Deep DMA: 16 x 1023 frames ~= 370 ms at 44.1 kHz. The radio decodes into
     * this, so shallow buffering turned every network hiccup into an audible
     * cut; 1023 is the driver's per-block maximum. */
    chan_cfg.dma_desc_num = 16;
    chan_cfg.dma_frame_num = 1023;
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s_new_channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "init std mode");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "channel enable");

    s_rate = sample_rate;
    ESP_LOGI(TAG, "I2S master %" PRIu32 " Hz, 16-bit stereo: BCLK=%d WS=%d DOUT=%d",
             sample_rate, PIN_I2S_BCLK, PIN_I2S_WS, PIN_I2S_DOUT);
    return ESP_OK;
}

esp_err_t audio_i2s_set_rate(uint32_t sample_rate)
{
    if (s_tx == NULL || sample_rate == 0 || sample_rate == s_rate) {
        return ESP_OK;
    }

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);

    esp_err_t err = i2s_channel_disable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "disable for reclock failed: %s", esp_err_to_name(err));
        return err;
    }
    err = i2s_channel_reconfig_std_clock(s_tx, &clk_cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "reclocked %" PRIu32 " -> %" PRIu32 " Hz", s_rate, sample_rate);
        s_rate = sample_rate;
    } else {
        ESP_LOGE(TAG, "reclock to %" PRIu32 " failed: %s", sample_rate, esp_err_to_name(err));
    }
    /* Always leave the channel enabled, even if the reclock failed: silence at
     * the old rate beats a dead DSP. */
    esp_err_t re_enable = i2s_channel_enable(s_tx);
    if (re_enable != ESP_OK) {
        ESP_LOGE(TAG, "re-enable failed: %s", esp_err_to_name(re_enable));
    }
    return err;
}

uint32_t audio_i2s_get_rate(void)
{
    return s_rate;
}

size_t audio_i2s_write(const void *data, size_t len)
{
    if (s_tx == NULL || data == NULL || len == 0) {
        return 0;
    }

    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_tx, data, len, &written, pdMS_TO_TICKS(500));
    if (err != ESP_OK) {
        /* This runs in the A2DP data callback: count and move on rather than
         * log per packet, or a stalled stream floods the console. */
        s_short_writes++;
        note_short_write();
        return 0;
    }
    if (written != len) {
        s_short_writes++;
        note_short_write();
    }
    return written;
}

uint32_t audio_i2s_short_writes(void)
{
    return s_short_writes;
}

bool audio_i2s_underrun_alarm(void)
{
    bool flagged;

    portENTER_CRITICAL(&s_underrun_lock);
    flagged = s_underrun_alarm;
    portEXIT_CRITICAL(&s_underrun_lock);
    return flagged;
}

void audio_i2s_clear_underrun_alarm(void)
{
    portENTER_CRITICAL(&s_underrun_lock);
    s_underrun_alarm = false;
    portEXIT_CRITICAL(&s_underrun_lock);
}
