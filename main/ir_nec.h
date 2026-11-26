/**
 * @file ir_nec.h
 * @brief NEC infrared receiver on RMT, replacing the IRremote library.
 *
 * Delivers decoded (address, command, repeat) events for the BRAVA remote
 * (address 0x40). Repeat frames are resolved against the last full frame, which
 * is how the sketch's IRremote repeat flag behaved.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef void (*ir_nec_cb_t)(uint8_t address, uint8_t command, bool repeat);

/** Start receiving on PIN_IR_RX. The callback runs in the IR task context. */
esp_err_t ir_nec_start(ir_nec_cb_t cb);

/** How many frames (including repeats) have been decoded since boot. */
uint32_t ir_nec_frame_count(void);
