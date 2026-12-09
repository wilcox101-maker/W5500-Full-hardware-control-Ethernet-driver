/*
 * W5500 native example
 *  - hardware TCP/IP: DHCP (or static), DNS (cached, primary/secondary), ping, SNTP
 *  - HTTPS GET over a hardware TCP socket (mbedTLS + ESP certificate bundle)
 *  - single-task TCP + UDP echo server driven by w5500_poll()
 *  - optional hybrid mode: lwIP on socket 0 running esp_http_client at the same time
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <stdio.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "w5500.h"
#include "w5500_socket.h"
#include "w5500_net.h"
#include "w5500_tls.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#if CONFIG_W5500_HYBRID
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "w5500_netif.h"
#endif

static const char *TAG = "app";
static w5500_handle_t s_eth;

static void on_event(w5500_handle_t h, w5500_event_t ev, const void *data, void *arg)
{
    switch (ev) {
    case W5500_EVT_LINK_UP:     ESP_LOGI(TAG, "event: link up"); break;
    case W5500_EVT_LINK_DOWN:   ESP_LOGW(TAG, "event: link down"); break;
    case W5500_EVT_IP_CONFLICT: ESP_LOGE(TAG, "event: IP address conflict"); break;
    case W5500_EVT_UNREACHABLE: {
        const w5500_unreach_t *u = data;
        ESP_LOGW(TAG, "event: unreachable " W5500_IPSTR ":%u", W5500_IP2STR(u->ip), u->port);
        break;
    }
    case W5500_EVT_DHCP_BOUND:  ESP_LOGI(TAG, "event: DHCP bound"); break;
    case W5500_EVT_DHCP_LOST:   ESP_LOGW(TAG, "event: DHCP lost"); break;
    }
}

/* ---------- one task, several sockets: TCP x2 + UDP echo using w5500_poll ---------- */

#define ECHO_TCP_SOCKS 2

static int open_listener(void)
{
    int sn = -1;
    w5500_sock_opts_t o = {.no_delayed_ack = true, .keepalive_5s = 2};
    if (w5500_sock_open(s_eth, W5500_SOCK_ANY, W5500_SOCK_TCP, CONFIG_W5500_ECHO_PORT, &o, &sn) != ESP_OK) {
        return -1;
    }
    if (w5500_tcp_listen(s_eth, sn) != ESP_OK) {
        w5500_sock_close(s_eth, sn);
        return -1;
    }
    return sn;
}

static void echo_server_task(void *arg)
{
    int tcp[ECHO_TCP_SOCKS];
    bool connected[ECHO_TCP_SOCKS] = {false};
    for (int i = 0; i < ECHO_TCP_SOCKS; i++) {
        tcp[i] = open_listener();
    }
    int udp = -1;
    w5500_sock_open(s_eth, W5500_SOCK_ANY, W5500_SOCK_UDP, CONFIG_W5500_ECHO_PORT, NULL, &udp);
    ESP_LOGI(TAG, "echo server on port %d: TCP sockets %d,%d  UDP socket %d", CONFIG_W5500_ECHO_PORT,
             tcp[0], tcp[1], udp);

    static uint8_t buf[1472];
    for (;;) {
        w5500_pollfd_t fds[ECHO_TCP_SOCKS + 1];
        int n = 0;
        for (int i = 0; i < ECHO_TCP_SOCKS; i++) {
            if (tcp[i] < 0) {
                tcp[i] = open_listener();
            }
            if (tcp[i] >= 0) {
                fds[n++] = (w5500_pollfd_t){.sn = tcp[i], .events = W5500_POLL_READ};
            }
        }
        if (udp >= 0) {
            fds[n++] = (w5500_pollfd_t){.sn = udp, .events = W5500_POLL_READ};
        }
        int ready = 0;
        if (n == 0 || w5500_poll(s_eth, fds, n, 1000, &ready) != ESP_OK) {
            continue;
        }
        for (int k = 0; k < n; k++) {
            if (!fds[k].revents) {
                continue;
            }
            int sn = fds[k].sn;
            if (sn == udp) {
                size_t len = 0;
                uint8_t src[4];
                uint16_t sport;
                esp_err_t r = w5500_recvfrom(s_eth, sn, buf, sizeof(buf), &len, src, &sport, W5500_NONBLOCK);
                if (r == ESP_OK || r == ESP_ERR_INVALID_SIZE) {
                    w5500_sendto(s_eth, sn, buf, len, src, sport, 1000);
                }
                continue;
            }
            int i = (sn == tcp[0]) ? 0 : 1;
            if (!connected[i]) {
                uint8_t peer[4];
                uint16_t pport;
                if (w5500_tcp_accept(s_eth, sn, peer, &pport, W5500_NONBLOCK) == ESP_OK) {
                    connected[i] = true;
                    ESP_LOGI(TAG, "echo: socket %d client " W5500_IPSTR ":%u", sn, W5500_IP2STR(peer), pport);
                    continue;
                }
            }
            size_t len = 0;
            esp_err_t r = (fds[k].revents & W5500_POLL_ERR) ? ESP_FAIL
                          : w5500_tcp_recv(s_eth, sn, buf, sizeof(buf), &len, W5500_NONBLOCK);
            if (r == ESP_OK && len > 0) {
                size_t sent = 0;
                w5500_tcp_send(s_eth, sn, buf, len, &sent, 2000);
            } else if (r != ESP_ERR_TIMEOUT) {
                ESP_LOGI(TAG, "echo: socket %d closed", sn);
                w5500_tcp_disconnect(s_eth, sn, 1000);
                connected[i] = false;
                tcp[i] = open_listener();
            }
        }
    }
}

/* ---------- HTTPS over a hardware TCP socket ---------- */

static void https_get_demo(const char *host)
{
    w5500_tls_config_t tcfg = {.use_crt_bundle = true, .timeout_ms = 15000};
    w5500_tls_handle_t tls;
    if (w5500_tls_connect(s_eth, host, 443, &tcfg, &tls) != ESP_OK) {
        return;
    }
    char req[160];
    int len = snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    w5500_tls_write(tls, req, len, 5000);
    char buf[512];
    size_t got = 0, total = 0;
    bool first = true;
    while (w5500_tls_read(tls, buf, sizeof(buf) - 1, &got, 10000) == ESP_OK && got > 0) {
        if (first) {
            buf[got] = 0;
            char *eol = strstr(buf, "\r\n");
            if (eol) {
                *eol = 0;
            }
            ESP_LOGI(TAG, "HTTPS (hardware socket): %s", buf);
            first = false;
        }
        total += got;
    }
    ESP_LOGI(TAG, "HTTPS: %u bytes", (unsigned)total);
    w5500_tls_close(tls);
}

#if CONFIG_W5500_HYBRID
static void lwip_http_demo(void)
{
    esp_http_client_config_t c = {
        .url = "https://" CONFIG_W5500_HTTP_HOST "/",
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (cl && esp_http_client_perform(cl) == ESP_OK) {
        ESP_LOGI(TAG, "esp_http_client over lwIP/socket 0: status %d, length %lld",
                 esp_http_client_get_status_code(cl), (long long)esp_http_client_get_content_length(cl));
    } else {
        ESP_LOGW(TAG, "esp_http_client over lwIP failed");
    }
    if (cl) {
        esp_http_client_cleanup(cl);
    }
}
#endif

static void print_sockets(void)
{
    ESP_LOGI(TAG, "sock  state        port   txfree  rxpend  buf(tx/rx KB)");
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        w5500_sock_info_t i;
        if (w5500_sock_get_info(s_eth, s, &i) == ESP_OK) {
            ESP_LOGI(TAG, "%4d  %-11s  %5u  %6u  %6u  %u/%u", s, w5500_sock_status_str(i.status), i.local_port,
                     i.tx_free, i.rx_pending, i.tx_kb, i.rx_kb);
        }
    }
}

void app_main(void)
{
    w5500_config_t cfg = W5500_DEFAULT_CONFIG();
#if CONFIG_W5500_SPI_HOST == 2 && SOC_SPI_PERIPH_NUM > 2
    cfg.spi_host = SPI3_HOST;
#else
    cfg.spi_host = SPI2_HOST;       /* the only general-purpose host on C2/C3/C5/C6/H2 */
#endif
    cfg.sclk_gpio = CONFIG_W5500_SCLK_GPIO;
    cfg.mosi_gpio = CONFIG_W5500_MOSI_GPIO;
    cfg.miso_gpio = CONFIG_W5500_MISO_GPIO;
    cfg.cs_gpio = CONFIG_W5500_CS_GPIO;
    cfg.int_gpio = CONFIG_W5500_INT_GPIO;
    cfg.rst_gpio = CONFIG_W5500_RST_GPIO;
    cfg.clock_hz = CONFIG_W5500_SPI_CLOCK_MHZ * 1000 * 1000;
#if CONFIG_W5500_HYBRID
    /* socket 0 gets 4 KB each way for lwIP frames; 12 KB left for sockets 1-7 */
    const uint8_t kb[W5500_SOCK_NUM] = {4, 2, 2, 2, 2, 2, 1, 1};
    memcpy(cfg.tx_buf_kb, kb, sizeof(kb));
    memcpy(cfg.rx_buf_kb, kb, sizeof(kb));
#endif
    ESP_ERROR_CHECK(w5500_new(&cfg, &s_eth));
    w5500_set_event_cb(s_eth, on_event, NULL);

    ESP_LOGI(TAG, "waiting for link...");
    while (w5500_wait_link(s_eth, 10000) != ESP_OK) {
        ESP_LOGW(TAG, "no link yet - check the cable");
    }

#if CONFIG_W5500_STATIC_IP
    uint8_t ip[4], mask[4], gw[4], dns[4];
    ESP_ERROR_CHECK(w5500_ip_from_str(CONFIG_W5500_IP_ADDR, ip));
    ESP_ERROR_CHECK(w5500_ip_from_str(CONFIG_W5500_NETMASK, mask));
    ESP_ERROR_CHECK(w5500_ip_from_str(CONFIG_W5500_GATEWAY, gw));
    ESP_ERROR_CHECK(w5500_ip_from_str(CONFIG_W5500_DNS, dns));
    ESP_ERROR_CHECK(w5500_set_ip(s_eth, ip, mask, gw));
    ESP_ERROR_CHECK(w5500_set_dns(s_eth, dns, NULL));
#else
    w5500_dhcp_config_t dcfg = {
        .hostname = CONFIG_W5500_HOSTNAME,
#if CONFIG_W5500_HYBRID
        .client_id = "w5500-hw",          /* separate lease from lwIP's */
#endif
    };
    ESP_ERROR_CHECK(w5500_dhcp_start(s_eth, &dcfg));
    while (w5500_dhcp_wait_bound(s_eth, 30000) != ESP_OK) {
        ESP_LOGW(TAG, "still waiting for DHCP");
    }
#endif
    uint8_t myip[4], gwip[4];
    w5500_get_ip(s_eth, myip, NULL, gwip);
    ESP_LOGI(TAG, "hardware stack IP " W5500_IPSTR "  gateway " W5500_IPSTR, W5500_IP2STR(myip), W5500_IP2STR(gwip));

    for (uint16_t seq = 1; seq <= 4; seq++) {
        uint32_t rtt = 0;
        esp_err_t r = w5500_ping(s_eth, gwip, seq, 32, 1000, &rtt);
        if (r == ESP_OK) {
            ESP_LOGI(TAG, "ping " W5500_IPSTR " seq=%u time=%" PRIu32 " ms", W5500_IP2STR(gwip), seq, rtt);
        } else {
            ESP_LOGW(TAG, "ping " W5500_IPSTR " seq=%u: %s", W5500_IP2STR(gwip), seq, esp_err_to_name(r));
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    /* real time is needed for certificate validity checks */
    ESP_ERROR_CHECK_WITHOUT_ABORT(w5500_sntp_start(s_eth, NULL, 3600));
    for (int i = 0; i < 20 && !w5500_sntp_synced(s_eth); i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    time_t now = time(NULL);
    ESP_LOGI(TAG, "UTC time: %s", ctime(&now));

    https_get_demo(CONFIG_W5500_HTTP_HOST);

#if CONFIG_W5500_HYBRID
    esp_netif_t *netif;
    esp_eth_handle_t eth;
    w5500_netif_config_t ncfg = {.hostname = CONFIG_W5500_HOSTNAME "-lwip"};
    ESP_ERROR_CHECK(w5500_netif_new(s_eth, &ncfg, &netif, &eth));
    ESP_ERROR_CHECK(w5500_netif_start(eth));
    esp_netif_ip_info_t info = {0};
    for (int i = 0; i < 60 && info.ip.addr == 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_netif_get_ip_info(netif, &info);
    }
    ESP_LOGI(TAG, "lwIP (socket 0) IP " IPSTR, IP2STR(&info.ip));
    if (info.ip.addr) {
        lwip_http_demo();
    }
#endif

    xTaskCreate(echo_server_task, "echo", 4096, NULL, 5, NULL);
    w5500_dump_regs(s_eth);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        print_sockets();
    }
}
