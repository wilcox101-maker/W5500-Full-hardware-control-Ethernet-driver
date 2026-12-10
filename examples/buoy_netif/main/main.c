/*
 * W5500 native driver - Node:Buoy style example (ESP-IDF v5.5 and v6.x).
 *
 * lwIP esp_netif on the W5500's socket 0 (MACRAW), as a drop-in for the esp_eth W5500 netif:
 *   - bench pins for the ESP32-C5 + blue 2x5-header W5500 module, 8 MHz SPI, RST on GPIO 8
 *   - DHCP, falling back to a static address after CONFIG_BUOY_DHCP_TIMEOUT_S
 *   - SNTP (UDP 123) through esp_netif_sntp
 *   - HTTP server on TCP 80 (status page)
 *   - Wi-Fi started (STA, not connected) alongside, as Buoy keeps the radio on for ESP-NOW
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_eth.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#if CONFIG_BUOY_START_WIFI
#include "esp_wifi.h"
#endif
#include "w5500.h"
#include "w5500_netif.h"

static const char *TAG = "buoy_eth";

#define GOT_IP_BIT BIT0

static w5500_handle_t s_w5500;
static esp_netif_t *s_netif;
static EventGroupHandle_t s_events;
static bool s_static_fallback;

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        if (e->esp_netif != s_netif) {
            return;
        }
        ESP_LOGI(TAG, "IP " IPSTR " mask " IPSTR " gw " IPSTR, IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.netmask),
                 IP2STR(&e->ip_info.gw));
        xEventGroupSetBits(s_events, GOT_IP_BIT);
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        ESP_LOGW(TAG, "IP lost");
        xEventGroupClearBits(s_events, GOT_IP_BIT);
    }
}

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case ETHERNET_EVENT_CONNECTED:    ESP_LOGI(TAG, "link up"); break;
    case ETHERNET_EVENT_DISCONNECTED: ESP_LOGW(TAG, "link down"); break;
    case ETHERNET_EVENT_START:        ESP_LOGI(TAG, "ethernet started"); break;
    case ETHERNET_EVENT_STOP:         ESP_LOGI(TAG, "ethernet stopped"); break;
    default: break;
    }
}

#if CONFIG_BUOY_DHCP_TIMEOUT_S > 0
static esp_err_t use_static_ip(void)
{
    esp_netif_ip_info_t ip = {0};
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_BUOY_STATIC_IP, &ip.ip), TAG, "static IP");
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_BUOY_STATIC_NETMASK, &ip.netmask), TAG, "netmask");
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_BUOY_STATIC_GW, &ip.gw), TAG, "gateway");
    esp_err_t r = esp_netif_dhcpc_stop(s_netif);
    if (r != ESP_OK && r != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return r;
    }
    ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(s_netif, &ip), TAG, "set_ip_info");   /* posts ETH_GOT_IP */
    s_static_fallback = true;
    ESP_LOGW(TAG, "no DHCP lease after %d s: static " CONFIG_BUOY_STATIC_IP, CONFIG_BUOY_DHCP_TIMEOUT_S);
    return ESP_OK;
}
#endif

/* ---------- HTTP status page (TCP 80) ---------- */

static esp_err_t status_get(httpd_req_t *req)
{
    esp_netif_ip_info_t ip = {0};
    esp_netif_get_ip_info(s_netif, &ip);
    w5500_phy_status_t phy = {0};
    w5500_phy_get_status(s_w5500, &phy);
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);

    char body[512];
    int n = snprintf(body, sizeof(body),
                     "W5500 Buoy bench\n"
                     "ip      " IPSTR " (%s)\n"
                     "gw      " IPSTR "\n"
                     "link    %s %s %s\n"
                     "chip    VERSIONR 0x%02x\n"
                     "time    %s%s\n"
                     "uptime  %lld s\n",
                     IP2STR(&ip.ip), s_static_fallback ? "static fallback" : "DHCP", IP2STR(&ip.gw),
                     phy.link_up ? "up" : "down", phy.speed_100 ? "100M" : "10M", phy.full_duplex ? "FD" : "HD",
                     w5500_get_version(s_w5500), ts, esp_netif_sntp_sync_wait(0) == ESP_OK ? "" : " (not synced)",
                     (long long)(esp_timer_get_time() / 1000000));
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, body, n < (int)sizeof(body) ? n : (int)sizeof(body) - 1);
}

static httpd_handle_t start_http(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return NULL;
    }
    static const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = status_get};
    httpd_register_uri_handler(srv, &root);
    ESP_LOGI(TAG, "HTTP server on port 80");
    return srv;
}

/* ---------- Wi-Fi alongside (radio on, no association) ---------- */

#if CONFIG_BUOY_START_WIFI
static void start_wifi(void)
{
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Wi-Fi started (STA, not connected)");
}
#endif

void app_main(void)
{
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);
    ESP_ERROR_CHECK(esp_netif_init());
    r = esp_event_loop_create_default();
    if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) {      /* Buoy may have created it already */
        ESP_ERROR_CHECK(r);
    }
    s_events = xEventGroupCreate();

#if CONFIG_BUOY_START_WIFI
    start_wifi();
#endif

    w5500_config_t cfg = W5500_DEFAULT_CONFIG();
    cfg.spi_host = SPI2_HOST;
    cfg.sclk_gpio = CONFIG_BUOY_SCLK_GPIO;
    cfg.mosi_gpio = CONFIG_BUOY_MOSI_GPIO;
    cfg.miso_gpio = CONFIG_BUOY_MISO_GPIO;
    cfg.cs_gpio = CONFIG_BUOY_CS_GPIO;
    cfg.int_gpio = CONFIG_BUOY_INT_GPIO;
    cfg.rst_gpio = CONFIG_BUOY_RST_GPIO;
    cfg.clock_hz = CONFIG_BUOY_SPI_CLOCK_MHZ * 1000 * 1000;
    /* netif only: all 16 KB each way to socket 0 (MACRAW); sockets 1-7 get none */
    const uint8_t kb[W5500_SOCK_NUM] = {16, 0, 0, 0, 0, 0, 0, 0};
    memcpy(cfg.tx_buf_kb, kb, sizeof(kb));
    memcpy(cfg.rx_buf_kb, kb, sizeof(kb));
    ESP_ERROR_CHECK(w5500_new(&cfg, &s_w5500));
    ESP_LOGI(TAG, "W5500 VERSIONR 0x%02x, SPI %d MHz", w5500_get_version(s_w5500), CONFIG_BUOY_SPI_CLOCK_MHZ);

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, NULL));

    w5500_netif_config_t ncfg = {.hostname = "buoy"};
    esp_eth_handle_t eth = NULL;
    ESP_ERROR_CHECK(w5500_netif_new(s_w5500, &ncfg, &s_netif, &eth));
    ESP_ERROR_CHECK(w5500_netif_start(eth));

#if CONFIG_BUOY_DHCP_TIMEOUT_S > 0
    if (!(xEventGroupWaitBits(s_events, GOT_IP_BIT, pdFALSE, pdTRUE,
                              pdMS_TO_TICKS(CONFIG_BUOY_DHCP_TIMEOUT_S * 1000)) & GOT_IP_BIT)) {
        ESP_ERROR_CHECK(use_static_ip());
    }
#endif
    xEventGroupWaitBits(s_events, GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    esp_sntp_config_t scfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_BUOY_SNTP_SERVER);
    ESP_ERROR_CHECK(esp_netif_sntp_init(&scfg));
    start_http();

    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000)) == ESP_OK) {
        ESP_LOGI(TAG, "SNTP synced");
    } else {
        ESP_LOGW(TAG, "SNTP not synced yet (keeps trying in the background)");
    }
}
