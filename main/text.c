/**
 * @file text.c
 * @brief UTF-8 folding for the 4-digit 14-segment panel.
 */

#include "text.h"

#include <string.h>

/** Decode one UTF-8 sequence. Returns the codepoint, or 0 when invalid. */
static uint32_t utf8_decode(const unsigned char *s, size_t avail, size_t *used)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        *used = 1;
        return c;
    }
    int len;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) {
        len = 2;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
        cp = c & 0x07;
    } else {
        *used = 1;
        return 0;
    }
    if (avail < (size_t)len) {
        *used = 1;
        return 0;
    }
    for (int i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *used = 1;
            return 0;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *used = (size_t)len;
    return cp;
}

static char fold_codepoint(uint32_t cp)
{
    switch (cp) {
    case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
        return cp < 0xE0 ? 'A' : 'a';
    case 0xC6: return 'A';
    case 0xE6: return 'a';
    case 0xC7: return 'C';
    case 0xE7: return 'c';
    case 0xC8: case 0xC9: case 0xCA: case 0xCB:
    case 0xE8: case 0xE9: case 0xEA: case 0xEB:
        return cp < 0xE0 ? 'E' : 'e';
    case 0xCC: case 0xCD: case 0xCE: case 0xCF:
    case 0xEC: case 0xED: case 0xEE: case 0xEF:
        return cp < 0xE0 ? 'I' : 'i';
    case 0xD1: return 'N';
    case 0xF1: return 'n';
    case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD8:
    case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF8:
        return cp < 0xE0 ? 'O' : 'o';
    case 0xD9: case 0xDA: case 0xDB: case 0xDC:
    case 0xF9: case 0xFA: case 0xFB: case 0xFC:
        return cp < 0xE0 ? 'U' : 'u';
    case 0xDD: return 'Y';
    case 0xFD: case 0xFF: return 'y';
    case 0xDE: return 'P';
    case 0xFE: return 'p';
    case 0xDF: return 's';
    /* Typographic punctuation the streams love. */
    case 0x2018: case 0x2019: case 0x201B: return '\'';
    case 0x201C: case 0x201D: case 0x201E: return '"';
    case 0x2013: case 0x2014: case 0x2212: return '-';
    case 0x2026: return '.';
    case 0x00A0: return ' ';
    default: return '?';
    }
}

size_t text_to_ascii(const char *src, size_t src_max, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return 0;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return 0;
    }

    size_t out = 0;
    size_t i = 0;
    while (i < src_max && src[i] != '\0' && out + 1 < dst_size) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            /* Keep printable ASCII, collapse control characters to spaces. */
            dst[out++] = (c >= 0x20 && c <= 0x7E) ? (char)c : ' ';
            i++;
            continue;
        }

        size_t used = 0;
        uint32_t cp = utf8_decode((const unsigned char *)src + i, src_max - i, &used);
        char folded = (cp != 0) ? fold_codepoint(cp) : '?';
        dst[out++] = folded;
        i += used;
    }
    dst[out] = '\0';
    return out;
}

void text_to_upper(char *s)
{
    if (s == NULL) {
        return;
    }
    for (; *s != '\0'; s++) {
        if (*s >= 'a' && *s <= 'z') {
            *s = (char)(*s - 'a' + 'A');
        }
    }
}

bool text_plausible(const char *s, size_t max_len)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    size_t len = 0;
    bool has_alnum = false;
    bool has_non_ascii = false;

    while (s[len] != '\0' && len <= max_len) {
        unsigned char c = (unsigned char)s[len];
        if (c < 0x20) {
            return false;   /* control characters: not a name */
        }
        if (c >= 0x80) {
            has_non_ascii = true;
        } else if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            has_alnum = true;
        }
        len++;
    }
    if (len < 2 || len > max_len) {
        return false;
    }
    return has_alnum || has_non_ascii;
}
