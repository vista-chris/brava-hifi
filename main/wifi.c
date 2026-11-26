/**
 * @file wifi.c
 * @brief Wi-Fi station bring-up for the radio.
 */

#include "wifi.h"

#include <inttypes.h>
#include <string.h>

#include "esp_event.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";

static bool s_inited = false;
static bool s_started = false;
static bool s_connected = false;
static bool s_connecting = false;
static char s_ip[16] = "0.0.0.0";
static esp_netif_t *s_netif = NULL;

/* Reconnect backoff, 2 s -> 5 s -> 10 s -> 30 s (capped).
 *
 * The radio task used to be the only thing that retried a dropped link, and only
 * while it was streaming: AirPlay and UPDATE mode had no reconnect logic at all,
 * so one disconnect left those modes offline until the unit was power-cycled.
 * The driver's own retry is not enough either - esp_wifi_connect() gives up after
 * a while when the AP is gone. */
static const uint32_t k_retry_delay_ms[] = {2000, 5000, 10000, 30000};
static esp_timer_handle_t s_retry_timer = NULL;
static uint8_t s_retry_step = 0;

static void on_retry_timer(void *arg)
{
    (void)arg;

    if (!s_started || s_connected) {
        return;
    }
    s_connecting = true;
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        s_connecting = false;
        ESP_LOGW(TAG, "reconnect failed: %s", esp_err_to_name(err));
    }
}

/** Arm the next attempt, one backoff step further along. */
static void schedule_reconnect(void)
{
    if (!s_started) {
        return;
    }

    if (s_retry_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = on_retry_timer,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_retry",
        };
        esp_err_t err = esp_timer_create(&args, &s_retry_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "reconnect timer: %s", esp_err_to_name(err));
            s_retry_timer = NULL;
            /* Without a timer, reconnect at once rather than never. */
            s_connecting = true;
            esp_wifi_connect();
            return;
        }
    }

    if (esp_timer_is_active(s_retry_timer)) {
        esp_timer_stop(s_retry_timer);
    }

    uint32_t delay = k_retry_delay_ms[s_retry_step];
    if (s_retry_step < (uint8_t)(sizeof(k_retry_delay_ms) / sizeof(k_retry_delay_ms[0]) - 1)) {
        s_retry_step++;
    }

    /* Keep s_connecting set while the retry is queued: wifi_start() only kicks
     * the driver when neither flag is set, and it is called on every radio
     * attempt - without this the backoff would be skipped. */
    s_connecting = true;
    esp_err_t err = esp_timer_start_once(s_retry_timer, (uint64_t)delay * 1000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cannot arm reconnect: %s", esp_err_to_name(err));
        s_connecting = false;
        return;
    }
    ESP_LOGW(TAG, "reconnecting in %" PRIu32 " ms", delay);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        s_connecting = true;
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_connected) {
            ESP_LOGW(TAG, "disconnected");
        }
        bool was_connecting = s_connecting;
        s_connected = false;
        s_connecting = false;
        snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
        /* A failed association attempt also lands here; back off either way so a
         * missing AP does not turn into a connect/retry spin. */
        if (s_started) {
            if (!was_connecting) {
                s_retry_step = 0;   /* lost a working link: start the ladder over */
            }
            schedule_reconnect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&evt->ip_info.ip));
        s_connected = true;
        s_connecting = false;
        s_retry_step = 0;
        if (s_retry_timer != NULL && esp_timer_is_active(s_retry_timer)) {
            esp_timer_stop(s_retry_timer);
        }
        ESP_LOGI(TAG, "got address %s", s_ip);
    }
}

esp_err_t wifi_start(void)
{
    if (s_started) {
        /* Only kick the driver when it is neither up nor already trying: a
         * second esp_wifi_connect() during association makes the driver log
         * "sta is connecting, return error" on every radio retry. */
        if (!s_connected && !s_connecting) {
            s_connecting = true;
            esp_wifi_connect();
        }
        return ESP_OK;
    }

    if (!s_inited) {
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        s_netif = esp_netif_create_default_wifi_sta();

        wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi_init");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                      on_wifi_event, NULL), TAG, "wifi handler");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                      on_wifi_event, NULL), TAG, "ip handler");

        wifi_config_t cfg = {0};
        strncpy((char *)cfg.sta.ssid, CONFIG_BRAVA_WIFI_SSID, sizeof(cfg.sta.ssid) - 1);
        strncpy((char *)cfg.sta.password, CONFIG_BRAVA_WIFI_PASSWORD, sizeof(cfg.sta.password) - 1);
        cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "set config");
        /* No modem sleep: this is a mains-powered streamer, and power save shows
         * up as throughput dips that a live radio stream hears as stalls. */
        ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "set ps");
        s_inited = true;

        if (CONFIG_BRAVA_WIFI_SSID[0] == '\0') {
            ESP_LOGW(TAG, "no SSID configured - set it in idf.py menuconfig (BRAVA HiFi)");
        }
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi_start");
    /* A fresh start begins the reconnect ladder at its first step. */
    s_retry_step = 0;
    s_started = true;
    return ESP_OK;
}

void wifi_stop(void)
{
    if (!s_started) {
        return;
    }
    /* Clear this first: esp_wifi_disconnect() below raises STA_DISCONNECTED, and
     * the handler only re-arms when the interface is meant to be up. */
    s_started = false;
    if (s_retry_timer != NULL && esp_timer_is_active(s_retry_timer)) {
        esp_timer_stop(s_retry_timer);
    }
    esp_wifi_disconnect();
    esp_wifi_stop();
    s_connected = false;
    s_connecting = false;
    snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
}

bool wifi_connected(void)
{
    return s_connected;
}

bool wifi_wait(uint32_t timeout_ms)
{
    uint32_t waited = 0;
    while (!s_connected && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    return s_connected;
}

const char *wifi_ip(void)
{
    return s_ip;
}

int wifi_rssi(void)
{
    if (!s_connected) {
        return 0;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
}
