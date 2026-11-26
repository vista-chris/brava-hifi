/**
 * @file mdns.c
 * @brief Minimal multi-service mDNS/DNS-SD responder (see mdns.h).
 *
 * Names are written uncompressed: full responses stay under one datagram, and
 * every resolver accepts the longer form. Queries are parsed with
 * compression-pointer support, the only place a resolver can legally compress.
 */

#include "mdns.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "wifi.h"

static const char *TAG = "mdns";

#define MDNS_PORT          5353
#define MDNS_GROUP         "224.0.0.251"
#define MDNS_TTL_SERVICE   4500
#define MDNS_TTL_HOST      120
#define MDNS_RESPONSE_MAX  1400
#define MDNS_RDATA_MAX     700
#define MDNS_REFRESH_MS    60000

typedef struct {
    bool used;
    char instance[96];
    char type[48];
    char full[160];             /* <instance>.<type> */
    uint16_t port;
    char txt[MDNS_MAX_TXT][MDNS_TXT_LEN];
    int txt_count;
} service_entry_t;

static service_entry_t s_services[MDNS_MAX_SERVICES];
static char s_host_full[80];    /* <host>.local */
static uint8_t s_ip[4];
static uint32_t s_ip_be;

static TaskHandle_t s_task = NULL;
static SemaphoreHandle_t s_lock = NULL;
static volatile bool s_run = false;
static volatile bool s_announce_pending = false;
static int s_sock = -1;

/* --- output buffer --------------------------------------------------------- */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    bool error;
} dns_out_t;

static void out_bytes(dns_out_t *o, const void *data, size_t len)
{
    if (o->error || o->len + len > o->cap) {
        o->error = true;
        return;
    }
    memcpy(o->buf + o->len, data, len);
    o->len += len;
}

static void out_u8(dns_out_t *o, uint8_t v)
{
    out_bytes(o, &v, 1);
}

static void out_u16(dns_out_t *o, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    out_bytes(o, b, 2);
}

static void out_u32(dns_out_t *o, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    out_bytes(o, b, 4);
}

/** Encode a dotted name as DNS labels. */
static void out_name(dns_out_t *o, const char *name)
{
    while (*name != '\0') {
        const char *dot = strchr(name, '.');
        size_t len = dot != NULL ? (size_t)(dot - name) : strlen(name);
        if (len == 0 || len > 63) {
            o->error = true;
            return;
        }
        out_u8(o, (uint8_t)len);
        out_bytes(o, name, len);
        if (dot == NULL) {
            break;
        }
        name = dot + 1;
    }
    out_u8(o, 0);
}

static void out_record(dns_out_t *o, const char *owner, uint16_t type, uint32_t ttl,
                       bool cache_flush, const uint8_t *rdata, size_t rdlen)
{
    out_name(o, owner);
    out_u16(o, type);
    out_u16(o, (uint16_t)(1 | (cache_flush ? 0x8000 : 0)));
    out_u32(o, ttl);
    out_u16(o, (uint16_t)rdlen);
    out_bytes(o, rdata, rdlen);
}

/* --- message construction -------------------------------------------------- */

static int active_services(void)
{
    int count = 0;
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        if (s_services[i].used) {
            count++;
        }
    }
    return count;
}

/** Unique service types, for the `_services._dns-sd._udp.local` enumeration. */
static int unique_types(void)
{
    int count = 0;
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        if (!s_services[i].used) {
            continue;
        }
        bool seen = false;
        for (int j = 0; j < i; j++) {
            if (s_services[j].used && strcasecmp(s_services[j].type, s_services[i].type) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            count++;
        }
    }
    return count;
}

/**
 * Build one response. @p question is echoed back when non-NULL (a query
 * response); announcements pass NULL. @p only limits the answer to one entry
 * (used for a per-service goodbye).
 */
static size_t build_message(uint8_t *buf, size_t cap, bool goodbye, const char *question,
                            uint16_t qtype, bool enum_only, const service_entry_t *only)
{
    dns_out_t o = {.buf = buf, .len = 0, .cap = cap, .error = false};
    uint32_t ttl = goodbye ? 0 : MDNS_TTL_SERVICE;
    uint8_t rdata[MDNS_RDATA_MAX];
    int services = only != NULL ? 1 : active_services();
    int answers = enum_only ? (only != NULL ? 1 : unique_types())
                            : services * 3 + (only == NULL ? 1 : 0);

    out_u16(&o, 0);                                   /* id */
    out_u16(&o, 0x8400);                              /* QR + AA */
    out_u16(&o, question != NULL ? 1 : 0);            /* qdcount */
    out_u16(&o, (uint16_t)answers);                   /* ancount */
    out_u16(&o, 0);                                   /* nscount */
    out_u16(&o, 0);                                   /* arcount */

    if (question != NULL) {
        out_name(&o, question);
        out_u16(&o, qtype);
        out_u16(&o, 1);
    }

    if (enum_only) {
        for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
            if (!s_services[i].used) {
                continue;
            }
            if (only != NULL && &s_services[i] != only) {
                continue;
            }
            bool seen = false;
            for (int j = 0; j < i; j++) {
                if (s_services[j].used && strcasecmp(s_services[j].type, s_services[i].type) == 0) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                continue;
            }
            dns_out_t r = {.buf = rdata, .len = 0, .cap = sizeof(rdata), .error = false};
            out_name(&r, s_services[i].type);
            if (!r.error) {
                out_record(&o, "_services._dns-sd._udp.local", 12, ttl, false, rdata, r.len);
            }
        }
        return o.error ? 0 : o.len;
    }

    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        service_entry_t *svc = &s_services[i];
        if (!svc->used || (only != NULL && svc != only)) {
            continue;
        }

        /* PTR: <type> -> <instance>.<type> */
        {
            dns_out_t r = {.buf = rdata, .len = 0, .cap = sizeof(rdata), .error = false};
            out_name(&r, svc->full);
            if (!r.error) {
                out_record(&o, svc->type, 12, ttl, false, rdata, r.len);
            }
        }

        /* SRV: <instance>.<type> -> <host>.local:<port> */
        {
            dns_out_t r = {.buf = rdata, .len = 0, .cap = sizeof(rdata), .error = false};
            out_u16(&r, 0);
            out_u16(&r, 0);
            out_u16(&r, svc->port);
            out_name(&r, s_host_full);
            if (!r.error) {
                out_record(&o, svc->full, 33, ttl, true, rdata, r.len);
            }
        }

        /* TXT: one or more length-prefixed strings (long values are split). */
        {
            dns_out_t r = {.buf = rdata, .len = 0, .cap = sizeof(rdata), .error = false};
            for (int t = 0; t < svc->txt_count; t++) {
                size_t len = strlen(svc->txt[t]);
                size_t off = 0;
                while (off < len) {
                    size_t chunk = len - off;
                    if (chunk > 255) {
                        chunk = 255;
                    }
                    out_u8(&r, (uint8_t)chunk);
                    out_bytes(&r, svc->txt[t] + off, chunk);
                    off += chunk;
                }
            }
            if (!r.error) {
                out_record(&o, svc->full, 16, ttl, true, rdata, r.len);
            }
        }
    }

    /* A: <host>.local -> IPv4 address. Omitted from a per-service goodbye so
     * the host record is not withdrawn while another service still uses it. */
    if (only == NULL) {
        uint32_t host_ttl = goodbye ? 0 : MDNS_TTL_HOST;
        out_record(&o, s_host_full, 1, host_ttl, true, s_ip, sizeof(s_ip));
    }

    return o.error ? 0 : o.len;
}

/* --- query parsing --------------------------------------------------------- */

/** Decode a (possibly compressed) name; @p off advances past it in the packet. */
static bool read_name(const uint8_t *pkt, size_t len, size_t *off, char *out, size_t out_size)
{
    size_t pos = *off;
    size_t used = 0;
    int jumps = 0;
    bool jumped = false;

    while (pos < len) {
        uint8_t label = pkt[pos];
        if ((label & 0xC0) == 0xC0) {
            if (pos + 1 >= len) {
                return false;
            }
            size_t target = ((size_t)(label & 0x3F) << 8) | pkt[pos + 1];
            if (!jumped) {
                *off = pos + 2;
                jumped = true;
            }
            if (++jumps > 8 || target >= len) {
                return false;
            }
            pos = target;
            continue;
        }
        if (label == 0) {
            if (!jumped) {
                *off = pos + 1;
            }
            out[used] = '\0';
            return true;
        }
        if (label > 63 || pos + 1 + label > len) {
            return false;
        }
        if (used + label + 2 >= out_size) {
            return false;
        }
        if (used != 0) {
            out[used++] = '.';
        }
        memcpy(out + used, pkt + pos + 1, label);
        used += label;
        pos += 1 + label;
    }
    return false;
}

static void send_datagram(const struct sockaddr_in *to, const uint8_t *buf, size_t len)
{
    if (s_sock < 0 || len == 0) {
        return;
    }
    sendto(s_sock, buf, len, 0, (const struct sockaddr *)to, sizeof(*to));
}

static struct sockaddr_in group_address(void)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(MDNS_PORT);
    to.sin_addr.s_addr = inet_addr(MDNS_GROUP);
    return to;
}

static void announce(bool goodbye, const service_entry_t *only)
{
    uint8_t buf[MDNS_RESPONSE_MAX];
    size_t len;

    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    len = build_message(buf, sizeof(buf), goodbye, NULL, 0, false, only);
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }

    struct sockaddr_in to = group_address();
    send_datagram(&to, buf, len);
}

static bool query_matches(const char *name, uint16_t qtype)
{
    if (qtype == 12 && strcasecmp(name, "_services._dns-sd._udp.local") == 0) {
        return true;
    }
    if (qtype == 1 && strcasecmp(name, s_host_full) == 0) {
        return true;
    }
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        if (!s_services[i].used) {
            continue;
        }
        if ((qtype == 12 || qtype == 255) && strcasecmp(name, s_services[i].type) == 0) {
            return true;
        }
        if ((qtype == 33 || qtype == 16 || qtype == 255) &&
            strcasecmp(name, s_services[i].full) == 0) {
            return true;
        }
    }
    return false;
}

static void handle_packet(const uint8_t *pkt, size_t len, const struct sockaddr_in *from)
{
    if (len < 12) {
        return;
    }
    if ((pkt[2] & 0x80) != 0) {
        return;                                  /* a response, not a query */
    }

    uint16_t questions = (uint16_t)((pkt[4] << 8) | pkt[5]);
    size_t off = 12;

    for (int q = 0; q < questions; q++) {
        char name[160];
        if (!read_name(pkt, len, &off, name, sizeof(name)) || off + 4 > len) {
            return;
        }
        uint16_t qtype = (uint16_t)((pkt[off] << 8) | pkt[off + 1]);
        uint16_t qclass = (uint16_t)((pkt[off + 2] << 8) | pkt[off + 3]);
        off += 4;

        if ((qclass & 0x7FFF) != 1) {            /* only IN */
            continue;
        }

        bool enum_query = (qtype == 12) && strcasecmp(name, "_services._dns-sd._udp.local") == 0;
        if (!query_matches(name, qtype)) {
            continue;
        }

        uint8_t resp[MDNS_RESPONSE_MAX];
        size_t rlen;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        rlen = build_message(resp, sizeof(resp), false, name, qtype, enum_query, NULL);
        xSemaphoreGive(s_lock);

        if (rlen == 0) {
            continue;
        }

        /* Answer unicast when the asker set the QU bit or is not using the
         * mDNS port; otherwise multicast so every listener caches it. */
        if ((qclass & 0x8000) != 0 || ntohs(from->sin_port) != MDNS_PORT) {
            send_datagram(from, resp, rlen);
        } else {
            struct sockaddr_in to = group_address();
            send_datagram(&to, resp, rlen);
        }
    }
}

/* --- task ------------------------------------------------------------------ */

static void mdns_task(void *arg)
{
    (void)arg;
    uint8_t pkt[1500];

    for (int i = 0; i < 3 && s_run; i++) {
        announce(false, NULL);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    uint32_t last_announce = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    while (s_run) {
        if (s_announce_pending) {
            s_announce_pending = false;
            announce(false, NULL);
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        if (s_sock >= 0) {
            FD_SET(s_sock, &rfds);
        }
        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        int ready = s_sock >= 0 ? select(s_sock + 1, &rfds, NULL, NULL, &tv) : 0;

        if (ready > 0 && FD_ISSET(s_sock, &rfds)) {
            struct sockaddr_in from;
            socklen_t from_len = sizeof(from);
            int n = recvfrom(s_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &from_len);
            if (n > 0) {
                handle_packet(pkt, (size_t)n, &from);
            }
        }

        uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (now - last_announce >= MDNS_REFRESH_MS) {
            last_announce = now;
            announce(false, NULL);
        }
    }

    if (s_sock >= 0) {
        announce(true, NULL);
    }
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    ESP_LOGI(TAG, "stopped");
    s_task = NULL;
    vTaskDelete(NULL);
}

/* --- lifecycle ------------------------------------------------------------- */

static bool open_socket(void)
{
    s_ip_be = inet_addr(wifi_ip());
    if (s_ip_be == 0 || s_ip_be == 0xFFFFFFFFu) {
        ESP_LOGW(TAG, "no IPv4 address yet");
        return false;
    }
    {
        struct in_addr ia;
        ia.s_addr = s_ip_be;
        memcpy(s_ip, &ia, sizeof(s_ip));
    }
    {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_host_full, sizeof(s_host_full), "brava-%02x%02x%02x.local", mac[3], mac[4],
                 mac[5]);
    }

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "socket failed: errno %d", errno);
        return false;
    }

    int yes = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(MDNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind 5353 failed: errno %d", errno);
        close(s_sock);
        s_sock = -1;
        return false;
    }

    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(MDNS_GROUP);
    mreq.imr_interface.s_addr = s_ip_be;
    if (setsockopt(s_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
        ESP_LOGW(TAG, "IGMP join failed: errno %d", errno);
    }

    uint8_t ttl = 255;
    setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    uint8_t loop = 1;
    setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    {
        struct in_addr ifaddr;
        ifaddr.s_addr = s_ip_be;
        setsockopt(s_sock, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof(ifaddr));
    }
    return true;
}

esp_err_t mdns_register(const char *instance, const char *type, uint16_t port,
                        const char *const *txt, int txt_count)
{
    if (instance == NULL || type == NULL || instance[0] == '\0' || type[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    int slot = -1;
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        if (s_services[i].used && strcasecmp(s_services[i].instance, instance) == 0 &&
            strcasecmp(s_services[i].type, type) == 0) {
            slot = i;
            break;
        }
        if (!s_services[i].used && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    service_entry_t *svc = &s_services[slot];
    memset(svc, 0, sizeof(*svc));
    svc->used = true;
    strncpy(svc->instance, instance, sizeof(svc->instance) - 1);
    strncpy(svc->type, type, sizeof(svc->type) - 1);
    {
        char full[sizeof(svc->full)];
        snprintf(full, sizeof(full), "%s.%s", instance, type);
        strncpy(svc->full, full, sizeof(svc->full) - 1);
    }
    svc->port = port;
    for (int i = 0; i < txt_count && i < MDNS_MAX_TXT; i++) {
        if (txt[i] == NULL) {
            continue;
        }
        strncpy(svc->txt[svc->txt_count], txt[i], MDNS_TXT_LEN - 1);
        svc->txt_count++;
    }

    xSemaphoreGive(s_lock);

    if (s_task == NULL) {
        if (!open_socket()) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            svc->used = false;
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_STATE;
        }
        s_run = true;
        if (xTaskCreate(mdns_task, "mdns", 8192, NULL, 5, &s_task) != pdPASS) {
            s_task = NULL;
            s_run = false;
            close(s_sock);
            s_sock = -1;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            svc->used = false;
            xSemaphoreGive(s_lock);
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "serving %s port %u", svc->full, svc->port);
    } else {
        s_announce_pending = true;
        ESP_LOGI(TAG, "added %s port %u", svc->full, svc->port);
    }
    return ESP_OK;
}

void mdns_unregister(const char *instance, const char *type)
{
    if (s_lock == NULL || instance == NULL || type == NULL) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    service_entry_t *match = NULL;
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        if (s_services[i].used && strcasecmp(s_services[i].instance, instance) == 0 &&
            strcasecmp(s_services[i].type, type) == 0) {
            match = &s_services[i];
            break;
        }
    }
    xSemaphoreGive(s_lock);

    if (match == NULL) {
        return;
    }

    announce(true, match);                      /* goodbye for this service */

    xSemaphoreTake(s_lock, portMAX_DELAY);
    match->used = false;
    bool any = active_services() > 0;
    xSemaphoreGive(s_lock);

    if (!any) {
        s_run = false;                          /* task closes the socket */
    }
}

void mdns_stop_all(void)
{
    if (s_lock == NULL) {
        return;
    }
    announce(true, NULL);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MDNS_MAX_SERVICES; i++) {
        s_services[i].used = false;
    }
    xSemaphoreGive(s_lock);
    s_run = false;

    for (int i = 0; i < 40 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

bool mdns_running(void)
{
    return s_task != NULL;
}
