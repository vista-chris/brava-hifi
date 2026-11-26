/**
 * @file dsp.h
 * @brief ADAU1401 SigmaDSP parameter writes over I2C.
 *
 * Replaces the sketch's Wire-based writeDSPRegister()/setGainParameter()/
 * setMuxParameter()/applySoundModeToDspChecked().
 *
 * NOTE: the shipped sketch writes parameter RAM directly (a 6-byte I2C frame:
 * 16-bit address + 32-bit big-endian value). The README documents a safeload
 * path with read-back verification and a probe, but no such code exists in
 * brava-hifi2.ino - so this port reproduces the direct write that is known to
 * work on the hardware, and leaves safeload as a documented option.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Parameter-RAM cells of the exported SigmaStudio design. */
#define DSP_ADDR_MASTER    0x0000
#define DSP_ADDR_SUB       0x0001
#define DSP_ADDR_CENTER    0x0002
#define DSP_ADDR_SURROUND  0x0003
#define DSP_ADDR_FRONT     0x0004   /* front L/R pair */
#define DSP_ADDR_MUX       0x00C7   /* sound-mode selector (was 0x00BA in the README) */

#define DSP_PRESET_TRIM_USER 0xFF

/** Open the DSP bus, drive write-protect to "writable" and probe 0x34. */
esp_err_t dsp_init(void);

/** False once a write has failed; recovered only by a successful probe/restore. */
bool dsp_ok(void);

/** Reset the I2C bus and re-probe. True when the DSP answers again. */
bool dsp_recover(void);

/** Write one gain cell in volume steps (0..60). */
esp_err_t dsp_write_gain(uint16_t register_address, int step);

/** Write the sound-mode multiplexer index. */
esp_err_t dsp_write_mux(uint16_t register_address, int index);

/**
 * Apply a sound-mode preset: the four channel trims (preset or user value) then
 * the mux, mirroring the sketch's ordering (routing before master volume).
 */
bool dsp_apply_sound_mode(uint8_t mode_index, const uint8_t user_trims[4]);

/** Master volume, taking mute into account (mute -> step 0). */
esp_err_t dsp_set_master(int step, bool muted);

/** Re-push the whole state: mode + trims, then master volume last. */
bool dsp_restore(int master_step, bool muted, uint8_t mode_index, const uint8_t user_trims[4]);

/** Four-character panel code for a sound mode ("HIFI", "dTS", ...). */
const char *dsp_sound_mode_code(uint8_t mode_index);

/** Full preset name, for the scroll animation ("SURROUND", "MUSIC", ...). */
const char *dsp_sound_mode_name(uint8_t mode_index);

/** Mux index of a preset (for logging/serial info in later phases). */
uint8_t dsp_sound_mode_mux(uint8_t mode_index);
