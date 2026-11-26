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
 * Note: the sketch's array holds 25 entries even though the README table lists
 * 28 (it includes KFI and others that are not in the array).
 */
#pragma once

#include <stdint.h>

typedef struct {
    const char *name;
    const char *code;   /* what the 4-digit panel shows */
    const char *url;
    const char *info;   /* codec + bitrate label */
} radio_station_t;

static const radio_station_t k_stations[] = {
    /* Kenya - Radio Africa / Royal Media / Mediamax on StreamGuys */
    {"Citizen 106.7", "CTZN", "http://radiocitizen-atunwadigital.streamguys1.com/radiocitizen", "AAC-LC 130K"},
    {"Kiss 100", "KISS", "http://kiss100fm-atunwadigital.streamguys1.com/kiss100fm", "AAC-LC 64K"},
    {"Radio Jambo", "JAMB", "http://radiojambo-atunwadigital.streamguys1.com/radiojambo", "AAC-LC 65K"},
    {"Homeboyz 103.5", "HYBZ", "http://homeboyzradio-atunwadigital.streamguys1.com/homeboyzradio", "AAC-LC 65K"},
    {"Hot 96", "HOT", "http://hot96-atunwadigital.streamguys1.com/hot96", "AAC-LC 50K"},
    {"Classic 105", "C105", "http://classic105-atunwadigital.streamguys1.com/classic105", "MP3 192K"},
    {"Capital FM 98.4", "CAPK", "http://atunwadigital.streamguys1.com/capitalfm", "MP3 128K"},
    {"Radio 47", "R47", "http://streaming.shoutcast.com/radio-47", "MP3 128K"},
    {"Kameme FM", "KAME", "http://kamemefm-atunwadigital.streamguys1.com/kamemefm", "AAC-LC 128K"},
    {"Milele FM", "MILE", "http://milelefm-atunwadigital.streamguys1.com/milelefm", "AAC-LC 128K"},
    {"Inooro FM", "INOO", "http://inoorofm-atunwadigital.streamguys1.com/inoorofm", "AAC-LC 66K"},
    {"Ramogi FM", "RAMO", "http://ramogifm-atunwadigital.streamguys1.com/ramogifm", "AAC-LC 67K"},
    {"Musyi FM", "MUSY", "http://musyifm-atunwadigital.streamguys1.com/musyifm", "AAC-LC 68K"},
    {"Mulembe FM", "MULE", "http://mulembefm-atunwadigital.streamguys1.com/mulembefm", "AAC-LC 66K"},
    {"Wimwaro FM", "WIMW", "http://wimwarofm-atunwadigital.streamguys1.com/wimwarofm", "AAC-LC 67K"},
    {"Chamgei FM", "CHAM", "http://chamgeifm-atunwadigital.streamguys1.com/chamgeifm", "AAC-LC 67K"},
    {"Mayian FM", "MAYI", "http://mayianfm-atunwadigital.streamguys1.com/mayianfm", "AAC-LC 128K"},

    /* UK - Global's icecast edge (HE-AAC, SBR) */
    {"LBC News UK", "LBC", "http://media-ice.musicradio.com/LBCUK", "AAC+ 48K"},
    {"Smooth London", "SMTH", "http://media-the.musicradio.com/SmoothLondon", "AAC+ 48K"},
    {"Capital Xtra", "CXT", "http://media-the.musicradio.com/CapitalXTRALondon", "AAC+ 48K"},
    {"Capital London", "CAPL", "http://media-ice.musicradio.com/Capital", "AAC+ 48K"},
    {"Heart London", "HRT", "http://media-ice.musicradio.com/HeartLondon", "AAC+ 48K"},
    {"Classic FM", "CLAS", "http://media-ice.musicradio.com/ClassicFM", "AAC+ 48K"},
    {"Radio X London", "RADX", "http://media-ice.musicradio.com/RadioXLondon", "AAC+ 48K"},
    {"BBC World Service", "BBCW", "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service", "MP3 56K"},
    {"Heart 80s", "H80S", "http://media-ssl.musicradio.com/Heart80sMP3", "MP3 128K"},
    {"Gold Radio", "GOLD", "http://media-ssl.musicradio.com/GoldMP3", "MP3 128K"},
    {"Radio Caroline", "CROL", "http://78.129.202.200:8040/", "MP3 128K"},

    /* US - iHeart revma edge; no suffix serves HE-AAC */
    {"Z100 (WHTZ)", "Z100", "http://stream.revma.ihrhls.com/zc1469", "AAC+ 48K"},
    {"KIIS-FM 102.7", "KIIS", "http://stream.revma.ihrhls.com/zc185", "AAC+ 48K"},
    {"104.3 MYfm (KBIG)", "KBIG", "http://stream.revma.ihrhls.com/zc173", "AAC+ 48K"},
    {"106.7 Lite FM (WLTW)", "LITE", "http://stream.revma.ihrhls.com/zc1477", "AAC+ 48K"},
    {"NPR 24 Hour", "NPR1", "http://npr-ice.streamguys1.com/live.mp3", "MP3 96K"},
    {"KEXP Seattle", "KEXP", "http://kexp.streamguys1.com/kexp160.aac", "AAC 160K"},
    {"YourClassical Relax", "YCRL", "http://relax.stream.publicradio.org/relax.mp3", "MP3 128K"},
    {".977 80s", "N977", "http://17573.live.streamtheworld.com:3690/977_80_SC", "MP3 128K"},
    {"MSNBC", "MSNB", "http://tunein.cdnstream1.com/3511_96.mp3", "MP3 96K"},
    {"SomaFM Secret Agent", "SECA", "http://ice2.somafm.com/secretagent-128-mp3", "MP3 128K"},
    {"WFMU", "WFMU", "http://stream0.wfmu.org/freeform-128k", "MP3 128K"},

    /* MP3 (MPEG Layer III) - verified audio/mpeg, decoded by helix_mp3 */
    {"Groove Salad", "SOMA", "http://ice1.somafm.com/groovesalad-128-mp3", "MP3 128K"},
    {"Radio Paradise", "RPAR", "http://stream.radioparadise.com/mp3-128", "MP3 128K"},
    
};
