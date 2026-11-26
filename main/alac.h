/**
 * @file alac.h
 * @brief ALAC (Apple Lossless) decoder used by the AirPlay receiver.
 *
 * AirPlay 1 sends Apple Lossless frames, one per RTP packet: 352 frames of
 * 16-bit stereo in the default SDP parameter set
 * (`a=fmtp:96 352 0 16 40 10 14 2 ...`).  The decoder is therefore created for a
 * fixed 16-bit stereo stream and only has to handle that configuration; the
 * frame header still carries the real sample count, because the last frame of a
 * track is usually short.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int max_samples;        /* frames per packet, 352 for AirPlay */
    int sample_size;        /* bits per sample, 16 */
    int channels;           /* stream channels: 1 (mono) or 2 (stereo) */
    int bytes_per_frame;    /* output bytes per sample frame */

    /* "pb", "mb" and "kb" from the SDP fmtp line. */
    int rice_history_mult;
    int rice_initial_history;
    int rice_kmodifier;

    int32_t *error_a;
    int32_t *error_b;
    int32_t *out_a;
    int32_t *out_b;
    int32_t *uncompressed_a;
    int32_t *uncompressed_b;
} alac_dec_t;

/** Allocate a decoder for @p max_samples frames of @p sample_size-bit audio. */
alac_dec_t *alac_create(int max_samples, int sample_size, int channels);

void alac_free(alac_dec_t *dec);

/**
 * Decode one ALAC frame.
 *
 * @param in          frame bytes (the packet payload after the RTP header)
 * @param in_len      bytes available at @p in
 * @param out         interleaved 16-bit output, 2 channels
 * @param out_capacity bytes available at @p out
 * @param out_bytes   receives the number of bytes written
 * @return samples per channel, or 0 when the frame is malformed
 */
int alac_decode(alac_dec_t *dec, const uint8_t *in, size_t in_len, int16_t *out,
                size_t out_capacity, size_t *out_bytes);
