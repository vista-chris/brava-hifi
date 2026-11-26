/**
 * @file alac_dec.c
 * @brief ALAC (Apple Lossless Audio Codec) decoder for the AirPlay receiver.
 *
 * The bitstream layout, the adaptive Rice entropy coder and the adaptive FIR
 * predictor follow David Hammerton's MIT-licensed ALAC decoder (the one
 * shairport-sync uses, itself a rewrite of Apple's open-source ALACDecoder).
 * This version is specialised for the single configuration AirPlay sends
 * (16-bit stereo, one frame per RTP packet) and is hardened for a network
 * face: every read is bounds-checked, the "run of zeros" length is clamped to
 * the frame, and a malformed frame is rejected instead of writing past the
 * caller's buffer.
 */

#include "alac.h"

#include <string.h>

#include "esp_heap_caps.h"

/* --- bit reader ------------------------------------------------------------ */

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int bit;        /* 0..7, bits already consumed in buf[pos] */
    bool error;
} bitreader_t;

/** Read 0..32 bits, most significant first. Sets br->error past the end. */
static uint32_t br_bits(bitreader_t *br, int n)
{
    uint32_t value = 0;

    while (n > 0) {
        if (br->pos >= br->len) {
            br->error = true;
            return 0;
        }
        int available = 8 - br->bit;
        int take = n < available ? n : available;
        int shift = available - take;
        uint32_t byte = br->buf[br->pos];

        value = (value << take) | ((byte >> shift) & ((1u << take) - 1u));
        br->bit += take;
        if (br->bit == 8) {
            br->bit = 0;
            br->pos++;
        }
        n -= take;
    }
    return value;
}

/** Read one bit; the Rice decoder uses this in a tight loop. */
static inline int br_bit(bitreader_t *br)
{
    return (int)br_bits(br, 1);
}

/** Step back exactly one bit (the Rice coder's one-bit lookahead). */
static void br_unread_one(bitreader_t *br)
{
    if (br->error) {
        return;
    }
    if (br->bit > 0) {
        br->bit--;
    } else if (br->pos > 0) {
        br->pos--;
        br->bit = 7;
    } else {
        br->error = true;
    }
}

static int leading_zeros(uint32_t v)
{
    return v == 0 ? 32 : __builtin_clz(v);
}

/** Sign-extend the low @p bits of @p v. */
static inline int32_t sign_extend(uint32_t v, int bits)
{
    if (bits <= 0) {
        return 0;
    }
    if (bits >= 32) {
        return (int32_t)v;
    }
    uint32_t mask = (1u << bits) - 1u;
    uint32_t sign = 1u << (bits - 1);
    v &= mask;
    return (int32_t)((v ^ sign) - sign);
}

/* --- entropy decoder ------------------------------------------------------- */

#define RICE_THRESHOLD 8

/**
 * One Rice-coded value. @p k is the parameter, @p kmod_mask the "compressed
 * block" mask; the caller passes 0xffffffff for ordinary samples.
 */
static int32_t rice_value(bitreader_t *br, int read_sample_size, int k, uint32_t kmod_mask)
{
    int32_t x = 0;

    while (x <= RICE_THRESHOLD && br_bit(br)) {
        x++;
    }
    if (br->error) {
        return 0;
    }

    if (x > RICE_THRESHOLD) {
        /* Escape: the sample follows as a raw two's-complement value. */
        uint32_t raw = br_bits(br, read_sample_size);
        if (read_sample_size < 32) {
            raw &= (1u << read_sample_size) - 1u;
        }
        x = (int32_t)raw;
    } else if (k != 1) {
        uint32_t extra = br_bits(br, k);
        x *= (int32_t)(((1u << k) - 1u) & kmod_mask);
        if (extra > 1) {
            x += (int32_t)(extra - 1);
        } else {
            br_unread_one(br);
        }
    }
    return x;
}

/**
 * Decode @p count residual samples. @p history_mult is the per-channel
 * "ricemodifier" already scaled by the frame's "pb" (the caller passes
 * ricemodifier * pb / 4, exactly as the reference decoder does).
 */
static bool rice_decode(bitreader_t *br, int32_t *out, int count, int read_sample_size,
                        int initial_history, int kmod, int history_mult, uint32_t kmod_mask)
{
    int history = initial_history;
    int sign_modifier = 0;

    for (int i = 0; i < count; i++) {
        int k = 31 - kmod - leading_zeros((uint32_t)((history >> 9) + 3));
        if (k < 0) {
            k += kmod;
        } else {
            k = kmod;
        }

        int32_t decoded = rice_value(br, read_sample_size, k, 0xFFFFFFFFu);
        if (br->error) {
            return false;
        }

        decoded += sign_modifier;
        int32_t value = (decoded + 1) / 2;      /* arithmetic shift, sign in bit 0 */
        if (decoded & 1) {
            value = -value;
        }
        out[i] = value;

        sign_modifier = 0;
        history += (int)(decoded * history_mult) - ((history * history_mult) >> 9);
        if (decoded > 0xFFFF) {
            history = 0xFFFF;
        }

        /* "Compressed block of zeros": a short run length follows, coded with a
         * different k. The run is clamped to the frame: a corrupted stream must
         * not be able to memset past out[count]. */
        if (history < 128 && i + 1 < count) {
            sign_modifier = 1;
            k = leading_zeros((uint32_t)history) + ((history + 16) / 64) - 24;
            int32_t block = rice_value(br, 16, k, kmod_mask);
            if (br->error) {
                return false;
            }
            if (block > 0) {
                if (block > count - i - 1) {
                    block = count - i - 1;
                }
                memset(&out[i + 1], 0, (size_t)block * sizeof(*out));
                i += (int)block;
            }
            if (block > 0xFFFF) {
                sign_modifier = 0;
            }
            history = 0;
        }
    }
    return true;
}

/* --- adaptive FIR predictor ------------------------------------------------ */

#define SIGN_ONLY(v) ((v) < 0 ? -1 : ((v) > 0 ? 1 : 0))

/**
 * Reverse the adaptive FIR prediction filter. @p error holds the residuals on
 * entry; @p out receives the reconstructed samples. The coefficient table is
 * adapted in place while decoding, so it has to be a private copy.
 */
static void fir_decode(const int32_t *error, int32_t *out, int count, int read_sample_size,
                       const int16_t *coef_table, int coef_count, int quantisation)
{
    int16_t coef[32];
    int32_t rounding = quantisation > 0 ? ((int32_t)1 << (quantisation - 1)) : 0;

    if (count <= 0) {
        return;
    }
    if (coef_count > 32) {
        coef_count = 32;
    }
    memcpy(coef, coef_table, (size_t)coef_count * sizeof(coef[0]));

    out[0] = error[0];
    if (coef_count == 0) {
        if (count > 1) {
            memcpy(out + 1, error + 1, (size_t)(count - 1) * sizeof(*out));
        }
        return;
    }

    if (coef_count == 0x1f) {
        /* Worst case the format allows: each sample differs from the previous
         * one only by the residual. */
        for (int i = 0; i < count - 1; i++) {
            out[i + 1] = sign_extend((uint32_t)(out[i] + error[i + 1]), read_sample_size);
        }
        return;
    }

    /* Warm-up: the first coef_count samples are predicted one order lower. */
    for (int i = 0; i < coef_count && i + 1 < count; i++) {
        out[i + 1] = sign_extend((uint32_t)(out[i] + error[i + 1]), read_sample_size);
    }

    for (int i = coef_count + 1; i < count; i++) {
        int base = i - coef_count - 1;
        int32_t sum = 0;
        int32_t err = error[i];

        for (int j = 0; j < coef_count; j++) {
            sum += (out[base + coef_count - j] - out[base]) * coef[j];
        }

        int32_t value = rounding + sum;
        value >>= quantisation;
        value += out[base] + err;
        out[i] = sign_extend((uint32_t)value, read_sample_size);

        /* Adapt the coefficients towards the residual, as the reference
         * decoder does. The window is anchored on out[base]. */
        if (err > 0) {
            for (int p = coef_count - 1; p >= 0 && err > 0; p--) {
                int32_t v = out[base] - out[base + coef_count - p];
                int sign = SIGN_ONLY(v);
                coef[p] = (int16_t)(coef[p] - sign);
                v *= sign;
                err -= (v >> quantisation) * (coef_count - p);
            }
        } else if (err < 0) {
            for (int p = coef_count - 1; p >= 0 && err < 0; p--) {
                int32_t v = out[base] - out[base + coef_count - p];
                int sign = -SIGN_ONLY(v);
                coef[p] = (int16_t)(coef[p] - sign);
                v *= sign;
                err -= (v >> quantisation) * (coef_count - p);
            }
        }
    }
}

/* --- frame ---------------------------------------------------------------- */

typedef struct {
    int prediction_type;
    int quantisation;
    int rice_modifier;
    int coef_count;
    int16_t coef[32];
} channel_params_t;

/**
 * Read one channel's predictor description. Both channels' descriptions come
 * before either channel's Rice data, so this is split from the decode step.
 */
static bool read_channel_params(bitreader_t *br, channel_params_t *params)
{
    params->prediction_type = (int)br_bits(br, 4);
    params->quantisation = (int)br_bits(br, 4);
    params->rice_modifier = (int)br_bits(br, 3);
    params->coef_count = (int)br_bits(br, 5);

    if (br->error || params->quantisation > 31 || params->coef_count > 32) {
        return false;
    }
    for (int i = 0; i < params->coef_count; i++) {
        params->coef[i] = (int16_t)br_bits(br, 16);
    }
    return !br->error;
}

/** Decode one channel's Rice-coded residuals and run the predictor. */
static bool decode_channel(bitreader_t *br, alac_dec_t *dec, const channel_params_t *params,
                           int count, int read_sample_size, int32_t *residual, int32_t *out)
{
    if (params->prediction_type != 0) {
        /* Only the adaptive FIR prediction is defined for AirPlay streams. */
        return false;
    }

    if (!rice_decode(br, residual, count, read_sample_size, dec->rice_initial_history,
                     dec->rice_kmodifier, params->rice_modifier * dec->rice_history_mult / 4,
                     (uint32_t)((1u << dec->rice_kmodifier) - 1u))) {
        return false;
    }
    fir_decode(residual, out, count, read_sample_size, params->coef, params->coef_count,
               params->quantisation);
    return true;
}

int alac_decode(alac_dec_t *dec, const uint8_t *in, size_t in_len, int16_t *out,
                size_t out_capacity, size_t *out_bytes)
{
    bitreader_t br = {
        .buf = in,
        .len = in_len,
        .pos = 0,
        .bit = 0,
        .error = false,
    };

    if (dec == NULL || in == NULL || out == NULL || out_bytes == NULL) {
        return 0;
    }
    *out_bytes = 0;

    int channels = (int)br_bits(&br, 3);        /* 0 mono, 1 stereo */
    if (br.error || channels > 1) {
        return 0;
    }

    int count = dec->max_samples;
    br_bits(&br, 4);                            /* unknown, always 0 */
    br_bits(&br, 12);                           /* unknown, always 0 */
    int has_size = (int)br_bits(&br, 1);
    int uncompressed_bytes = (int)br_bits(&br, 2);
    int is_raw = (int)br_bits(&br, 1);
    if (br.error) {
        return 0;
    }

    if (has_size) {
        uint32_t size = br_bits(&br, 32);
        if (br.error || size == 0 || size > (uint32_t)dec->max_samples) {
            return 0;
        }
        count = (int)size;
    }
    if (count <= 0) {
        return 0;
    }

    /* Stereo residuals carry one extra bit (the interlacing difference). */
    int read_sample_size = dec->sample_size - uncompressed_bytes * 8 + (channels == 1 ? 1 : 0);
    if (read_sample_size <= 0 || read_sample_size > 32) {
        return 0;
    }

    int32_t *a = dec->out_a;
    int32_t *b = dec->out_b;

    if (is_raw) {
        if (channels == 1) {
            for (int i = 0; i < count; i++) {
                a[i] = sign_extend(br_bits(&br, dec->sample_size), dec->sample_size);
                b[i] = sign_extend(br_bits(&br, dec->sample_size), dec->sample_size);
            }
        } else {
            for (int i = 0; i < count; i++) {
                a[i] = sign_extend(br_bits(&br, dec->sample_size), dec->sample_size);
            }
        }
        if (br.error) {
            return 0;
        }
        for (int i = 0; i < count; i++) {
            out[i * 2] = (int16_t)a[i];
            out[i * 2 + 1] = (int16_t)(channels == 1 ? b[i] : a[i]);
        }
    } else {
        channel_params_t params_a;
        channel_params_t params_b;
        int interlacing_shift = (int)br_bits(&br, 8);
        int interlacing_weight = (int)br_bits(&br, 8);

        /* The shift is an 8-bit field but only values below 32 are meaningful;
         * clamp it so a malformed frame cannot turn into an undefined shift. */
        if (interlacing_shift > 31) {
            interlacing_shift = 31;
        }

        if (!read_channel_params(&br, &params_a)) {
            return 0;
        }
        if (channels == 1) {
            if (!read_channel_params(&br, &params_b)) {
                return 0;
            }
        }

        /* Low-order bytes of 24-bit samples come before the residuals. AirPlay
         * sends 16-bit audio, so these only ever appear if a 24-bit stream is
         * negotiated; they are consumed to keep the bit position correct. */
        if (uncompressed_bytes) {
            for (int i = 0; i < count; i++) {
                br_bits(&br, uncompressed_bytes * 8);
                if (channels == 1) {
                    br_bits(&br, uncompressed_bytes * 8);
                }
            }
            if (br.error) {
                return 0;
            }
        }

        if (!decode_channel(&br, dec, &params_a, count, read_sample_size, dec->error_a, a)) {
            return 0;
        }
        if (channels == 1) {
            if (!decode_channel(&br, dec, &params_b, count, read_sample_size, dec->error_b, b)) {
                return 0;
            }
        }

        /* De-interlace. The weighted form reconstructs the right channel from
         * the mid/right-difference pair. */
        if (channels == 0) {
            for (int i = 0; i < count; i++) {
                out[i * 2] = (int16_t)a[i];
                out[i * 2 + 1] = (int16_t)a[i];
            }
        } else if (interlacing_weight) {
            for (int i = 0; i < count; i++) {
                int32_t mid_right = a[i];
                int32_t difference = b[i];
                int32_t right = mid_right - ((difference * interlacing_weight) >> interlacing_shift);
                int32_t left = right + difference;
                out[i * 2] = (int16_t)left;
                out[i * 2 + 1] = (int16_t)right;
            }
        } else {
            for (int i = 0; i < count; i++) {
                out[i * 2] = (int16_t)a[i];
                out[i * 2 + 1] = (int16_t)b[i];
            }
        }
    }

    size_t bytes = (size_t)count * 2 * sizeof(int16_t);
    if (bytes > out_capacity) {
        return 0;
    }
    *out_bytes = bytes;
    return count;
}

/* --- lifecycle ------------------------------------------------------------- */

static int32_t *alloc_buffer(int max_samples)
{
    int32_t *p = heap_caps_malloc((size_t)max_samples * sizeof(int32_t), MALLOC_CAP_INTERNAL);
    if (p != NULL) {
        memset(p, 0, (size_t)max_samples * sizeof(int32_t));
    }
    return p;
}

alac_dec_t *alac_create(int max_samples, int sample_size, int channels)
{
    if (max_samples <= 0 || max_samples > 4096 || (channels != 1 && channels != 2)) {
        return NULL;
    }
    if (sample_size != 16 && sample_size != 24) {
        return NULL;
    }

    alac_dec_t *dec = heap_caps_calloc(1, sizeof(*dec), MALLOC_CAP_INTERNAL);
    if (dec == NULL) {
        return NULL;
    }

    dec->max_samples = max_samples;
    dec->sample_size = sample_size;
    dec->channels = channels;
    dec->bytes_per_frame = channels * (sample_size / 8);

    /* AirPlay's SDP parameter set: pb=40, mb=10, kb=14. */
    dec->rice_history_mult = 40;
    dec->rice_initial_history = 10;
    dec->rice_kmodifier = 14;

    dec->error_a = alloc_buffer(max_samples);
    dec->error_b = alloc_buffer(max_samples);
    dec->out_a = alloc_buffer(max_samples);
    dec->out_b = alloc_buffer(max_samples);
    if (dec->error_a == NULL || dec->error_b == NULL || dec->out_a == NULL || dec->out_b == NULL) {
        alac_free(dec);
        return NULL;
    }
    return dec;
}

void alac_free(alac_dec_t *dec)
{
    if (dec == NULL) {
        return;
    }
    heap_caps_free(dec->error_a);
    heap_caps_free(dec->error_b);
    heap_caps_free(dec->out_a);
    heap_caps_free(dec->out_b);
    heap_caps_free(dec->uncompressed_a);
    heap_caps_free(dec->uncompressed_b);
    heap_caps_free(dec);
}
