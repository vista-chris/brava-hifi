/**
 * @file text.h
 * @brief UTF-8 to panel-ASCII sanitising, replacing the sketch's
 *        foldCodePoint()/sanitizeToAscii()/isPlausibleText().
 *
 * The 14-segment font only knows ASCII, so peer names and stream titles have to
 * be folded first; otherwise a title with an accent renders as blanks.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/**
 * Copy @p src into @p dst, folding common Latin-1/Latin Extended characters to
 * their ASCII equivalents and replacing anything else with '?'. Always
 * NUL-terminates. Returns the number of characters written (excluding NUL).
 */
size_t text_to_ascii(const char *src, size_t src_max, char *dst, size_t dst_size);

/** True when @p s looks like a real name: non-empty, in range, printable. */
bool text_plausible(const char *s, size_t max_len);

/** Uppercase ASCII in place (metadata is always shown in capitals). */
void text_to_upper(char *s);
