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

// OTA password. Leaving this as "" disables authentication completely (ArduinoOTA does not
// check credentials when no password was set), so anyone who can reach the device while UPDATE
// mode is open can push firmware. Set a value here unless the unit is on a network you fully
// trust. If set, enter the same password in Arduino IDE: Sketch -> Upload via OTA.
//
// Note that the SSID/password above are recoverable from a flash dump of the board - see the
// header comment in ota_config.h before provisioning the unit with a network you care about.
#define OTA_PASSWORD      ""

// WiFi connection timeout in milliseconds.
// WiFi is brought up on demand only when the user enters UPDATE mode (see
// switchToUpdateMode()); it is not connected at boot and is switched off again on
// exit. If the network does not answer within this window the panel shows "noFi"
// and OTA stays unavailable until UPDATE is pressed again. Bluetooth audio never
// waits for WiFi and never shares the radio with it in normal operation.
#define OTA_WIFI_TIMEOUT_MS 8000
