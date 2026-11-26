/**
 * @file font14.h
 * @brief 4-digit 14-segment font, ported verbatim from the Arduino sketch's
 *        SEG14_* / SEG_* tables and getSegment().
 */
#pragma once

#include <stdint.h>

/* Segment bit order of the HT16K33 backpack, exactly as the working build had it. */
#define SEG14_A   0x0001
#define SEG14_B   0x0002
#define SEG14_C   0x0004
#define SEG14_D   0x0008
#define SEG14_E   0x0010
#define SEG14_F   0x0020
#define SEG14_G1  0x0040
#define SEG14_G2  0x0080
#define SEG14_H   0x0100
#define SEG14_I   0x0200
#define SEG14_J   0x0400
#define SEG14_K   0x0800
#define SEG14_L   0x1000
#define SEG14_M   0x2000

#define SEG_SPACE 0x0000
#define SEG_DASH  (SEG14_G1 | SEG14_G2)

/** Bitmask for one character; 0 when the character has no glyph. */
uint16_t font14_segment(char c);

/** Convert up to @p max chars of @p text, left-aligned, padding with spaces. */
uint8_t font14_build(const char *text, uint16_t *out, uint8_t max);
