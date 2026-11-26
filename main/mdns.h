/**
 * @file mdns.h
 * @brief Minimal mDNS/DNS-SD responder shared by the network sources.
 *
 * ESP-IDF v6.1 no longer ships an mDNS component (it moved to the component
 * registry), so this project carries the small subset it needs: register one or
 * more services, answer PTR/SRV/TXT/A queries, and send announcements and
 * goodbyes. The AirPlay `_raop._tcp` service uses it; the responder keeps a
 * small registry so additional services can be advertised without a second
 * socket.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define MDNS_MAX_SERVICES 4
#define MDNS_MAX_TXT 16
#define MDNS_TXT_LEN 400

/**
 * Register a service.
 *
 * @param instance  service instance label, e.g. "BRAVA-Audio"
 * @param type      service type, e.g. "_raop._tcp.local"
 * @param port      TCP port of the service
 * @param txt       NULL-terminated "key=value" strings
 * @param txt_count number of TXT strings
 */
esp_err_t mdns_register(const char *instance, const char *type, uint16_t port,
                        const char *const *txt, int txt_count);

/** Withdraw one service (sends a goodbye record) and stop when none are left. */
void mdns_unregister(const char *instance, const char *type);

/** Withdraw everything. */
void mdns_stop_all(void);

bool mdns_running(void);
