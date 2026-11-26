/**
 * @file Arduino.h
 * @brief Minimal stand-in for the Arduino core header, needed only because the
 *        ESP8266Audio fork of Helix includes <Arduino.h> and <pgmspace.h>.
 *
 * On ESP32-S31 everything is memory-mapped, so PROGMEM is a no-op and the
 * pgm_read_* helpers are ordinary loads. Nothing here is Arduino-specific.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
