/**
 * @file ota.c
 * @brief esp_ota over a minimal esp_http_server.
 */

#include "ota.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

#define OTA_CHUNK_BYTES 4096

static httpd_handle_t s_server = NULL;
/* Written by the httpd task, polled by the main loop (ota_in_progress()). */
static atomic_bool s_in_progress = false;
static atomic_bool s_applied = false;
static char s_status[64] = "idle";

static esp_err_t handle_root(httpd_req_t *req)
{
    char page[256];
    int len = snprintf(page, sizeof(page),
                       "BRAVA HiFi - update mode\n"
                       "POST the firmware image to /update\n"
                       "status: %s\n",
                       s_status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, page, len);
}

static esp_err_t handle_update(httpd_req_t *req)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        snprintf(s_status, sizeof(s_status), "no OTA partition");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
        return ESP_FAIL;
    }
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "receiving %u bytes into %s", (unsigned)req->content_len, target->label);
    snprintf(s_status, sizeof(s_status), "receiving %u bytes",
             (unsigned)req->content_len);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        snprintf(s_status, sizeof(s_status), "begin failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
        return ESP_FAIL;
    }

    atomic_store(&s_in_progress, true);

    static uint8_t chunk[OTA_CHUNK_BYTES];
    uint32_t written = 0;
    int remaining = (int)req->content_len;

    while (remaining > 0) {
        int to_read = remaining < OTA_CHUNK_BYTES ? remaining : OTA_CHUNK_BYTES;
        int received = httpd_req_recv(req, (char *)chunk, (size_t)to_read);
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;   /* let the client retry rather than aborting */
            }
            ESP_LOGE(TAG, "receive failed (%d) after %u bytes", received, (unsigned)written);
            esp_ota_abort(handle);
            atomic_store(&s_in_progress, false);
            snprintf(s_status, sizeof(s_status), "receive failed");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "receive failed");
            return ESP_FAIL;
        }

        err = esp_ota_write(handle, chunk, (size_t)received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            esp_ota_abort(handle);
            atomic_store(&s_in_progress, false);
            snprintf(s_status, sizeof(s_status), "write failed: %s", esp_err_to_name(err));
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed");
            return ESP_FAIL;
        }
        written += (uint32_t)received;
        remaining -= received;
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        /* The most common cause is a truncated or wrong-target image. */
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        atomic_store(&s_in_progress, false);
        snprintf(s_status, sizeof(s_status), "image rejected: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "image rejected");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        atomic_store(&s_in_progress, false);
        snprintf(s_status, sizeof(s_status), "boot partition: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "set boot partition: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set boot failed");
        return ESP_FAIL;
    }

    atomic_store(&s_in_progress, false);
    atomic_store(&s_applied, true);
    snprintf(s_status, sizeof(s_status), "applied %u bytes - rebooting", (unsigned)written);
    ESP_LOGI(TAG, "image applied (%u bytes) - rebooting", (unsigned)written);

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "OK - rebooting\n");

    vTaskDelay(pdMS_TO_TICKS(700));
    esp_restart();
    return ESP_OK;   /* not reached */
}

esp_err_t ota_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        s_server = NULL;
        return err;
    }

    static const httpd_uri_t uri_root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = handle_root,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_update = {
        .uri = "/update",
        .method = HTTP_POST,
        .handler = handle_update,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_server, &uri_root);
    httpd_register_uri_handler(s_server, &uri_update);

    snprintf(s_status, sizeof(s_status), "listening");
    ESP_LOGI(TAG, "update server on port 80 (POST /update)");
    return ESP_OK;
}

void ota_stop(void)
{
    if (s_server == NULL) {
        return;
    }
    /* A transfer owns the flash: stopping mid-write would corrupt the image. */
    if (atomic_load(&s_in_progress)) {
        ESP_LOGW(TAG, "transfer in progress - refusing to stop");
        return;
    }
    httpd_stop(s_server);
    s_server = NULL;
    if (!atomic_load(&s_applied)) {
        snprintf(s_status, sizeof(s_status), "stopped");
    }
    ESP_LOGI(TAG, "update server stopped");
}

bool ota_in_progress(void)
{
    return atomic_load(&s_in_progress);
}

const char *ota_status(void)
{
    return s_status;
}
