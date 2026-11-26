/**
 * @file mp3_dec.c
 * @brief MP3 framing plus the vendored Helix decoder.
 */

#include "mp3_dec.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mp3dec.h"

static const char *TAG = "mp3_dec";

/* MPEG1 Layer III tops out at 1152 samples per channel; 2 channels interleaved. */
#define MP3_MAX_SAMPLES_PER_CH 1152
#define MP3_PCM_INTS           (MP3_MAX_SAMPLES_PER_CH * 2)

struct mp3_dec {
    HMP3Decoder handle;
    int16_t *pcm;      /* internal RAM: the I2S DMA cannot read PSRAM */
    size_t samples;    /* per channel, last frame */
    uint8_t channels;
    uint32_t rate;
};

/* bitrate index -> kbps, indexed [layer][index]; layer 0 = Layer I ... 2 = III */
static const int16_t k_bitrate_mpeg1[3][16] = {
    {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0},
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},
    {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
};
static const int16_t k_bitrate_mpeg2[3][16] = {
    {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0},
    {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
    {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
};
/* [version group][samplerate index]: 0 = MPEG1, 1 = MPEG2, 2 = MPEG2.5 */
static const int32_t k_samplerate[3][3] = {
    {44100, 48000, 32000},
    {22050, 24000, 16000},
    {11025, 12000, 8000},
};

mp3_dec_t *mp3_dec_create(void)
{
    mp3_dec_t *dec = calloc(1, sizeof(*dec));
    if (dec == NULL) {
        return NULL;
    }
    dec->pcm = heap_caps_malloc(MP3_PCM_INTS * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    dec->handle = MP3InitDecoder();
    if (dec->pcm == NULL || dec->handle == NULL) {
        ESP_LOGE(TAG, "MP3 decoder allocation failed");
        mp3_dec_destroy(dec);
        return NULL;
    }
    ESP_LOGI(TAG, "MP3 decoder ready (%d bytes PCM)", (int)(MP3_PCM_INTS * sizeof(int16_t)));
    return dec;
}

void mp3_dec_destroy(mp3_dec_t *dec)
{
    if (dec == NULL) {
        return;
    }
    if (dec->handle != NULL) {
        MP3FreeDecoder(dec->handle);
    }
    free(dec->pcm);
    free(dec);
}

int mp3_dec_id3_tag_len(const uint8_t *buf, int avail)
{
    if (avail < 10 || buf[0] != 'I' || buf[1] != 'D' || buf[2] != '3') {
        return 0;
    }
    int size = ((buf[6] & 0x7F) << 21) | ((buf[7] & 0x7F) << 14) |
               ((buf[8] & 0x7F) << 7) | (buf[9] & 0x7F);
    int total = 10 + size;              /* footer is counted in size when present */
    if (total > avail) {
        return -1;                      /* tag not fully buffered yet */
    }
    return total;
}

/** Parse a frame header at @p p. Returns frame length, or -1 if invalid. */
static int frame_length(const uint8_t *p)
{
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) {
        return -1;
    }
    int version_bits = (p[1] >> 3) & 0x03;   /* 3 = MPEG1, 2 = MPEG2, 0 = 2.5 */
    int layer_bits = (p[1] >> 1) & 0x03;     /* 3 = I, 2 = II, 1 = III */
    if (version_bits == 1 || layer_bits == 0) {
        return -1;
    }

    int layer = 3 - layer_bits;              /* 0 = I, 1 = II, 2 = III */
    int bitrate_index = (p[2] >> 4) & 0x0F;
    int sr_index = (p[2] >> 2) & 0x03;
    int padding = (p[2] >> 1) & 0x01;
    if (bitrate_index == 0 || bitrate_index == 15 || sr_index == 3) {
        return -1;
    }

    int version_group = (version_bits == 3) ? 0 : (version_bits == 2 ? 1 : 2);
    int bitrate = (version_group == 0) ? k_bitrate_mpeg1[layer][bitrate_index]
                                       : k_bitrate_mpeg2[layer][bitrate_index];
    int samplerate = k_samplerate[version_group][sr_index];
    if (bitrate <= 0 || samplerate <= 0) {
        return -1;
    }

    int len;
    if (layer == 0) {                        /* Layer I */
        len = (12 * bitrate * 1000 / samplerate + padding) * 4;
    } else if (layer == 1 || version_group == 0) {   /* Layer II, or Layer III MPEG1 */
        len = 144 * bitrate * 1000 / samplerate + padding;
    } else {                                 /* Layer III MPEG2 / MPEG2.5 */
        len = 72 * bitrate * 1000 / samplerate + padding;
    }
    return (len > 4) ? len : -1;
}

int mp3_dec_find_frame(const uint8_t *buf, int avail, int *frame_len)
{
    for (int i = 0; i + 4 <= avail; i++) {
        if (buf[i] != 0xFF) {
            continue;
        }
        int len = frame_length(buf + i);
        if (len < 0) {
            continue;
        }
        if (i + len > avail) {
            return -1;      /* header is valid but the frame is still arriving */
        }
        *frame_len = len;
        return i;
    }
    return -1;
}

int mp3_dec_decode(mp3_dec_t *dec, const uint8_t *frame, int frame_len)
{
    if (dec == NULL || dec->handle == NULL || frame == NULL || frame_len <= 0) {
        return -1;
    }

    unsigned char *in = (unsigned char *)frame;
    int left = frame_len;
    int err = MP3Decode(dec->handle, &in, &left, dec->pcm, 0);
    if (err != 0) {
        return -1000 - err;     /* distinguishable from a sample count */
    }

    MP3FrameInfo info;
    MP3GetLastFrameInfo(dec->handle, &info);
    dec->rate = (uint32_t)info.samprate;
    dec->channels = (uint8_t)info.nChans;
    dec->samples = info.nChans > 0 ? (size_t)(info.outputSamps / info.nChans) : 0;
    return 0;
}

const int16_t *mp3_dec_pcm(const mp3_dec_t *dec)
{
    static const int16_t silent[2] = {0, 0};
    return (dec != NULL && dec->pcm != NULL) ? dec->pcm : silent;
}

size_t mp3_dec_pcm_samples(const mp3_dec_t *dec)
{
    return dec != NULL ? dec->samples : 0;
}

uint8_t mp3_dec_channels(const mp3_dec_t *dec)
{
    return dec != NULL ? dec->channels : 0;
}

uint32_t mp3_dec_rate(const mp3_dec_t *dec)
{
    return dec != NULL ? dec->rate : 0;
}
