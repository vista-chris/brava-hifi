/**
 * @file mp3_dec.h
 * @brief MPEG-1/2/2.5 Layer III decoding for the radio (Helix, fixed point).
 *
 * Helix's MP3Decode() expects the buffer to begin at a frame header - it does no
 * sync search of its own - so framing is done here: find a sync, compute the
 * frame length from the layer/bitrate/samplerate tables, and only hand the
 * decoder a complete frame. That also keeps the decoder away from truncated
 * frames, which is what used to wedge the AAC path.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mp3_dec mp3_dec_t;

mp3_dec_t *mp3_dec_create(void);
void mp3_dec_destroy(mp3_dec_t *dec);

/**
 * Bytes of an ID3v2 tag at the start of @p buf.
 * Returns the tag length when the whole tag is buffered, -1 when more data is
 * needed, and 0 when the buffer does not start with "ID3".
 */
int mp3_dec_id3_tag_len(const uint8_t *buf, int avail);

/**
 * Find one complete frame at or after @p buf.
 * Returns the offset of its sync word (>= 0) and stores the frame length in
 * @p frame_len, or -1 when no complete frame is buffered yet.
 */
int mp3_dec_find_frame(const uint8_t *buf, int avail, int *frame_len);

/** Decode exactly one frame (starting at its sync word). 0 on success. */
int mp3_dec_decode(mp3_dec_t *dec, const uint8_t *frame, int frame_len);

const int16_t *mp3_dec_pcm(const mp3_dec_t *dec);
size_t mp3_dec_pcm_samples(const mp3_dec_t *dec);
uint8_t mp3_dec_channels(const mp3_dec_t *dec);
uint32_t mp3_dec_rate(const mp3_dec_t *dec);
