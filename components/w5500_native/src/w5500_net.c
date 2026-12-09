/*
 * W5500 native driver - DHCP client, DNS resolver and ICMP ping over hardware sockets.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "w5500_priv.h"
#include "w5500_socket.h"
#include "w5500_net.h"
#include "w5500_proto.h"

static const char *TAG = "w5500.net";

static const uint8_t IP_BCAST[4] = {255, 255, 255, 255};
static const uint8_t IP_ZERO[4] = {0, 0, 0, 0};

/* ========================================================================= */
/* DHCP                                                                      */
/* ========================================================================= */

#define DHCP_SERVER_PORT     67
#define DHCP_CLIENT_PORT     68
struct w5500_dhcp_s {
    w5500_dev_t *dev;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop;
    char hostname[33];
    char client_id[33];
    bool skip_probe;
    uint32_t retry_ms;
    uint8_t max_retries;
    uint32_t xid;
    uint8_t server[4];
    uint8_t offered[4];
    uint32_t lease_s, t1_s, t2_s;
    uint8_t ntp[4];
    char domain[64];
    bool bound;
};

/* One request/response exchange on a temporary UDP socket bound to port 68 */
static esp_err_t dhcp_exchange(struct w5500_dhcp_s *c, uint8_t type, const uint8_t dest[4], const uint8_t ciaddr[4],
                               const uint8_t req_ip[4], const uint8_t server_id[4], uint8_t want1, uint8_t want2,
                               w5500_dhcp_reply_t *reply)
{
    w5500_dev_t *d = c->dev;
    uint8_t *msg = malloc(W5500_DHCP_MSG_MAX);
    ESP_RETURN_ON_FALSE(msg, ESP_ERR_NO_MEM, TAG, "no mem");
    int sn = -1;
    esp_err_t ret = w5500_sock_open(d, W5500_SOCK_ANY, W5500_SOCK_UDP, DHCP_CLIENT_PORT, NULL, &sn);
    if (ret != ESP_OK) {
        free(msg);
        return ret;
    }
    uint32_t wait = c->retry_ms;
    ret = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < c->max_retries && !c->stop; attempt++) {
        size_t len = w5500_proto_dhcp_build(msg, c->xid, c->dev->mac, type, ciaddr, req_ip, server_id, c->hostname, c->client_id);
        if (w5500_sendto(d, sn, msg, len, dest, DHCP_SERVER_PORT, 1000) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        int64_t deadline = esp_timer_get_time() + (int64_t)wait * 1000;
        while (!c->stop && esp_timer_get_time() < deadline) {
            size_t got = 0;
            uint32_t left = (uint32_t)((deadline - esp_timer_get_time()) / 1000);
            esp_err_t r = w5500_recvfrom(d, sn, msg, W5500_DHCP_MSG_MAX, &got, NULL, NULL, left ? left : 1);
            if ((r == ESP_OK || r == ESP_ERR_INVALID_SIZE) && w5500_proto_dhcp_parse(msg, got, c->xid, c->dev->mac, reply) &&
                (reply->msg_type == want1 || reply->msg_type == want2)) {
                ret = ESP_OK;
                goto out;
            }
            if (r == ESP_ERR_TIMEOUT) {
                break;
            }
        }
        wait = wait * 2 > 64000 ? 64000 : wait * 2;   /* RFC 2131 exponential back-off */
    }
out:
    w5500_sock_close(d, sn);
    free(msg);
    return ret;
}

/* Fire-and-forget message (DECLINE / RELEASE) */
static void dhcp_send_only(struct w5500_dhcp_s *c, uint8_t type, const uint8_t dest[4], const uint8_t ciaddr[4],
                           const uint8_t req_ip[4], const uint8_t server_id[4])
{
    uint8_t *msg = malloc(W5500_DHCP_MSG_MAX);
    if (!msg) {
        return;
    }
    int sn = -1;
    if (w5500_sock_open(c->dev, W5500_SOCK_ANY, W5500_SOCK_UDP, DHCP_CLIENT_PORT, NULL, &sn) == ESP_OK) {
        size_t len = w5500_proto_dhcp_build(msg, c->xid, c->dev->mac, type, ciaddr, req_ip, server_id, c->hostname, c->client_id);
        w5500_sendto(c->dev, sn, msg, len, dest, DHCP_SERVER_PORT, 1000);
        w5500_sock_close(c->dev, sn);
    }
    free(msg);
}

/* ARP probe of the offered address before using it (SIPR is still 0.0.0.0, so the chip's ARP
 * request is a proper probe). Same technique as WIZnet's ioLibrary DHCP: a UDP send to the
 * address only completes if someone answers ARP for it. */
static bool dhcp_ip_in_use(struct w5500_dhcp_s *c, const uint8_t ip[4])
{
    w5500_dev_t *d = c->dev;
    bool in_use = false;
    int sn = -1;
    if (w5500_sock_open(d, W5500_SOCK_ANY, W5500_SOCK_UDP, 0, NULL, &sn) != ESP_OK) {
        return false;
    }
    w5500_wr8(d, W5500_BSB_COMMON, W5500_RCR, 2);          /* short ARP retry for the probe */
    static const char probe[] = "ARP-PROBE";
    esp_err_t r = w5500_sendto(d, sn, probe, sizeof(probe) - 1, ip, 5000, 5000);
    w5500_wr8(d, W5500_BSB_COMMON, W5500_RCR, d->rcr);     /* restore */
    if (r == ESP_OK) {
        in_use = true;              /* ARP answered: another host owns the address */
    }
    w5500_sock_close(d, sn);
    return in_use;
}

static void dhcp_apply(struct w5500_dhcp_s *c, const w5500_dhcp_reply_t *r)
{
    w5500_dev_t *d = c->dev;
    w5500_set_ip(d, r->yiaddr, r->mask, r->router);
    if (r->dns[0] | r->dns[1] | r->dns[2] | r->dns[3]) {
        bool has2 = r->dns2[0] | r->dns2[1] | r->dns2[2] | r->dns2[3];
        w5500_set_dns(d, r->dns, has2 ? r->dns2 : NULL);
    }
    memcpy(c->ntp, r->ntp, 4);
    memcpy(c->domain, r->domain, sizeof(c->domain));
    memcpy(c->offered, r->yiaddr, 4);
    if (r->server[0] | r->server[1] | r->server[2] | r->server[3]) {
        memcpy(c->server, r->server, 4);
    }
    c->lease_s = r->lease ? r->lease : 3600;
    c->t1_s = r->t1 ? r->t1 : c->lease_s / 2;
    c->t2_s = r->t2 ? r->t2 : (uint32_t)((uint64_t)c->lease_s * 7 / 8);
    bool was_bound = c->bound;
    c->bound = true;
    xEventGroupSetBits(d->dev_events, W5500_DEVB_DHCP);
    if (!was_bound) {
        ESP_LOGI(TAG, "DHCP bound " W5500_IPSTR " mask " W5500_IPSTR " gw " W5500_IPSTR " dns " W5500_IPSTR
                 " lease %" PRIu32 " s", W5500_IP2STR(r->yiaddr), W5500_IP2STR(r->mask), W5500_IP2STR(r->router),
                 W5500_IP2STR(d->dns), c->lease_s);
        w5500_post_event(d, W5500_EVT_DHCP_BOUND, NULL);
    } else {
        ESP_LOGI(TAG, "DHCP renewed, lease %" PRIu32 " s", c->lease_s);
    }
}

static void dhcp_unbind(struct w5500_dhcp_s *c)
{
    w5500_dev_t *d = c->dev;
    xEventGroupClearBits(d->dev_events, W5500_DEVB_DHCP);
    w5500_set_ip(d, IP_ZERO, IP_ZERO, IP_ZERO);
    if (c->bound) {
        c->bound = false;
        ESP_LOGW(TAG, "DHCP lease lost");
        w5500_post_event(d, W5500_EVT_DHCP_LOST, NULL);
    }
}

/* Sleep up to ms; returns false if stopped or the link dropped */
static bool dhcp_sleep(struct w5500_dhcp_s *c, uint64_t ms)
{
    while (ms > 0 && !c->stop) {
        uint32_t step = ms > 1000 ? 1000 : (uint32_t)ms;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(step));
        ms -= step;
        if (!c->dev->link_up) {
            return false;
        }
    }
    return !c->stop;
}

static void dhcp_task(void *arg)
{
    struct w5500_dhcp_s *c = arg;
    w5500_dev_t *d = c->dev;
    while (!c->stop) {
        /* INIT */
        dhcp_unbind(c);
        while (!c->stop && w5500_wait_link(d, 1000) != ESP_OK) {
        }
        if (c->stop) {
            break;
        }
        c->xid = esp_random();
        w5500_dhcp_reply_t r;
        if (dhcp_exchange(c, W5500_DHCPDISCOVER, IP_BCAST, NULL, NULL, NULL, W5500_DHCPOFFER, W5500_DHCPOFFER, &r) != ESP_OK) {
            ESP_LOGW(TAG, "no DHCP offer, retrying");
            dhcp_sleep(c, 5000);
            continue;
        }
        uint8_t offer[4], server[4];
        memcpy(offer, r.yiaddr, 4);
        memcpy(server, r.server, 4);
        if (dhcp_exchange(c, W5500_DHCPREQUEST, IP_BCAST, NULL, offer, server, W5500_DHCPACK, W5500_DHCPNAK, &r) != ESP_OK ||
            r.msg_type != W5500_DHCPACK) {
            ESP_LOGW(TAG, "DHCP request %s", r.msg_type == W5500_DHCPNAK ? "NAKed" : "unanswered");
            dhcp_sleep(c, 2000);
            continue;
        }
        if (!c->skip_probe && dhcp_ip_in_use(c, r.yiaddr)) {
            ESP_LOGW(TAG, "offered address " W5500_IPSTR " is in use - declining", W5500_IP2STR(r.yiaddr));
            dhcp_send_only(c, W5500_DHCPDECLINE, IP_BCAST, NULL, r.yiaddr, server);
            w5500_post_event(d, W5500_EVT_IP_CONFLICT, NULL);
            dhcp_sleep(c, 10000);   /* RFC 2131: wait before restarting */
            continue;
        }
        dhcp_apply(c, &r);

        /* BOUND -> RENEWING -> REBINDING */
        for (;;) {
            int64_t bound_at = esp_timer_get_time();
            if (!dhcp_sleep(c, (uint64_t)c->t1_s * 1000)) {
                break;
            }
            bool renewed = false;
            /* RENEWING: unicast to the leasing server until T2 */
            while (!c->stop && (esp_timer_get_time() - bound_at) / 1000000 < c->t2_s) {
                c->xid = esp_random();
                if (dhcp_exchange(c, W5500_DHCPREQUEST, c->server, d->ip, NULL, NULL, W5500_DHCPACK, W5500_DHCPNAK, &r) == ESP_OK) {
                    if (r.msg_type == W5500_DHCPACK) {
                        dhcp_apply(c, &r);
                        renewed = true;
                    }
                    break;
                }
                if (!dhcp_sleep(c, 10000)) {
                    break;
                }
            }
            if (renewed) {
                continue;
            }
            if (r.msg_type == W5500_DHCPNAK || c->stop || !d->link_up) {
                break;
            }
            /* REBINDING: broadcast until the lease expires */
            while (!c->stop && (esp_timer_get_time() - bound_at) / 1000000 < c->lease_s) {
                c->xid = esp_random();
                if (dhcp_exchange(c, W5500_DHCPREQUEST, IP_BCAST, d->ip, NULL, NULL, W5500_DHCPACK, W5500_DHCPNAK, &r) == ESP_OK) {
                    if (r.msg_type == W5500_DHCPACK) {
                        dhcp_apply(c, &r);
                        renewed = true;
                    }
                    break;
                }
                if (!dhcp_sleep(c, 10000)) {
                    break;
                }
            }
            if (!renewed) {
                break;      /* lease expired, NAK, link loss or stop -> INIT */
            }
        }
    }
    if (c->bound && d->link_up) {
        c->xid = esp_random();
        dhcp_send_only(c, W5500_DHCPRELEASE, c->server, d->ip, NULL, c->server);
        ESP_LOGI(TAG, "DHCP lease released");
    }
    dhcp_unbind(c);
    xSemaphoreGive(c->done);
    vTaskDelete(NULL);
}

esp_err_t w5500_dhcp_start(w5500_handle_t h, const w5500_dhcp_config_t *config)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    ESP_RETURN_ON_FALSE(!h->dhcp, ESP_ERR_INVALID_STATE, TAG, "DHCP already running");
    struct w5500_dhcp_s *c = calloc(1, sizeof(*c));
    ESP_RETURN_ON_FALSE(c, ESP_ERR_NO_MEM, TAG, "no mem");
    c->dev = h;
    c->retry_ms = (config && config->retry_timeout_ms) ? config->retry_timeout_ms : 4000;
    c->max_retries = (config && config->max_retries) ? config->max_retries : 4;
    if (config && config->hostname) {
        strncpy(c->hostname, config->hostname, sizeof(c->hostname) - 1);
    }
    if (config && config->client_id) {
        strncpy(c->client_id, config->client_id, sizeof(c->client_id) - 1);
    }
    c->skip_probe = config && config->skip_conflict_check;
    c->done = xSemaphoreCreateBinary();
    if (!c->done) {
        free(c);
        return ESP_ERR_NO_MEM;
    }
    h->dhcp = c;
    if (xTaskCreate(dhcp_task, "w5500_dhcp", 4096, c, 5, &c->task) != pdPASS) {
        h->dhcp = NULL;
        vSemaphoreDelete(c->done);
        free(c);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t w5500_dhcp_stop(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    struct w5500_dhcp_s *c = h->dhcp;
    if (!c) {
        return ESP_OK;
    }
    c->stop = true;
    xTaskNotifyGive(c->task);
    xSemaphoreTake(c->done, portMAX_DELAY);
    vSemaphoreDelete(c->done);
    h->dhcp = NULL;
    free(c);
    return ESP_OK;
}

esp_err_t w5500_dhcp_wait_bound(w5500_handle_t h, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    EventBits_t b = xEventGroupWaitBits(h->dev_events, W5500_DEVB_DHCP, pdFALSE, pdTRUE, w5500_ms_to_ticks(timeout_ms));
    return (b & W5500_DEVB_DHCP) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t w5500_dhcp_get_info(w5500_handle_t h, w5500_dhcp_info_t *info)
{
    ESP_RETURN_ON_FALSE(h && info, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    struct w5500_dhcp_s *c = h->dhcp;
    ESP_RETURN_ON_FALSE(c && c->bound, ESP_ERR_INVALID_STATE, TAG, "no lease");
    memset(info, 0, sizeof(*info));
    w5500_get_ip(h, info->ip, info->netmask, info->gateway);
    w5500_get_dns(h, info->dns, info->dns2);
    memcpy(info->server, c->server, 4);
    memcpy(info->ntp, c->ntp, 4);
    memcpy(info->domain, c->domain, sizeof(info->domain));
    info->lease_s = c->lease_s;
    info->t1_s = c->t1_s;
    info->t2_s = c->t2_s;
    return ESP_OK;
}

/* ========================================================================= */
/* DNS                                                                       */
/* ========================================================================= */

#define DNS_PORT        53
#define DNS_MSG_MAX     W5500_DNS_MSG_MAX

#define DNS_CACHE_SIZE      8
#define DNS_TTL_MIN_S       30
#define DNS_TTL_MAX_S       3600

struct w5500_dns_cache_s {
    struct {
        char name[64];
        uint8_t ip[4];
        int64_t expires_us;
    } e[DNS_CACHE_SIZE];
};

static bool cache_get(w5500_dev_t *d, const char *name, uint8_t ip[4])
{
    bool hit = false;
    xSemaphoreTake(d->dns_lock, portMAX_DELAY);
    if (d->dns_cache) {
        int64_t now = esp_timer_get_time();
        for (int k = 0; k < DNS_CACHE_SIZE; k++) {
            if (d->dns_cache->e[k].name[0] && d->dns_cache->e[k].expires_us > now &&
                strcasecmp(d->dns_cache->e[k].name, name) == 0) {
                memcpy(ip, d->dns_cache->e[k].ip, 4);
                hit = true;
                break;
            }
        }
    }
    xSemaphoreGive(d->dns_lock);
    return hit;
}

static void cache_put(w5500_dev_t *d, const char *name, const uint8_t ip[4], uint32_t ttl)
{
    if (strlen(name) >= sizeof(((struct w5500_dns_cache_s *)0)->e[0].name)) {
        return;
    }
    ttl = ttl < DNS_TTL_MIN_S ? DNS_TTL_MIN_S : (ttl > DNS_TTL_MAX_S ? DNS_TTL_MAX_S : ttl);
    xSemaphoreTake(d->dns_lock, portMAX_DELAY);
    if (!d->dns_cache) {
        d->dns_cache = calloc(1, sizeof(*d->dns_cache));
    }
    if (d->dns_cache) {
        int slot = 0;
        int64_t oldest = INT64_MAX;
        for (int k = 0; k < DNS_CACHE_SIZE; k++) {
            if (strcasecmp(d->dns_cache->e[k].name, name) == 0) {
                slot = k;                /* refresh existing entry */
                break;
            }
            if (d->dns_cache->e[k].expires_us < oldest) {
                oldest = d->dns_cache->e[k].expires_us;
                slot = k;                /* evict the soonest to expire */
            }
        }
        strcpy(d->dns_cache->e[slot].name, name);
        memcpy(d->dns_cache->e[slot].ip, ip, 4);
        d->dns_cache->e[slot].expires_us = esp_timer_get_time() + (int64_t)ttl * 1000000;
    }
    xSemaphoreGive(d->dns_lock);
}

void w5500_dns_cache_clear(w5500_handle_t h)
{
    if (!h) {
        return;
    }
    xSemaphoreTake(h->dns_lock, portMAX_DELAY);
    if (h->dns_cache) {
        memset(h->dns_cache, 0, sizeof(*h->dns_cache));
    }
    xSemaphoreGive(h->dns_lock);
}

/* One server, up to 2 attempts */
static esp_err_t dns_query(w5500_dev_t *h, int sn, uint8_t *m, const char *hostname, const uint8_t server[4],
                           uint8_t out_ip[4], uint32_t *ttl, uint32_t timeout_ms)
{
    uint16_t id = (uint16_t)esp_random();
    size_t qlen = w5500_proto_dns_build(m, id, hostname);
    if (qlen == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const int tries = 2;
    uint32_t per_try = timeout_ms / tries ? timeout_ms / tries : 1;
    for (int t = 0; t < tries; t++) {
        w5500_proto_dns_build(m, id, hostname);
        if (w5500_sendto(h, sn, m, qlen, server, DNS_PORT, 1000) != ESP_OK) {
            continue;                    /* ARP for the server failed */
        }
        int64_t deadline = esp_timer_get_time() + (int64_t)per_try * 1000;
        while (esp_timer_get_time() < deadline) {
            size_t got = 0;
            uint8_t src[4];
            uint16_t sport = 0;
            uint32_t left = (uint32_t)((deadline - esp_timer_get_time()) / 1000);
            esp_err_t r = w5500_recvfrom(h, sn, m, DNS_MSG_MAX, &got, src, &sport, left ? left : 1);
            if (r == ESP_ERR_TIMEOUT) {
                break;
            }
            if ((r == ESP_OK || r == ESP_ERR_INVALID_SIZE) && sport == DNS_PORT && memcmp(src, server, 4) == 0) {
                switch (w5500_proto_dns_parse(m, got, id, out_ip, ttl)) {
                case W5500_DNS_OK:          return ESP_OK;
                case W5500_DNS_NXDOMAIN:
                case W5500_DNS_NO_ADDRESS:  return ESP_ERR_NOT_FOUND;
                case W5500_DNS_SERVER_FAIL: return ESP_FAIL;
                case W5500_DNS_BAD_PACKET:  break;      /* not our reply: keep waiting */
                }
            }
        }
    }
    return ESP_ERR_TIMEOUT;
}

static bool ip_nonzero(const uint8_t ip[4])
{
    return ip[0] | ip[1] | ip[2] | ip[3];
}

esp_err_t w5500_dns_resolve(w5500_handle_t h, const char *hostname, const uint8_t dns_server[4],
                            uint8_t out_ip[4], uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(h && hostname && out_ip, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    if (w5500_ip_from_str(hostname, out_ip) == ESP_OK) {
        return ESP_OK;                   /* already a dotted quad */
    }
    if (cache_get(h, hostname, out_ip)) {
        return ESP_OK;
    }
    uint8_t servers[2][4];
    int nserv = 0;
    if (dns_server) {
        memcpy(servers[nserv++], dns_server, 4);
    } else {
        if (ip_nonzero(h->dns)) {
            memcpy(servers[nserv++], h->dns, 4);
        }
        if (ip_nonzero(h->dns2)) {
            memcpy(servers[nserv++], h->dns2, 4);
        }
    }
    ESP_RETURN_ON_FALSE(nserv > 0, ESP_ERR_INVALID_STATE, TAG, "no DNS server");

    uint8_t *m = malloc(DNS_MSG_MAX);
    ESP_RETURN_ON_FALSE(m, ESP_ERR_NO_MEM, TAG, "no mem");
    int sn = -1;
    esp_err_t ret = w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 0, NULL, &sn);
    if (ret != ESP_OK) {
        free(m);
        return ret;
    }
    uint32_t ttl = 0;
    for (int k = 0; k < nserv; k++) {
        ret = dns_query(h, sn, m, hostname, servers[k], out_ip, &ttl, nserv > 1 ? timeout_ms / 2 : timeout_ms);
        if (ret == ESP_OK || ret == ESP_ERR_NOT_FOUND || ret == ESP_ERR_INVALID_ARG) {
            break;                       /* definitive answer: don't ask the secondary */
        }
        ESP_LOGD(TAG, "DNS server " W5500_IPSTR " failed (%s)", W5500_IP2STR(servers[k]), esp_err_to_name(ret));
    }
    w5500_sock_close(h, sn);
    free(m);
    if (ret == ESP_OK) {
        cache_put(h, hostname, out_ip, ttl);
        ESP_LOGD(TAG, "%s -> " W5500_IPSTR " (ttl %" PRIu32 ")", hostname, W5500_IP2STR(out_ip), ttl);
    }
    return ret;
}

/* ========================================================================= */
/* SNTP                                                                      */
/* ========================================================================= */

#define NTP_PORT            123
#define NTP_PACKET_LEN      48
#define NTP_DEFAULT_SERVER  "pool.ntp.org"

typedef struct {
    w5500_dev_t *dev;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop;
    char server[64];
    uint32_t interval_s;
} sntp_ctx_t;

static volatile bool s_sntp_synced;   /* system clock is global, so is this flag */

static int64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

esp_err_t w5500_sntp_sync(w5500_handle_t h, const char *server, uint32_t timeout_ms, int64_t *offset_us)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    uint8_t ip[4];
    if (server) {
        ESP_RETURN_ON_ERROR(w5500_dns_resolve(h, server, NULL, ip, timeout_ms), TAG, "resolve %s", server);
    } else if (h->dhcp && h->dhcp->bound && ip_nonzero(h->dhcp->ntp)) {
        memcpy(ip, h->dhcp->ntp, 4);
    } else {
        ESP_RETURN_ON_ERROR(w5500_dns_resolve(h, NTP_DEFAULT_SERVER, NULL, ip, timeout_ms), TAG, "resolve NTP pool");
    }
    int sn = -1;
    ESP_RETURN_ON_ERROR(w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 0, NULL, &sn), TAG, "socket");
    uint8_t pkt[NTP_PACKET_LEN];
    esp_err_t ret = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < 2 && ret != ESP_OK; attempt++) {
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = (0 << 6) | (4 << 3) | 3;            /* LI 0, VN 4, mode 3 (client) */
        int64_t t1 = now_us();
        uint8_t t1b[8];
        w5500_proto_us_to_ntp(t1, t1b);
        memcpy(&pkt[40], t1b, 8);                     /* transmit timestamp, echoed as originate */
        if (w5500_sendto(h, sn, pkt, sizeof(pkt), ip, NTP_PORT, 1000) != ESP_OK) {
            continue;
        }
        int64_t deadline = esp_timer_get_time() + (int64_t)(timeout_ms / 2 ? timeout_ms / 2 : 1) * 1000;
        while (esp_timer_get_time() < deadline) {
            size_t got = 0;
            uint8_t src[4];
            uint16_t sport = 0;
            uint32_t left = (uint32_t)((deadline - esp_timer_get_time()) / 1000);
            esp_err_t r = w5500_recvfrom(h, sn, pkt, sizeof(pkt), &got, src, &sport, left ? left : 1);
            if (r == ESP_ERR_TIMEOUT) {
                break;
            }
            int64_t t4 = now_us();
            if ((r != ESP_OK && r != ESP_ERR_INVALID_SIZE) || got < NTP_PACKET_LEN || sport != NTP_PORT ||
                memcmp(src, ip, 4) != 0 || (pkt[0] & 0x07) != 4 || pkt[1] == 0 || memcmp(&pkt[24], t1b, 8) != 0) {
                continue;                             /* not our reply, or kiss-of-death (stratum 0) */
            }
            int64_t t2 = w5500_proto_ntp_to_us(&pkt[32]);
            int64_t t3 = w5500_proto_ntp_to_us(&pkt[40]);
            int64_t offset = w5500_proto_ntp_offset(t1, t2, t3, t4);
            int64_t corrected = now_us() + offset;
            struct timeval tv = {.tv_sec = corrected / 1000000, .tv_usec = corrected % 1000000};
            settimeofday(&tv, NULL);
            s_sntp_synced = true;
            if (offset_us) {
                *offset_us = offset;
            }
            ESP_LOGI(TAG, "SNTP: clock set from " W5500_IPSTR " (offset %lld ms, rtt %lld ms)", W5500_IP2STR(ip),
                     (long long)(offset / 1000), (long long)((t4 - t1 - (t3 - t2)) / 1000));
            ret = ESP_OK;
            break;
        }
    }
    w5500_sock_close(h, sn);
    return ret;
}

static void sntp_task(void *arg)
{
    sntp_ctx_t *c = arg;
    while (!c->stop) {
        esp_err_t r = w5500_sntp_sync(c->dev, c->server[0] ? c->server : NULL, 5000, NULL);
        uint32_t wait_s = (r == ESP_OK) ? c->interval_s : 30;   /* retry soon after a failure */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((uint64_t)wait_s * 1000));
    }
    xSemaphoreGive(c->done);
    vTaskDelete(NULL);
}

esp_err_t w5500_sntp_start(w5500_handle_t h, const char *server, uint32_t interval_s)
{
    ESP_RETURN_ON_FALSE(h && interval_s >= 15, ESP_ERR_INVALID_ARG, TAG, "interval must be >= 15 s");
    ESP_RETURN_ON_FALSE(!h->sntp, ESP_ERR_INVALID_STATE, TAG, "SNTP already running");
    sntp_ctx_t *c = calloc(1, sizeof(*c));
    ESP_RETURN_ON_FALSE(c, ESP_ERR_NO_MEM, TAG, "no mem");
    c->dev = h;
    c->interval_s = interval_s;
    if (server) {
        strncpy(c->server, server, sizeof(c->server) - 1);
    }
    c->done = xSemaphoreCreateBinary();
    if (!c->done || xTaskCreate(sntp_task, "w5500_sntp", 4096, c, 4, &c->task) != pdPASS) {
        if (c->done) {
            vSemaphoreDelete(c->done);
        }
        free(c);
        return ESP_ERR_NO_MEM;
    }
    h->sntp = c;
    return ESP_OK;
}

esp_err_t w5500_sntp_stop(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    sntp_ctx_t *c = h->sntp;
    if (!c) {
        return ESP_OK;
    }
    c->stop = true;
    xTaskNotifyGive(c->task);
    xSemaphoreTake(c->done, portMAX_DELAY);
    vSemaphoreDelete(c->done);
    h->sntp = NULL;
    free(c);
    return ESP_OK;
}

bool w5500_sntp_synced(w5500_handle_t h)
{
    (void)h;
    return s_sntp_synced;
}

void w5500_net_free(w5500_dev_t *d)
{
    w5500_sntp_stop(d);
    w5500_dhcp_stop(d);
    xSemaphoreTake(d->dns_lock, portMAX_DELAY);
    free(d->dns_cache);
    d->dns_cache = NULL;
    xSemaphoreGive(d->dns_lock);
}

/* ========================================================================= */
/* Ping                                                                      */
/* ========================================================================= */

#define ICMP_ECHO_REQUEST   8
#define ICMP_ECHO_REPLY     0
#define ICMP_HDR_LEN        8
#define PING_MAX_PAYLOAD    1024

esp_err_t w5500_ping(w5500_handle_t h, const uint8_t ip[4], uint16_t seq, uint16_t payload_len,
                     uint32_t timeout_ms, uint32_t *rtt_ms)
{
    ESP_RETURN_ON_FALSE(h && ip, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(payload_len <= PING_MAX_PAYLOAD, ESP_ERR_INVALID_SIZE, TAG, "payload too large");
    size_t len = ICMP_HDR_LEN + payload_len;
    uint8_t *pkt = malloc(len + 64);
    ESP_RETURN_ON_FALSE(pkt, ESP_ERR_NO_MEM, TAG, "no mem");
    uint16_t ident = (uint16_t)esp_random();
    memset(pkt, 0, len);
    pkt[0] = ICMP_ECHO_REQUEST;
    pkt[4] = ident >> 8;
    pkt[5] = ident;
    pkt[6] = seq >> 8;
    pkt[7] = seq;
    for (uint16_t i = 0; i < payload_len; i++) {
        pkt[ICMP_HDR_LEN + i] = 'a' + (i % 26);
    }
    uint16_t ck = w5500_proto_inet_checksum(pkt, len);
    pkt[2] = ck >> 8;
    pkt[3] = ck;

    w5500_sock_opts_t o = {.ip_proto = 1};
    int sn = -1;
    esp_err_t ret = w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_IPRAW, 0, &o, &sn);
    if (ret != ESP_OK) {
        free(pkt);
        return ret;
    }
    int64_t start = esp_timer_get_time();
    int64_t deadline = start + (int64_t)timeout_ms * 1000;
    ret = w5500_sendto(h, sn, pkt, len, ip, 0, timeout_ms);
    if (ret != ESP_OK) {
        goto out;          /* ESP_ERR_TIMEOUT here = ARP for the target failed */
    }
    ret = ESP_ERR_TIMEOUT;
    while (esp_timer_get_time() < deadline) {
        size_t got = 0;
        uint8_t src[4];
        uint32_t left = (uint32_t)((deadline - esp_timer_get_time()) / 1000);
        esp_err_t r = w5500_recvfrom(h, sn, pkt, len + 64, &got, src, NULL, left ? left : 1);
        if (r == ESP_ERR_TIMEOUT) {
            break;
        }
        if ((r == ESP_OK || r == ESP_ERR_INVALID_SIZE) && got >= ICMP_HDR_LEN && memcmp(src, ip, 4) == 0 &&
            pkt[0] == ICMP_ECHO_REPLY && ((pkt[4] << 8) | pkt[5]) == ident && ((pkt[6] << 8) | pkt[7]) == seq) {
            if (rtt_ms) {
                *rtt_ms = (uint32_t)((esp_timer_get_time() - start) / 1000);
            }
            ret = ESP_OK;
            break;
        }
    }
out:
    w5500_sock_close(h, sn);
    free(pkt);
    return ret;
}
