/**
 * @file ota.h
 * @brief HTTP firmware update server for UPDATE mode.
 *
 * The Arduino build used ArduinoOTA, whose protocol is not esp_ota's, so the
 * "network port" workflow is replaced by a plain HTTP POST:
 *
 *     curl --data-binary @build/brava_s31.bin http://<unit-ip>/update
 *
 * The device verifies the image, switches the boot partition and reboots.
 *
 * One esp_http_server instance serves both jobs: in UPDATE mode it carries
 * /update plus the web API; with CONFIG_BRAVA_WEB_API_STANDALONE it can also be
 * brought up for the web API alone while the unit plays (no /update endpoint
 * exists in that case).
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

/** Start the update server (Wi-Fi must already be up). */
esp_err_t ota_start(void);

/** Stop the server. Refuses while a transfer is in flight. */
void ota_stop(void);

/** True while an image is being written to flash. */
bool ota_in_progress(void);

/** Human-readable state, for the `info` command. */
const char *ota_status(void);

#if CONFIG_BRAVA_WEB_API_STANDALONE
/**
 * Bring the server up in status-only mode: the web API is registered, /update is
 * not. Refused (ESP_ERR_INVALID_STATE) while UPDATE mode owns the server.
 */
esp_err_t ota_web_start(void);

/** Tear the status-only server down. A no-op while UPDATE mode owns it. */
void ota_web_stop(void);

/** True while the status-only server is up (the update server does not count). */
bool ota_web_running(void);
#endif
