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
