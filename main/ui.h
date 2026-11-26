/**
 * @file ui.h
 * @brief Panel ownership and the scroll/blink engine.
 *
 * The sketch spread this across uiState + a dozen animator functions. Here one
 * module owns the 4 digits: callers set a base string (what the panel shows when
 * idle) and then request effects. Only one effect runs at a time, so a station
 * code cannot overwrite a boot scroll.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/** Text shown when no effect is active (typically the volume). */
void ui_set_base(const char *text);

/** Hold @p text for @p ms, then fall back to the base. */
void ui_transient(const char *text, uint32_t ms);

/** Scroll @p text across the panel, one step every @p frame_ms. Ends at base. */
void ui_scroll(const char *text, uint32_t frame_ms);

/** Blink @p text until ui_cancel() or another effect is requested. */
void ui_blink(const char *text, uint32_t frame_ms);

/**
 * Channel-mode intro, as the sketch had it: play the channel's segment
 * animation (@p frames, two masks per frame, drawn on the left two digits)
 * while the current dB value stays on the right, then hold @p name centred for
 * a second, then scroll @p db_text across the panel. Ends at the base; the
 * caller then resumes blinking the channel level.
 */
void ui_channel_intro(const uint16_t (*frames)[2], uint8_t frame_count,
                      const char *name, const char *db_text);

/**
 * Volume feedback, matching the sketch: the dB number is shown immediately
 * while the key is being pressed, and only once it has been quiet for
 * @p settle_ms does the unit slide in ("-20d" then "20dB"), hold, and return.
 * Calling this again restarts the wait, so holding the key never animates.
 * @p db_text is the 4-character right-aligned dB field.
 */
void ui_volume_begin(const char *db_text, uint32_t settle_ms);

/** Drop any effect and repaint the base immediately. */
void ui_cancel(void);

/** True while an effect owns the panel. */
bool ui_busy(void);

/** Advance the animation. Call every ~100 ms from the main loop. */
void ui_tick(void);
