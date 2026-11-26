/**
 * @file display.c
 * @brief HT16K33 driver over the ESP-IDF i2c_master bus.
 *
 * The backpack's RAM is 16 bytes; a 4-digit 14-segment module uses the first 8,
 * two bytes per digit, little-endian.
 */

#include "display.h"

#include <string.h>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "brava_pins.h"
#include "font14.h"

static const char *TAG = "display";

/* HT16K33 command bytes */
#define HT16K33_CMD_OSC_ON      0x21
#define HT16K33_CMD_DISP_ON     0x81   /* blink off */
#define HT16K33_CMD_BRIGHT(lo)  (uint8_t)(0xE0 | ((lo) & 0x0F))

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static bool s_present = false;

static uint16_t s_cached[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
static bool s_force = true;
static uint8_t s_brightness = 0xFF;

/* The IR task and app_main both draw; a recursive mutex keeps a whole
 * command+data transaction atomic without clear() deadlocking on itself. */
static SemaphoreHandle_t s_lock = NULL;

static esp_err_t ht16k33_cmd(uint8_t cmd)
{
    return i2c_master_transmit(s_dev, &cmd, 1, 50);
}

esp_err_t display_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_DISPLAY_SDA,
        .scl_io_num = PIN_DISPLAY_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = HT16K33_I2C_ADDRESS,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev), TAG, "add device");

    s_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (ht16k33_cmd(HT16K33_CMD_OSC_ON) != ESP_OK) {
        ESP_LOGW(TAG, "no HT16K33 at 0x%02X - continuing without a panel", HT16K33_I2C_ADDRESS);
        s_present = false;
        return ESP_OK;
    }

    s_present = true;
    ht16k33_cmd(HT16K33_CMD_DISP_ON);
    display_set_brightness(4);   /* middle of the 0-7 range, matching the sketch's default */
    display_clear();
    ESP_LOGI(TAG, "HT16K33 ready on SDA=%d SCL=%d", PIN_DISPLAY_SDA, PIN_DISPLAY_SCL);
    return ESP_OK;
}

bool display_present(void)
{
    return s_present;
}

void display_force_refresh(void)
{
    s_force = true;
}

void display_set_segments(const uint16_t segments[4])
{
    if (!s_present || segments == NULL || s_lock == NULL) {
        return;
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);

    bool changed = s_force;
    for (int i = 0; i < 4 && !changed; i++) {
        if (s_cached[i] != segments[i]) {
            changed = true;
        }
    }
    if (!changed) {
        xSemaphoreGiveRecursive(s_lock);
        return;
    }

    /* [0x00 pointer][16 data bytes]; only the first 8 carry the four digits. */
    uint8_t buf[17] = {0};
    for (int i = 0; i < 4; i++) {
        s_cached[i] = segments[i];
        buf[1 + i * 2] = (uint8_t)(segments[i] & 0xFF);
        buf[2 + i * 2] = (uint8_t)(segments[i] >> 8);
    }

    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "display write failed: %s", esp_err_to_name(err));
    } else {
        s_force = false;
    }
    xSemaphoreGiveRecursive(s_lock);
}

void display_show_text(const char *text)
{
    uint16_t segs[4];
    font14_build(text, segs, 4);
    display_set_segments(segs);
}

void display_set_brightness(uint8_t level)
{
    if (!s_present || s_lock == NULL) {
        return;
    }
    uint8_t chip_level = (uint8_t)(level * 2);
    if (chip_level > 15) {
        chip_level = 15;
    }

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (s_brightness != chip_level) {
        if (ht16k33_cmd(HT16K33_CMD_BRIGHT(chip_level)) == ESP_OK) {
            s_brightness = chip_level;
            s_force = true;
        }
    }
    xSemaphoreGiveRecursive(s_lock);
}

void display_clear(void)
{
    static const uint16_t blank[4] = {0, 0, 0, 0};
    if (s_present) {
        s_force = true;
    }
    display_set_segments(blank);
}
