/**
 * @file webapi.h
 * @brief Web status and control endpoints for the UPDATE-mode HTTP server.
 *
 * The URLs are served by the esp_http_server that ota_start() already runs in
 * UPDATE mode - the only mode that brings a server up, so normal playback
 * exposes nothing on the network (see CONFIG_BRAVA_WEB_API and
 * CONFIG_BRAVA_WEB_API_STANDALONE):
 *
 *   GET  /            a small page with buttons for the calls below
 *   GET  /status      {"mode":"RADIO","station":"KISS","volume":42,...}
 *   GET  /stations    [{"index":0,"name":"...","code":"...","url":"...",...}]
 *   POST /volume      {"volume":45}  or  {"delta":-1}
 *   POST /source      {"mode":"RADIO"}   (BT, AUX, RADIO, AIRPLAY)
 *   POST /station     {"index":5}
 *
 * Threading: the handlers run on the httpd task and must not touch the settings,
 * the DSP, the panel or the Bluetooth stack. They enqueue a command and
 * webapi_poll() - called from the main loop - applies it through the hooks
 * below, so every mutation still happens in the one context that owns that
 * state.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

/** What GET /status reports. The strings are fixed ASCII panel codes. */
typedef struct {
    char mode[12];        /* "BT", "AUX", "RADIO", "AIRPLAY", "UPDATE" */
    char station[8];      /* panel code of the selected station */
    int volume;           /* 0..BRAVA_MAX_VOLUME steps for the current source */
    bool muted;
    bool powered;
    char sound_mode[12];  /* panel code of the active preset, e.g. "HIFI" */
    bool bt_connected;
    int wifi_rssi;        /* dBm, 0 when not associated */
    uint32_t uptime_s;
    uint32_t heap;        /* free internal heap, bytes */
} webapi_status_t;

/** The application side of the API. All hooks run on the main task. */
typedef struct {
    /** Fill @p out with the current state. */
    void (*status)(webapi_status_t *out);
    /** Apply an absolute volume step; returns the step now in force, or -1. */
    int (*set_volume)(int step);
    /** Apply a relative volume change; returns the step now in force, or -1. */
    int (*adjust_volume)(int delta);
    /** Select a station by index; returns the index now in force, or -1. */
    int (*set_station)(int index);
    /** Select a source by name; true when the switch was accepted. */
    bool (*set_source)(const char *name);
} webapi_hooks_t;

/** Store the hooks and create the command queue. Call once from app_main(). */
esp_err_t webapi_init(const webapi_hooks_t *hooks);

/** Apply one pending command. Call from the main loop (never from a handler). */
void webapi_poll(void);

/**
 * Register the endpoints on @p server. Returns ESP_ERR_NOT_SUPPORTED when
 * CONFIG_BRAVA_WEB_API is off (or the hooks were never installed), so the
 * caller can fall back to its plain text page.
 */
esp_err_t webapi_register(httpd_handle_t server);

/** True while the endpoints are registered and the server is running. */
bool webapi_active(void);
