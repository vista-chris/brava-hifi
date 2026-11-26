/**
 * @file bt_audio.c
 * @brief Bluetooth Classic A2DP sink on Bluedroid (ESP-IDF v6.1).
 *
 * Mirrors the behaviour the Arduino build got from BluetoothA2DPSink:
 *   - device advertises under a configurable name,
 *   - SBC is decoded by the stack and delivered as PCM,
 *   - the I2S clock follows the negotiated stream rate,
 *   - discoverable whenever no peer is connected,
 *   - the whole stack is torn down when another source is selected (the old
 *     firmware released Bluetooth for the radio; here it is a clean deinit,
 *     which this chip can reverse without a reboot),
 *   - AVRCP gives transport control and track titles, and re-arms its
 *     notifications so a new track is not reported only once.
 */

#include "bt_audio.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "audio_i2s.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "text.h"

static const char *TAG = "bt_audio";

static bt_audio_conn_cb_t s_conn_cb = NULL;
static bt_audio_rate_cb_t s_rate_cb = NULL;
static bt_audio_title_cb_t s_title_cb = NULL;
static bt_audio_name_cb_t s_name_cb = NULL;

static bool s_connected = false;
static bool s_streaming = false;
static bool s_stack_up = false;
static bool s_nvs_ready = false;
static char s_codec[24] = "none";
static char s_name[32] = "BRAVA-Audio";

/* Peer address, kept for reconnects and for disconnecting during suspend. */
static uint8_t s_peer_bda[6];
static bool s_have_peer = false;

/* A pending sample rate, applied by the writer (see a2d_data_cb). */
static uint32_t s_pending_rate = 0;

/* Radio mode owns the I2S channel; a still-connected phone must not interleave. */
/* Read in the A2DP data callback, written by the main loop when the source
 * changes: atomic so the gate cannot be sampled half-updated. */
static atomic_bool s_output_enabled = true;

/* --- helpers ---------------------------------------------------------------- */

static void bda_to_str(const uint8_t *bda, char out[18])
{
    if (bda == NULL) {
        snprintf(out, 18, "00:00:00:00:00:00");
        return;
    }
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

/** Translate the negotiated SBC capability into a sample rate. */
static uint32_t sbc_rate_hz(const esp_a2d_mcc_t *mcc)
{
    if (mcc == NULL || mcc->type != ESP_A2D_MCT_SBC) {
        return 0;
    }
    if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_48K) {
        return 48000;
    }
    if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_44K) {
        return 44100;
    }
    if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_32K) {
        return 32000;
    }
    if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_16K) {
        return 16000;
    }
    return 0;
}

/* --- stack callbacks -------------------------------------------------------- */

/**
 * PCM arrives here, in the A2DP sink task, at the stream's rate.
 * It must not block for long and must not log per packet.
 */
static void a2d_data_cb(const uint8_t *data, uint32_t len)
{
    if (!atomic_load(&s_output_enabled)) {
        return;
    }

    /* Sole writer: safe place to re-clock, because no other task can be inside
     * i2s_channel_write() at this moment. */
    if (s_pending_rate != 0 && s_pending_rate != audio_i2s_get_rate()) {
        uint32_t rate = s_pending_rate;
        s_pending_rate = 0;
        esp_err_t err = audio_i2s_set_rate(rate);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2S re-clock to %" PRIu32 " Hz failed: %s",
                     rate, esp_err_to_name(err));
        } else if (s_rate_cb != NULL) {
            s_rate_cb(rate);
        }
    }
    audio_i2s_write(data, len);
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        char bda[18];
        bda_to_str(param->conn_stat.remote_bda, bda);

        switch (param->conn_stat.state) {
        case ESP_A2D_CONNECTION_STATE_CONNECTING:
            ESP_LOGI(TAG, "connecting to %s", bda);
            break;
        case ESP_A2D_CONNECTION_STATE_CONNECTED:
            s_connected = true;
            memcpy(s_peer_bda, param->conn_stat.remote_bda, sizeof(s_peer_bda));
            s_have_peer = true;
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            ESP_LOGI(TAG, "connected: %s", bda);
            /* Forget the previous name, then ask for this phone's: both happen on
             * this task, in this order, before the reply can arrive. */
            if (s_name_cb != NULL) {
                s_name_cb(NULL);
            }
            esp_bt_gap_read_remote_name(param->conn_stat.remote_bda);
            break;
        case ESP_A2D_CONNECTION_STATE_DISCONNECTING:
            ESP_LOGI(TAG, "disconnecting %s", bda);
            break;
        case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
            s_connected = false;
            s_streaming = false;
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            ESP_LOGI(TAG, "disconnected: %s", bda);
            break;
        default:
            break;
        }

        if (s_conn_cb != NULL) {
            s_conn_cb(s_connected, param->conn_stat.remote_bda);
        }
        break;
    }

    case ESP_A2D_AUDIO_STATE_EVT: {
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            s_streaming = true;
            /* A new stream may be a different track: ask AVRCP again. */
            esp_avrc_ct_send_metadata_cmd(1, ESP_AVRC_MD_ATTR_TITLE);
            ESP_LOGI(TAG, "stream started (%s, %" PRIu32 " Hz)",
                     bt_audio_codec_name(), audio_i2s_get_rate());
        } else {
            s_streaming = false;
            ESP_LOGI(TAG, "stream suspended");
        }
        break;
    }

    case ESP_A2D_AUDIO_CFG_EVT: {
        uint32_t rate = sbc_rate_hz(&param->audio_cfg.mcc);
        if (rate != 0) {
            snprintf(s_codec, sizeof(s_codec), "SBC %" PRIu32 "K", rate / 1000);
        } else {
            snprintf(s_codec, sizeof(s_codec), "codec %d", (int)param->audio_cfg.mcc.type);
        }
        ESP_LOGI(TAG, "stream config: %s", s_codec);

        if (rate != 0) {
            /* Do not touch the I2S channel here: see s_pending_rate. */
            s_pending_rate = rate;
        }
        break;
    }

    default:
        ESP_LOGD(TAG, "a2d event %d", (int)event);
        break;
    }
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP confirm %06" PRIu32, param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;

    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP passkey %06" PRIu32, param->key_notif.passkey);
        break;

    case ESP_BT_GAP_AUTH_CMPL_EVT: {
        char bda[18];
        bda_to_str(param->auth_cmpl.bda, bda);
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired with %s (%s)", bda, param->auth_cmpl.device_name);
        } else {
            ESP_LOGW(TAG, "pairing with %s failed: %d", bda, param->auth_cmpl.stat);
        }
        break;
    }

    case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
        if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            char clean[40];
            text_to_ascii((const char *)param->read_rmt_name.rmt_name,
                          sizeof(param->read_rmt_name.rmt_name), clean, sizeof(clean));
            text_to_upper(clean);
            ESP_LOGI(TAG, "peer name \"%s\"", clean);
            if (s_name_cb != NULL && clean[0] != '\0') {
                s_name_cb(clean);
            }
        } else {
            ESP_LOGW(TAG, "remote name read failed: %d", param->read_rmt_name.stat);
        }
        break;
    }

    default:
        ESP_LOGD(TAG, "gap event %d", (int)event);
        break;
    }
}

/* Re-arm the one-shot AVRCP notifications we care about. */
static void avrc_arm_notifications(void)
{
    esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_TRACK_CHANGE, 0);
    esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_PLAY_STATUS_CHANGE, 0);
}

static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "AVRCP %s", param->conn_stat.connected ? "connected" : "disconnected");
        if (param->conn_stat.connected) {
            esp_avrc_ct_send_metadata_cmd(1, ESP_AVRC_MD_ATTR_TITLE);
            esp_avrc_ct_send_get_play_status_cmd(1);
            avrc_arm_notifications();
        }
        break;

    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT: {
        uint8_t ev = param->change_ntf.event_id;
        if (ev == ESP_AVRC_RN_TRACK_CHANGE) {
            /* New track: ask for its title. */
            esp_avrc_ct_send_metadata_cmd(1, ESP_AVRC_MD_ATTR_TITLE);
            ESP_LOGD(TAG, "track change");
        } else if (ev == ESP_AVRC_RN_PLAY_STATUS_CHANGE) {
            ESP_LOGD(TAG, "play status change");
        }
        /* Notifications are one-shot: re-arm, or the phone reports once only. */
        esp_avrc_ct_send_register_notification_cmd(1, ev, 0);
        break;
    }

    case ESP_AVRC_CT_METADATA_RSP_EVT: {
        if (param->meta_rsp.attr_id != ESP_AVRC_MD_ATTR_TITLE || param->meta_rsp.attr_text == NULL) {
            break;
        }
        char clean[80];
        text_to_ascii((const char *)param->meta_rsp.attr_text,
                      (size_t)param->meta_rsp.attr_length, clean, sizeof(clean));
        text_to_upper(clean);
        if (s_title_cb != NULL && clean[0] != '\0') {
            s_title_cb(clean);
        }
        break;
    }

    case ESP_AVRC_CT_PLAY_STATUS_RSP_EVT:
        ESP_LOGD(TAG, "play status %d", param->play_status_rsp.play_status);
        break;

    default:
        ESP_LOGD(TAG, "avrc ct event %d", (int)event);
        break;
    }
}

static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    (void)param;
    ESP_LOGD(TAG, "avrc tg event %d", (int)event);
}

/* --- stack lifecycle ------------------------------------------------------- */

/**
 * Registration is idempotent-ish: after a teardown Bluedroid can still report
 * ESP_ERR_INVALID_STATE for a callback that is in fact the same one we are about
 * to install again. Treating that as fatal left Bluetooth dead after a visit to
 * the radio, so only real errors abort.
 */
static esp_err_t tolerate_registered(esp_err_t err, const char *what)
{
    if (err == ESP_OK) {
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGD(TAG, "%s already registered, continuing", what);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "%s: %s", what, esp_err_to_name(err));
    return err;
}

static esp_err_t stack_up(void)
{
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bt_controller_init(&bt_cfg), TAG, "controller init");
    ESP_RETURN_ON_ERROR(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT), TAG, "controller enable");

    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bluedroid_init_with_cfg(&bluedroid_cfg), TAG, "bluedroid init");
    ESP_RETURN_ON_ERROR(esp_bluedroid_enable(), TAG, "bluedroid enable");

    /* Legacy pairing PIN, for sources that do not do SSP. */
    esp_bt_pin_code_t pin = {'1', '2', '3', '4'};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin);

    ESP_RETURN_ON_ERROR(tolerate_registered(esp_bt_gap_register_callback(gap_cb), "gap callback"),
                        TAG, "gap callback");
    ESP_RETURN_ON_ERROR(tolerate_registered(esp_a2d_register_callback(a2d_cb), "a2d callback"),
                        TAG, "a2d callback");

    /* AVRCP must be brought up before the A2DP sink: Bluedroid warns
     * "AVRC Controller is expected to be initialized in advance of A2DP"
     * otherwise, because the sink checks for an AVRCP instance when it
     * registers its stream endpoints. */
    tolerate_registered(esp_avrc_ct_init(), "avrc ct init");
    esp_avrc_ct_register_callback(avrc_ct_cb);
    tolerate_registered(esp_avrc_tg_init(), "avrc tg init");
    esp_avrc_tg_register_callback(avrc_tg_cb);

    ESP_RETURN_ON_ERROR(tolerate_registered(esp_a2d_sink_init(), "a2d sink init"),
                        TAG, "a2d sink init");
    ESP_RETURN_ON_ERROR(tolerate_registered(esp_a2d_sink_register_data_callback(a2d_data_cb),
                                            "data callback"),
                        TAG, "data callback");

    s_stack_up = true;
    return ESP_OK;
}

static void stack_down(void)
{
    if (!s_stack_up) {
        return;
    }

    if (s_connected && s_have_peer) {
        esp_a2d_sink_disconnect(s_peer_bda);
        /* Give the stack a moment to tear the link down before deinit. */
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    s_connected = false;
    s_streaming = false;

    esp_a2d_sink_deinit();
    esp_avrc_ct_deinit();
    esp_avrc_tg_deinit();
    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();

    s_stack_up = false;
    ESP_LOGI(TAG, "Bluetooth stack powered down");
}

/* --- public API ------------------------------------------------------------ */

esp_err_t bt_audio_start(const char *device_name)
{
    if (!s_nvs_ready) {
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
        ESP_RETURN_ON_ERROR(err, TAG, "nvs_flash_init");
        s_nvs_ready = true;
    }

    if (device_name != NULL && device_name[0] != '\0') {
        strncpy(s_name, device_name, sizeof(s_name) - 1);
        s_name[sizeof(s_name) - 1] = '\0';
    }

    if (s_stack_up) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(stack_up(), TAG, "stack up");
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_device_name(s_name), TAG, "set device name");

    char bda[18];
    bda_to_str(esp_bt_dev_get_address(), bda);
    ESP_LOGI(TAG, "advertising as \"%s\" (own address %s)", s_name, bda);

    ESP_RETURN_ON_ERROR(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE),
                        TAG, "scan mode");
    return ESP_OK;
}

void bt_audio_suspend(void)
{
    stack_down();
}

esp_err_t bt_audio_resume(void)
{
    if (s_stack_up) {
        return ESP_OK;
    }
    esp_err_t err = stack_up();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not bring Bluetooth back: %s", esp_err_to_name(err));
        return err;
    }
    esp_bt_gap_set_device_name(s_name);
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    ESP_LOGI(TAG, "Bluetooth stack powered up (\"%s\")", s_name);
    return ESP_OK;
}

bool bt_audio_is_streaming(void)
{
    return s_streaming;
}

bool bt_audio_is_connected(void)
{
    return s_connected;
}

bool bt_audio_stack_up(void)
{
    return s_stack_up;
}

void bt_audio_register_conn_cb(bt_audio_conn_cb_t cb)
{
    s_conn_cb = cb;
}

void bt_audio_register_rate_cb(bt_audio_rate_cb_t cb)
{
    s_rate_cb = cb;
}

void bt_audio_set_title_cb(bt_audio_title_cb_t cb)
{
    s_title_cb = cb;
}

void bt_audio_set_peer_name_cb(bt_audio_name_cb_t cb)
{
    s_name_cb = cb;
}

const char *bt_audio_codec_name(void)
{
    return s_codec;
}

void bt_audio_set_output_enabled(bool enabled)
{
    atomic_store(&s_output_enabled, enabled);
    ESP_LOGI(TAG, "PCM output %s", enabled ? "enabled" : "disabled (another source owns I2S)");
}

esp_err_t bt_audio_set_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    strncpy(s_name, name, sizeof(s_name) - 1);
    s_name[sizeof(s_name) - 1] = '\0';

    if (!s_stack_up) {
        return ESP_OK;   /* applied on the next resume */
    }
    esp_err_t err = esp_bt_gap_set_device_name(s_name);
    if (err == ESP_OK) {
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        ESP_LOGI(TAG, "device name now \"%s\"", s_name);
    }
    return err;
}

esp_err_t bt_audio_forget_peer(const uint8_t bda[6])
{
    if (bda == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_stack_up) {
        return ESP_OK;   /* nothing bonded while the stack is down */
    }
    esp_err_t err = esp_bt_gap_remove_bond_device((uint8_t *)bda);
    ESP_LOGI(TAG, "link key removal for %02x:%02x:%02x:%02x:%02x:%02x: %s",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5], esp_err_to_name(err));
    return err;
}

esp_err_t bt_audio_connect(const uint8_t bda[6])
{
    if (bda == NULL || !s_stack_up) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Only meaningful while disconnected: the sink supports one peer. */
    esp_err_t err = esp_a2d_sink_connect((uint8_t *)bda);
    ESP_LOGD(TAG, "reconnect attempt: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t avrc_passthrough(uint8_t code)
{
    if (!s_stack_up || !s_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_avrc_ct_send_passthrough_cmd(1, code, ESP_AVRC_PT_CMD_STATE_PRESSED);
    if (err != ESP_OK) {
        return err;
    }
    return esp_avrc_ct_send_passthrough_cmd(1, code, ESP_AVRC_PT_CMD_STATE_RELEASED);
}

esp_err_t bt_audio_transport(bt_transport_t action)
{
    switch (action) {
    case BT_TRANSPORT_NEXT:
        return avrc_passthrough(ESP_AVRC_PT_CMD_FORWARD);
    case BT_TRANSPORT_PREV:
        return avrc_passthrough(ESP_AVRC_PT_CMD_BACKWARD);
    case BT_TRANSPORT_TOGGLE:
    default:
        return avrc_passthrough(s_streaming ? ESP_AVRC_PT_CMD_PAUSE : ESP_AVRC_PT_CMD_PLAY);
    }
}
