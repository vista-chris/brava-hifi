/**
 * @file radio.h
 * @brief Internet radio: ICY/HTTP stream -> Helix AAC -> I2S.
 *
 * Replaces AudioFileSourceICYStream + AudioFileSourceBuffer + AudioGeneratorAAC.
 * The stream is fetched over a plain TCP socket (several stations answer with an
 * "ICY 200 OK" status line that a strict HTTP parser would reject) and decoded
 * by the vendored Helix decoder.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    RADIO_IDLE = 0,
    RADIO_CONNECTING,
    RADIO_STREAMING,
    RADIO_NO_WIFI,      /* panel: noFi */
    RADIO_NO_STATION,   /* panel: noSt */
} radio_state_t;

/** Create the radio task. Does not touch Wi-Fi. */
esp_err_t radio_init(void);

/** Switch to @p index and (re)connect. Also used to retry after noSt. */
void radio_play(uint8_t index);

/** Stop playback and close the stream. */
void radio_stop(void);

/** Move by @p delta stations, wrapping, and play. */
void radio_next(int delta);

radio_state_t radio_state(void);
uint8_t radio_station(void);
uint8_t radio_station_count(void);
const char *radio_station_name(uint8_t index);
const char *radio_station_code(uint8_t index);
const char *radio_station_url(uint8_t index);
const char *radio_station_info(uint8_t index);
uint32_t radio_rate(void);
bool radio_sbr(void);

/** Current ICY StreamTitle (ASCII-folded), or "" when the station sends none. */
const char *radio_title(void);

/** Increments whenever the title changes, so the UI can react once per change. */
uint32_t radio_title_seq(void);

/** Frames decoded since boot; a flat count while "streaming" means silence. */
uint32_t radio_frames(void);

/** Frames the decoder rejected since boot. */
uint32_t radio_decode_errors(void);

/** Where the radio task is: 0 loop, 1 decoder, 2 backpressure, 3 socket read. */
int radio_stage(void);
