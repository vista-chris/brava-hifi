/**
 * @file wifi.h
 * @brief Station-mode Wi-Fi, used only by internet radio (and later OTA).
 *
 * The Arduino build switched the radio on when RADIO or UPDATE was entered and
 * off on exit, because Wi-Fi and Bluetooth share the 2.4 GHz front end. The port
 * keeps that discipline.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** Initialise the station interface and start connecting. Idempotent. */
esp_err_t wifi_start(void);

/** Disconnect and stop the radio (the driver stays initialised). */
void wifi_stop(void);

bool wifi_connected(void);

/** Block until connected or @p timeout_ms elapses. */
bool wifi_wait(uint32_t timeout_ms);

/** Current IPv4 address as a string, or "0.0.0.0". */
const char *wifi_ip(void);

/** Signal strength of the associated AP in dBm, or 0 when there is no link. */
int wifi_rssi(void);
