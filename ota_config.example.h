// ota_config.example.h - TEMPLATE. Copy to ota_config.h and fill in your own values.
// ota_config.h is gitignored and must never be committed.
//
//   copy ota_config.example.h ota_config.h
//
#pragma once

// WiFi credentials used only while UPDATE mode is active (OTA flashing).
#define OTA_WIFI_SSID     "YOUR_WIFI_SSID"
#define OTA_WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// OTA hostname (appears in the Arduino IDE Ports list as a network port).
#define OTA_HOSTNAME      "brava-audio"

// OTA password - leave as "" to disable password protection.
// If set, enter it in Arduino IDE: Sketch -> Upload via OTA -> enter password.
#define OTA_PASSWORD      ""

// WiFi connection timeout in milliseconds.
// WiFi is brought up on demand only when the user enters UPDATE mode (see
// switchToUpdateMode()); it is not connected at boot and is switched off again on
// exit. If the network does not answer within this window the panel shows "noFi"
// and OTA stays unavailable until UPDATE is pressed again. Bluetooth audio never
// waits for WiFi and never shares the radio with it in normal operation.
#define OTA_WIFI_TIMEOUT_MS 8000
