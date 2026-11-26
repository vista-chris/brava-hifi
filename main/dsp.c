/**
 * @file dsp.c
 * @brief ADAU1401 parameter writes.
 */

#include "dsp.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"

#include "brava_pins.h"
#include "settings.h"

static const char *TAG = "dsp";

/* Q5.23 fixed point: 1 sign + 4 integer + 23 fractional bits. The taper tops out
 * at 1.0, so nothing can overflow the +-16 range. */
#define DSP_FIXED_SCALE 8388608.0f

/* 1 dB per step, unity at step 60 - copied from the sketch's gainTable[] so the
 * DSP receives byte-identical gains. */
static const float k_gain_table[BRAVA_MAX_VOLUME + 1] = {
    0.000000f, 0.001122f, 0.001259f, 0.001413f, 0.001585f, 0.001778f,
    0.001995f, 0.002239f, 0.002512f, 0.002818f, 0.003162f, 0.003548f,
    0.003981f, 0.004467f, 0.005012f, 0.005623f, 0.006310f, 0.007079f,
    0.007943f, 0.008913f, 0.010000f, 0.011220f, 0.012589f, 0.014125f,
    0.015849f, 0.017783f, 0.019953f, 0.022387f, 0.025119f, 0.028184f,
    0.031623f, 0.035481f, 0.039811f, 0.044668f, 0.050119f, 0.056234f,
    0.063096f, 0.070795f, 0.079433f, 0.089125f, 0.100000f, 0.112202f,
    0.125893f, 0.141254f, 0.158489f, 0.177828f, 0.199526f, 0.223872f,
    0.251189f, 0.281838f, 0.316228f, 0.354813f, 0.398107f, 0.446684f,
    0.501187f, 0.562341f, 0.630957f, 0.707946f, 0.794328f, 0.891251f,
    1.000000f,
};

/**
 * Preset order follows the array in the sketch, which is also the order the
 * SOUND key cycles through. Note this is NOT the SoundMode enum order and not
 * the table in the README: index 3 is PARTY and index 4 is SURROUND here,
 * because that is what the shipped code actually applies.
 */
typedef struct {
    uint8_t mux;
    uint8_t trim[4];   /* front, surround, center, sub; 0xFF = user value */
    const char *code;  /* 4 characters for the panel */
    const char *name;  /* what the scroll animation shows */
} dsp_preset_t;

static const dsp_preset_t k_presets[BRAVA_NUM_SOUND_MODES] = {
    {0, {DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER}, "HIFI", "HIFI"},
    {1, {DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER}, "dTS", "DTS"},
    {1, {DSP_PRESET_TRIM_USER, DSP_PRESET_TRIM_USER, 50, DSP_PRESET_TRIM_USER}, "MUS", "MUSIC"},
    {1, {DSP_PRESET_TRIM_USER, 50, DSP_PRESET_TRIM_USER, 60}, "PRTY", "PARTY"},
    {1, {50, 60, 50, 50}, "SURR", "SURROUND"},
    {1, {60, 60, 60, 50}, "MOVI", "MOVIE"},
    {0, {DSP_PRESET_TRIM_USER, 50, 60, 50}, "VOCL", "VOCAL"},
};

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static bool s_ok = false;

/* Mirror of what the DSP was last told, so a restore cannot half-apply. */
static uint8_t s_applied_trims[4] = {0, 0, 0, 0};
static uint8_t s_applied_mode = 0;

static int clamp_step(int step)
{
    if (step < BRAVA_MIN_VOLUME) {
        return BRAVA_MIN_VOLUME;
    }
    if (step > BRAVA_MAX_VOLUME) {
        return BRAVA_MAX_VOLUME;
    }
    return step;
}

static int32_t to_fixed(float value)
{
    return (int32_t)(value * DSP_FIXED_SCALE);
}

/** One parameter write: [addr_hi][addr_lo][b0][b1][b2][b3]. */
static esp_err_t dsp_write_raw(uint16_t address, int32_t value)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t buf[6] = {
        (uint8_t)(address >> 8),
        (uint8_t)(address & 0xFF),
        (uint8_t)(value >> 24),
        (uint8_t)(value >> 16),
        (uint8_t)(value >> 8),
        (uint8_t)(value & 0xFF),
    };

    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write 0x%04X failed: %s", address, esp_err_to_name(err));
        s_ok = false;
    }
    return err;
}

esp_err_t dsp_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    /* Write-protect high: this is the level the sketch uses while it is writing
     * parameters. OTA will pull it low to freeze the DSP (Phase 5). */
    gpio_config_t wp = {
        .pin_bit_mask = 1ULL << PIN_DSP_WP,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&wp), TAG, "WP gpio");
    gpio_set_level(PIN_DSP_WP, 1);

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_DSP_SDA,
        .scl_io_num = PIN_DSP_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DSP_I2C_ADDRESS,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev), TAG, "add device");

    esp_err_t err = i2c_master_probe(s_bus, DSP_I2C_ADDRESS, 50);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADAU1401 did not answer at 0x%02X (%s)", DSP_I2C_ADDRESS,
                 esp_err_to_name(err));
        s_ok = false;
        return ESP_OK;   /* keep booting: the panel should still come up */
    }

    s_ok = true;
    ESP_LOGI(TAG, "ADAU1401 present on SDA=%d SCL=%d", PIN_DSP_SDA, PIN_DSP_SCL);
    return ESP_OK;
}

bool dsp_ok(void)
{
    return s_ok;
}

bool dsp_recover(void)
{
    if (s_bus == NULL) {
        return false;
    }
    /* The sketch bit-banged nine clocks to free a slave holding SDA low; the
     * driver's bus reset does the same job for the peripheral. */
    esp_err_t err = i2c_master_bus_reset(s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bus reset: %s", esp_err_to_name(err));
    }
    err = i2c_master_probe(s_bus, DSP_I2C_ADDRESS, 50);
    s_ok = (err == ESP_OK);
    if (s_ok) {
        ESP_LOGI(TAG, "I2C recovered, ADAU1401 answering again");
    } else {
        ESP_LOGE(TAG, "ADAU1401 still absent: %s", esp_err_to_name(err));
    }
    return s_ok;
}

esp_err_t dsp_write_gain(uint16_t register_address, int step)
{
    step = clamp_step(step);
    return dsp_write_raw(register_address, to_fixed(k_gain_table[step]));
}

esp_err_t dsp_write_mux(uint16_t register_address, int index)
{
    /* StMuxSwSlew's index is a plain integer, not Q5.23. */
    return dsp_write_raw(register_address, (int32_t)index);
}

bool dsp_apply_sound_mode(uint8_t mode_index, const uint8_t user_trims[4])
{
    if (mode_index >= BRAVA_NUM_SOUND_MODES) {
        return false;
    }
    const dsp_preset_t *preset = &k_presets[mode_index];
    static const uint16_t regs[4] = {
        DSP_ADDR_FRONT, DSP_ADDR_SURROUND, DSP_ADDR_CENTER, DSP_ADDR_SUB,
    };

    bool ok = true;
    for (int i = 0; i < 4; i++) {
        uint8_t step = (preset->trim[i] == DSP_PRESET_TRIM_USER) ? user_trims[i]
                                                                 : preset->trim[i];
        ok = (dsp_write_gain(regs[i], step) == ESP_OK) && ok;
        s_applied_trims[i] = step;
    }
    ok = (dsp_write_mux(DSP_ADDR_MUX, preset->mux) == ESP_OK) && ok;
    s_applied_mode = mode_index;

    if (!ok) {
        ESP_LOGE(TAG, "sound mode %u applied incompletely", mode_index);
    }
    return ok;
}

esp_err_t dsp_set_master(int step, bool muted)
{
    return dsp_write_gain(DSP_ADDR_MASTER, muted ? 0 : step);
}

bool dsp_restore(int master_step, bool muted, uint8_t mode_index, const uint8_t user_trims[4])
{
    if (!s_ok) {
        return false;
    }
    /* Routing and trims first, master last - the gain that unmutes the path is
     * written only once the mode is in place. */
    if (!dsp_apply_sound_mode(mode_index, user_trims)) {
        ESP_LOGE(TAG, "DSP state restore incomplete");
        return false;
    }
    if (dsp_set_master(master_step, muted) != ESP_OK) {
        return false;
    }
    ESP_LOGI(TAG, "DSP state restored (mode %u, trims %u/%u/%u/%u, master %d%s)",
             mode_index, s_applied_trims[0], s_applied_trims[1], s_applied_trims[2],
             s_applied_trims[3], master_step, muted ? ", muted" : "");
    return true;
}

const char *dsp_sound_mode_code(uint8_t mode_index)
{
    if (mode_index >= BRAVA_NUM_SOUND_MODES) {
        return "----";
    }
    return k_presets[mode_index].code;
}

const char *dsp_sound_mode_name(uint8_t mode_index)
{
    if (mode_index >= BRAVA_NUM_SOUND_MODES) {
        return "----";
    }
    return k_presets[mode_index].name;
}

uint8_t dsp_sound_mode_mux(uint8_t mode_index)
{
    if (mode_index >= BRAVA_NUM_SOUND_MODES) {
        return 0;
    }
    return k_presets[mode_index].mux;
}
