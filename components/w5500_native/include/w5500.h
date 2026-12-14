/*
 * WIZnet W5500 native driver for ESP-IDF - core API.
 *
 * Uses the W5500 as designed: its hardwired TCP/IP engine, 8 hardware sockets, 32 KB buffer
 * memory and internal 10/100 PHY. Optionally, socket 0 can also carry an lwIP/esp_netif
 * interface in MACRAW mode (see w5500_netif.h) while sockets 1-7 stay on the hardware stack.
 *
 * Target: ESP-IDF v5.5 and v6.x (TLS works with mbedTLS 3 on v5.5 and mbedTLS 4 / PSA on v6).
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "driver/spi_master.h"

#ifdef __cplusplus
extern "C" {
#endif

#define W5500_SOCK_NUM            8
#define W5500_BUF_TOTAL_KB        16          /* per direction */

typedef struct w5500_dev_s *w5500_handle_t;

typedef struct {
    /* SPI */
    spi_host_device_t spi_host;
    int sclk_gpio;
    int mosi_gpio;
    int miso_gpio;
    int cs_gpio;
    int clock_hz;                 /*!< up to 80 MHz (datasheet); 20 MHz default for wired modules */
    uint8_t spi_mode;             /*!< 0 or 3 (both supported by the W5500) */
    bool init_spi_bus;            /*!< true: driver initialises and frees the bus */
    bool exclusive_bus;           /*!< true: driver holds the bus for its lifetime */
    /* Control pins */
    int int_gpio;                 /*!< INTn, -1 = poll */
    int rst_gpio;                 /*!< RSTn, -1 = not wired (soft reset only) */
    /* Event task */
    uint32_t poll_period_ms;      /*!< interrupt-status poll; safety net when int_gpio is used */
    uint32_t link_check_ms;       /*!< PHY link polling period */
    uint32_t task_stack;
    uint32_t task_prio;
    /* Socket memory: each entry 0,1,2,4,8 or 16 KB; each direction must total <= 16 KB */
    uint8_t tx_buf_kb[W5500_SOCK_NUM];
    uint8_t rx_buf_kb[W5500_SOCK_NUM];
    /* MAC address: NULL = use the ESP32's eFuse-derived Ethernet MAC */
    const uint8_t *mac;
} w5500_config_t;

#define W5500_DEFAULT_CONFIG()                                  \
    {                                                           \
        .spi_host = SPI2_HOST,                                  \
        .sclk_gpio = -1, .mosi_gpio = -1, .miso_gpio = -1,      \
        .cs_gpio = -1,                                          \
        .clock_hz = 20 * 1000 * 1000,                           \
        .spi_mode = 0,                                          \
        .init_spi_bus = true,                                   \
        .exclusive_bus = true,                                  \
        .int_gpio = -1, .rst_gpio = -1,                         \
        .poll_period_ms = 10,                                   \
        .link_check_ms = 250,                                   \
        .task_stack = 4096,                                     \
        .task_prio = 12,                                        \
        .tx_buf_kb = {2, 2, 2, 2, 2, 2, 2, 2},                  \
        .rx_buf_kb = {2, 2, 2, 2, 2, 2, 2, 2},                  \
        .mac = NULL,                                            \
    }

/* ---------------- Lifecycle ---------------- */

/** Reset the chip (RSTn pulse if wired, then soft reset), verify VERSIONR, apply buffer layout,
 *  MAC address and interrupt masks, and start the event task. */
esp_err_t w5500_new(const w5500_config_t *config, w5500_handle_t *out);
esp_err_t w5500_del(w5500_handle_t h);

/** Soft reset (MR.RST) and re-apply the stored configuration (MAC, IP, buffers, retry, PHY mode).
 *  All sockets are closed. */
esp_err_t w5500_soft_reset(w5500_handle_t h);

/* ---------------- Network configuration ---------------- */

esp_err_t w5500_set_mac(w5500_handle_t h, const uint8_t mac[6]);
esp_err_t w5500_get_mac(w5500_handle_t h, uint8_t mac[6]);

/** Source IP, subnet mask and gateway (SIPR / SUBR / GAR). Any argument may be NULL to leave it. */
esp_err_t w5500_set_ip(w5500_handle_t h, const uint8_t ip[4], const uint8_t netmask[4], const uint8_t gw[4]);
esp_err_t w5500_get_ip(w5500_handle_t h, uint8_t ip[4], uint8_t netmask[4], uint8_t gw[4]);

/** DNS servers used by w5500_dns_resolve() when none is given (set by DHCP, or manually).
 *  secondary may be NULL. The resolver falls back to the secondary when the primary fails. */
esp_err_t w5500_set_dns(w5500_handle_t h, const uint8_t primary[4], const uint8_t secondary[4]);
esp_err_t w5500_get_dns(w5500_handle_t h, uint8_t primary[4], uint8_t secondary[4]);

/** Retransmission timeout (RTR, units of 100 us; chip default 2000 = 200 ms) and retry count
 *  (RCR; default 8). Applies to TCP segments and ARP. */
esp_err_t w5500_set_retry(w5500_handle_t h, uint16_t rtr_100us, uint8_t rcr);

/** MR.PB: when true the chip does not answer ICMP echo (ping). */
esp_err_t w5500_set_ping_block(w5500_handle_t h, bool block);

/** MR.FARP: force an ARP request before every UDP/TCP send. */
esp_err_t w5500_set_force_arp(w5500_handle_t h, bool force);

/** INTLEVEL: minimum INTn de-assert interval, in the chip's PLL-clock units (see datasheet). */
esp_err_t w5500_set_int_level(w5500_handle_t h, uint16_t level);

/* ---------------- PHY ---------------- */

typedef enum {
    W5500_PHY_10_HALF       = 0,
    W5500_PHY_10_FULL       = 1,
    W5500_PHY_100_HALF      = 2,
    W5500_PHY_100_FULL      = 3,
    W5500_PHY_100_HALF_AUTO = 4,   /*!< 100BT half duplex, auto-negotiation enabled */
    W5500_PHY_POWER_DOWN    = 6,
    W5500_PHY_AUTO          = 7,   /*!< all capable, auto-negotiation enabled (default) */
} w5500_phy_mode_t;

typedef struct {
    bool link_up;
    bool speed_100;
    bool full_duplex;
    w5500_phy_mode_t mode;
    bool configured_by_pins;      /*!< PHYCFGR.OPMD = 0: PMODE pins decide */
} w5500_phy_status_t;

/** Set operating mode (PHYCFGR.OPMD = 1) and pulse the PHY reset so it takes effect. */
esp_err_t w5500_phy_set_mode(w5500_handle_t h, w5500_phy_mode_t mode);
/** Hand PHY configuration back to the PMODE[2:0] strap pins (PHYCFGR.OPMD = 0). */
esp_err_t w5500_phy_use_pins(w5500_handle_t h);
esp_err_t w5500_phy_reset(w5500_handle_t h);
esp_err_t w5500_phy_get_status(w5500_handle_t h, w5500_phy_status_t *status);
/** Block until the link is up. */
esp_err_t w5500_wait_link(w5500_handle_t h, uint32_t timeout_ms);

/* ---------------- Chip events ---------------- */

typedef enum {
    W5500_EVT_LINK_UP,
    W5500_EVT_LINK_DOWN,
    W5500_EVT_IP_CONFLICT,        /*!< ARP reply from another host using our SIPR */
    W5500_EVT_UNREACHABLE,        /*!< ICMP destination unreachable; data = w5500_unreach_t* */
    W5500_EVT_DHCP_BOUND,         /*!< IP configured by DHCP */
    W5500_EVT_DHCP_LOST,          /*!< lease expired / link lost */
} w5500_event_t;

typedef struct {
    uint8_t ip[4];
    uint16_t port;
} w5500_unreach_t;

/** Called from the driver's event task (not ISR context). Keep it short. */
typedef void (*w5500_event_cb_t)(w5500_handle_t h, w5500_event_t event, const void *data, void *arg);
esp_err_t w5500_set_event_cb(w5500_handle_t h, w5500_event_cb_t cb, void *arg);

/* ---------------- Socket buffer layout ---------------- */

/* The W5500 has 16 KB of TX and 16 KB of RX memory, split among the 8 sockets: each gets 0, 1, 2, 4, 8 or
 * 16 KB per direction, and each direction totals <= 16 KB. The chip assigns the memory sequentially from
 * socket 0 to socket 7 (W5500 datasheet v1.1.0, 3.3 and 4.2), so resizing one socket moves the ones after it.
 * A socket with 0 KB in either direction is never picked by W5500_SOCK_ANY. */
typedef enum {
    W5500_BUF_BALANCED      = 0,  /*!< 2 KB x 8 (chip reset layout) */
    W5500_BUF_SINGLE_STREAM = 1,  /*!< 8/2/1/1/1/1/1/1: one bulk socket (0), seven light ones */
    W5500_BUF_NETIF_ONLY    = 2,  /*!< 16/0/0/0/0/0/0/0: lwIP on socket 0 only */
    W5500_BUF_HYBRID        = 3,  /*!< 4/2/2/2/2/2/1/1: lwIP on socket 0 plus hardware sockets 1-7 */
} w5500_buf_preset_t;

/** Fill tx_kb/rx_kb (e.g. w5500_config_t.tx_buf_kb/rx_buf_kb) with a preset layout. */
esp_err_t w5500_buf_preset(w5500_buf_preset_t preset, uint8_t tx_kb[W5500_SOCK_NUM], uint8_t rx_kb[W5500_SOCK_NUM]);

/** Re-split the socket memory at runtime. Every socket must be closed (including DHCP/DNS/SNTP/ping sockets,
 *  and the hybrid interface stopped): ESP_ERR_INVALID_STATE otherwise. With a hybrid interface created,
 *  socket 0 must keep >= 2 KB each way (one full Ethernet frame). Invalid layouts: ESP_ERR_INVALID_ARG. */
esp_err_t w5500_set_buffers(w5500_handle_t h, const uint8_t tx_kb[W5500_SOCK_NUM], const uint8_t rx_kb[W5500_SOCK_NUM]);
/** Current layout (as written to Sn_TXBUF_SIZE / Sn_RXBUF_SIZE). */
esp_err_t w5500_get_buffers(w5500_handle_t h, uint8_t tx_kb[W5500_SOCK_NUM], uint8_t rx_kb[W5500_SOCK_NUM]);

/* ---------------- Raw access & diagnostics ---------------- */

/** Raw read/write of any block: bsb = W5500 block select (0 = common, 4n+1 = socket n registers,
 *  4n+2 = socket n TX buffer, 4n+3 = socket n RX buffer), offset = 16-bit address. */
esp_err_t w5500_raw_read(w5500_handle_t h, uint8_t bsb, uint16_t offset, void *buf, size_t len);
esp_err_t w5500_raw_write(w5500_handle_t h, uint8_t bsb, uint16_t offset, const void *buf, size_t len);

/** Log every common register and all 8 socket register blocks. */
esp_err_t w5500_dump_regs(w5500_handle_t h);
uint8_t w5500_get_version(w5500_handle_t h);
/** Last ICMP-unreachable destination (UIPR / UPORTR). */
esp_err_t w5500_get_unreachable(w5500_handle_t h, w5500_unreach_t *out);

/* ---------------- Helpers ---------------- */

/** Parse "a.b.c.d". */
esp_err_t w5500_ip_from_str(const char *str, uint8_t ip[4]);

#define W5500_IPSTR       "%u.%u.%u.%u"
#define W5500_IP2STR(ip)  (ip)[0], (ip)[1], (ip)[2], (ip)[3]

#ifdef __cplusplus
}
#endif
