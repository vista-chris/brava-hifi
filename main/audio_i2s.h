/**
 * @file audio_i2s.h
 * @brief I2S transmitter feeding the ADAU1401 SigmaDSP.
 *
 * Replaces the Arduino core's ESP_I2S class. STD mode, 16-bit stereo, ESP32-S31
 * as master, with the clock reconfigurable when the A2DP source changes rate.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/** Create the I2S TX channel and start it at @p sample_rate. */
esp_err_t audio_i2s_init(uint32_t sample_rate);

/** Reclock the running channel (44.1 kHz <-> 48 kHz). No-op when unchanged. */
esp_err_t audio_i2s_set_rate(uint32_t sample_rate);

/** Current sample rate, or 0 before init. */
uint32_t audio_i2s_get_rate(void);

/** Blocking write of interleaved stereo PCM. Returns bytes accepted. */
size_t audio_i2s_write(const void *data, size_t len);

/** Count of writes that did not complete (underrun / timeout / no channel). */
uint32_t audio_i2s_short_writes(void);

/**
 * True when more than ten short writes landed inside a five-second window, i.e.
 * the transmitter is being starved rather than merely starting up. The flag
 * stays set until audio_i2s_clear_underrun_alarm() consumes it.
 */
bool audio_i2s_underrun_alarm(void);

/** Clear the underrun flag after the caller has shown it. */
void audio_i2s_clear_underrun_alarm(void);
