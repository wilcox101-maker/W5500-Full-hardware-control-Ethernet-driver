/*
 * W5500 native driver - private definitions shared by core, socket and service code.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "w5500.h"
#include "w5500_regs.h"

/* Per-socket event bits (event group) */
#define W5500_EVB_CON        (1 << 0)
#define W5500_EVB_DISCON     (1 << 1)
#define W5500_EVB_RECV       (1 << 2)
#define W5500_EVB_TIMEOUT    (1 << 3)
#define W5500_EVB_SENDOK     (1 << 4)
#define W5500_EVB_ALL        0x1F     /* same bit order as Sn_IR */
#define W5500_EVB_LINKDOWN   (1 << 5) /* driver-generated */

/* Device-level event bits */
#define W5500_DEVB_LINK      (1 << 0)
#define W5500_DEVB_DHCP      (1 << 1)
#define W5500_DEVB_SOCK(s)   (1 << (8 + (s)))   /* any activity on socket s (for w5500_poll) */
#define W5500_DEVB_SOCK_ALL  (0xFF << 8)

typedef struct {
    SemaphoreHandle_t lock;       /* serialises API calls on this socket */
    EventGroupHandle_t events;
    bool in_use;
    bool sending;                 /* a SEND is in flight; next SEND must wait for SEND_OK */
    bool shut_wr;                 /* FIN sent via w5500_tcp_shutdown */
    bool listening;               /* LISTEN issued, connection not yet accepted */
    bool reserved;                /* only opened by explicit number (socket 0 in hybrid mode) */
    uint8_t type;                 /* Sn_MR protocol bits */
    uint16_t local_port;
    void (*cb)(struct w5500_dev_s *h, int sn, uint8_t events, void *arg);
    void *cb_arg;
} w5500_sock_t;

struct w5500_dhcp_s;
struct w5500_dns_cache_s;
struct w5500_dev_s;

struct w5500_dev_s {
    w5500_config_t cfg;
    spi_device_handle_t spi;
    bool bus_inited;
    bool bus_acquired;
    bool isr_added;
    SemaphoreHandle_t spi_lock;
    SemaphoreHandle_t alloc_lock;     /* socket allocation */
    EventGroupHandle_t dev_events;
    TaskHandle_t task;
    SemaphoreHandle_t task_done;
    volatile bool task_exit;
    w5500_sock_t sock[W5500_SOCK_NUM];
    uint16_t next_port;
    /* stored configuration, re-applied after soft reset */
    uint8_t mac[6];
    uint8_t ip[4], mask[4], gw[4], dns[4], dns2[4];
    uint16_t rtr;
    uint8_t rcr;
    uint8_t mr_flags;                 /* PB | FARP */
    uint16_t intlevel;
    uint8_t phy_cfg;                  /* last PHYCFGR mode written (OPMD|OPMDC), 0 = pins */
    uint8_t version;
    bool link_up;
    w5500_event_cb_t evt_cb;
    void *evt_arg;
    struct w5500_dhcp_s *dhcp;
    struct w5500_dns_cache_s *dns_cache;
    void *sntp;
    void *netif_ctx;
    SemaphoreHandle_t dns_lock;
};

typedef struct w5500_dev_s w5500_dev_t;

/* core helpers used by the socket/service layers */
esp_err_t w5500_xfer(w5500_dev_t *d, uint8_t bsb, uint16_t off, bool write, void *data, size_t len);
esp_err_t w5500_rd8(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint8_t *v);
esp_err_t w5500_wr8(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint8_t v);
esp_err_t w5500_rd16(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t *v);
esp_err_t w5500_rd16_stable(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t *v);
esp_err_t w5500_wr16(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t v);
void w5500_post_event(w5500_dev_t *d, w5500_event_t ev, const void *data);
void w5500_sockets_reset_state(w5500_dev_t *d);
void w5500_sockets_link_down(w5500_dev_t *d);
void w5500_net_free(w5500_dev_t *d);

static inline TickType_t w5500_ms_to_ticks(uint32_t ms)
{
    return (ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(ms);
}

/* At least one tick and never shorter than requested: pdMS_TO_TICKS() rounds down, so with the
 * default 100 Hz tick a 1-9 ms request becomes 0 (a busy loop), and a delay also starts part-way
 * through the current tick. */
static inline TickType_t w5500_ticks_min(uint32_t ms)
{
    TickType_t t = (TickType_t)(((uint64_t)ms * configTICK_RATE_HZ + 999) / 1000);
    return t + 1;
}

/* Period rounded up to whole ticks, minimum 1 (for poll/notify timeouts) */
static inline TickType_t w5500_ticks_ceil(uint32_t ms)
{
    TickType_t t = (TickType_t)(((uint64_t)ms * configTICK_RATE_HZ + 999) / 1000);
    return t ? t : 1;
}

esp_err_t w5500_wait_sendok_direct(w5500_dev_t *d, int sn, uint32_t spin_us);
void w5500_settle_tx(w5500_dev_t *d, int sn);
