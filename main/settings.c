/**
 * @file settings.c
 * @brief NVS persistence for the BRAVA settings.
 */

#include "settings.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "radio.h"

static const char *TAG = "settings";

#define NS_NAME          "hifi_audio"
#define K_VOL_MASTER     "volMaster"
#define K_VOL_MASTER_AUX "volMasterAux"
#define K_VOL_RADIO      "volMasterRad"
#define K_VOL_AIRPLAY    "volMasterAip"
#define K_VOL_FRONT      "volFront"
#define K_VOL_SURR       "volSurr"
#define K_VOL_CENTER     "volCenter"
#define K_VOL_SUB        "volSub"
#define K_BRIGHTNESS     "brightness"
#define K_OP_MODE        "opMode"
#define K_SOUND_MODE     "soundMode"
#define K_POWER          "isPowOn"
#define K_BT_NAME        "btName"
#define K_PEER_BDA       "peerBda"
#define K_STATION        "radioStn"
#define K_CFG_VERSION    "cfgVer"

#define CURRENT_CONFIG_VERSION 1

/* Last state written to NVS, so a debounced save only touches changed keys. */
static brava_settings_t s_saved;
static bool s_saved_valid = false;

static uint8_t clamp_vol(int v)
{
    if (v < BRAVA_MIN_VOLUME) {
        return BRAVA_MIN_VOLUME;
    }
    if (v > BRAVA_MAX_VOLUME) {
        return BRAVA_MAX_VOLUME;
    }
    return (uint8_t)v;
}

static bool text_is_plausible(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    size_t len = strnlen(s, BRAVA_BT_NAME_MAX + 1);
    if (len == 0 || len > BRAVA_BT_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)s[i] < 0x20) {
            return false;
        }
    }
    return true;
}

esp_err_t settings_init(brava_settings_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs_flash_init");

    memset(out, 0, sizeof(*out));
    out->vol_bt = 40;
    out->vol_aux = 40;
    out->vol_radio = 40;
    out->vol_airplay = 40;
    out->trims[0] = 54;
    out->trims[1] = 54;
    out->trims[2] = 54;
    out->trims[3] = 54;
    out->brightness = 4;
    out->mode = BRAVA_MODE_BLUETOOTH;
    out->sound_mode = 0;
    out->powered = true;
    snprintf(out->bt_name, sizeof(out->bt_name), "BRAVA-Audio");
    out->station = 0;

    nvs_handle_t h;
    err = nvs_open(NS_NAME, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no stored settings yet - using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs_open ro");

    int32_t i32 = 0;
    uint8_t u8 = 0;
    size_t blob_len = 0;

    if (nvs_get_i32(h, K_VOL_MASTER, &i32) == ESP_OK) {
        out->vol_bt = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_MASTER_AUX, &i32) == ESP_OK) {
        out->vol_aux = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_RADIO, &i32) == ESP_OK) {
        out->vol_radio = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_AIRPLAY, &i32) == ESP_OK) {
        out->vol_airplay = clamp_vol(i32);
    }
    /* A blank device used to boot with the front pair louder than default; use
     * the same 54 the sketch falls back to. */
    if (nvs_get_i32(h, K_VOL_FRONT, &i32) == ESP_OK) {
        out->trims[0] = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_SURR, &i32) == ESP_OK) {
        out->trims[1] = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_CENTER, &i32) == ESP_OK) {
        out->trims[2] = clamp_vol(i32);
    }
    if (nvs_get_i32(h, K_VOL_SUB, &i32) == ESP_OK) {
        out->trims[3] = clamp_vol(i32);
    }
    if (nvs_get_u8(h, K_BRIGHTNESS, &u8) == ESP_OK) {
        out->brightness = u8 > 7 ? 7 : u8;
    }
    if (nvs_get_u8(h, K_OP_MODE, &u8) == ESP_OK &&
        (u8 == BRAVA_MODE_BLUETOOTH || u8 == BRAVA_MODE_AUX || u8 == BRAVA_MODE_RADIO ||
         u8 == BRAVA_MODE_AIRPLAY)) {
        out->mode = u8;
    }
    if (nvs_get_u8(h, K_SOUND_MODE, &u8) == ESP_OK && u8 < BRAVA_NUM_SOUND_MODES) {
        out->sound_mode = u8;
    }
    /* Clamp against the table the radio actually ships, not a second copy of
     * the number: the two disagreed (25 vs 42) and the smaller one won. */
    if (nvs_get_u8(h, K_STATION, &u8) == ESP_OK && u8 < radio_station_count()) {
        out->station = u8;
    }
    if (nvs_get_u8(h, K_POWER, &u8) == ESP_OK) {
        out->powered = (u8 != 0);
    }
    blob_len = sizeof(out->bt_name);
    if (nvs_get_str(h, K_BT_NAME, out->bt_name, &blob_len) != ESP_OK ||
        !text_is_plausible(out->bt_name)) {
        snprintf(out->bt_name, sizeof(out->bt_name), "BRAVA-Audio");
    }
    blob_len = sizeof(out->peer_bda);
    out->have_peer = (nvs_get_blob(h, K_PEER_BDA, out->peer_bda, &blob_len) == ESP_OK &&
                      blob_len == sizeof(out->peer_bda));
    nvs_close(h);

    {
        uint8_t version = 0;
        if (nvs_open(NS_NAME, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u8(h, K_CFG_VERSION, &version);
            nvs_close(h);
        }
        if (version != CURRENT_CONFIG_VERSION) {
            ESP_LOGI(TAG, "config version %u -> %u (defaults fill any changed key)",
                     version, CURRENT_CONFIG_VERSION);
            if (nvs_open(NS_NAME, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_u8(h, K_CFG_VERSION, (uint8_t)CURRENT_CONFIG_VERSION);
                nvs_commit(h);
                nvs_close(h);
            }
        }
    }

    ESP_LOGI(TAG, "loaded: vol %u/%u/%u/%u trims %u/%u/%u/%u bright %u mode %u snd %u",
             out->vol_bt, out->vol_aux, out->vol_radio, out->vol_airplay,
             out->trims[0], out->trims[1], out->trims[2], out->trims[3],
             out->brightness, out->mode, out->sound_mode);
    return ESP_OK;
}

esp_err_t settings_save_if_changed(const brava_settings_t *s)
{
    if (s == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Compare each field with the last state written and touch only the keys
     * that differ. The caller debounces this to one call every 2 s, but a volume
     * nudge still used to rewrite all fifteen keys; NVS rewrites whole pages, so
     * that is real flash wear for one changed byte. Without a baseline (the
     * first save after boot) every key is written. */
    const brava_settings_t *prev = s_saved_valid ? &s_saved : NULL;

    const bool vol_bt = prev == NULL || s->vol_bt != prev->vol_bt;
    const bool vol_aux = prev == NULL || s->vol_aux != prev->vol_aux;
    const bool vol_radio = prev == NULL || s->vol_radio != prev->vol_radio;
    const bool vol_airplay = prev == NULL || s->vol_airplay != prev->vol_airplay;
    bool trim[4];
    for (int i = 0; i < 4; i++) {
        trim[i] = prev == NULL || s->trims[i] != prev->trims[i];
    }
    const bool brightness = prev == NULL || s->brightness != prev->brightness;
    const bool mode = prev == NULL || s->mode != prev->mode;
    const bool sound_mode = prev == NULL || s->sound_mode != prev->sound_mode;
    const bool station = prev == NULL || s->station != prev->station;
    const bool power = prev == NULL || s->powered != prev->powered;
    const bool bt_name =
        prev == NULL || strncmp(s->bt_name, prev->bt_name, sizeof(s->bt_name)) != 0;
    /* The peer key is a blob and its presence matters: forgetting a peer has to
     * erase the key, not rewrite the old address. */
    const bool peer = prev == NULL || s->have_peer != prev->have_peer ||
                      (s->have_peer &&
                       memcmp(s->peer_bda, prev->peer_bda, sizeof(s->peer_bda)) != 0);

    bool any = vol_bt || vol_aux || vol_radio || vol_airplay || brightness || mode ||
               sound_mode || station || power || bt_name || peer;
    for (int i = 0; i < 4; i++) {
        any = any || trim[i];
    }
    if (!any) {
        return ESP_OK;
    }

    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NS_NAME, NVS_READWRITE, &h), TAG, "nvs_open rw");

    unsigned written = 0;
    if (vol_bt) {
        nvs_set_i32(h, K_VOL_MASTER, s->vol_bt);
        written++;
    }
    if (vol_aux) {
        nvs_set_i32(h, K_VOL_MASTER_AUX, s->vol_aux);
        written++;
    }
    if (vol_radio) {
        nvs_set_i32(h, K_VOL_RADIO, s->vol_radio);
        written++;
    }
    if (vol_airplay) {
        nvs_set_i32(h, K_VOL_AIRPLAY, s->vol_airplay);
        written++;
    }
    static const char *const k_trim_keys[4] = {
        K_VOL_FRONT, K_VOL_SURR, K_VOL_CENTER, K_VOL_SUB,
    };
    for (int i = 0; i < 4; i++) {
        if (trim[i]) {
            nvs_set_i32(h, k_trim_keys[i], s->trims[i]);
            written++;
        }
    }
    if (brightness) {
        nvs_set_u8(h, K_BRIGHTNESS, s->brightness);
        written++;
    }
    if (mode) {
        nvs_set_u8(h, K_OP_MODE, s->mode);
        written++;
    }
    if (sound_mode) {
        nvs_set_u8(h, K_SOUND_MODE, s->sound_mode);
        written++;
    }
    if (station) {
        nvs_set_u8(h, K_STATION, s->station);
        written++;
    }
    if (power) {
        nvs_set_u8(h, K_POWER, s->powered ? 1 : 0);
        written++;
    }
    if (bt_name) {
        nvs_set_str(h, K_BT_NAME, s->bt_name);
        written++;
    }
    if (peer) {
        if (s->have_peer) {
            nvs_set_blob(h, K_PEER_BDA, s->peer_bda, sizeof(s->peer_bda));
        } else {
            nvs_erase_key(h, K_PEER_BDA);
        }
        written++;
    }

    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    ESP_RETURN_ON_ERROR(err, TAG, "nvs_commit");

    s_saved = *s;
    s_saved_valid = true;
    ESP_LOGI(TAG, "settings saved (%u key%s)", written, written == 1 ? "" : "s");
    return ESP_OK;
}

uint8_t *settings_volume_for(brava_settings_t *settings, uint8_t mode)
{
    switch (mode) {
    case BRAVA_MODE_AUX:
        return &settings->vol_aux;
    case BRAVA_MODE_RADIO:
        return &settings->vol_radio;
    case BRAVA_MODE_AIRPLAY:
        return &settings->vol_airplay;
    case BRAVA_MODE_BLUETOOTH:
    default:
        return &settings->vol_bt;
    }
}

void settings_volume_db_text(int step, char out[5])
{
    /* Mirror of the sketch's showVolume(): 1 dB per step, unity at 60. */
    out[0] = ' ';
    out[1] = ' ';
    out[2] = ' ';
    out[3] = ' ';
    out[4] = '\0';

    if (step <= BRAVA_MIN_VOLUME) {
        out[0] = '-';
        out[1] = '-';
        out[2] = '-';
        out[3] = '-';
        return;
    }
    if (step > BRAVA_MAX_VOLUME) {
        step = BRAVA_MAX_VOLUME;
    }

    int db = step - BRAVA_MAX_VOLUME;
    if (db == 0) {
        out[3] = '0';
        return;
    }

    int mag = db < 0 ? -db : db;
    char sign = db > 0 ? '+' : '-';
    if (mag >= 10) {
        out[1] = sign;
        out[2] = (char)('0' + mag / 10);
        out[3] = (char)('0' + mag % 10);
    } else {
        out[2] = sign;
        out[3] = (char)('0' + mag);
    }
}
