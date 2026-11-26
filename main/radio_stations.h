/**
 * @file radio_stations.h
 * @brief The station table.
 *
 * The AAC/AAC+ entries come from the sketch's RADIO_STATIONS[] and were verified
 * against the live streams when the Arduino build was written (2026-10-03/04).
 *
 * The MP3 entries are new: the port links the Helix MP3 decoder beside the AAC
 * one, and the radio picks the decoder from Content-Type (or from the first
 * bytes when the server is vague), so a mount's codec no longer has to be AAC.
 * Any MP3 mount can simply be added to this table.
 *
 * The table itself lives in radio_stations.c. It used to be a `static const`
 * array in this header, which quietly gave every including translation unit its
 * own copy; radio_station_count() is the only place that knows its length.
 */
#pragma once

#include <stdint.h>

typedef struct {
    const char *name;
    const char *code;   /* what the 4-digit panel shows */
    const char *url;
    const char *info;   /* codec + bitrate label */
} radio_station_t;

/** The station table (defined once, in radio_stations.c). Read-only. */
extern const radio_station_t k_stations[];

/** Number of entries in k_stations[]. */
extern const int k_station_count;
