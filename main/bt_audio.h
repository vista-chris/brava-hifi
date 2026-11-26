/**
 * @file bt_audio.h
 * @brief Bluetooth Classic A2DP sink (Bluedroid), replacing BluetoothA2DPSink.
 *
 * The stack decodes SBC internally and hands decoded PCM to a data callback;
 * this module forwards that PCM to the I2S transmitter and tells the application
 * when the link comes up or the stream changes sample rate.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** Connection state changed. @p bda is the 6-byte peer address (may be zero). */
typedef void (*bt_audio_conn_cb_t)(bool connected, const uint8_t bda[6]);

/** The negotiated stream rate changed (44100 / 48000). */
typedef void (*bt_audio_rate_cb_t)(uint32_t sample_rate);

/** Receives the peer's device name once the stack has read it (ASCII, upper). */
typedef void (*bt_audio_name_cb_t)(const char *name);

void bt_audio_set_peer_name_cb(bt_audio_name_cb_t cb);

/** Bring up the controller, Bluedroid and the A2DP sink, then become discoverable. */
esp_err_t bt_audio_start(const char *device_name);

/**
 * Tear the whole Bluetooth stack down (other sources own the radio then, as the
 * Arduino build did when it released Bluetooth memory for the radio).
 */
void bt_audio_suspend(void);

/** Bring the stack back after bt_audio_suspend(). */
esp_err_t bt_audio_resume(void);

/** True while the controller/host are initialised. */
bool bt_audio_stack_up(void);

/** True while the A2DP data path is started (not merely connected). */
bool bt_audio_is_streaming(void);

/** True while an A2DP peer is connected. */
bool bt_audio_is_connected(void);

void bt_audio_register_conn_cb(bt_audio_conn_cb_t cb);
void bt_audio_register_rate_cb(bt_audio_rate_cb_t cb);

/**
 * Human-readable codec summary of the current stream, e.g. "SBC 48K".
 */
const char *bt_audio_codec_name(void);

/**
 * Gate the PCM path. Any non-Bluetooth source disables it so a phone that is
 * still attached cannot interleave its stream into the I2S channel another
 * source owns.
 */
void bt_audio_set_output_enabled(bool enabled);

/** Apply a new local name to the running stack (persistence is the caller's job). */
esp_err_t bt_audio_set_name(const char *name);

/** Remove a stored link key, so the peer has to pair again. */
esp_err_t bt_audio_forget_peer(const uint8_t bda[6]);

/** Ask the stack to connect to a remembered peer (used by the reconnect loop). */
esp_err_t bt_audio_connect(const uint8_t bda[6]);

/** AV/C transport command for the attached phone. */
typedef enum {
    BT_TRANSPORT_TOGGLE = 0,   /* play when stopped, pause when playing */
    BT_TRANSPORT_NEXT,
    BT_TRANSPORT_PREV,
} bt_transport_t;

esp_err_t bt_audio_transport(bt_transport_t action);

/** Receives each new track title from the phone (already ASCII-folded). */
typedef void (*bt_audio_title_cb_t)(const char *title);

void bt_audio_set_title_cb(bt_audio_title_cb_t cb);
