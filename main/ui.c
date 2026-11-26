/**
 * @file ui.c
 * @brief Panel effects: static, transient, scroll, blink.
 *
 * Scroll geometry is the sketch's: the window starts four characters off to the
 * left (SCROLL_START_OFFSET = -4) and advances one character per frame until it
 * has passed the end of the text, so an N-character string takes N+5 frames.
 */

#include "ui.h"

#include <string.h>

#include "display.h"
#include "esp_timer.h"
#include "font14.h"

#define UI_TEXT_MAX     96
#define UI_BASE_MAX     16
#define SCROLL_START    (-4)
#define UI_WIDTH        4

typedef enum {
    UI_MODE_BASE = 0,
    UI_MODE_TRANSIENT,
    UI_MODE_SCROLL,
    UI_MODE_BLINK,
    UI_MODE_VOLUME_UNIT,
    UI_MODE_CHANNEL,
} ui_mode_t;

/* The sketch's volume-unit timings. */
#define VOLUME_UNIT_SLIDE_MS   120
#define VOLUME_UNIT_HOLD_MS    1000

/* Channel intro, matching the sketch: 100 ms animation frames, the channel
 * name held for a second, then the dB text scrolled at SCROLL_DELAY_CHANNEL. */
#define CHANNEL_FRAME_MS       100
#define CHANNEL_NAME_MS        1000
#define CHANNEL_SCROLL_MS      160

static char s_base[UI_BASE_MAX] = {0};
static char s_effect[UI_TEXT_MAX] = {0};
static ui_mode_t s_mode = UI_MODE_BASE;
static uint32_t s_frame_ms = 200;
static uint32_t s_next_frame = 0;
static uint32_t s_until = 0;
static int s_step = SCROLL_START;
static bool s_blink_on = true;
static uint8_t s_unit_stage = 0;   /* 0 = number, 1 = "-20d", 2 = "20dB" */

/* Channel intro state: the animation frames, then the centred name, then the
 * dB text (kept in s_effect so the existing scroll window can paint it). */
static const uint16_t (*s_chan_frames)[2] = NULL;
static uint8_t s_chan_frame_count = 0;
static uint8_t s_chan_frame = 0;
static uint8_t s_chan_stage = 0;   /* 0 frames, 1 name, 2 dB scroll */
static char s_chan_name[8] = {0};

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* --- volume unit strip ------------------------------------------------------ */

/*
 * The sketch built a six-cell strip and slid a four-cell window across it:
 *
 *   [0] blank   [1..3] the number   [4] 'd'   [5] 'B'
 *
 * Frame 1 shows cells 1..4 ("-20d"), frame 2 shows cells 2..5 ("20dB").
 * Our dB field is four right-aligned characters whose first cell is a space, so
 * cells 1..3 are db_text[1..3].
 */
static uint8_t s_unit_strip[6];

static void build_unit_strip(const char *db_text)
{
    s_unit_strip[0] = ' ';
    s_unit_strip[1] = (uint8_t)db_text[1];
    s_unit_strip[2] = (uint8_t)db_text[2];
    s_unit_strip[3] = (uint8_t)db_text[3];
    s_unit_strip[4] = 'd';
    s_unit_strip[5] = 'B';
}

static void paint_cells(const uint8_t *cells, int count)
{
    uint16_t segs[UI_WIDTH] = {0, 0, 0, 0};
    for (int j = 0; j < UI_WIDTH && j < count; j++) {
        segs[j] = font14_segment((char)cells[j]);
    }
    display_set_segments(segs);
}

static void paint_window(const char *text, int start)
{
    uint16_t segs[UI_WIDTH] = {0, 0, 0, 0};
    int len = (int)strlen(text);
    if (len > UI_TEXT_MAX) {
        len = UI_TEXT_MAX;
    }
    for (int j = 0; j < UI_WIDTH; j++) {
        int idx = start + j;
        if (idx >= 0 && idx < len) {
            segs[j] = font14_segment(text[idx]);
        }
    }
    display_set_segments(segs);
}

static void paint_base(void)
{
    paint_window(s_base, 0);
}

/* Channel names are two characters, centred on the middle two digits exactly as
 * the sketch's startChannelIntro() painted them. */
static void paint_channel_name(void)
{
    uint16_t segs[UI_WIDTH] = {0, 0, 0, 0};
    size_t len = strlen(s_chan_name);
    if (len > 2) {
        len = 2;
    }
    for (size_t i = 0; i < len; i++) {
        segs[1 + i] = font14_segment(s_chan_name[i]);
    }
    display_set_segments(segs);
}

/* The animation only fills the left two digits; the dB value stays visible on
 * the right, which is what the sketch's updateDisplay(frame, 2, 0) did. */
static void paint_channel_frame(uint8_t frame)
{
    size_t db_len = strlen(s_effect);
    uint16_t segs[UI_WIDTH] = {
        s_chan_frames[frame][0],
        s_chan_frames[frame][1],
        (db_len > 2) ? font14_segment(s_effect[2]) : 0,
        (db_len > 3) ? font14_segment(s_effect[3]) : 0,
    };
    display_set_segments(segs);
}

void ui_set_base(const char *text)
{
    if (text == NULL) {
        return;
    }
    strncpy(s_base, text, sizeof(s_base) - 1);
    s_base[sizeof(s_base) - 1] = '\0';
    if (s_mode == UI_MODE_BASE) {
        paint_base();
    }
}

void ui_transient(const char *text, uint32_t ms)
{
    if (text == NULL) {
        return;
    }
    strncpy(s_effect, text, sizeof(s_effect) - 1);
    s_effect[sizeof(s_effect) - 1] = '\0';
    s_mode = UI_MODE_TRANSIENT;
    s_until = now_ms() + ms;
    paint_window(s_effect, 0);
}

void ui_scroll(const char *text, uint32_t frame_ms)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    strncpy(s_effect, text, sizeof(s_effect) - 1);
    s_effect[sizeof(s_effect) - 1] = '\0';
    s_mode = UI_MODE_SCROLL;
    s_frame_ms = frame_ms;
    s_step = SCROLL_START;
    s_next_frame = now_ms();
}

void ui_blink(const char *text, uint32_t frame_ms)
{
    if (text == NULL) {
        return;
    }
    strncpy(s_effect, text, sizeof(s_effect) - 1);
    s_effect[sizeof(s_effect) - 1] = '\0';
    s_mode = UI_MODE_BLINK;
    s_frame_ms = frame_ms;
    s_blink_on = true;
    s_next_frame = now_ms() + frame_ms;
    paint_window(s_effect, 0);
}

void ui_channel_intro(const uint16_t (*frames)[2], uint8_t frame_count,
                      const char *name, const char *db_text)
{
    if (frames == NULL || frame_count == 0 || name == NULL || db_text == NULL ||
        db_text[0] == '\0') {
        return;
    }

    strncpy(s_chan_name, name, sizeof(s_chan_name) - 1);
    s_chan_name[sizeof(s_chan_name) - 1] = '\0';
    strncpy(s_effect, db_text, sizeof(s_effect) - 1);
    s_effect[sizeof(s_effect) - 1] = '\0';

    s_mode = UI_MODE_CHANNEL;
    s_chan_frames = frames;
    s_chan_frame_count = frame_count;
    s_chan_frame = 0;
    s_chan_stage = 0;
    s_next_frame = now_ms() + CHANNEL_FRAME_MS;
    paint_window(s_effect, 0);   /* the dB value sits on the right */
}

void ui_volume_begin(const char *db_text, uint32_t settle_ms)
{
    if (db_text == NULL) {
        return;
    }

    build_unit_strip(db_text);
    strncpy(s_effect, db_text, sizeof(s_effect) - 1);
    s_effect[sizeof(s_effect) - 1] = '\0';

    s_mode = UI_MODE_VOLUME_UNIT;
    s_unit_stage = 0;
    s_next_frame = now_ms() + settle_ms;
    paint_window(db_text, 0);   /* the number, exactly as showVolume() did */
}

void ui_cancel(void)
{
    s_mode = UI_MODE_BASE;
    paint_base();
}

bool ui_busy(void)
{
    return s_mode != UI_MODE_BASE;
}

void ui_tick(void)
{
    uint32_t now = now_ms();

    switch (s_mode) {
    case UI_MODE_BASE:
        break;

    case UI_MODE_TRANSIENT:
        if ((int32_t)(now - s_until) >= 0) {
            s_mode = UI_MODE_BASE;
            paint_base();
        }
        break;

    case UI_MODE_SCROLL:
        if ((int32_t)(now - s_next_frame) >= 0) {
            s_next_frame = now + s_frame_ms;
            paint_window(s_effect, s_step);
            s_step++;
            if (s_step > (int)strlen(s_effect)) {
                s_mode = UI_MODE_BASE;
                paint_base();
            }
        }
        break;

    case UI_MODE_BLINK:
        if ((int32_t)(now - s_next_frame) >= 0) {
            s_next_frame = now + s_frame_ms;
            s_blink_on = !s_blink_on;
            if (s_blink_on) {
                paint_window(s_effect, 0);
            } else {
                display_clear();
            }
        }
        break;

    case UI_MODE_VOLUME_UNIT:
        /* Number first; the unit only slides in once the key has been quiet. */
        if ((int32_t)(now - s_next_frame) >= 0) {
            if (s_unit_stage == 0) {
                s_unit_stage = 1;
                paint_cells(&s_unit_strip[1], 4);
                s_next_frame = now + VOLUME_UNIT_SLIDE_MS;
            } else if (s_unit_stage == 1) {
                s_unit_stage = 2;
                paint_cells(&s_unit_strip[2], 4);
                s_next_frame = now + VOLUME_UNIT_HOLD_MS;
            } else {
                s_mode = UI_MODE_BASE;
                paint_base();
            }
        }
        break;

    case UI_MODE_CHANNEL:
        if ((int32_t)(now - s_next_frame) < 0) {
            break;
        }
        if (s_chan_stage == 0) {
            paint_channel_frame(s_chan_frame);
            s_chan_frame++;
            if (s_chan_frame >= s_chan_frame_count) {
                s_chan_stage = 1;      /* let the final frame sit for one beat */
            }
            s_next_frame = now + CHANNEL_FRAME_MS;
        } else if (s_chan_stage == 1) {
            paint_channel_name();
            s_chan_stage = 2;
            s_next_frame = now + CHANNEL_NAME_MS;
        } else {
            paint_window(s_effect, s_step);
            s_step++;
            if (s_step > (int)strlen(s_effect)) {
                s_mode = UI_MODE_BASE;
                paint_base();
            } else {
                s_next_frame = now + CHANNEL_SCROLL_MS;
            }
        }
        break;
    }
}
