/**
 * @file airplay.c
 * @brief AirPlay 1 (RAOP) audio receiver.
 *
 * Protocol notes (cross-checked against shairport-sync's MIT-licensed
 * implementation):
 *   - Discovery is an mDNS `_raop._tcp` service. The TXT record advertises
 *     ALAC (`cn=0,1`) and RSA-encrypted AES (`et=0,1`), and `pk` carries the
 *     device's 2048-bit RSA modulus.
 *   - The sender opens one RTSP connection on port 5000. ANNOUNCE carries an
 *     SDP body with `a=rsaaeskey:` (the 16-byte AES key, RSA-OAEP/SHA-1
 *     encrypted with that modulus) and `a=aesiv:` (the AES-CTR counter).
 *   - SETUP negotiates the audio path. Senders normally ask for `RTP/AVP/UDP`
 *     plus their own control/timing ports; the reply carries the receiver's
 *     three ports. A sender may instead ask for `RTP/AVP/TCP;interleaved=A-B`,
 *     in which case the RTP packets arrive on the RTSP connection as
 *     `$<channel><len16><payload>` frames. Both are implemented.
 *   - An audio payload is a 12-byte RTP header followed by exactly one ALAC
 *     frame. AirPlay 1 encrypts each payload independently with AES-128-CBC,
 *     using the session IV for every packet, and only the whole 16-byte blocks:
 *     the trailing `len & 15` bytes are plaintext. Packet loss therefore never
 *     desynchronises the cipher; missing packets are simply skipped.
 *
 * Audio is decrypted and decoded on the network task but played from a PSRAM
 * ring by a separate task, so a burst of packets (senders pre-buffer) or a
 * blocking I2S write cannot stall RTSP control or overflow the socket.
 */

#include "airplay.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

#include "alac.h"
#include "audio_i2s.h"
#include "mdns.h"
#include "text.h"
#include "wifi.h"

static const char *TAG = "airplay";

#define AIRPLAY_RTSP_PORT   5000
#define AIRPLAY_RX_BYTES    (64 * 1024)
#define AIRPLAY_HEADER_MAX  3072
#define AIRPLAY_BODY_MAX    (32 * 1024)
#define AIRPLAY_SAMPLES     352          /* ALAC frames per packet */
#define AIRPLAY_RATE        44100
#define AIRPLAY_TASK_STACK  14336
#define AIRPLAY_PLAYER_STACK 4096

/* PCM ring: ~3 s of 44.1 kHz 16-bit stereo. Big enough that a sender's
 * pre-buffer burst never has to be dropped, and PSRAM is plentiful. */
#define RING_BYTES          (1u << 19)
#define RING_MASK           (RING_BYTES - 1u)

#define UDP_SLOTS           64
#define UDP_PAYLOAD_MAX     1500

/* --- state ----------------------------------------------------------------- */

static TaskHandle_t s_task = NULL;
static TaskHandle_t s_player_task = NULL;
static volatile bool s_enabled = false;
static volatile bool s_quit = false;
static volatile airplay_state_t s_state = AIRPLAY_OFF;

static int s_listen = -1;
static int s_sess = -1;                 /* so stop() can break a blocked recv() */
static uint8_t *s_rx = NULL;            /* PSRAM: RTSP + interleaved frames */
static char s_name[40];

static volatile bool s_client = false;
static volatile bool s_paused = false;
static volatile uint32_t s_frames = 0;
static volatile uint32_t s_errors = 0;
static volatile int s_stage = 0;

/* Playback ring. */
static uint8_t *s_ring = NULL;
static uint32_t s_ring_head = 0;        /* written by the network task */
static uint32_t s_ring_tail = 0;        /* written by the player task */
static SemaphoreHandle_t s_ring_lock = NULL;
static uint8_t s_play_buffer[4096];

/* Title: written by the session task, read by the main loop. */
static portMUX_TYPE s_title_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_title[96];
static volatile uint32_t s_title_seq = 0;

/* Sender's device name (X-Apple-Client-Name), same ownership as the title. */
static portMUX_TYPE s_client_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_client_name[64];

/* Classic AirPlay 1 does not use a per-device RSA key: senders encrypt the
 * session key with the well-known AirPort Express public key and verify the
 * Apple-Challenge with it. This is the matching private key (the same one
 * shairport-sync uses), so an iPhone's rsaaeskey can actually be decrypted.
 * Advertising a freshly generated pk in TXT is not workable because a 2048-bit
 * modulus does not fit in one DNS-SD character-string. */
static const char k_airport_key_b64[] =
    "MIIEpQIBAAKCAQEA59dE8qLieItsH1WgjrcFRKj6eUWqi+bGLOX1HL3U3GhC/j0Qg90u3sG/1CUtwC5vOYvfDmFI6oSFXi5E"
    "LabWJmT2dKHzBJKa3k9ok+8t9ucRqMd6DZHJ2YCCLlDRKSKv6kDqnw4UwPdpOMXziC/AMj3Z/lUVX1G7WSHCAWKf1zNS1eLv"
    "qr+boEjXuBOitnZ/bDzPHrTOZz0Dew0uowxf/+sG+NCK3eQJVxqcaJ/vEHKIVd2M+5qL71yJQ+87X6oV3eaYvt3zWZYD6z5v"
    "YTcrtij2VZ9Zmni/UAaHqn9JdsBWLUEpVviYnhimNVvYFZeCXg/IdTQ+x4IRdiXNv5hEewIDAQABAoIBAQDl8Axy9XfWBLmk"
    "zkEiqoSwF0PsmVrPzH9KsnwLGH+QZlvjWd8SWYGN7u1507HvhF5N3drJoVU3O14nDY4TFQAaLlJ9VM35AApXaLyY1ERrN7u9"
    "ALKd2LUwYhM7Km539O4yUFYikE2nIPscEsA5ltpxOgUGCY7b7ez5NtD6nL1ZKauw7aNXmVAvmJTcuPxWmoktF3gDJKK2wxZu"
    "NGcJE0uFQEG4Z3BrWP7yoNuSK3dii2jmlpPHr0O/KnPQtzI3eguhe0TwUem/eYSdyzMyVx/YpwkzwtYL3sR5k0o9rKQLtvLz"
    "fAqdBxBurcizaaA/L0HIgAmOit1GJA2saMxTVPNhAoGBAPfgv1oeZxgxmotiCcMXFEQEWflzhWYTsXrhUIuz5jFua39GLS99"
    "ZEErhLdrwj8rDDViRVJ5skOp9zFvlYAHs0xh92ji1E7V/ysnKBfsMrPkk5KSKPrnjndMoPdevWnVkgJ5jxFuNgxkOLMuG9i5"
    "3B4yMvDTCRiIPMQ++N2iLDaRAoGBAO9v//mU8eVkQaoANf0ZoMjW8CN4xwWA2cSEIHkd9AfFkftuv8oyLDCG3ZAf0vrhrrtk"
    "rfa7ef+AUb69DNggq4mHQAYBp7L+k5DKzJrKuO0r+R0YbY9pZD1+/g9dVt91d6LQNepUE/yY2PP5CNoFmjedpLHMOPFdVgqD"
    "zDFxU8hLAoGBANDrr7xAJbqBjHVwIzQ4To9pb4BNeqDndk5Qe7fT3+/H1njGaC0/rXE0Qb7q5ySgnsCb3DvAcJyRM9SJ7OKl"
    "Gt0FMSdJD5KG0XPIpAVNwgpXXH5MDJg09KHeh0kXo+QA6viFBi21y340NonnEfdf54PX4ZGS/Xac1UK+pLkBB+zRAoGAf0AY"
    "3H3qKS2lMEI4bzEFoHeK3G895pDaK3TFBVmD7fV0Zhov17fegFPMwOII8MisYm9ZfT2Z0s5Ro3s5rkt+nvLAdfC/PYPKzTLa"
    "lpGSwomSNYJcB9HNMlmhkGzc1JnLYT4iyUyx6pcZBmCd8bD0iwY/FzcgNDaUmbX9+XDvRA0CgYEAkE7pIPlE71qvfJQgoA9e"
    "m0gILAuE4Pu13aKiJnfft7hIjbK+5kyb3TysZvoyDnb3HOKvInK7vXbKuU4ISgxB2bB3HcYzQMGsz1qJ2gG0N5hvJpzwwhbh"
    "XqFKA4zaaSrw622wDniAK5MlIE0tIAKKP4yxNGjoD2QYjhBGuhvkWKY=";

/* RSA identity, imported once and kept for the life of the process. */
static bool s_psa_ready = false;
static psa_key_id_t s_rsa_key = 0;      /* OAEP decrypt */
static psa_key_id_t s_sign_key = 0;     /* PKCS#1 v1.5 raw sign, same key material */
static char s_instance[80];
static char s_host[64];

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* --- PCM ring -------------------------------------------------------------- */

static void ring_reset(void)
{
    if (s_ring_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_ring_head = 0;
    s_ring_tail = 0;
    xSemaphoreGive(s_ring_lock);
}

/** Append PCM; drops the tail of @p len when the ring is full. */
static void ring_push(const void *data, size_t len)
{
    if (s_ring_lock == NULL || s_ring == NULL || len == 0) {
        return;
    }
    const uint8_t *src = data;
    size_t aligned = len & ~3u;

    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t used = s_ring_head - s_ring_tail;
    uint32_t space = RING_BYTES - used;
    if (aligned > space) {
        aligned = space & ~3u;
        s_errors++;
    }
    if (aligned != 0) {
        uint32_t pos = s_ring_head & RING_MASK;
        size_t first = RING_BYTES - pos;
        if (first > aligned) {
            first = aligned;
        }
        memcpy(s_ring + pos, src, first);
        if (aligned > first) {
            memcpy(s_ring, src + first, aligned - first);
        }
        s_ring_head += (uint32_t)aligned;
    }
    xSemaphoreGive(s_ring_lock);
}

static size_t ring_pop(void *dst, size_t max)
{
    if (s_ring_lock == NULL || s_ring == NULL) {
        return 0;
    }
    uint8_t *out = dst;
    size_t n = 0;

    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t used = s_ring_head - s_ring_tail;
    if (used != 0) {
        n = used < max ? used : max;
        n &= ~3u;
        uint32_t pos = s_ring_tail & RING_MASK;
        size_t first = RING_BYTES - pos;
        if (first > n) {
            first = n;
        }
        memcpy(out, s_ring + pos, first);
        if (n > first) {
            memcpy(out + first, s_ring, n - first);
        }
        s_ring_tail += (uint32_t)n;
    }
    xSemaphoreGive(s_ring_lock);
    return n;
}

/** Playback task: drain the ring into the I2S DMA, which paces the stream. */
static void player_task(void *arg)
{
    (void)arg;

    while (!s_quit) {
        if (!s_enabled) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (s_paused) {
            /* Hold the queued audio so a resume continues seamlessly; the I2S
             * DMA plays out its ~370 ms and then goes quiet. */
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t n = ring_pop(s_play_buffer, sizeof(s_play_buffer));
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        audio_i2s_write(s_play_buffer, n);
    }
    s_player_task = NULL;
    vTaskDelete(NULL);
}

/* --- base64 ---------------------------------------------------------------- */

static const char k_b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_encode(const uint8_t *in, size_t len, char *out)
{
    size_t o = 0;

    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        if (i + 2 < len) {
            v |= in[i + 2];
        }
        out[o++] = k_b64[(v >> 18) & 63];
        out[o++] = k_b64[(v >> 12) & 63];
        out[o++] = i + 1 < len ? k_b64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? k_b64[v & 63] : '=';
    }
    out[o] = '\0';
}

static int b64_decode(const char *in, size_t len, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;

    for (size_t i = 0; i < len; i++) {
        char c = in[i];
        int d;

        if (c >= 'A' && c <= 'Z') {
            d = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            d = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            d = c - '0' + 52;
        } else if (c == '+') {
            d = 62;
        } else if (c == '/') {
            d = 63;
        } else {
            continue;                            /* padding and line breaks */
        }
        acc = (acc << 6) | (uint32_t)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < cap) {
                out[o++] = (uint8_t)(acc >> bits);
            }
            acc &= bits > 0 ? (1u << bits) - 1u : 0;
        }
    }
    return (int)o;
}

/* --- Apple-Challenge ------------------------------------------------------- */

/**
 * iTunes/macOS may authenticate the receiver before playing: it sends an
 * `Apple-Challenge` header and expects `Apple-Response`, the base64 RSA
 * signature (PKCS#1 v1.5, no digest) of challenge || receiver IPv4 || MAC.
 */
static bool make_apple_response(const char *challenge_b64, char *out, size_t out_cap)
{
    /* Apple's challenge is 16 or 22 random bytes; iTunes 6 used 22, and iOS
     * must not be rejected just because it is longer than the AirPort's old
     * 16-byte example. */
    uint8_t challenge[32];
    uint8_t buffer[48];
    uint8_t mac[6] = {0};
    uint8_t signature[256];
    size_t signature_len = 0;
    char encoded[352];

    if (s_sign_key == 0) {
        return false;
    }
    int challenge_len = b64_decode(challenge_b64, strlen(challenge_b64), challenge,
                                   sizeof(challenge));
    if (challenge_len <= 0 || challenge_len > (int)sizeof(challenge)) {
        ESP_LOGW(TAG, "Apple-Challenge is %d bytes, expected 16 or 22", challenge_len);
        return false;
    }

    memset(buffer, 0, sizeof(buffer));
    memcpy(buffer, challenge, (size_t)challenge_len);
    size_t len = (size_t)challenge_len;

    struct in_addr address;
    address.s_addr = inet_addr(wifi_ip());
    memcpy(buffer + len, &address.s_addr, 4);
    len += 4;
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    memcpy(buffer + len, mac, sizeof(mac));
    len += sizeof(mac);
    if (len < 0x20) {
        len = 0x20;                     /* the reference pads short challenges */
    }

    if (psa_sign_hash(s_sign_key, PSA_ALG_RSA_PKCS1V15_SIGN_RAW, buffer, len, signature,
                      sizeof(signature), &signature_len) != PSA_SUCCESS) {
        return false;
    }

    b64_encode(signature, signature_len, encoded);
    char *padding = strchr(encoded, '=');
    if (padding != NULL) {
        *padding = '\0';
    }
    int written = snprintf(out, out_cap, "Apple-Response: %s\r\n", encoded);
    return written > 0 && (size_t)written < out_cap;
}

/* --- RSA identity ---------------------------------------------------------- */

static bool key_ensure(void)
{
    if (s_rsa_key != 0) {
        return true;
    }
    if (!s_psa_ready) {
        psa_status_t init = psa_crypto_init();
        if (init != PSA_SUCCESS) {
            ESP_LOGE(TAG, "psa_crypto_init failed: %d", (int)init);
            return false;
        }
        s_psa_ready = true;
    }

    uint8_t der[1600];
    int der_len = b64_decode(k_airport_key_b64, strlen(k_airport_key_b64), der, sizeof(der));
    if (der_len <= 0) {
        ESP_LOGE(TAG, "could not decode the AirPort RSA key");
        return false;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
    psa_set_key_bits(&attr, 2048);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_RSA_OAEP(PSA_ALG_SHA_1));

    psa_status_t status = psa_import_key(&attr, der, (size_t)der_len, &s_rsa_key);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "AirPort RSA key import failed: %d", (int)status);
        s_rsa_key = 0;
        return false;
    }

    /* The same key material signs the Apple-Challenge response; a PSA key policy
     * allows only one algorithm, so import a second handle for signing. */
    psa_key_attributes_t sign_attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&sign_attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
    psa_set_key_bits(&sign_attr, 2048);
    psa_set_key_usage_flags(&sign_attr, PSA_KEY_USAGE_SIGN_HASH);
    psa_set_key_algorithm(&sign_attr, PSA_ALG_RSA_PKCS1V15_SIGN_RAW);
    if (psa_import_key(&sign_attr, der, (size_t)der_len, &s_sign_key) != PSA_SUCCESS) {
        ESP_LOGW(TAG, "could not create the Apple-Challenge signing key");
        s_sign_key = 0;
    }

    ESP_LOGI(TAG, "AirPort RSA identity loaded");
    return true;
}

/* --- helpers --------------------------------------------------------------- */

static void publish_title(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    portENTER_CRITICAL(&s_title_mux);
    if (strcmp(s_title, text) != 0) {
        strncpy(s_title, text, sizeof(s_title) - 1);
        s_title[sizeof(s_title) - 1] = '\0';
        s_title_seq++;
    }
    portEXIT_CRITICAL(&s_title_mux);
}

/** Remember the sender's device name, folded to the panel's ASCII alphabet. */
static void publish_client_name(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }

    char folded[sizeof(s_client_name)];
    text_to_ascii(text, strlen(text), folded, sizeof(folded));
    text_to_upper(folded);
    if (folded[0] == '\0') {
        return;
    }

    bool changed = false;
    portENTER_CRITICAL(&s_client_mux);
    if (strcmp(s_client_name, folded) != 0) {
        strncpy(s_client_name, folded, sizeof(s_client_name) - 1);
        s_client_name[sizeof(s_client_name) - 1] = '\0';
        changed = true;
    }
    portEXIT_CRITICAL(&s_client_mux);

    if (changed) {
        ESP_LOGI(TAG, "client device: %s", folded);
    }
}

static void write_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        sent += (size_t)n;
    }
}

static void send_interleaved(int fd, uint8_t channel, const uint8_t *data, size_t len)
{
    uint8_t header[4] = {'$', channel, (uint8_t)(len >> 8), (uint8_t)len};

    write_all(fd, header, sizeof(header));
    write_all(fd, data, len);
}

static void ntp_timestamp(uint8_t out[8])
{
    uint64_t us = (uint64_t)esp_timer_get_time();
    uint64_t seconds = us / 1000000u + 2208988800ULL;      /* NTP epoch is 1900 */
    uint32_t fraction = (uint32_t)(((us % 1000000u) << 32) / 1000000u);

    out[0] = (uint8_t)(seconds >> 24);
    out[1] = (uint8_t)(seconds >> 16);
    out[2] = (uint8_t)(seconds >> 8);
    out[3] = (uint8_t)seconds;
    out[4] = (uint8_t)(fraction >> 24);
    out[5] = (uint8_t)(fraction >> 16);
    out[6] = (uint8_t)(fraction >> 8);
    out[7] = (uint8_t)fraction;
}

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* --- session --------------------------------------------------------------- */

typedef struct {
    uint16_t seq;
    uint16_t len;
    uint8_t data[UDP_PAYLOAD_MAX];
} udp_slot_t;

typedef struct {
    int fd;
    char peer[20];
    struct sockaddr_in client_addr;

    bool have_aes;
    bool have_iv;
    psa_key_id_t aes;
    uint8_t iv[16];

    alac_dec_t *alac;
    bool recorded;
    bool done;
    size_t discard;

    /* Transport. */
    bool udp;
    int audio_fd;
    int control_fd;
    int timing_fd;
    struct sockaddr_in client_control;
    struct sockaddr_in client_timing;

    /* In-order UDP reassembly and resend requests. */
    udp_slot_t *slots;
    uint16_t next_seq;
    bool have_next;
    uint32_t last_resend_ms;
    uint32_t last_rx_ms;
    uint32_t last_activity_ms;
    uint32_t gap_since_ms;

    uint8_t plain[2048];
    int16_t pcm[AIRPLAY_SAMPLES * 2];
    char apple_resp[400];
} session_t;

typedef struct {
    char method[16];
    char url[192];
    char content_type[64];
    char transport[160];
    char rtp_info[96];
    char apple_challenge[64];
    char client_name[64];
    int cseq;
    int content_length;
    const uint8_t *body;
    size_t body_len;
} request_t;

static void rtsp_reply(session_t *s, int cseq, const char *extra, const void *body, size_t body_len)
{
    char header[1024];
    int n = snprintf(header, sizeof(header),
                     "RTSP/1.0 200 OK\r\n"
                     "Server: AirTunes/105.1\r\n"
                     "CSeq: %d\r\n"
                     "%s"
                     "%s"
                     "Content-Length: %u\r\n\r\n",
                     cseq, s->apple_resp, extra != NULL ? extra : "", (unsigned)body_len);
    if (n > 0 && (size_t)n < sizeof(header)) {
        write_all(s->fd, header, (size_t)n);
    }
    if (body_len != 0 && body != NULL) {
        write_all(s->fd, body, body_len);
    }
    s->apple_resp[0] = '\0';
}

static bool parse_request(const uint8_t *header, size_t header_len, request_t *req)
{
    char text[AIRPLAY_HEADER_MAX + 1];

    if (header_len > AIRPLAY_HEADER_MAX) {
        return false;
    }
    memcpy(text, header, header_len);
    text[header_len] = '\0';
    memset(req, 0, sizeof(*req));

    char *save = NULL;
    char *line = strtok_r(text, "\r\n", &save);
    if (line == NULL || sscanf(line, "%15s %191s", req->method, req->url) != 2) {
        return false;
    }

    while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
        char *colon = strchr(line, ':');
        if (colon == NULL) {
            continue;
        }
        *colon = '\0';
        char *value = colon + 1;
        while (*value == ' ' || *value == '\t') {
            value++;
        }
        if (strcasecmp(line, "CSeq") == 0) {
            req->cseq = atoi(value);
        } else if (strcasecmp(line, "Content-Length") == 0) {
            req->content_length = atoi(value);
        } else if (strcasecmp(line, "Content-Type") == 0) {
            strncpy(req->content_type, value, sizeof(req->content_type) - 1);
        } else if (strcasecmp(line, "Transport") == 0) {
            strncpy(req->transport, value, sizeof(req->transport) - 1);
        } else if (strcasecmp(line, "RTP-Info") == 0) {
            strncpy(req->rtp_info, value, sizeof(req->rtp_info) - 1);
        } else if (strcasecmp(line, "Apple-Challenge") == 0) {
            strncpy(req->apple_challenge, value, sizeof(req->apple_challenge) - 1);
        } else if (strcasecmp(line, "X-Apple-Client-Name") == 0) {
            strncpy(req->client_name, value, sizeof(req->client_name) - 1);
        }
    }
    return true;
}

/* --- AES-CTR --------------------------------------------------------------- */

static psa_key_id_t aes_import(const uint8_t key[16])
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CBC_NO_PADDING);

    psa_key_id_t id = 0;
    if (psa_import_key(&attr, key, 16, &id) != PSA_SUCCESS) {
        return 0;
    }
    return id;
}

/**
 * Decrypt one RTP audio payload the way AirPlay 1 defines it: AES-128-CBC over
 * the whole blocks with the session IV, then the remaining bytes copied as-is.
 */
static bool aes_decrypt_payload(session_t *s, const uint8_t *in, size_t len, uint8_t *out)
{
    size_t encrypted_len = len & ~(size_t)0xF;

    if (encrypted_len != 0) {
        psa_cipher_operation_t op;
        size_t produced = 0;
        size_t finished = 0;

        memset(&op, 0, sizeof(op));
        if (psa_cipher_decrypt_setup(&op, s->aes, PSA_ALG_CBC_NO_PADDING) != PSA_SUCCESS ||
            psa_cipher_set_iv(&op, s->iv, sizeof(s->iv)) != PSA_SUCCESS ||
            psa_cipher_update(&op, in, encrypted_len, out, encrypted_len, &produced) !=
                PSA_SUCCESS ||
            psa_cipher_finish(&op, out + produced, encrypted_len - produced, &finished) !=
                PSA_SUCCESS) {
            psa_cipher_abort(&op);
            return false;
        }
    }
    if (len > encrypted_len) {
        memcpy(out + encrypted_len, in + encrypted_len, len - encrypted_len);
    }
    return true;
}

/* --- audio decode ---------------------------------------------------------- */

/**
 * Decrypt (when needed) and decode one RTP audio packet, then append the PCM to
 * the playback ring. Must be called in RTP sequence order: AES-CTR is a stream
 * cipher over the whole session's payload bytes.
 */
static void decode_audio(session_t *s, const uint8_t *packet, size_t len)
{
    if (len < 16 || (packet[1] & 0x7F) != 96) {
        return;
    }
    /* Some senders resume without a second RECORD; flowing audio is the
     * authoritative "playing again" signal. */
    s_paused = false;
    if (s->alac == NULL) {
        s->alac = alac_create(AIRPLAY_SAMPLES, 16, 2);
        if (s->alac == NULL) {
            return;
        }
    }

    const uint8_t *payload = packet + 12;
    size_t payload_len = len - 12;

    if (s->have_aes) {
        if (!s->have_iv || payload_len > sizeof(s->plain) ||
            !aes_decrypt_payload(s, payload, payload_len, s->plain)) {
            s_errors++;
            return;
        }
        payload = s->plain;
    }

    size_t out_bytes = 0;
    int samples = alac_decode(s->alac, payload, payload_len, s->pcm, sizeof(s->pcm), &out_bytes);
    if (samples <= 0) {
        s_errors++;
        return;
    }

    ring_push(s->pcm, out_bytes);
    s_frames += (uint32_t)samples;
    s_stage = 4;
}

/* --- UDP transport --------------------------------------------------------- */

static inline bool seq_newer(uint16_t a, uint16_t b)
{
    return (int16_t)(a - b) > 0;
}

static void udp_request_resend(session_t *s, uint16_t first, uint16_t count, bool force)
{
    if (s->control_fd < 0 || s->client_control.sin_port == 0 || count == 0) {
        return;
    }
    uint32_t now = now_ms();
    if (!force && (now - s->last_resend_ms) < 100) {
        return;
    }
    if (count > 128) {
        count = 128;
    }
    s->last_resend_ms = now;

    uint8_t request[8];
    request[0] = 0x80;
    request[1] = 0xD5;                         /* Apple "resend request" */
    request[2] = 0x00;
    request[3] = 0x01;
    request[4] = (uint8_t)(first >> 8);
    request[5] = (uint8_t)first;
    request[6] = (uint8_t)(count >> 8);
    request[7] = (uint8_t)count;
    sendto(s->control_fd, request, sizeof(request), 0, (struct sockaddr *)&s->client_control,
           sizeof(s->client_control));
}

static void udp_slot_clear(session_t *s)
{
    for (int i = 0; i < UDP_SLOTS; i++) {
        s->slots[i].len = 0;
    }
    s->have_next = false;
    s->next_seq = 0;
    s->gap_since_ms = 0;
}

/** Decrypt and play every packet now contiguous with next_seq. */
static void udp_drain(session_t *s)
{
    bool progressed = true;

    while (progressed) {
        progressed = false;
        for (int i = 0; i < UDP_SLOTS; i++) {
            if (s->slots[i].len != 0 && s->slots[i].seq == s->next_seq) {
                decode_audio(s, s->slots[i].data, s->slots[i].len);
                s->slots[i].len = 0;
                s->next_seq++;
                progressed = true;
                s->gap_since_ms = 0;
                s->last_rx_ms = now_ms();
            }
        }
    }
}

static void udp_audio_packet(session_t *s, const uint8_t *packet, size_t len)
{
    if (len < 16) {
        return;
    }
    uint16_t seq = read_be16(packet + 2);

    if (!s->have_next) {
        s->next_seq = seq;
        s->have_next = true;
        decode_audio(s, packet, len);
        s->next_seq++;
        udp_drain(s);
        return;
    }

    if (seq == s->next_seq) {
        decode_audio(s, packet, len);
        s->next_seq++;
        udp_drain(s);
        return;
    }

    if (!seq_newer(seq, s->next_seq)) {
        return;                                /* duplicate or long past */
    }

    uint16_t ahead = (uint16_t)(seq - s->next_seq);
    if (ahead >= UDP_SLOTS) {
        s_errors++;
        return;                                /* too far ahead to buffer */
    }

    /* Store the out-of-order packet, then ask for the gap in front of it. */
    if (s->gap_since_ms == 0) {
        s->gap_since_ms = now_ms();
    }
    for (int i = 0; i < UDP_SLOTS; i++) {
        if (s->slots[i].len == 0) {
            s->slots[i].seq = seq;
            s->slots[i].len = (uint16_t)len;
            memcpy(s->slots[i].data, packet, len);
            break;
        }
    }
    udp_request_resend(s, s->next_seq, ahead, false);
}

/** Retry a persistent gap, and account for a stream that stopped. */
static void udp_tick(session_t *s)
{
    if (!s->udp || !s->recorded || !s->have_next) {
        return;
    }

    uint16_t furthest = s->next_seq;
    uint16_t lowest = 0;
    bool have_buffered = false;
    for (int i = 0; i < UDP_SLOTS; i++) {
        if (s->slots[i].len == 0) {
            continue;
        }
        if (seq_newer(s->slots[i].seq, furthest)) {
            furthest = s->slots[i].seq;
        }
        if (!have_buffered || seq_newer(lowest, s->slots[i].seq)) {
            lowest = s->slots[i].seq;
            have_buffered = true;
        }
    }

    if (furthest == s->next_seq) {
        return;
    }

    /* Each packet is decrypted on its own, so a gap is harmless: give the
     * resend a short window, then skip forward to the oldest packet we have. */
    if (have_buffered && s->gap_since_ms != 0 && (now_ms() - s->gap_since_ms) > 200) {
        ESP_LOGW(TAG, "UDP: skipping %u missing packet(s)",
                 (unsigned)(uint16_t)(lowest - s->next_seq));
        s->next_seq = lowest;
        s->gap_since_ms = 0;
        udp_drain(s);
        return;
    }

    udp_request_resend(s, s->next_seq, (uint16_t)(furthest - s->next_seq), false);
}

static int udp_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint16_t socket_port(int fd)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

static int transport_port(const char *transport, const char *key)
{
    const char *p = strstr(transport, key);
    if (p == NULL) {
        return 0;
    }
    return atoi(p + strlen(key));
}

/* --- RTSP handlers --------------------------------------------------------- */

static void on_timing(session_t *s, const uint8_t *packet, size_t len)
{
    if (len < 32) {
        return;
    }
    uint8_t reply[32];

    memset(reply, 0, sizeof(reply));
    reply[0] = 0x80;
    reply[1] = 0xD3;                                /* timing reply */
    reply[2] = packet[2];                           /* sequence number */
    reply[3] = packet[3];
    memcpy(reply + 8, packet + 24, 8);              /* origin = sender's transmit time */
    ntp_timestamp(reply + 16);                      /* receive time */
    ntp_timestamp(reply + 24);                      /* transmit time */
    if (s->udp) {
        if (s->client_timing.sin_port != 0) {
            sendto(s->timing_fd, reply, sizeof(reply), 0, (struct sockaddr *)&s->client_timing,
                   sizeof(s->client_timing));
        }
    } else {
        send_interleaved(s->fd, 2, reply, sizeof(reply));
    }
    s_stage = 5;
}

typedef struct {
    char title[64];
    char artist[64];
    char album[64];
} dmap_info_t;

static void dmap_copy(char *dst, size_t cap, const uint8_t *value, size_t len)
{
    char raw[96];
    char folded[96];

    if (len >= sizeof(raw)) {
        len = sizeof(raw) - 1;
    }
    memcpy(raw, value, len);
    raw[len] = '\0';
    text_to_ascii(raw, len, folded, sizeof(folded));
    text_to_upper(folded);
    strncpy(dst, folded, cap - 1);
    dst[cap - 1] = '\0';
}

/** Walk the nested DMAP TLV tree and pick out the text items we display. */
static void dmap_scan(const uint8_t *p, size_t len, dmap_info_t *info, int depth)
{
    while (len >= 8) {
        uint32_t item_len = read_be32(p + 4);
        if (item_len > len - 8) {
            return;
        }
        const uint8_t *value = p + 8;

        if (memcmp(p, "minm", 4) == 0) {
            dmap_copy(info->title, sizeof(info->title), value, item_len);
        } else if (memcmp(p, "asar", 4) == 0) {
            dmap_copy(info->artist, sizeof(info->artist), value, item_len);
        } else if (memcmp(p, "asal", 4) == 0) {
            dmap_copy(info->album, sizeof(info->album), value, item_len);
        } else if (depth < 4) {
            dmap_scan(value, item_len, info, depth + 1);
        }

        p += 8 + item_len;
        len -= 8 + item_len;
    }
}

static void publish_dmap(const uint8_t *body, size_t len)
{
    dmap_info_t info;
    char line[160];

    memset(&info, 0, sizeof(info));
    dmap_scan(body, len, &info, 0);

    if (info.artist[0] != '\0' && info.title[0] != '\0') {
        snprintf(line, sizeof(line), "%s - %s", info.artist, info.title);
    } else if (info.title[0] != '\0') {
        snprintf(line, sizeof(line), "%s", info.title);
    } else if (info.album[0] != '\0') {
        snprintf(line, sizeof(line), "%s", info.album);
    } else {
        return;
    }
    publish_title(line);
    ESP_LOGI(TAG, "title: %s", line);
}

static bool sdp_value(const char *sdp, const char *key, const char **value, size_t *len)
{
    size_t key_len = strlen(key);
    const char *p = sdp;

    while ((p = strstr(p, key)) != NULL) {
        const char *start = p + key_len;
        const char *end = start;
        while (*end != '\0' && *end != '\r' && *end != '\n') {
            end++;
        }
        *value = start;
        *len = (size_t)(end - start);
        return true;
    }
    return false;
}

static void handle_announce(session_t *s, const request_t *req)
{
    /* The SDP is small; the 32 kB body limit exists for metadata with artwork. */
    char sdp[2049];
    size_t len = req->body_len < sizeof(sdp) - 1 ? req->body_len : sizeof(sdp) - 1;

    memcpy(sdp, req->body, len);
    sdp[len] = '\0';

    const char *value;
    size_t value_len;
    bool encrypted = sdp_value(sdp, "a=rsaaeskey:", &value, &value_len);

    if (encrypted) {
        uint8_t cipher[512];
        int cipher_len = b64_decode(value, value_len, cipher, sizeof(cipher));
        if (cipher_len != 256) {
            ESP_LOGW(TAG, "ANNOUNCE: rsaaeskey is %d bytes, expected 256", cipher_len);
            encrypted = false;
        } else {
            uint8_t key[64];
            size_t key_len = 0;
            psa_status_t status = psa_asymmetric_decrypt(
                s_rsa_key, PSA_ALG_RSA_OAEP(PSA_ALG_SHA_1), cipher, (size_t)cipher_len, NULL, 0,
                key, sizeof(key), &key_len);
            if (status != PSA_SUCCESS || key_len != 16) {
                ESP_LOGE(TAG, "ANNOUNCE: RSA decrypt failed (%d, %u bytes)", (int)status,
                         (unsigned)key_len);
                encrypted = false;
            } else {
                if (s->aes != 0) {
                    psa_destroy_key(s->aes);
                    s->aes = 0;
                }
                s->aes = aes_import(key);
                encrypted = s->aes != 0;
            }
        }
    }

    s->have_aes = encrypted;

    if (sdp_value(sdp, "a=aesiv:", &value, &value_len)) {
        int iv_len = b64_decode(value, value_len, s->iv, sizeof(s->iv));
        s->have_iv = iv_len == 16;
        if (!s->have_iv) {
            ESP_LOGW(TAG, "ANNOUNCE: aesiv is %d bytes, expected 16", iv_len);
        }
    } else {
        s->have_iv = false;
    }

    if (s->alac == NULL) {
        s->alac = alac_create(AIRPLAY_SAMPLES, 16, 2);
    }

    if (s->have_aes && !s->have_iv) {
        ESP_LOGE(TAG, "ANNOUNCE: encrypted stream without an AES IV");
        s->have_aes = false;
    }

    ESP_LOGI(TAG, "ANNOUNCE from %s: %s", s->peer, s->have_aes ? "AES-128-CBC" : "unencrypted");
    rtsp_reply(s, req->cseq, NULL, NULL, 0);
}

static void handle_setup(session_t *s, const request_t *req)
{
    char transport[200];

    /* Senders use either "RTP/AVP/TCP;...;interleaved=0-1" or, from some
     * clients, "RTP/AVP;...;interleaved=0-1" without the /TCP suffix. Treat
     * any interleaved transport that does not ask for UDP as TCP, otherwise the
     * reply advertises UDP ports the sender will never use. */
    bool interleaved = strstr(req->transport, "TCP") != NULL ||
                       (strstr(req->transport, "interleaved=") != NULL &&
                        strstr(req->transport, "UDP") == NULL);

    if (interleaved) {
        /* Interleaved audio, control and timing on the RTSP connection. */
        s->udp = false;
        snprintf(transport, sizeof(transport),
                 "RTP/AVP/TCP;unicast;interleaved=0-1;mode=record");
    } else {
        s->udp = true;
        /* A repeated SETUP replaces the ports; release the previous bindings. */
        if (s->audio_fd >= 0) {
            close(s->audio_fd);
        }
        if (s->control_fd >= 0) {
            close(s->control_fd);
        }
        if (s->timing_fd >= 0) {
            close(s->timing_fd);
        }
        s->audio_fd = udp_socket();
        s->control_fd = udp_socket();
        s->timing_fd = udp_socket();
        if (s->audio_fd < 0 || s->control_fd < 0 || s->timing_fd < 0) {
            ESP_LOGE(TAG, "SETUP: could not bind the RTP ports");
            if (s->audio_fd >= 0) {
                close(s->audio_fd);
                s->audio_fd = -1;
            }
            if (s->control_fd >= 0) {
                close(s->control_fd);
                s->control_fd = -1;
            }
            if (s->timing_fd >= 0) {
                close(s->timing_fd);
                s->timing_fd = -1;
            }
            s->udp = false;
            rtsp_reply(s, req->cseq, NULL, NULL, 0);
            return;
        }

        int control_port = transport_port(req->transport, "control_port=");
        int timing_port = transport_port(req->transport, "timing_port=");
        if (control_port > 0) {
            s->client_control = s->client_addr;
            s->client_control.sin_port = htons((uint16_t)control_port);
        }
        if (timing_port > 0) {
            s->client_timing = s->client_addr;
            s->client_timing.sin_port = htons((uint16_t)timing_port);
        }

        snprintf(transport, sizeof(transport),
                 "RTP/AVP/UDP;unicast;mode=record;control_port=%u;"
                 "timing_port=%u;server_port=%u",
                 (unsigned)socket_port(s->control_fd), (unsigned)socket_port(s->timing_fd),
                 (unsigned)socket_port(s->audio_fd));
        ESP_LOGI(TAG, "SETUP UDP: audio -> %u, control -> %u, timing -> %u",
                 (unsigned)socket_port(s->audio_fd), (unsigned)socket_port(s->control_fd),
                 (unsigned)socket_port(s->timing_fd));
    }

    if (s_state != AIRPLAY_PLAYING) {
        s_state = AIRPLAY_CONNECTING;
    }

    char extra[384];
    snprintf(extra, sizeof(extra),
             "Transport: %s\r\nSession: 1\r\n"
             "Audio-Jack-Status: connected; type=analog\r\n",
             transport);
    rtsp_reply(s, req->cseq, extra, NULL, 0);
}

static void handle_record(session_t *s, const request_t *req)
{
    audio_i2s_set_rate(AIRPLAY_RATE);

    /* Only the first RECORD of a session restarts the stream. A RECORD that
     * follows a PAUSE resumes the same sequence and cipher state, so dropping
     * the queued audio or the sequence bookkeeping there would cut a hole. */
    if (!s->recorded) {
        s->recorded = true;
        s_frames = 0;
        s_errors = 0;
        ring_reset();
        if (s->udp) {
            udp_slot_clear(s);
            /* RTP-Info names the first sequence number of the stream. */
            const char *seq = strstr(req->rtp_info, "seq=");
            if (seq != NULL) {
                s->next_seq = (uint16_t)atoi(seq + 4);
                s->have_next = true;
            }
        }
    }
    s->last_rx_ms = now_ms();
    s_paused = false;
    s_state = AIRPLAY_PLAYING;
    ESP_LOGI(TAG, "RECORD: streaming (%s)", s->udp ? "UDP" : "TCP interleaved");
    rtsp_reply(s, req->cseq,
               "Audio-Latency: 11025\r\n"
               "Audio-Jack-Status: connected; type=analog\r\n",
               NULL, 0);
}

static void handle_flush(session_t *s, const request_t *req)
{
    /* A seek begins a new stream: drop what is queued and re-lock onto the
     * sender's next sequence number. The AES key and IV stay valid. */
    ring_reset();
    if (s->udp) {
        udp_slot_clear(s);
    }
    ESP_LOGI(TAG, "FLUSH");
    rtsp_reply(s, req->cseq, NULL, NULL, 0);
}

static void handle_set_parameter(session_t *s, const request_t *req)
{
    if (req->body != NULL && req->body_len > 0) {
        if (strcasecmp(req->content_type, "text/parameters") == 0) {
            char text[512];
            size_t len = req->body_len < sizeof(text) - 1 ? req->body_len : sizeof(text) - 1;
            memcpy(text, req->body, len);
            text[len] = '\0';

            char *save = NULL;
            for (char *line = strtok_r(text, "\r\n", &save); line != NULL;
                 line = strtok_r(NULL, "\r\n", &save)) {
                if (strncasecmp(line, "volume:", 7) == 0) {
                    /* The DSP master volume belongs to the remote; the sender's
                     * slider is parsed but not applied. */
                    ESP_LOGD(TAG, "sender volume%s", line + 7);
                }
            }
        } else if (strcasecmp(req->content_type, "application/x-dmap-tagged") == 0) {
            publish_dmap(req->body, req->body_len);
        }
    }
    rtsp_reply(s, req->cseq, "Audio-Jack-Status: connected; type=analog\r\n", NULL, 0);
}

static void handle_request(session_t *s, const request_t *req)
{
    s->apple_resp[0] = '\0';
    publish_client_name(req->client_name);
    ESP_LOGI(TAG, "RTSP %s from %s", req->method, s->peer);
    if (req->apple_challenge[0] != '\0' &&
        !make_apple_response(req->apple_challenge, s->apple_resp, sizeof(s->apple_resp))) {
        ESP_LOGW(TAG, "could not answer the Apple-Challenge");
    }

    if (strcasecmp(req->method, "OPTIONS") == 0) {
        rtsp_reply(s, req->cseq,
                   "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, "
                   "GET_PARAMETER, SET_PARAMETER\r\n",
                   NULL, 0);
    } else if (strcasecmp(req->method, "ANNOUNCE") == 0) {
        handle_announce(s, req);
    } else if (strcasecmp(req->method, "SETUP") == 0) {
        handle_setup(s, req);
    } else if (strcasecmp(req->method, "RECORD") == 0) {
        handle_record(s, req);
    } else if (strcasecmp(req->method, "PAUSE") == 0) {
        s_paused = true;
        s_state = AIRPLAY_CONNECTING;
        rtsp_reply(s, req->cseq, NULL, NULL, 0);
    } else if (strcasecmp(req->method, "FLUSH") == 0) {
        handle_flush(s, req);
    } else if (strcasecmp(req->method, "SET_PARAMETER") == 0) {
        handle_set_parameter(s, req);
    } else if (strcasecmp(req->method, "GET_PARAMETER") == 0) {
        rtsp_reply(s, req->cseq, NULL, NULL, 0);
    } else if (strcasecmp(req->method, "TEARDOWN") == 0) {
        s->done = true;
        rtsp_reply(s, req->cseq, "Connection: close\r\n", NULL, 0);
    } else if (strcasecmp(req->method, "POST") == 0) {
        rtsp_reply(s, req->cseq, NULL, NULL, 0);
    } else {
        ESP_LOGD(TAG, "unhandled %s %s", req->method, req->url);
        rtsp_reply(s, req->cseq, NULL, NULL, 0);
    }
}

/* --- session loop ---------------------------------------------------------- */

static uint8_t *find_header_end(uint8_t *buf, size_t len)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static void session_close(session_t *s)
{
    if (s->aes != 0) {
        psa_destroy_key(s->aes);
        s->aes = 0;
    }
    alac_free(s->alac);
    s->alac = NULL;
    if (s->audio_fd >= 0) {
        close(s->audio_fd);
    }
    if (s->control_fd >= 0) {
        close(s->control_fd);
    }
    if (s->timing_fd >= 0) {
        close(s->timing_fd);
    }
    heap_caps_free(s->slots);
    s->slots = NULL;
}

/** Process every complete RTSP request or interleaved frame in the buffer. */
static void process_rx(session_t *s, size_t *length)
{
    size_t len = *length;
    bool progress = true;

    while (progress) {
        progress = false;

        if (s->discard != 0) {
            size_t take = len < s->discard ? len : s->discard;
            if (take != 0) {
                memmove(s_rx, s_rx + take, len - take);
                len -= take;
                s->discard -= take;
            }
            if (s->discard != 0) {
                break;
            }
            progress = true;
            continue;
        }

        if (len == 0) {
            break;
        }

        if (s_rx[0] == '$') {
            if (len < 4) {
                break;
            }
            size_t frame_len = ((size_t)s_rx[2] << 8) | s_rx[3];
            if (frame_len > AIRPLAY_RX_BYTES - 4) {
                s_errors++;
                s->done = true;
                break;
            }
            if (len < 4 + frame_len) {
                break;
            }
            uint8_t channel = s_rx[1];
            if (channel == 0) {
                decode_audio(s, s_rx + 4, frame_len);
            } else if (channel == 2) {
                on_timing(s, s_rx + 4, frame_len);
            }
            memmove(s_rx, s_rx + 4 + frame_len, len - 4 - frame_len);
            len -= 4 + frame_len;
            progress = true;
            continue;
        }

        uint8_t *end = find_header_end(s_rx, len);
        if (end == NULL) {
            if (len > AIRPLAY_HEADER_MAX) {
                s_errors++;
                s->done = true;
            }
            break;
        }

        size_t header_len = (size_t)(end - s_rx) + 4;
        request_t req;
        if (!parse_request(s_rx, header_len, &req)) {
            s_errors++;
            s->done = true;
            break;
        }

        size_t body_len = req.content_length > 0 ? (size_t)req.content_length : 0;

        if (body_len > AIRPLAY_BODY_MAX) {
            /* Cover art, typically. Drop the header, reply, and drain the body
             * so the next request is still framed correctly. */
            memmove(s_rx, s_rx + header_len, len - header_len);
            len -= header_len;
            s->discard = body_len;
            rtsp_reply(s, req.cseq, NULL, NULL, 0);
            progress = true;
            continue;
        }

        if (len < header_len + body_len) {
            break;                               /* body still arriving */
        }

        req.body = s_rx + header_len;
        req.body_len = body_len;
        handle_request(s, &req);

        memmove(s_rx, s_rx + header_len + body_len, len - header_len - body_len);
        len -= header_len + body_len;
        progress = true;
    }
    *length = len;
}

/** One RTSP session. */
static void run_session(session_t *s)
{
    size_t len = 0;

    s->slots = heap_caps_calloc(UDP_SLOTS, sizeof(udp_slot_t), MALLOC_CAP_SPIRAM);
    if (s->slots == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the reorder buffer");
        return;
    }

    while (!s->done && s_enabled && !s_quit) {
        process_rx(s, &len);

        if (s->done || !s_enabled || s_quit) {
            break;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s->fd, &rfds);
        int max_fd = s->fd;
        if (s->udp) {
            if (s->audio_fd >= 0) {
                FD_SET(s->audio_fd, &rfds);
                if (s->audio_fd > max_fd) {
                    max_fd = s->audio_fd;
                }
            }
            if (s->timing_fd >= 0) {
                FD_SET(s->timing_fd, &rfds);
                if (s->timing_fd > max_fd) {
                    max_fd = s->timing_fd;
                }
            }
            if (s->control_fd >= 0) {
                FD_SET(s->control_fd, &rfds);
                if (s->control_fd > max_fd) {
                    max_fd = s->control_fd;
                }
            }
        }

        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (ready == 0) {
            /* A sender that vanishes without TEARDOWN would otherwise hold the
             * (single) RTSP session forever. */
            if ((now_ms() - s->last_activity_ms) > 120000) {
                ESP_LOGW(TAG, "session idle for 120 s - closing");
                return;
            }
            udp_tick(s);
            continue;
        }

        if (FD_ISSET(s->fd, &rfds)) {
            if (len == AIRPLAY_RX_BYTES) {
                s_errors++;
                return;
            }
            ssize_t received = recv(s->fd, s_rx + len, AIRPLAY_RX_BYTES - len, 0);
            if (received <= 0) {
                return;
            }
            len += (size_t)received;
            s->last_activity_ms = now_ms();
        }

        if (s->udp && s->audio_fd >= 0 && FD_ISSET(s->audio_fd, &rfds)) {
            uint8_t packet[UDP_PAYLOAD_MAX];
            ssize_t received = recv(s->audio_fd, packet, sizeof(packet), 0);
            if (received > 0) {
                s->last_rx_ms = now_ms();
                s->last_activity_ms = s->last_rx_ms;
                udp_audio_packet(s, packet, (size_t)received);
            }
        }
        if (s->udp && s->control_fd >= 0 && FD_ISSET(s->control_fd, &rfds)) {
            uint8_t packet[UDP_PAYLOAD_MAX];
            recv(s->control_fd, packet, sizeof(packet), 0);
        }
        if (s->udp && s->timing_fd >= 0 && FD_ISSET(s->timing_fd, &rfds)) {
            uint8_t packet[64];
            ssize_t received = recv(s->timing_fd, packet, sizeof(packet), 0);
            if (received > 0) {
                on_timing(s, packet, (size_t)received);
            }
        }
        s_stage = 6;
    }
}

/* --- service --------------------------------------------------------------- */

static int make_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket failed: errno %d", errno);
        return -1;
    }

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(AIRPLAY_RTSP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %d failed: errno %d", AIRPLAY_RTSP_PORT, errno);
        close(fd);
        return -1;
    }
    if (listen(fd, 4) != 0) {
        ESP_LOGE(TAG, "listen failed: errno %d", errno);
        close(fd);
        return -1;
    }
    return fd;
}

static void build_identity(void)
{
    uint8_t mac[6] = {0};

    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_instance, sizeof(s_instance), "%02X%02X%02X%02X%02X%02X@%s",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], s_name);
    snprintf(s_host, sizeof(s_host), "brava-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static void start_advertising(void)
{
    static const char *const txt[] = {
        "txtvers=1", "ch=2",     "cn=0,1",   "ek=1",    "et=0,1",  "sv=false", "da=true",
        "sr=44100",  "ss=16",    "pw=false", "vn=65537", "tp=UDP", "md=0,1,2",
        "vs=105.1",  "am=AirPort10,115", "sf=0x4",
    };
    const char *records[MDNS_MAX_TXT];
    int count = 0;

    for (size_t i = 0; i < sizeof(txt) / sizeof(txt[0]); i++) {
        records[count++] = txt[i];
    }

    if (mdns_register(s_instance, "_raop._tcp.local", AIRPLAY_RTSP_PORT, records, count) == ESP_OK) {
        s_state = AIRPLAY_READY;
        ESP_LOGI(TAG, "advertising as %s", s_instance);
    }
}

static void stop_advertising(void)
{
    if (s_instance[0] != '\0') {
        mdns_unregister(s_instance, "_raop._tcp.local");
    }
}

static void airplay_task(void *arg)
{
    (void)arg;
    bool advertising = false;

    s_rx = heap_caps_malloc(AIRPLAY_RX_BYTES, MALLOC_CAP_SPIRAM);
    if (s_rx == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the receive buffer");
        s_state = AIRPLAY_ERROR;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    while (!s_quit) {
        if (!s_enabled) {
            if (advertising) {
                stop_advertising();
                advertising = false;
            }
            if (s_listen >= 0) {
                close(s_listen);
                s_listen = -1;
            }
            if (s_sess >= 0) {
                close(s_sess);
                s_sess = -1;
            }
            s_client = false;
            s_state = AIRPLAY_OFF;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (!wifi_connected()) {
            if (advertising) {
                stop_advertising();
                advertising = false;
            }
            if (s_state != AIRPLAY_NO_WIFI) {
                ESP_LOGW(TAG, "waiting for Wi-Fi");
            }
            s_state = AIRPLAY_NO_WIFI;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        if (s_rsa_key == 0) {
            s_state = AIRPLAY_STARTING;
            if (!key_ensure()) {
                s_state = AIRPLAY_ERROR;
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            build_identity();
        }

        if (!advertising) {
            start_advertising();
            advertising = s_state == AIRPLAY_READY;
        }

        if (s_listen < 0) {
            s_listen = make_listener();
            if (s_listen < 0) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s_listen, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        int ready = select(s_listen + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(s_listen);
            s_listen = -1;
            continue;
        }
        if (ready == 0) {
            continue;
        }

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd = accept(s_listen, (struct sockaddr *)&peer, &peer_len);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(s_listen);
            s_listen = -1;
            continue;
        }

        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        session_t *session = heap_caps_calloc(1, sizeof(*session), MALLOC_CAP_INTERNAL);
        if (session == NULL) {
            close(fd);
            continue;
        }
        session->fd = fd;
        session->audio_fd = -1;
        session->control_fd = -1;
        session->timing_fd = -1;
        session->last_activity_ms = now_ms();
        session->client_addr = peer;
        inet_ntop(AF_INET, &peer.sin_addr, session->peer, sizeof(session->peer));

        s_sess = fd;
        s_client = true;
        s_paused = false;
        s_state = AIRPLAY_CONNECTING;
        s_stage = 1;
        s_frames = 0;
        s_errors = 0;
        /* Forget the previous sender's name until this one announces itself. */
        portENTER_CRITICAL(&s_client_mux);
        s_client_name[0] = '\0';
        portEXIT_CRITICAL(&s_client_mux);
        /* Drop the previous session's title; a new sender may repeat the same
         * text, and without clearing it the "changed" test would hide it. */
        portENTER_CRITICAL(&s_title_mux);
        s_title[0] = '\0';
        s_title_seq++;
        portEXIT_CRITICAL(&s_title_mux);
        ESP_LOGI(TAG, "session from %s", session->peer);

        run_session(session);

        session_close(session);
        heap_caps_free(session);
        close(fd);
        s_sess = -1;
        s_client = false;
        s_stage = 0;
        if (s_enabled) {
            s_state = AIRPLAY_READY;
        }
        ESP_LOGI(TAG, "session closed (%" PRIu32 " frames, %" PRIu32 " errors)", s_frames,
                 s_errors);
    }

    if (advertising) {
        stop_advertising();
    }
    if (s_listen >= 0) {
        close(s_listen);
        s_listen = -1;
    }
    heap_caps_free(s_rx);
    s_rx = NULL;
    s_state = AIRPLAY_OFF;
    s_task = NULL;
    vTaskDelete(NULL);
}

/* --- public API ------------------------------------------------------------ */

esp_err_t airplay_start(const char *device_name)
{
    if (device_name != NULL && device_name[0] != '\0') {
        strncpy(s_name, device_name, sizeof(s_name) - 1);
        s_name[sizeof(s_name) - 1] = '\0';
    } else if (s_name[0] == '\0') {
        snprintf(s_name, sizeof(s_name), "BRAVA-Audio");
    }

    if (s_ring == NULL) {
        s_ring = heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
        s_ring_lock = xSemaphoreCreateMutex();
        if (s_ring == NULL || s_ring_lock == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the playback ring");
            heap_caps_free(s_ring);
            s_ring = NULL;
            if (s_ring_lock != NULL) {
                vSemaphoreDelete(s_ring_lock);
                s_ring_lock = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
    }

    s_enabled = true;

    if (s_player_task == NULL) {
        if (xTaskCreate(player_task, "ap_play", AIRPLAY_PLAYER_STACK, NULL, 11,
                        &s_player_task) != pdPASS) {
            s_player_task = NULL;
            s_enabled = false;
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_task == NULL) {
        if (xTaskCreate(airplay_task, "airplay", AIRPLAY_TASK_STACK, NULL, 12, &s_task) != pdPASS) {
            s_enabled = false;
            s_task = NULL;
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void airplay_stop(void)
{
    s_enabled = false;
    s_paused = false;
    ring_reset();                       /* drop up to 3 s of queued audio */
    if (s_sess >= 0) {
        shutdown(s_sess, SHUT_RDWR);
    }
    if (s_listen >= 0) {
        shutdown(s_listen, SHUT_RDWR);
    }
}

airplay_state_t airplay_state(void)
{
    return s_state;
}

const char *airplay_state_name(airplay_state_t state)
{
    switch (state) {
    case AIRPLAY_OFF:        return "off";
    case AIRPLAY_STARTING:   return "starting";
    case AIRPLAY_READY:      return "ready";
    case AIRPLAY_CONNECTING: return "connecting";
    case AIRPLAY_PLAYING:    return "playing";
    case AIRPLAY_NO_WIFI:    return "no-wifi";
    case AIRPLAY_ERROR:      return "error";
    default:                 return "?";
    }
}

bool airplay_connected(void)
{
    return s_client;
}

uint32_t airplay_rate(void)
{
    return s_state == AIRPLAY_PLAYING ? AIRPLAY_RATE : 0;
}

const char *airplay_title(void)
{
    static char copy[sizeof(s_title)];

    portENTER_CRITICAL(&s_title_mux);
    memcpy(copy, s_title, sizeof(copy));
    portEXIT_CRITICAL(&s_title_mux);
    return copy;
}

uint32_t airplay_title_seq(void)
{
    return s_title_seq;
}

const char *airplay_client_name(void)
{
    static char copy[sizeof(s_client_name)];

    portENTER_CRITICAL(&s_client_mux);
    memcpy(copy, s_client_name, sizeof(copy));
    portEXIT_CRITICAL(&s_client_mux);
    return copy;
}

uint32_t airplay_frames(void)
{
    return s_frames;
}

uint32_t airplay_errors(void)
{
    return s_errors;
}

int airplay_stage(void)
{
    return s_stage;
}
