/**
 * @file settings.h
 * @brief NVS-backed settings, replacing the Arduino Preferences store.
 *
 * Key names, defaults and ranges are carried over from the sketch so the stored
 * layout keeps the same meaning (and so `cfgVer` migration stays meaningful).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define BRAVA_MIN_VOLUME   0
#define BRAVA_MAX_VOLUME   60
#define BRAVA_NUM_SOUND_MODES 7
#define BRAVA_BT_NAME_MAX  24
/* The station count is not a settings constant: the table lives with the radio
 * (radio_stations.c) and radio_station_count() is the single source of truth.
 * Keeping a second number here is what silently dropped stations 25..41 on
 * reboot, because this file's clamp was the smaller of the two. */

/* Stored values must keep the sketch's meaning: BT=0, AUX=1, RADIO=2.
 * AIRPLAY=3 is new; UPDATE=4 is transient and never persisted. */
typedef enum {
    BRAVA_MODE_BLUETOOTH = 0,
    BRAVA_MODE_AUX = 1,
    BRAVA_MODE_RADIO = 2,
    BRAVA_MODE_AIRPLAY = 3,
    BRAVA_MODE_UPDATE = 4,
} brava_mode_t;

typedef struct {
    uint8_t vol_bt;      /* master volume for each source: 0..60 steps */
    uint8_t vol_aux;
    uint8_t vol_radio;
    uint8_t vol_airplay;
    uint8_t trims[4];    /* user channel volumes: front, surround, center, sub */
    uint8_t brightness;  /* 0..7 */
    uint8_t mode;        /* brava_mode_t */
    uint8_t sound_mode;  /* 0..6, index into the preset table */
    bool powered;
    char bt_name[BRAVA_BT_NAME_MAX + 1];
    uint8_t peer_bda[6];
    bool have_peer;
    uint8_t station;
} brava_settings_t;

/** Mount NVS and load settings into the caller's struct (defaults on a blank device). */
esp_err_t settings_init(brava_settings_t *out);

/**
 * Persist only the keys that changed since the last save. Cheap enough to call
 * from a 2 s debounce in the main loop; NVS wear is the reason it is debounced.
 */
esp_err_t settings_save_if_changed(const brava_settings_t *settings);

/** Master volume for a source, as a pointer into the settings struct. */
uint8_t *settings_volume_for(brava_settings_t *settings, uint8_t mode);

/**
 * Render a volume step as the panel's 4-character dB field, exactly as the
 * sketch's showVolume(): step 0 is "----", unity (60) shows a lone "0", and
 * every other step is right-aligned as "-20" / "  -5". @p out must hold 5 bytes.
 */
void settings_volume_db_text(int step, char out[5]);
