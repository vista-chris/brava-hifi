/**
 * @file font14.c
 * @brief 14-segment glyphs, copied from the sketch's getSegment() so the new
 *        firmware renders identically to the shipped unit.
 */

#include "font14.h"

#include <string.h>

static const uint16_t SEG_0 = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
static const uint16_t SEG_1 = SEG14_B | SEG14_C;
static const uint16_t SEG_2 = SEG14_A | SEG14_B | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
static const uint16_t SEG_3 = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_G2;
static const uint16_t SEG_4 = SEG14_B | SEG14_C | SEG14_F | SEG14_G1 | SEG14_G2;
static const uint16_t SEG_5 = SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
static const uint16_t SEG_6 = SEG14_A | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
static const uint16_t SEG_7 = SEG14_A | SEG14_B | SEG14_C;
static const uint16_t SEG_8 = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
static const uint16_t SEG_9 = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;

uint16_t font14_segment(char c)
{
    switch (c) {
    case '0': return SEG_0;
    case '1': return SEG_1;
    case '2': return SEG_2;
    case '3': return SEG_3;
    case '4': return SEG_4;
    case '5': return SEG_5;
    case '6': return SEG_6;
    case '7': return SEG_7;
    case '8': return SEG_8;
    case '9': return SEG_9;
    case 'A': return SEG14_A | SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'B': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_G2 | SEG14_I | SEG14_L;
    case 'C': return SEG14_A | SEG14_D | SEG14_E | SEG14_F;
    case 'D': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_I | SEG14_L;
    case 'E': return SEG14_A | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'F': return SEG14_A | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'G': return SEG14_A | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G2;
    case 'H': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'I': return SEG14_A | SEG14_D | SEG14_I | SEG14_L;
    case 'J': return SEG14_B | SEG14_C | SEG14_D | SEG14_E;
    case 'K': return SEG14_E | SEG14_F | SEG14_G1 | SEG14_J | SEG14_K;
    case 'L': return SEG14_D | SEG14_E | SEG14_F;
    case 'M': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_J;
    case 'N': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_M;
    case 'O': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
    case 'P': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'Q': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_M;
    case 'R': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_K;
    case 'S': return SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'T': return SEG14_A | SEG14_I | SEG14_L;
    case 'U': return SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
    case 'V': return SEG14_E | SEG14_F | SEG14_K | SEG14_J;
    case 'W': return SEG14_C | SEG14_E | SEG14_F | SEG14_K | SEG14_M;
    case 'X': return SEG14_H | SEG14_J | SEG14_K | SEG14_M;
    case 'Y': return SEG14_B | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_L;
    case 'Z': return SEG14_A | SEG14_D | SEG14_J | SEG14_K | SEG14_G1 | SEG14_G2;
    case 'a': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
    case 'b': return SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'c': return SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
    case 'd': return SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
    case 'e': return SEG14_A | SEG14_B | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'f': return SEG14_A | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'g': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'h': return SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'i': return SEG14_D | SEG14_L;
    case 'j': return SEG14_B | SEG14_C | SEG14_D | SEG14_E;
    case 'k': return SEG14_E | SEG14_F | SEG14_G1 | SEG14_J | SEG14_K;
    case 'l': return SEG14_D | SEG14_E | SEG14_F;
    case 'm': return SEG14_C | SEG14_E | SEG14_G1 | SEG14_G2 | SEG14_J;
    case 'n': return SEG14_C | SEG14_E | SEG14_G1 | SEG14_G2;
    case 'o': return SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
    case 'p': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'q': return SEG14_A | SEG14_B | SEG14_C | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'r': return SEG14_E | SEG14_G1 | SEG14_G2;
    case 's': return SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
    case 't': return SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
    case 'u': return SEG14_C | SEG14_D | SEG14_E;
    case 'v': return SEG14_E | SEG14_K | SEG14_J;
    case 'w': return SEG14_C | SEG14_E | SEG14_K | SEG14_M;
    case 'x': return SEG14_H | SEG14_J | SEG14_K | SEG14_M;
    case 'y': return SEG14_B | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_L;
    case 'z': return SEG14_A | SEG14_D | SEG14_J | SEG14_K | SEG14_G1 | SEG14_G2;
    case ' ': return SEG_SPACE;
    case '-': return SEG_DASH;
    default:  return SEG_SPACE;
    }
}

uint8_t font14_build(const char *text, uint16_t *out, uint8_t max)
{
    uint8_t n = 0;
    for (; n < max; n++) {
        char c = (text != NULL && text[n] != '\0') ? text[n] : ' ';
        out[n] = font14_segment(c);
    }
    return n;
}
