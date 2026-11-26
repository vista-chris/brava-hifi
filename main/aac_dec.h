/**
 * @file aac_dec.h
 * @brief Thin wrapper around the vendored Helix AAC/HE-AAC decoder.
 *
 * Replaces AudioGeneratorAAC. Notably, the decoder state is allocated in PSRAM
 * via AACInitDecoderPre(): its SBR state alone is a 50,788-byte contiguous
 * block, which is exactly what starved the radio on the 4 MB ESP32.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct aac_dec aac_dec_t;

/** Allocate the decoder and its PCM buffer. NULL when out of memory. */
aac_dec_t *aac_dec_open(void);

void aac_dec_close(aac_dec_t *dec);

/**
 * Decode one frame that starts at @p buf (which must begin on an ADTS sync word).
 * Returns the number of bytes consumed, or a negative Helix error code.
 */
/**
 * Decode one frame, letting Helix find the frame boundary inside @p *in with
 * @p *left bytes available. Both are advanced by the bytes consumed. Returns 0
 * on success, or a negative value that encodes the decoder's error.
 *
 * Prefer this over aac_dec_decode() on a network stream: ADTS framing is the
 * decoder's business, and pre-slicing with our own length parse made Helix
 * reject valid frames (transport underflow) on about 7 % of them.
 */
int aac_dec_decode_stream(aac_dec_t *dec, uint8_t **in, int *left);

/** Decode one frame from an exactly-sized ADTS frame (kept for tests). */
int aac_dec_decode(aac_dec_t *dec, uint8_t *buf, int len);

/** Interleaved 16-bit PCM of the last decoded frame. */
const int16_t *aac_dec_pcm(const aac_dec_t *dec);

/** Samples per channel in the last decoded frame. */
size_t aac_dec_pcm_samples(const aac_dec_t *dec);

/** Stream rate as reported by the decoder, with SBR doubling applied. */
uint32_t aac_dec_rate(const aac_dec_t *dec);

/** 1 or 2 - mono streams are duplicated to stereo before reaching the DSP. */
uint8_t aac_dec_channels(const aac_dec_t *dec);

/** True when the decoder reported a doubled rate, i.e. SBR is active. */
bool aac_dec_sbr(const aac_dec_t *dec);

/** First ADTS sync offset in @p buf, or -1. */
int aac_dec_find_sync(const uint8_t *buf, int len);
