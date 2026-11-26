/**
 * @file airplay.h
 * @brief AirPlay 1 (RAOP) audio receiver: RTSP/RAOP -> ALAC -> I2S.
 *
 * This is the "classic" AirPlay protocol that AirPort Express uses: an mDNS
 * `_raop._tcp` service, an RTSP session on port 5000, an AES key carried in the
 * ANNOUNCE SDP (encrypted with the device's RSA key), and ALAC frames in RTP
 * packets interleaved on the RTSP connection. It works with iPhone/iPad, macOS
 * and iTunes, and therefore with Spotify's own AirPlay output.
 *
 * AirPlay 2 needs an MFi authentication chip (FairPlay) and is not implemented.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    AIRPLAY_OFF = 0,        /**< not selected / stopped */
    AIRPLAY_STARTING,       /**< generating the RSA identity */
    AIRPLAY_READY,          /**< advertising, no sender attached */
    AIRPLAY_CONNECTING,     /**< sender attached, stream not started yet */
    AIRPLAY_PLAYING,        /**< RECORD received, audio flowing */
    AIRPLAY_NO_WIFI,        /**< selected, but the station is not associated */
    AIRPLAY_ERROR,          /**< key or socket failure */
} airplay_state_t;

/** Enable the receiver and start advertising as @p device_name. Idempotent. */
esp_err_t airplay_start(const char *device_name);

/** Stop the session and withdraw the mDNS service. */
void airplay_stop(void);

airplay_state_t airplay_state(void);

/** Human-readable state, for logs and the serial `info` command. */
const char *airplay_state_name(airplay_state_t state);

/** True while a sender has an RTSP session open. */
bool airplay_connected(void);

/** Current stream rate, or 0 when idle. */
uint32_t airplay_rate(void);

/** "ARTIST - TITLE" from the sender's DMAP metadata (ASCII, upper case). */
const char *airplay_title(void);

/** Name of the device that opened this session (X-Apple-Client-Name), or "". */
const char *airplay_client_name(void);

/** Bumps whenever the title changes, so the UI can react once per change. */
uint32_t airplay_title_seq(void);

/** Frames written to I2S since the stream started. */
uint32_t airplay_frames(void);

/** Malformed packets / decode failures since boot. */
uint32_t airplay_errors(void);

/** Where the session task is: 0 idle, 1 accept, 2 RTSP, 4 audio, 5 timing, 6 wait. */
int airplay_stage(void);
