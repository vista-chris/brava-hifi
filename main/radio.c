/**
 * @file radio.c
 * @brief Internet radio: plain-TCP ICY/HTTP fetch -> Helix AAC -> I2S.
 *
 * Design notes
 * ------------
 * - A hand-rolled TCP client is used instead of esp_http_client because several
 *   of the table's stations answer with an "ICY 200 OK" status line, which a
 *   strict HTTP parser rejects. It also lets us send the same User-Agent the
 *   Arduino build needed (some hosts 403 anything else).
 * - HTTP/1.0 + "Connection: close" is requested so no chunked encoding or
 *   keep-alive re-framing is involved: the body is the raw ADTS stream.
 * - Icy-MetaData is requested, so the server interleaves StreamTitle blocks every
 *   `icy-metaint` audio bytes. Those blocks are stripped before the decoder sees
 *   them (feeding one to Helix desyncs it) and the title is published for the UI.
 * - The decode buffer lives in PSRAM (16 KB); the PCM that goes to I2S stays in
 *   internal RAM because the DMA cannot read PSRAM on this target.
 */

#include "radio.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "aac_dec.h"
#include "audio_i2s.h"
#include "radio_stations.h"
#include "mp3_dec.h"
#include "text.h"
#include "wifi.h"

static const char *TAG = "radio";

#define STREAM_BUF_BYTES     (32 * 1024)
#define RAW_BUF_BYTES        4096
#define PREBUFFER_BYTES      (8 * 1024)   /* ~1 s at 64 kbps before playback starts */
#define STREAM_TIMEOUT_MS    50           /* socket read timeout while streaming */
#define STALL_TIMEOUT_MS     8000         /* no bytes at all for this long = dead */
#define CONNECT_TIMEOUT_MS   2500
#define READ_TIMEOUT_MS      STREAM_TIMEOUT_MS
#define RETRY_MS             5000
#define NO_WIFI_RETRY_MS     15000
#define FAIL_LIMIT           3
#define USER_AGENT           "WinampMPEG/5.09"
#define MAX_REDIRECTS        2

typedef enum { CMD_PLAY = 0, CMD_STOP, CMD_NEXT } cmd_kind_t;
typedef struct {
    cmd_kind_t kind;
    int arg;
} radio_cmd_t;

static QueueHandle_t s_queue = NULL;
static TaskHandle_t s_task = NULL;

static volatile radio_state_t s_state = RADIO_IDLE;
static volatile uint8_t s_station = 0;
static volatile uint32_t s_rate = 0;
static atomic_bool s_sbr = false;

static uint8_t s_fails = 0;
static uint32_t s_retry_at = 0;

/* Cleared synchronously by radio_stop(). The task can be mid-recv when the user
 * leaves radio mode and Wi-Fi is torn down; without this it would treat the
 * resulting error as a transient failure and reconnect a stream nobody wants. */
static atomic_bool s_enabled = false;

static uint8_t *s_buf = NULL;      /* PSRAM: ADTS window (metadata stripped) */
static uint8_t *s_raw = NULL;      /* PSRAM: what came off the socket */
static int16_t *s_stereo = NULL;   /* internal RAM: mono -> stereo expansion */
static aac_dec_t *s_dec = NULL;
static mp3_dec_t *s_mp3 = NULL;

/* Stream codec: 0 = decide from Content-Type or the first bytes, 1 = AAC/ADTS,
 * 2 = MPEG Layer III. */
#define CODEC_AAC 1
#define CODEC_MP3 2
static volatile int s_codec = 0;

static void set_state(radio_state_t state);
static int s_sock = -1;
static int s_have = 0;

/* ICY de-interleaving state. */
static int s_metaint = 0;          /* audio bytes between metadata blocks, 0 = none */
static int s_to_meta = 0;          /* audio bytes still due before the next block */
static bool s_in_meta = false;
static int s_meta_len = 0;
static int s_meta_pos = 0;
static uint8_t s_meta[512];

static char s_title[80] = "";
static volatile uint32_t s_title_seq = 0;

/* Stream health: a mount that answers 200 but never yields a decodable frame
 * must fail loudly instead of sitting in "streaming" with silence. */
static bool s_decoded_any = false;
static uint32_t s_open_ms = 0;
static uint32_t s_decode_errors = 0;
static bool s_first_bytes_logged = false;
static uint32_t s_frames = 0;
static uint32_t s_last_rx_ms = 0;
static uint32_t s_rx_bytes = 0;   /* diagnostic: input rate vs decode rate */
/* Body bytes that arrived in the same read as the HTTP headers. */
static int s_leftover_len = 0;
/* Why the decode loop stopped last time; logged when it misbehaves. */
static uint32_t s_sync_misses = 0;
static uint32_t s_wait_underflow = 0;
static uint32_t s_rx_calls = 0;
/* Where the streaming call is right now: a blocked task shows its stage. */
static volatile int s_stage = 0;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint8_t station_wrap(int index)
{
    int n = (int)radio_station_count();
    if (n <= 0) {
        return 0;
    }
    while (index < 0) {
        index += n;
    }
    return (uint8_t)(index % n);
}

/* --- stream plumbing ------------------------------------------------------- */

/* I2S re-clock detector used by emit_samples(): the same rate has to be
 * reported twice in a row before the clock moves. These are file-scope only so
 * stream_close() can clear them; as function-local statics they survived a
 * station or codec change, so the next stream's first frames were compared
 * against the previous stream's rate and the re-clock was delayed. */
static uint32_t s_candidate_rate = 0;
static uint8_t s_candidate_hits = 0;

static void reset_rate_detect(void)
{
    s_candidate_rate = 0;
    s_candidate_hits = 0;
}

static void stream_close(void)
{
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    s_have = 0;
    /* Start the next stream with a clean ICY state and a clean re-clock
     * detector, so the new stream's rate is decided on its own frames. */
    s_metaint = 0;
    s_to_meta = 0;
    s_in_meta = false;
    s_meta_len = 0;
    s_meta_pos = 0;
    reset_rate_detect();
}

/**
 * Wait until @p sock has data, at most @p ms. Returns 1 readable, 0 timeout,
 * -1 error.
 *
 * Every read is gated by select() rather than a blocking recv() with
 * SO_RCVTIMEO: on this stack the timeout did not bound the call, so the radio
 * task blocked inside recv() and stopped decoding altogether (heartbeat stopped,
 * frame counter frozen). select() cannot wedge.
 */
static int wait_readable(int sock, int ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
    return select(sock + 1, &rfds, NULL, NULL, &tv);
}

/**
 * Case-insensitive substring test, for Content-Type matching.
 */
static bool contains_ci(const char *haystack, const char *needle)
{
    size_t n = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        if (strncasecmp(p, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * Decide the codec from the first body bytes, for servers that answer with a
 * vague Content-Type. ADTS always has layer bits 00; MPEG Layer III has a
 * non-zero layer in its sync word, and an ID3 tag means MP3 in practice.
 */
static int sniff_codec(const uint8_t *p, int n)
{
    if (n >= 3 && p[0] == 'I' && p[1] == 'D' && p[2] == '3') {
        return CODEC_MP3;
    }
    if (n >= 2 && p[0] == 0xFF) {
        if ((p[1] & 0xF6) == 0xF0) {
            return CODEC_AAC;                       /* ADTS sync */
        }
        if ((p[1] & 0xE0) == 0xE0 && ((p[1] >> 1) & 0x03) != 0) {
            return CODEC_MP3;                       /* MPEG audio sync */
        }
    }
    return 0;
}

/**
 * Open one HTTP/ICY request and leave @p sock ready to stream.
 * Returns 0 on success, 1 when the server redirected (@p location filled),
 * and a negative value on failure.
 */
static int stream_open(const char *url, char *location, size_t location_len)
{
    const char *scheme = strstr(url, "://");
    if (scheme == NULL) {
        return -1;
    }
    const char *host_path = scheme + 3;
    const char *slash = strchr(host_path, '/');
    char host[96] = {0};
    const char *path = "/";

    if (slash != NULL) {
        size_t host_len = (size_t)(slash - host_path);
        if (host_len >= sizeof(host)) {
            return -1;
        }
        memcpy(host, host_path, host_len);
        path = slash;
    } else {
        strncpy(host, host_path, sizeof(host) - 1);
    }

    int port = 80;
    char *colon = strrchr(host, ':');
    if (colon != NULL) {
        *colon = '\0';
        port = atoi(colon + 1);
    }

    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == NULL) {
        ESP_LOGW(TAG, "DNS failed for %s", host);
        return -2;
    }

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        return -3;
    }

    /* Bounded connect: the Arduino build had to add setConnectTimeout(2500) for
     * the same reason - a dead station must not stall the panel. */
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(sock, res->ai_addr, res->ai_addrlen);
    if (rc != 0 && errno != EINPROGRESS) {
        close(sock);
        freeaddrinfo(res);
        return -4;
    }
    if (rc != 0) {
        fd_set wfds;
        struct timeval tv = {.tv_sec = CONNECT_TIMEOUT_MS / 1000,
                             .tv_usec = (CONNECT_TIMEOUT_MS % 1000) * 1000};
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        if (select(sock + 1, NULL, &wfds, NULL, &tv) <= 0) {
            ESP_LOGW(TAG, "connect timeout to %s", host);
            close(sock);
            freeaddrinfo(res);
            return -5;
        }
    }
    fcntl(sock, F_SETFL, flags);
    freeaddrinfo(res);

    /* Non-blocking from here on. SO_RCVTIMEO is not a reliable way to bound a
     * stream read on this stack: the radio task blocked in recv() and stopped
     * decoding entirely (heartbeat stopped, frames frozen). Polling instead of
     * blocking makes the task unable to wedge. */
    int nflags = fcntl(sock, F_GETFL, 0);
    if (nflags >= 0) {
        fcntl(sock, F_SETFL, nflags | O_NONBLOCK);
    }

    /* The header phase needs patience: some StreamGuys mounts take seconds to
     * answer. A short socket timeout here was aborting perfectly good opens and
     * burning the three-failure budget, which the panel showed as noSt. */
    struct timeval hdr_timeout = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &hdr_timeout, sizeof(hdr_timeout));

    char request[384];
    int req_len = snprintf(request, sizeof(request),
                           "GET %s HTTP/1.0\r\n"
                           "Host: %s\r\n"
                           "User-Agent: %s\r\n"
                           "Accept: */*\r\n"
                           "Icy-MetaData: 1\r\n"
                           "Connection: close\r\n\r\n",
                           path, host, USER_AGENT);
    if (send(sock, request, (size_t)req_len, 0) != req_len) {
        close(sock);
        return -6;
    }

    /* Read the status line and headers. Works for "HTTP/1.x" and "ICY". */
    char header[2048];
    size_t used = 0;
    uint32_t deadline = now_ms() + 8000;
    bool have_headers = false;
    while (used < sizeof(header) - 1) {
        if (wait_readable(sock, 100) <= 0) {
            if ((int32_t)(now_ms() - deadline) < 0) {
                continue;
            }
            ESP_LOGW(TAG, "header timeout from %s", host);
            close(sock);
            return -7;
        }
        int n = recv(sock, header + used, sizeof(header) - 1 - used, 0);
        if (n > 0) {
            used += (size_t)n;
            header[used] = '\0';
            if (strstr(header, "\r\n\r\n") != NULL) {
                have_headers = true;
                break;
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if ((int32_t)(now_ms() - deadline) < 0) {
                vTaskDelay(pdMS_TO_TICKS(10));   /* non-blocking: poll politely */
                continue;
            }
            ESP_LOGW(TAG, "header timeout from %s", host);
            close(sock);
            return -7;
        }
        close(sock);
        return -7;
    }
    if (!have_headers) {
        ESP_LOGW(TAG, "no end of headers from %s", host);
        close(sock);
        return -8;
    }

    /* Whatever followed the blank line is audio, not header: throwing it away
     * started the stream mid-frame (the first "body bytes" used to be garbage). */
    char *eoh = strstr(header, "\r\n\r\n");
    size_t body_off = (size_t)(eoh - header) + 4;
    s_leftover_len = 0;
    if (used > body_off) {
        size_t extra = used - body_off;
        if (extra > RAW_BUF_BYTES) {
            extra = RAW_BUF_BYTES;
        }
        memcpy(s_raw, header + body_off, extra);
        s_leftover_len = (int)extra;
    }

    /* Back to the short timeout used while streaming. */
    struct timeval rcv = {.tv_sec = READ_TIMEOUT_MS / 1000,
                          .tv_usec = (READ_TIMEOUT_MS % 1000) * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv, sizeof(rcv));

    int status = 0;
    if (sscanf(header, "HTTP/%*s %d", &status) != 1 && sscanf(header, "ICY %d", &status) != 1) {
        ESP_LOGW(TAG, "unparsable status line from %s", host);
        close(sock);
        return -9;
    }

    if (status == 301 || status == 302 || status == 307) {
        location[0] = '\0';
        for (char *line = strstr(header, "\r\n"); line != NULL; line = strstr(line + 2, "\r\n")) {
            if (strncasecmp(line + 2, "Location:", 9) == 0) {
                const char *val = line + 11;
                while (*val == ' ') {
                    val++;
                }
                size_t len = strcspn(val, "\r\n");
                if (len < location_len) {
                    memcpy(location, val, len);
                    location[len] = '\0';
                }
                break;
            }
        }
        close(sock);
        return location[0] != '\0' ? 1 : -10;
    }

    if (status != 200) {
        ESP_LOGW(TAG, "%s answered %d", host, status);
        close(sock);
        return -11;
    }

    /* ICY metadata interval, if the server offers one. The value starts after
     * "icy-metaint" plus the ':' - skipping only the colon here is what made an
     * earlier version read 0 and feed metadata into the decoder. */
    s_metaint = 0;
    char content_type[40] = "?";
    for (char *line = strstr(header, "\r\n"); line != NULL; line = strstr(line + 2, "\r\n")) {
        const char *h = line + 2;
        if (strncasecmp(h, "icy-metaint:", 12) == 0) {
            const char *v = h + 12;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            s_metaint = atoi(v);
        } else if (strncasecmp(h, "content-type:", 13) == 0) {
            const char *v = h + 13;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            size_t len = strcspn(v, "\r\n");
            if (len >= sizeof(content_type)) {
                len = sizeof(content_type) - 1;
            }
            memcpy(content_type, v, len);
            content_type[len] = '\0';
        }
    }
    s_to_meta = s_metaint > 0 ? s_metaint : 0;
    s_in_meta = false;
    s_meta_len = 0;
    s_meta_pos = 0;

    /* Prefer the declared type; if it is ambiguous, the first body bytes decide
     * (see sniff_codec). The sketch could only do AAC, so MP3 mounts were simply
     * unplayable; now both decoders are linked and the stream picks one. */
    if (contains_ci(content_type, "mpeg") || contains_ci(content_type, "mp3")) {
        s_codec = CODEC_MP3;
    } else if (contains_ci(content_type, "aac") || contains_ci(content_type, "aacp")) {
        s_codec = CODEC_AAC;
    } else {
        s_codec = 0;
    }

    ESP_LOGI(TAG, "opened %s: content-type \"%s\", icy-metaint %d, codec %s", host,
             content_type, s_metaint,
             s_codec == CODEC_MP3 ? "MP3" : (s_codec == CODEC_AAC ? "AAC" : "sniff"));

    s_decoded_any = false;
    s_decode_errors = 0;
    s_first_bytes_logged = false;
    s_open_ms = now_ms();

    s_sock = sock;
    return 0;
}

/* --- ICY metadata ---------------------------------------------------------- */

/** Pull "StreamTitle='…'" out of one metadata block and publish it. */
static void parse_stream_title(const uint8_t *block, int len)
{
    char folded[sizeof(s_meta) + 1];
    text_to_ascii((const char *)block, (size_t)len, folded, sizeof(folded));

    const char *key = strstr(folded, "StreamTitle='");
    if (key == NULL) {
        return;
    }
    key += 13;
    const char *end = strchr(key, '\'');
    size_t n = (end != NULL) ? (size_t)(end - key) : strlen(key);
    if (n == 0) {
        return;
    }

    char clean[sizeof(s_title)];
    text_to_ascii(key, n, clean, sizeof(clean));

    /* Trim leading/trailing spaces left by the fold. */
    char *start = clean;
    while (*start == ' ') {
        start++;
    }
    size_t clean_len = strlen(start);
    while (clean_len > 0 && start[clean_len - 1] == ' ') {
        start[--clean_len] = '\0';
    }

    /* Uppercase BEFORE comparing: the sketch uppercased at render time, so a
     * title that repeats kept matching itself. Comparing raw text against the
     * stored uppercase copy made every metadata block look like a new title,
     * which re-scrolled the panel on a loop. */
    text_to_upper(start);

    if (clean_len == 0 || strcmp(start, s_title) == 0) {
        return;
    }

    /* Some mounts send "-" or whitespace as a placeholder; showing that on the
     * panel is worse than showing nothing. */
    bool has_content = false;
    for (const char *p = start; *p != '\0'; p++) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            has_content = true;
            break;
        }
    }
    if (!has_content) {
        return;
    }

    strncpy(s_title, start, sizeof(s_title) - 1);
    s_title[sizeof(s_title) - 1] = '\0';
    s_title_seq++;
    ESP_LOGI(TAG, "title: %s", s_title);
}

/**
 * Copy socket bytes into the decode buffer, dropping the metadata blocks the
 * server interleaves. Feeding metadata to Helix desyncs the ADTS parser, so this
 * gate is what makes titles safe.
 */
static void feed_raw(const uint8_t *p, int n)
{
    int space = STREAM_BUF_BYTES - s_have;

    while (n > 0 && space > 0) {
        if (s_metaint <= 0) {
            int take = (n < space) ? n : space;
            memcpy(s_buf + s_have, p, (size_t)take);
            s_have += take;
            p += take;
            n -= take;
            space -= take;
            continue;
        }

        if (s_in_meta) {
            int remaining = s_meta_len - s_meta_pos;
            int take = (n < remaining) ? n : remaining;
            int room = (int)sizeof(s_meta) - s_meta_pos;
            if (room > 0) {
                int copy = (take < room) ? take : room;
                memcpy(s_meta + s_meta_pos, p, (size_t)copy);
            }
            s_meta_pos += take;
            p += take;
            n -= take;
            if (s_meta_pos >= s_meta_len) {
                s_in_meta = false;
                parse_stream_title(s_meta, s_meta_len);
                s_to_meta = s_metaint;
            }
            continue;
        }

        if (s_to_meta <= 0) {
            /* The next byte is the metadata block length, in 16-byte units. */
            s_meta_len = (*p) * 16;
            p++;
            n--;
            s_meta_pos = 0;
            if (s_meta_len == 0) {
                s_to_meta = s_metaint;
            } else {
                s_in_meta = true;
            }
            continue;
        }

        int take = (n < s_to_meta) ? n : s_to_meta;
        if (take > space) {
            take = space;
        }
        memcpy(s_buf + s_have, p, (size_t)take);
        s_have += take;
        p += take;
        n -= take;
        space -= take;
        s_to_meta -= take;
    }
}

/* --- decode ---------------------------------------------------------------- */

/**
 * Write one decoded frame to I2S. Shared by the AAC and MP3 paths so the
 * re-clock guard, the frame counter and the mono duplication exist once.
 */
static void emit_samples(const int16_t *pcm, size_t samples, uint8_t channels, uint32_t rate)
{
    if (pcm == NULL || samples == 0) {
        return;
    }
    s_decoded_any = true;

    /* A frame counter is the only way to tell "playing" from "open but silent". */
    if ((++s_frames % 200) == 0) {
        ESP_LOGI(TAG, "%u frames, buf %d, errors %u, rate %" PRIu32,
                 (unsigned)s_frames, s_have, (unsigned)s_decode_errors, rate);
    }
    /* Falling behind looks like a full buffer; when that happens bytes get
     * dropped mid-frame and the result is audible as crackle. */
    if (s_have > (STREAM_BUF_BYTES * 3) / 4 && (s_frames % 100) == 0) {
        ESP_LOGW(TAG, "decode falling behind: %d bytes buffered", s_have);
    }

    if (rate != 0) {
        /* HE-AAC can report the core rate (22.05 kHz) for the first frames before
         * SBR locks, which would re-clock I2S twice at stream start. Only move the
         * clock once the same rate has been reported twice in a row. */
        if (rate == s_candidate_rate) {
            if (s_candidate_hits < 3) {
                s_candidate_hits++;
            }
        } else {
            s_candidate_rate = rate;
            s_candidate_hits = 1;
        }

        if (s_candidate_hits >= 2 && rate != audio_i2s_get_rate()) {
            ESP_LOGI(TAG, "re-clock I2S %" PRIu32 " -> %" PRIu32 " Hz",
                     audio_i2s_get_rate(), rate);
            audio_i2s_set_rate(rate);
        }
        s_rate = rate;
    }

    if (samples > 2048) {
        samples = 2048;
    }
    if (channels == 1) {
        for (size_t i = 0; i < samples; i++) {
            s_stereo[i * 2] = pcm[i];
            s_stereo[i * 2 + 1] = pcm[i];
        }
        s_stage = 81;
        audio_i2s_write(s_stereo, samples * 2 * sizeof(int16_t));
        s_stage = 82;
    } else {
        s_stage = 81;
        audio_i2s_write(pcm, samples * 2 * sizeof(int16_t));
        s_stage = 82;
    }
}

static void emit_aac_pcm(void)
{
    atomic_store(&s_sbr, aac_dec_sbr(s_dec));
    emit_samples(aac_dec_pcm(s_dec), aac_dec_pcm_samples(s_dec),
                 aac_dec_channels(s_dec), aac_dec_rate(s_dec));
}

/** Decode every complete ADTS frame currently buffered. */
static void decode_aac_frames(void)
{
    int offset = 0;

    for (;;) {
        s_stage = 70;
        int avail = s_have - offset;
        if (avail < 8) {
            break;
        }

        int sync = aac_dec_find_sync(s_buf + offset, avail);
        if (sync < 0) {
            /* Keep the final byte: it may be the first half of a sync word. */
            s_sync_misses++;
            offset = s_have - 1;
            break;
        }
        offset += sync;
        avail = s_have - offset;
        if (avail < 8) {
            break;
        }

        /* Hand Helix exactly one whole frame. It must never see a truncated one:
         * on a partial frame its bit reader does not return, it spins (stage 70
         * and a frozen frame counter), which is what stalled the stream. */
        int frame_len = ((s_buf[offset + 3] & 0x03) << 11) |
                        (s_buf[offset + 4] << 3) |
                        ((s_buf[offset + 5] & 0xE0) >> 5);
        if (frame_len < 8) {
            offset += 1;
            continue;
        }
        if (frame_len > avail) {
            s_wait_underflow++;
            break;   /* wait for the rest of the frame */
        }

        s_stage = 71;
        int used = aac_dec_decode(s_dec, s_buf + offset, frame_len);
        if (used <= 0) {
            s_decode_errors++;
            if (s_decode_errors <= 5) {
                char hex[3 * 12 + 1] = {0};
                int shown = (frame_len < 12) ? frame_len : 12;
                for (int i = 0; i < shown; i++) {
                    snprintf(hex + i * 3, 4, "%02x ", s_buf[offset + i]);
                }
                ESP_LOGW(TAG, "decode error %d on a %d-byte frame: %s", used, frame_len, hex);
            }
            offset += 1;   /* resync on the next search */
            continue;
        }
        offset += used;
        emit_aac_pcm();
    }

    if (offset > 0) {
        memmove(s_buf, s_buf + offset, (size_t)(s_have - offset));
        s_have -= offset;
    }
}

/** Decode every complete MPEG Layer III frame currently buffered. */
static void decode_mp3_frames(void)
{
    int offset = 0;

    for (;;) {
        s_stage = 70;
        int avail = s_have - offset;
        if (avail < 10) {
            break;
        }

        /* A stream can open with an ID3v2 tag; skip it whole or not at all. */
        int tag = mp3_dec_id3_tag_len(s_buf + offset, avail);
        if (tag > 0) {
            offset += tag;
            continue;
        }
        if (tag < 0) {
            break;      /* tag still arriving */
        }

        int frame_len = 0;
        int sync = mp3_dec_find_frame(s_buf + offset, avail, &frame_len);
        if (sync < 0) {
            break;      /* no complete frame yet */
        }
        offset += sync;
        avail = s_have - offset;
        if (frame_len > avail) {
            break;
        }

        s_stage = 71;
        int err = mp3_dec_decode(s_mp3, s_buf + offset, frame_len);
        if (err != 0) {
            s_decode_errors++;
            if (s_decode_errors <= 5) {
                ESP_LOGW(TAG, "MP3 decode error %d on a %d-byte frame", err, frame_len);
            }
            offset += 1;      /* resync on the next search */
            continue;
        }
        offset += frame_len;
        emit_samples(mp3_dec_pcm(s_mp3), mp3_dec_pcm_samples(s_mp3),
                     mp3_dec_channels(s_mp3), mp3_dec_rate(s_mp3));
    }

    if (offset > 0) {
        memmove(s_buf, s_buf + offset, (size_t)(s_have - offset));
        s_have -= offset;
    }
}

/** Pick the decoder for this stream, then drain whatever frames are buffered. */
static void decode_buffered(void)
{
    if (s_codec == 0) {
        if (s_have < 4) {
            return;
        }
        int sniffed = sniff_codec(s_buf, s_have);
        s_codec = (sniffed != 0) ? sniffed : CODEC_AAC;
        ESP_LOGI(TAG, "stream codec from the first bytes: %s",
                 s_codec == CODEC_MP3 ? "MP3" : "AAC");
    }

    if (s_codec == CODEC_MP3) {
        if (s_mp3 == NULL) {
            s_mp3 = mp3_dec_create();
            if (s_mp3 == NULL) {
                ESP_LOGE(TAG, "MP3 decoder unavailable - treating the mount as dead");
                stream_close();
                s_fails++;
                set_state(s_fails >= FAIL_LIMIT ? RADIO_NO_STATION : RADIO_CONNECTING);
                return;
            }
        }
        atomic_store(&s_sbr, false);
        decode_mp3_frames();
    } else {
        decode_aac_frames();
    }
}

/* --- task ------------------------------------------------------------------ */

static void set_state(radio_state_t state)
{
    if (s_state != state) {
        s_state = state;
        /* radio_station_code() is bounds-checked; indexing k_stations here read
         * past the table whenever s_station was stale or out of range. */
        ESP_LOGI(TAG, "state -> %d (%s)", (int)state, radio_station_code(s_station));
    }
}

static bool wait_with_commands(uint32_t ms)
{
    radio_cmd_t cmd;
    uint32_t deadline = now_ms() + ms;
    /* Signed difference, not "now < deadline": now_ms() wraps every ~49 days and
     * the plain comparison then holds for the whole first half of the new
     * epoch - a 5 s retry wait would become a 24-day one. */
    while ((int32_t)(now_ms() - deadline) < 0) {
        if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(20)) == pdPASS) {
            xQueueSendToFront(s_queue, &cmd, 0);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

static void attempt_connect(void)
{
    if (!atomic_load(&s_enabled)) {
        stream_close();
        set_state(RADIO_IDLE);
        return;
    }

    if (!wifi_connected()) {
        wifi_start();
        if (!wifi_wait(8000)) {
            ESP_LOGW(TAG, "no Wi-Fi (%s)", wifi_ip());
            set_state(RADIO_NO_WIFI);
            s_retry_at = now_ms() + NO_WIFI_RETRY_MS;
            return;
        }
    }

    char location[192] = {0};
    /* s_station only ever comes from station_wrap(), but clamping keeps a table
     * that shrinks (or a future caller of radio_play()) from turning this into a
     * read past the end of k_stations. */
    uint8_t index = s_station < radio_station_count() ? s_station : 0;
    const char *url = k_stations[index].url;
    int rc = stream_open(url, location, sizeof(location));

    for (int hop = 0; rc == 1 && hop < MAX_REDIRECTS; hop++) {
        ESP_LOGI(TAG, "redirect -> %s", location);
        rc = stream_open(location, location, sizeof(location));
    }

    if (rc != 0) {
        s_fails++;
        ESP_LOGW(TAG, "open failed (%d), %u/%u", rc, s_fails, FAIL_LIMIT);
        if (s_fails >= FAIL_LIMIT) {
            set_state(RADIO_NO_STATION);   /* noSt until the user picks again */
        } else {
            wait_with_commands(RETRY_MS);
        }
        return;
    }

    s_fails = 0;
    s_have = 0;
    s_last_rx_ms = now_ms();

    /* Audio that arrived alongside the headers: feed it before reading more, or
     * the stream starts a few bytes into a frame. */
    if (s_leftover_len > 0) {
        if (!s_first_bytes_logged) {
            s_first_bytes_logged = true;
            char hex[3 * 8 + 1] = {0};
            int shown = s_leftover_len < 8 ? s_leftover_len : 8;
            for (int i = 0; i < shown; i++) {
                snprintf(hex + i * 3, 4, "%02x ", s_raw[i]);
            }
            ESP_LOGI(TAG, "first body bytes: %s", hex);
        }
        feed_raw(s_raw, s_leftover_len);
        s_leftover_len = 0;
    }

    /* Pre-fill before playback. Everything downstream writes to I2S straight
     * from this buffer, so starting with about a second of audio in hand is what
     * turns network jitter into nothing instead of audible cuts. */
    uint32_t pre_deadline = now_ms() + 3000;
    while (s_have < PREBUFFER_BYTES && (int32_t)(now_ms() - pre_deadline) < 0) {
        if (!atomic_load(&s_enabled)) {
            stream_close();
            set_state(RADIO_IDLE);
            return;
        }
        int n = -1;
        if (wait_readable(s_sock, 100) > 0) {
            n = recv(s_sock, s_raw, RAW_BUF_BYTES, 0);
        } else {
            errno = EAGAIN;
        }
        if (n > 0) {
            if (!s_first_bytes_logged) {
                s_first_bytes_logged = true;
                char hex[3 * 8 + 1] = {0};
                int shown = n < 8 ? n : 8;
                for (int i = 0; i < shown; i++) {
                    snprintf(hex + i * 3, 4, "%02x ", s_raw[i]);
                }
                ESP_LOGI(TAG, "first body bytes: %s", hex);
            }
            feed_raw(s_raw, n);
            s_last_rx_ms = now_ms();
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            vTaskDelay(pdMS_TO_TICKS(15));
        } else {
            break;   /* EOF or error: stream_once() deals with it */
        }
    }
    ESP_LOGI(TAG, "prebuffered %d bytes", s_have);

    set_state(RADIO_STREAMING);
}

/**
 * A socket error while Wi-Fi is down is the link's fault, not the station's.
 * Park in RADIO_NO_WIFI with the 15 s hold-off instead of spending the
 * three-failure budget, so a temporary Wi-Fi blip cannot end in a permanent
 * noSt that only a manual station change clears.
 *
 * Returns true when the caller should return without touching s_fails.
 */
static bool park_if_wifi_lost(void)
{
    if (wifi_connected()) {
        return false;
    }
    ESP_LOGW(TAG, "Wi-Fi is down - holding the station instead of counting a failure");
    set_state(RADIO_NO_WIFI);
    s_retry_at = now_ms() + NO_WIFI_RETRY_MS;
    return true;
}

static void stream_once(void)
{
    if (!atomic_load(&s_enabled)) {
        stream_close();
        set_state(RADIO_IDLE);
        return;
    }

    if (s_sock < 0) {
        set_state(RADIO_CONNECTING);
        return;
    }

    /* A 200 with no decodable audio is a dead mount, not a working stream. */
    if (!s_decoded_any && (now_ms() - s_open_ms) >= 6000) {
        ESP_LOGW(TAG, "no audio within 6 s of open - dropping %s",
                 radio_station_code(s_station));
        stream_close();
        s_fails++;
        set_state(s_fails >= FAIL_LIMIT ? RADIO_NO_STATION : RADIO_CONNECTING);
        return;
    }

    /* Silence with a live socket means the server stopped feeding us: reconnect
     * rather than sitting in "streaming" forever. */
    if ((now_ms() - s_last_rx_ms) >= STALL_TIMEOUT_MS) {
        ESP_LOGW(TAG, "stream stalled - %u ms without data",
                 (unsigned)(now_ms() - s_last_rx_ms));
        stream_close();
        s_fails++;
        set_state(s_fails >= FAIL_LIMIT ? RADIO_NO_STATION : RADIO_CONNECTING);
        return;
    }

    s_stage = 1;
    decode_buffered();

    /* Backpressure: when we are ahead of the network, stop reading for a moment
     * instead of overfilling the buffer and dropping bytes mid-frame (the old
     * behaviour, heard as crackle). */
    if (s_have > (STREAM_BUF_BYTES * 3) / 4) {
        s_stage = 2;
        vTaskDelay(pdMS_TO_TICKS(10));
        s_stage = 0;
        return;
    }

    s_stage = 3;
    int readable = wait_readable(s_sock, 20);    s_stage = 4;
    int n = -1;
    if (readable > 0) {
        n = recv(s_sock, s_raw, RAW_BUF_BYTES, 0);
    } else {
        errno = EAGAIN;
    }
    s_stage = 5;
    if (n > 0) {
        /* Drain the socket in this pass rather than doing one recv per select()
         * cycle. One read per cycle capped the receive rate at ~21 KB/s on the
         * device while the same server fed this PC at 34 KB/s, so a 192 kbps MP3
         * mount arrived slower than it played and the I2S starved (heard as
         * breaking). Up to 8 x 4 KB per pass, and only while the buffer has room. */
        for (int pass = 0; pass < 8; pass++) {
            if (pass > 0) {
                n = recv(s_sock, s_raw, RAW_BUF_BYTES, 0);
                if (n <= 0) {
                    n = 0;
                    break;
                }
            }

            s_last_rx_ms = now_ms();
            s_rx_calls++;
            s_rx_bytes += (uint32_t)n;

            if (!s_first_bytes_logged) {
                s_first_bytes_logged = true;
                char hex[3 * 8 + 1] = {0};
                int shown = n < 8 ? n : 8;
                for (int i = 0; i < shown; i++) {
                    snprintf(hex + i * 3, 4, "%02x ", s_raw[i]);
                }
                ESP_LOGI(TAG, "first body bytes: %s", hex);
            }

            s_stage = 6;
            feed_raw(s_raw, n);
            s_stage = 7;

            if (s_have > (STREAM_BUF_BYTES * 3) / 4) {
                break;      /* plenty buffered: decode before reading more */
            }
        }


        decode_buffered();
        s_stage = 0;
        return;
    }

    if (n == 0) {
        /* Server closed the mount. Pause before reconnecting, or a server that
         * hangs up immediately turns this into a hot loop. */
        ESP_LOGW(TAG, "stream ended by server");
        stream_close();
        vTaskDelay(pdMS_TO_TICKS(500));
        /* A dropped Wi-Fi link also reads as EOF here. */
        if (park_if_wifi_lost()) {
            return;
        }
        s_fails++;
        set_state(s_fails >= FAIL_LIMIT ? RADIO_NO_STATION : RADIO_CONNECTING);
        return;
    }

    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        /* Non-blocking socket with no data right now. Sleep briefly so this is
         * not a hot spin; the stall check reconnects if it lasts. */
        vTaskDelay(pdMS_TO_TICKS(5));
        return;
    }

    ESP_LOGW(TAG, "recv error %d", errno);
    stream_close();
    if (park_if_wifi_lost()) {
        return;
    }
    s_fails++;
    set_state(s_fails >= FAIL_LIMIT ? RADIO_NO_STATION : RADIO_CONNECTING);
}

static void radio_task(void *arg)
{
    (void)arg;
    radio_cmd_t cmd;

    for (;;) {
        if (xQueueReceive(s_queue, &cmd, 0) == pdPASS) {
            switch (cmd.kind) {
            case CMD_PLAY:
                stream_close();
                s_station = station_wrap(cmd.arg);
                s_fails = 0;
                s_title[0] = '\0';
                s_title_seq++;
                set_state(RADIO_CONNECTING);
                break;
            case CMD_STOP:
                stream_close();
                set_state(RADIO_IDLE);
                break;
            case CMD_NEXT:
                stream_close();
                s_station = station_wrap((int)s_station + cmd.arg);
                s_fails = 0;
                s_title[0] = '\0';
                s_title_seq++;
                set_state(RADIO_CONNECTING);
                break;
            }
            continue;   /* commands take priority over I/O */
        }

        switch (s_state) {
        case RADIO_IDLE:
            vTaskDelay(pdMS_TO_TICKS(100));
            break;
        case RADIO_CONNECTING:
            attempt_connect();
            break;
        case RADIO_STREAMING:
            stream_once();
            break;
        case RADIO_NO_WIFI:
            /* Signed difference for the same wrap reason as wait_with_commands:
             * a plain "now >= s_retry_at" stalls for half the 49-day epoch. */
            if ((int32_t)(now_ms() - s_retry_at) >= 0) {
                set_state(RADIO_CONNECTING);
            } else {
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            break;
        case RADIO_NO_STATION:
            vTaskDelay(pdMS_TO_TICKS(200));
            break;
        }
    }
}

/* --- public API ------------------------------------------------------------ */

esp_err_t radio_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }

    s_buf = heap_caps_malloc(STREAM_BUF_BYTES, MALLOC_CAP_SPIRAM);
    if (s_buf == NULL) {
        s_buf = heap_caps_malloc(STREAM_BUF_BYTES, MALLOC_CAP_INTERNAL);
    }
    s_raw = heap_caps_malloc(RAW_BUF_BYTES, MALLOC_CAP_SPIRAM);
    if (s_raw == NULL) {
        s_raw = heap_caps_malloc(RAW_BUF_BYTES, MALLOC_CAP_INTERNAL);
    }
    s_stereo = heap_caps_malloc(2048 * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    if (s_buf == NULL || s_raw == NULL || s_stereo == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_dec = aac_dec_open();
    if (s_dec == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_queue = xQueueCreate(8, sizeof(radio_cmd_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* Priority 12: the decode must outrun the network. At priority 5 the Wi-Fi
     * task (23) could starve it during a burst, the buffer filled, and dropped
     * mid-frame bytes were heard as crackle. Bigger stack: Helix SBR recurses. */
    if (xTaskCreate(radio_task, "radio", 12288, NULL, 12, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "%u stations, %d KB stream buffer", radio_station_count(),
             STREAM_BUF_BYTES / 1024);
    return ESP_OK;
}

void radio_play(uint8_t index)
{
    atomic_store(&s_enabled, true);
    radio_cmd_t cmd = {.kind = CMD_PLAY, .arg = index};
    if (s_queue != NULL) {
        xQueueSend(s_queue, &cmd, pdMS_TO_TICKS(100));
    }
}

void radio_stop(void)
{
    /* Synchronous: the task must stop reconnecting even before it runs again. */
    atomic_store(&s_enabled, false);
    radio_cmd_t cmd = {.kind = CMD_STOP, .arg = 0};
    if (s_queue != NULL) {
        xQueueSend(s_queue, &cmd, pdMS_TO_TICKS(100));
    }
}

void radio_next(int delta)
{
    radio_cmd_t cmd = {.kind = CMD_NEXT, .arg = delta};
    if (s_queue != NULL) {
        xQueueSend(s_queue, &cmd, pdMS_TO_TICKS(100));
    }
}

radio_state_t radio_state(void)
{
    return s_state;
}

uint8_t radio_station(void)
{
    return s_station;
}

uint8_t radio_station_count(void)
{
    /* k_station_count is computed once in radio_stations.c; the array is no
     * longer visible here, so sizeof() cannot be used from this file. */
    return (uint8_t)k_station_count;
}

const char *radio_station_name(uint8_t index)
{
    if (index >= radio_station_count()) {
        return "";
    }
    return k_stations[index].name;
}

const char *radio_station_code(uint8_t index)
{
    if (index >= radio_station_count()) {
        return "----";
    }
    return k_stations[index].code;
}

const char *radio_station_url(uint8_t index)
{
    if (index >= radio_station_count()) {
        return "";
    }
    return k_stations[index].url;
}

const char *radio_station_info(uint8_t index)
{
    if (index >= radio_station_count()) {
        return "";
    }
    return k_stations[index].info;
}

uint32_t radio_rate(void)
{
    return s_rate;
}

bool radio_sbr(void)
{
    return atomic_load(&s_sbr);
}

const char *radio_title(void)
{
    return s_title;
}

uint32_t radio_title_seq(void)
{
    return s_title_seq;
}

uint32_t radio_frames(void)
{
    return s_frames;
}

uint32_t radio_decode_errors(void)
{
    return s_decode_errors;
}

int radio_stage(void)
{
    return s_stage;
}
