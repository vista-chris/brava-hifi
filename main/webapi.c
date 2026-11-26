/**
 * @file webapi.c
 * @brief JSON status/control endpoints, served by the UPDATE-mode HTTP server.
 *
 * The handlers only parse the request, enqueue one command and wait (briefly)
 * for the main loop to apply it; nothing here touches the settings, the DSP,
 * the panel or Bluetooth. See webapi.h for the URL list.
 */

#include "webapi.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "radio.h"

#if CONFIG_BRAVA_WEB_API

static const char *TAG = "webapi";

#define WEB_QUEUE_DEPTH  4
#define WEB_BODY_MAX     128     /* every accepted body is a few dozen bytes */
#define WEB_STATUS_MAX   512
#define WEB_STATION_MAX  384
#define WEB_WAIT_MS      1500    /* the main loop runs every 100 ms */

typedef enum {
    WEB_CMD_VOLUME_SET = 0,   /* arg = absolute step */
    WEB_CMD_VOLUME_DELTA,     /* arg = +/- steps */
    WEB_CMD_SOURCE,           /* text = mode name */
    WEB_CMD_STATION,          /* arg = station index */
} web_cmd_kind_t;

typedef struct {
    web_cmd_kind_t kind;
    int arg;
    char text[12];
    uint32_t seq;
} web_cmd_t;

static webapi_hooks_t s_hooks;
static httpd_handle_t s_server = NULL;
static QueueHandle_t s_queue = NULL;

/* One command in flight at a time: esp_http_server runs the handlers serially.
 * The lock publishes the result and its sequence number together, so the
 * waiting handler cannot read a result that belongs to a different request. */
static portMUX_TYPE s_done_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_done_seq = 0;
static int s_done_result = -1;
static uint32_t s_next_seq = 0;

/* --- request/response plumbing --------------------------------------------- */

static void publish_result(uint32_t seq, int result)
{
    portENTER_CRITICAL(&s_done_lock);
    s_done_result = result;
    s_done_seq = seq;
    portEXIT_CRITICAL(&s_done_lock);
}

/** Wait up to WEB_WAIT_MS for the main loop to publish @p seq's result. */
static bool wait_result(uint32_t seq, int *result)
{
    for (int waited = 0; waited < WEB_WAIT_MS; waited += 10) {
        bool done;
        int value;

        portENTER_CRITICAL(&s_done_lock);
        done = (s_done_seq == seq);
        value = s_done_result;
        portEXIT_CRITICAL(&s_done_lock);

        if (done) {
            if (result != NULL) {
                *result = value;
            }
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static bool submit(web_cmd_kind_t kind, int arg, const char *text, int *result)
{
    if (s_queue == NULL) {
        return false;
    }

    web_cmd_t cmd = {.kind = kind, .arg = arg, .seq = ++s_next_seq};
    if (text != NULL) {
        strncpy(cmd.text, text, sizeof(cmd.text) - 1);
    }

    if (xQueueSend(s_queue, &cmd, pdMS_TO_TICKS(50)) != pdPASS) {
        return false;
    }
    /* The command may already have been applied before we get here; the result
     * is published with its sequence number, so that is handled. */
    return wait_result(cmd.seq, result);
}

static esp_err_t reply_json(httpd_req_t *req, const char *status, const char *body)
{
    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t reply_error(httpd_req_t *req, const char *status, const char *message)
{
    char body[160];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", message);
    return reply_json(req, status, body);
}

/** Guard every endpoint: nothing is served once the server is gone. */
static bool server_ready(void)
{
    return s_server != NULL && s_queue != NULL;
}

static esp_err_t reply_no_server(httpd_req_t *req)
{
    return reply_error(req, "503 Service Unavailable", "server not running");
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t len)
{
    if (req->content_len == 0 || req->content_len >= len) {
        return ESP_ERR_INVALID_SIZE;
    }
    int received = httpd_req_recv(req, buf, req->content_len);
    if (received <= 0) {
        return ESP_FAIL;
    }
    buf[received] = '\0';
    return ESP_OK;
}

/* --- minimal JSON reading -------------------------------------------------- */

/**
 * The bodies accepted here are one flat object with a single scalar, e.g.
 * {"volume":45} - not worth a parser dependency. @p key must be a plain
 * identifier (no escapes).
 */
static const char *json_value(const char *json, const char *key)
{
    char pattern[24];
    int n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) {
        return NULL;
    }

    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return NULL;
    }
    p += n;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

static bool json_int(const char *json, const char *key, int *out)
{
    const char *p = json_value(json, key);
    if (p == NULL) {
        return false;
    }
    char *end = NULL;
    long value = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (int)value;
    return true;
}

static bool json_str(const char *json, const char *key, char *out, size_t out_len)
{
    const char *p = json_value(json, key);
    if (p == NULL || *p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p != '\0' && *p != '"' && (i + 1) < out_len) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return *p == '"';
}

/** Copy @p in into @p out as a JSON string body (no surrounding quotes). */
static void json_escape(const char *in, char *out, size_t out_len)
{
    size_t o = 0;
    for (const char *p = in; *p != '\0' && (o + 2) < out_len; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            out[o++] = ' ';
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

/* --- handlers -------------------------------------------------------------- */

static const char k_index_html[] =
    "<!DOCTYPE html>\n"
    "<html><head><meta charset='utf-8'><title>BRAVA HiFi</title>\n"
    "<style>body{font-family:system-ui,sans-serif;margin:1.5rem;max-width:40rem}"
    "button{margin:0.2rem;padding:0.5rem 0.9rem;font-size:1rem}"
    "input{width:5rem;padding:0.4rem}pre{background:#f0f0f0;padding:0.8rem;"
    "overflow:auto;white-space:pre-wrap}</style></head>\n"
    "<body><h2>BRAVA HiFi</h2>\n"
    "<p><button onclick='refresh()'>refresh</button></p>\n"
    "<pre id='status'>-</pre>\n"
    "<p><b>Volume</b> <button onclick='vol(-1)'>-1</button>"
    "<button onclick='vol(1)'>+1</button></p>\n"
    "<p><b>Source</b> <button onclick='src(0)'>BT</button>"
    "<button onclick='src(1)'>RADIO</button>"
    "<button onclick='src(2)'>AIRPLAY</button>"
    "<button onclick='src(3)'>AUX</button></p>\n"
    "<p><b>Station</b> <input id='idx' type='number' value='0' min='0'>"
    "<button onclick='stn()'>play</button></p>\n"
    "<script>\n"
    "function post(u,b){fetch(u,{method:'POST',headers:{'Content-Type':"
    "'application/json'},body:b}).then(refresh)}\n"
    "function refresh(){fetch('/status').then(function(r){return r.text()})"
    ".then(function(t){document.getElementById('status').textContent=t})}\n"
    "function vol(d){post('/volume',JSON.stringify({delta:d}))}\n"
    "function src(n){post('/source',JSON.stringify({mode:"
    "['BT','RADIO','AIRPLAY','AUX'][n]}))}\n"
    "function stn(){post('/station',JSON.stringify({index:"
    "+document.getElementById('idx').value}))}\n"
    "refresh();\n"
    "</script></body></html>\n";

static esp_err_t handle_index(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, k_index_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }

    webapi_status_t st;
    memset(&st, 0, sizeof(st));
    if (s_hooks.status != NULL) {
        s_hooks.status(&st);
    }

    /* Every string here is a fixed ASCII panel code from our own tables, never
     * user text (the Bluetooth name is not part of this response). */
    char body[WEB_STATUS_MAX];
    int len = snprintf(body, sizeof(body),
                       "{\"mode\":\"%s\",\"station\":\"%s\",\"volume\":%d,"
                       "\"muted\":%s,\"powered\":%s,\"sound_mode\":\"%s\","
                       "\"bt_connected\":%s,\"wifi_rssi\":%d,\"uptime_s\":%" PRIu32
                       ",\"heap\":%" PRIu32 "}",
                       st.mode, st.station, st.volume, st.muted ? "true" : "false",
                       st.powered ? "true" : "false", st.sound_mode,
                       st.bt_connected ? "true" : "false", st.wifi_rssi, st.uptime_s,
                       st.heap);
    if (len <= 0 || (size_t)len >= sizeof(body)) {
        return reply_error(req, "500 Internal Server Error", "status too large");
    }
    return reply_json(req, NULL, body);
}

static esp_err_t handle_stations(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }

    httpd_resp_set_type(req, "application/json");

    esp_err_t err = httpd_resp_sendstr_chunk(req, "[");
    int count = (int)radio_station_count();
    for (int i = 0; err == ESP_OK && i < count; i++) {
        char name[64];
        char url[128];
        char info[32];
        char item[WEB_STATION_MAX];

        json_escape(radio_station_name((uint8_t)i), name, sizeof(name));
        json_escape(radio_station_url((uint8_t)i), url, sizeof(url));
        json_escape(radio_station_info((uint8_t)i), info, sizeof(info));

        int len = snprintf(item, sizeof(item),
                           "%s{\"index\":%d,\"name\":\"%s\",\"code\":\"%s\","
                           "\"url\":\"%s\",\"info\":\"%s\"}",
                           i == 0 ? "" : ",", i, name, radio_station_code((uint8_t)i),
                           url, info);
        if (len <= 0 || (size_t)len >= sizeof(item)) {
            err = ESP_FAIL;
            break;
        }
        err = httpd_resp_sendstr_chunk(req, item);
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, "]");
    }
    /* NULL closes the chunked response whether or not anything failed. */
    httpd_resp_sendstr_chunk(req, NULL);
    return err;
}

static esp_err_t reply_volume(httpd_req_t *req, int volume)
{
    char body[80];
    snprintf(body, sizeof(body), "{\"ok\":true,\"volume\":%d}", volume);
    return reply_json(req, NULL, body);
}

static esp_err_t handle_volume(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }

    char body[WEB_BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return reply_error(req, "400 Bad Request",
                           "body must be {\"volume\":N} or {\"delta\":N}");
    }

    int value = 0;
    int applied = -1;
    bool accepted;

    if (json_int(body, "volume", &value)) {
        accepted = submit(WEB_CMD_VOLUME_SET, value, NULL, &applied);
    } else if (json_int(body, "delta", &value)) {
        accepted = submit(WEB_CMD_VOLUME_DELTA, value, NULL, &applied);
    } else {
        return reply_error(req, "400 Bad Request",
                           "body must be {\"volume\":N} or {\"delta\":N}");
    }

    if (!accepted) {
        return reply_error(req, "503 Service Unavailable", "volume not applied");
    }
    if (applied < 0) {
        return reply_error(req, "400 Bad Request", "volume rejected");
    }
    return reply_volume(req, applied);
}

static esp_err_t handle_source(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }

    char body[WEB_BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return reply_error(req, "400 Bad Request", "body must be {\"mode\":\"RADIO\"}");
    }

    char name[12];
    if (!json_str(body, "mode", name, sizeof(name))) {
        return reply_error(req, "400 Bad Request", "body must be {\"mode\":\"RADIO\"}");
    }

    int result = -1;
    if (!submit(WEB_CMD_SOURCE, 0, name, &result)) {
        return reply_error(req, "503 Service Unavailable", "source not applied");
    }
    if (result != 0) {
        return reply_error(req, "400 Bad Request",
                           "source rejected (BT, AUX, RADIO, AIRPLAY; power on)");
    }

    char reply[64];
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"mode\":\"%s\"}", name);
    return reply_json(req, NULL, reply);
}

static esp_err_t handle_station(httpd_req_t *req)
{
    if (!server_ready()) {
        return reply_no_server(req);
    }

    char body[WEB_BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return reply_error(req, "400 Bad Request", "body must be {\"index\":N}");
    }

    int index = 0;
    if (!json_int(body, "index", &index)) {
        return reply_error(req, "400 Bad Request", "body must be {\"index\":N}");
    }

    int applied = -1;
    if (!submit(WEB_CMD_STATION, index, NULL, &applied)) {
        return reply_error(req, "503 Service Unavailable", "station not applied");
    }
    if (applied < 0) {
        return reply_error(req, "400 Bad Request",
                           "station rejected (0..count-1, RADIO mode, powered)");
    }

    char reply[96];
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"index\":%d,\"station\":\"%s\"}",
             applied, radio_station_code((uint8_t)applied));
    return reply_json(req, NULL, reply);
}

/* --- public API ------------------------------------------------------------ */

esp_err_t webapi_init(const webapi_hooks_t *hooks)
{
    if (hooks == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue != NULL) {
        return ESP_OK;
    }

    s_hooks = *hooks;
    s_queue = xQueueCreate(WEB_QUEUE_DEPTH, sizeof(web_cmd_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void webapi_poll(void)
{
    if (s_queue == NULL) {
        return;
    }

    web_cmd_t cmd;
    if (xQueueReceive(s_queue, &cmd, 0) != pdPASS) {
        return;
    }

    int result = -1;
    switch (cmd.kind) {
    case WEB_CMD_VOLUME_SET:
        if (s_hooks.set_volume != NULL) {
            result = s_hooks.set_volume(cmd.arg);
        }
        break;
    case WEB_CMD_VOLUME_DELTA:
        if (s_hooks.adjust_volume != NULL) {
            result = s_hooks.adjust_volume(cmd.arg);
        }
        break;
    case WEB_CMD_STATION:
        if (s_hooks.set_station != NULL) {
            result = s_hooks.set_station(cmd.arg);
        }
        break;
    case WEB_CMD_SOURCE:
        if (s_hooks.set_source != NULL && s_hooks.set_source(cmd.text)) {
            result = 0;
        }
        break;
    }
    publish_result(cmd.seq, result);
}

esp_err_t webapi_register(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue == NULL) {
        ESP_LOGW(TAG, "not initialised - serving the plain page only");
        return ESP_ERR_INVALID_STATE;
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = handle_index},
        {.uri = "/status", .method = HTTP_GET, .handler = handle_status},
        {.uri = "/stations", .method = HTTP_GET, .handler = handle_stations},
        {.uri = "/volume", .method = HTTP_POST, .handler = handle_volume},
        {.uri = "/source", .method = HTTP_POST, .handler = handle_source},
        {.uri = "/station", .method = HTTP_POST, .handler = handle_station},
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "cannot register %s: %s", uris[i].uri, esp_err_to_name(err));
            s_server = NULL;
            return err;
        }
    }

    s_server = server;
    ESP_LOGI(TAG, "web API ready: / /status /stations /volume /source /station");
    return ESP_OK;
}

bool webapi_active(void)
{
    return s_server != NULL;
}

#else /* !CONFIG_BRAVA_WEB_API */

esp_err_t webapi_init(const webapi_hooks_t *hooks)
{
    (void)hooks;
    return ESP_ERR_NOT_SUPPORTED;
}

void webapi_poll(void)
{
}

esp_err_t webapi_register(httpd_handle_t server)
{
    (void)server;
    return ESP_ERR_NOT_SUPPORTED;
}

bool webapi_active(void)
{
    return false;
}

#endif /* CONFIG_BRAVA_WEB_API */
