/**
 * @file aac_dec.c
 * @brief Helix AAC decoder wrapper.
 */

#include "aac_dec.h"

#include <stdlib.h>
#include <string.h>

#include "aacdec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "aac_dec";

/* Generous: PSInfoBase (~26 KB) + PSInfoSBR (50,788 B in one block) + work
 * buffers. All of it lives in PSRAM so internal RAM stays free for the radio
 * and the Bluetooth stack. */
#define AAC_STATE_BYTES (128 * 1024)

/* Decoder output: nChans * 2048 samples for a stereo HE-AAC frame, exactly the
 * size the patched AudioGeneratorAAC allocates (it used to write 4 KB past a
 * 4096-byte block on every SBR frame). */
#define AAC_PCM_SAMPLES (2048 * 2)

struct aac_dec {
    HAACDecoder handle;
    void *state_mem;      /* PSRAM block handed to AACInitDecoderPre */
    int16_t *pcm;         /* internal RAM: DMA-adjacent, written every frame */
    uint32_t rate;
    uint8_t channels;
    bool sbr;
};

static int16_t s_dummy_pcm[2];

int aac_dec_find_sync(const uint8_t *buf, int len)
{
    if (buf == NULL || len <= 0) {
        return -1;
    }
    return AACFindSyncWord((unsigned char *)buf, len);
}

aac_dec_t *aac_dec_open(void)
{
    aac_dec_t *dec = calloc(1, sizeof(*dec));
    if (dec == NULL) {
        return NULL;
    }

    /* Preallocated path: keeps the large contiguous SBR block off internal RAM. */
    dec->state_mem = heap_caps_malloc(AAC_STATE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dec->state_mem != NULL) {
        dec->handle = AACInitDecoderPre(dec->state_mem, AAC_STATE_BYTES);
    }
    if (dec->handle == NULL) {
        ESP_LOGW(TAG, "PSRAM preallocation failed - falling back to internal heap");
        if (dec->state_mem != NULL) {
            heap_caps_free(dec->state_mem);
            dec->state_mem = NULL;
        }
        dec->handle = AACInitDecoder();
    }
    if (dec->handle == NULL) {
        ESP_LOGE(TAG, "AAC decoder allocation failed");
        free(dec);
        return NULL;
    }

    dec->pcm = heap_caps_malloc(AAC_PCM_SAMPLES * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (dec->pcm == NULL) {
        AACFreeDecoder(dec->handle);
        if (dec->state_mem != NULL) {
            heap_caps_free(dec->state_mem);
        }
        free(dec);
        return NULL;
    }

    ESP_LOGI(TAG, "Helix AAC ready (state %d KB in %s)", AAC_STATE_BYTES / 1024,
             dec->state_mem != NULL ? "PSRAM" : "internal RAM");
    return dec;
}

void aac_dec_close(aac_dec_t *dec)
{
    if (dec == NULL) {
        return;
    }
    if (dec->handle != NULL) {
        AACFreeDecoder(dec->handle);
    }
    if (dec->pcm != NULL) {
        heap_caps_free(dec->pcm);
    }
    if (dec->state_mem != NULL) {
        heap_caps_free(dec->state_mem);
    }
    free(dec);
}

int aac_dec_decode_stream(aac_dec_t *dec, uint8_t **in, int *left)
{
    if (dec == NULL || dec->handle == NULL || in == NULL || left == NULL) {
        return -1;
    }

    int ret = AACDecode(dec->handle, in, left, dec->pcm);
    if (ret != 0) {
        return -1000 - ret;   /* distinguishable from a consumed-byte count */
    }

    AACFrameInfo info;
    AACGetLastFrameInfo(dec->handle, &info);
    dec->rate = info.sampRateOut;
    dec->channels = info.nChans;
    dec->sbr = (info.sampRateOut > 24000);
    return 0;
}

int aac_dec_decode(aac_dec_t *dec, uint8_t *buf, int len)
{
    if (dec == NULL || dec->handle == NULL || buf == NULL || len <= 0) {
        return -1;
    }

    unsigned char *in = buf;
    int left = len;
    int ret = AACDecode(dec->handle, &in, &left, dec->pcm);
    if (ret != 0) {
        return -1000 - ret;   /* distinguishable from a consumed-byte count */
    }

    AACFrameInfo info;
    AACGetLastFrameInfo(dec->handle, &info);
    dec->rate = info.sampRateOut;
    dec->channels = info.nChans;
    /* Helix reports the SBR-doubled rate, so anything above the 24 kHz core band
     * means spectral band replication is active. */
    dec->sbr = (info.sampRateOut > 24000);

    return len - left;
}

const int16_t *aac_dec_pcm(const aac_dec_t *dec)
{
    return dec != NULL && dec->pcm != NULL ? dec->pcm : s_dummy_pcm;
}

size_t aac_dec_pcm_samples(const aac_dec_t *dec)
{
    if (dec == NULL || dec->channels == 0) {
        return 0;
    }
    AACFrameInfo info;
    AACGetLastFrameInfo(dec->handle, &info);
    return (size_t)(info.outputSamps / dec->channels);
}

uint32_t aac_dec_rate(const aac_dec_t *dec)
{
    return dec != NULL ? dec->rate : 0;
}

uint8_t aac_dec_channels(const aac_dec_t *dec)
{
    return dec != NULL ? dec->channels : 0;
}

bool aac_dec_sbr(const aac_dec_t *dec)
{
    return dec != NULL && dec->sbr;
}
