/**
 * @file display.h
 * @brief HT16K33 4-digit 14-segment backpack (I2C 0x70), replacing
 *        Adafruit_LED_Backpack / Adafruit_GFX.
 *
 * Keeps the sketch's behaviour: 4 characters, 0-7 brightness levels doubled to
 * the chip's 0-15, and a segment cache so a static display costs no I2C traffic.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** Bring up the display bus on I2C_NUM_1 and initialise the backpack. */
esp_err_t display_init(void);

/** False when the backpack did not answer at init (or was never created). */
bool display_present(void);

/** Write exactly 4 segment bitmasks. No-op when unchanged. */
void display_set_segments(const uint16_t segments[4]);

/** Render up to 4 characters, left-aligned and space-padded. */
void display_show_text(const char *text);

/** Brightness 0-7, as stored in NVS by the Arduino build. */
void display_set_brightness(uint8_t level);

/** Blank the panel. */
void display_clear(void);

/** Force the next set_segments() to reach the chip (after sleep or clear). */
void display_force_refresh(void);
