/**
 * @file pgmspace.h
 * @brief AVR-style flash access shims for ESP32-S31.
 *
 * The Helix tables are declared PROGMEM and read through pgm_read_*. On this
 * chip the flash is mapped into the address space, so these are plain loads;
 * PROGMEM expands to nothing.
 */
#pragma once

#include <stdint.h>

#ifndef PROGMEM
#define PROGMEM
#endif

#define pgm_read_byte(addr) (*(const uint8_t *)(addr))
#define pgm_read_word(addr) (*(const uint16_t *)(addr))
#define pgm_read_dword(addr) (*(const uint32_t *)(addr))
#define pgm_read_ptr(addr) (*(void *const *)(addr))
#define memcpy_P memcpy
