/*
 * WIZnet W5500 native driver - hybrid mode: socket 0 in MACRAW mode carries an lwIP/esp_netif
 * interface (so esp_http_client, esp-mqtt, esp-tls and BSD sockets work), while sockets 1-7
 * keep using the W5500 hardwired TCP/IP stack through w5500_socket.h.
 *
 * Addressing: lwIP and the hardware stack share the W5500 MAC address but must use DIFFERENT
 * IPv4 addresses. Frames for the hardware stack's address are handled by the chip; everything
 * else (including traffic for lwIP's address) reaches socket 0. If both get addresses by
 * DHCP, give the hardware client a distinct client ID (w5500_dhcp_config_t.client_id) so the
 * server issues two leases.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "esp_eth_driver.h"
#include "w5500.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *hostname;         /*!< lwIP DHCP hostname, may be NULL */
    bool promiscuous;             /*!< receive all frames (MAC filter off) */
    uint32_t rx_task_stack;       /*!< 0 = 4096 */
    uint32_t rx_task_prio;        /*!< 0 = 15 */
} w5500_netif_config_t;

/** Reserve socket 0 (MACRAW), install an esp_eth driver on it and attach a new esp_netif.
 *  esp_netif_init() and the default event loop are created if missing. DHCP client is on by
 *  default (use esp_netif_dhcpc_stop + esp_netif_set_ip_info for a static address). */
esp_err_t w5500_netif_new(w5500_handle_t h, const w5500_netif_config_t *cfg,
                          esp_netif_t **out_netif, esp_eth_handle_t *out_eth);
esp_err_t w5500_netif_start(esp_eth_handle_t eth);
esp_err_t w5500_netif_stop(esp_eth_handle_t eth);
/** Detach and free the netif and Ethernet driver and release socket 0. Call before w5500_del. */
esp_err_t w5500_netif_del(w5500_handle_t h, esp_netif_t *netif, esp_eth_handle_t eth);

#ifdef __cplusplus
}
#endif
