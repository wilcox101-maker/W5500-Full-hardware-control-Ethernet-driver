/*
 * W5500 native driver - hybrid mode: esp_eth MAC/PHY objects backed by socket 0 (MACRAW) of the
 * native driver, attached to esp_netif/lwIP. Checked against the esp_eth API of ESP-IDF v5.5 and v6.1.1 (same MAC/PHY vtable).
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/cdefs.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_eth_driver.h"
#include "esp_eth_netif_glue.h"
#include "esp_eth_spec.h"
#include "w5500_priv.h"
#include "w5500_socket.h"
#include "w5500_netif.h"

static const char *TAG = "w5500.netif";

#define NETIF_SOCK          0
#define MAX_FRAME           (ETH_MAX_PACKET_SIZE - ETH_CRC_LEN)   /* 1518 */
#define RX_POLL_MS          50

/* ========================================================================= */
/* MAC                                                                       */
/* ========================================================================= */

typedef struct {
    esp_eth_mac_t parent;
    esp_eth_mediator_t *eth;
    w5500_handle_t dev;
    TaskHandle_t rx_task;
    SemaphoreHandle_t rx_done;
    volatile bool rx_exit;
    volatile bool started;
    bool sock_open;
    bool promiscuous;
    bool all_multicast;
} wmac_t;

static void sock0_event(w5500_handle_t h, int sn, uint8_t events, void *arg);

static esp_err_t sock0_open(wmac_t *m)
{
    w5500_sock_opts_t o = {
        .mac_filter = !m->promiscuous,
        .block_multicast = !m->all_multicast && !m->promiscuous,
    };
    int sn = -1;
    ESP_RETURN_ON_ERROR(w5500_sock_open(m->dev, NETIF_SOCK, W5500_SOCK_MACRAW, 0, &o, &sn), TAG, "open MACRAW");
    m->sock_open = true;
    /* closing a socket drops its callback, so register on every open */
    w5500_sock_set_callback(m->dev, NETIF_SOCK, sock0_event, m);
    return ESP_OK;
}

static void sock0_close(wmac_t *m)
{
    if (m->sock_open) {
        w5500_sock_close(m->dev, NETIF_SOCK);
        m->sock_open = false;
    }
}

static esp_err_t sock0_reopen(wmac_t *m)
{
    if (!m->sock_open) {
        return ESP_OK;
    }
    sock0_close(m);
    return sock0_open(m);
}

static void sock0_event(w5500_handle_t h, int sn, uint8_t events, void *arg)
{
    wmac_t *m = arg;
    if ((events & W5500_SOCK_EVT_RECV) && m->rx_task) {
        xTaskNotifyGive(m->rx_task);
    }
}

static void rx_task(void *arg)
{
    wmac_t *m = arg;
    while (!m->rx_exit) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(RX_POLL_MS));
        while (m->started && !m->rx_exit) {
            size_t len = 0;
            if (w5500_peek_len(m->dev, NETIF_SOCK, &len) != ESP_OK || len == 0) {
                break;
            }
            if (len > MAX_FRAME) {
                len = MAX_FRAME;     /* recvfrom drops the excess */
            }
            uint8_t *buf = heap_caps_malloc((len + 3) & ~3u, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            if (!buf) {
                buf = malloc(len);
            }
            size_t got = 0;
            esp_err_t r = buf ? w5500_recvfrom(m->dev, NETIF_SOCK, buf, len, &got, NULL, NULL, W5500_NONBLOCK)
                              : ESP_ERR_NO_MEM;
            if (r == ESP_OK && got) {
                m->eth->stack_input(m->eth, buf, got);   /* stack frees buf */
            } else {
                free(buf);
                if (r == ESP_ERR_NO_MEM) {
                    uint8_t drop[64];
                    w5500_recvfrom(m->dev, NETIF_SOCK, drop, sizeof(drop), &got, NULL, NULL, W5500_NONBLOCK);
                }
                if (r == ESP_ERR_TIMEOUT) {
                    break;
                }
            }
        }
    }
    xSemaphoreGive(m->rx_done);
    vTaskDelete(NULL);
}

static esp_err_t mac_set_mediator(esp_eth_mac_t *mac, esp_eth_mediator_t *eth)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->eth = eth;
    return ESP_OK;
}

static esp_err_t mac_init(esp_eth_mac_t *mac)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    ESP_RETURN_ON_ERROR(m->eth->on_state_changed(m->eth, ETH_STATE_LLINIT, NULL), TAG, "lowlevel init");
    /* claim socket 0 now so the hardware-socket allocator never hands it out */
    esp_err_t ret = sock0_open(m);
    if (ret != ESP_OK) {
        m->eth->on_state_changed(m->eth, ETH_STATE_DEINIT, NULL);
        return ret;
    }
    return ESP_OK;
}

static esp_err_t mac_deinit(esp_eth_mac_t *mac)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->started = false;
    w5500_sock_set_callback(m->dev, NETIF_SOCK, NULL, NULL);
    sock0_close(m);
    m->eth->on_state_changed(m->eth, ETH_STATE_DEINIT, NULL);
    return ESP_OK;
}

static esp_err_t mac_start(esp_eth_mac_t *mac)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->started = true;
    xTaskNotifyGive(m->rx_task);
    return ESP_OK;
}

static esp_err_t mac_stop(esp_eth_mac_t *mac)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->started = false;
    return ESP_OK;
}

static esp_err_t mac_transmit(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    ESP_RETURN_ON_FALSE(length <= MAX_FRAME, ESP_ERR_INVALID_SIZE, TAG, "frame too long");
    return w5500_sendto(m->dev, NETIF_SOCK, buf, length, NULL, 0, 100);
}

static esp_err_t mac_transmit_ctrl_vargs(esp_eth_mac_t *mac, void *ctrl, uint32_t argc, va_list args)
{
    (void)ctrl;
    uint32_t n = argc / 2;           /* (uint8_t *buf, uint32_t len) pairs */
    uint8_t *frame = malloc(MAX_FRAME);
    ESP_RETURN_ON_FALSE(frame, ESP_ERR_NO_MEM, TAG, "no mem");
    uint32_t total = 0;
    esp_err_t ret = ESP_OK;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *b = va_arg(args, uint8_t *);
        uint32_t l = va_arg(args, uint32_t);
        if (total + l > MAX_FRAME) {
            ret = ESP_ERR_INVALID_SIZE;
            break;
        }
        memcpy(frame + total, b, l);
        total += l;
    }
    if (ret == ESP_OK) {
        ret = mac_transmit(mac, frame, total);
    }
    free(frame);
    return ret;
}

static esp_err_t mac_receive(esp_eth_mac_t *mac, uint8_t *buf, uint32_t *length)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    ESP_RETURN_ON_FALSE(buf && length, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    size_t got = 0;
    esp_err_t r = w5500_recvfrom(m->dev, NETIF_SOCK, buf, *length, &got, NULL, NULL, W5500_NONBLOCK);
    *length = got;
    return (r == ESP_ERR_TIMEOUT) ? ESP_OK : r;
}

/* "PHY registers" are W5500 common registers (the internal PHY has no MDIO) */
static esp_err_t mac_read_phy_reg(esp_eth_mac_t *mac, uint32_t phy_addr, uint32_t phy_reg, uint32_t *val)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    ESP_RETURN_ON_FALSE(val && phy_reg <= 0xFFFF, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(w5500_raw_read(m->dev, W5500_BSB_COMMON, (uint16_t)phy_reg, &v, 1), TAG, "read");
    *val = v;
    return ESP_OK;
}

static esp_err_t mac_write_phy_reg(esp_eth_mac_t *mac, uint32_t phy_addr, uint32_t phy_reg, uint32_t val)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    ESP_RETURN_ON_FALSE(phy_reg <= 0xFFFF, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    uint8_t v = (uint8_t)val;
    return w5500_raw_write(m->dev, W5500_BSB_COMMON, (uint16_t)phy_reg, &v, 1);
}

static esp_err_t mac_set_addr(esp_eth_mac_t *mac, uint8_t *addr)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    return w5500_set_mac(m->dev, addr);    /* shared with the hardware stack (SHAR) */
}

static esp_err_t mac_get_addr(esp_eth_mac_t *mac, uint8_t *addr)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    return w5500_get_mac(m->dev, addr);
}

static esp_err_t mac_set_link(esp_eth_mac_t *mac, eth_link_t link)
{
    return link == ETH_LINK_UP ? mac->start(mac) : mac->stop(mac);
}

static esp_err_t mac_set_speed(esp_eth_mac_t *mac, eth_speed_t speed)
{
    return (speed == ETH_SPEED_10M || speed == ETH_SPEED_100M) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t mac_set_duplex(esp_eth_mac_t *mac, eth_duplex_t duplex)
{
    return ESP_OK;
}

static esp_err_t mac_set_promiscuous(esp_eth_mac_t *mac, bool enable)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->promiscuous = enable;
    return sock0_reopen(m);
}

static esp_err_t mac_set_all_multicast(esp_eth_mac_t *mac, bool enable)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->all_multicast = enable;
    return sock0_reopen(m);
}

static esp_err_t mac_add_filter(esp_eth_mac_t *mac, uint8_t *addr)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    /* no per-group hash on the W5500: multicast is all-or-nothing */
    return ((addr[0] & 1) && (m->all_multicast || m->promiscuous)) ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t mac_rm_filter(esp_eth_mac_t *mac, uint8_t *addr)
{
    return (addr[0] & 1) ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t mac_enable_flow_ctrl(esp_eth_mac_t *mac, bool enable)
{
    return enable ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t mac_set_peer_pause(esp_eth_mac_t *mac, uint32_t ability)
{
    return ESP_OK;
}

static esp_err_t mac_del(esp_eth_mac_t *mac)
{
    wmac_t *m = __containerof(mac, wmac_t, parent);
    m->rx_exit = true;
    xTaskNotifyGive(m->rx_task);
    xSemaphoreTake(m->rx_done, portMAX_DELAY);
    vSemaphoreDelete(m->rx_done);
    free(m);
    return ESP_OK;
}

static esp_eth_mac_t *wmac_new(w5500_handle_t dev, const w5500_netif_config_t *cfg)
{
    wmac_t *m = calloc(1, sizeof(*m));
    ESP_RETURN_ON_FALSE(m, NULL, TAG, "no mem");
    m->dev = dev;
    m->promiscuous = cfg->promiscuous;
    m->all_multicast = true;         /* IPv6 ND / mDNS need multicast */
    m->parent.set_mediator = mac_set_mediator;
    m->parent.init = mac_init;
    m->parent.deinit = mac_deinit;
    m->parent.start = mac_start;
    m->parent.stop = mac_stop;
    m->parent.transmit = mac_transmit;
    m->parent.transmit_ctrl_vargs = mac_transmit_ctrl_vargs;
    m->parent.receive = mac_receive;
    m->parent.read_phy_reg = mac_read_phy_reg;
    m->parent.write_phy_reg = mac_write_phy_reg;
    m->parent.set_addr = mac_set_addr;
    m->parent.get_addr = mac_get_addr;
    m->parent.add_mac_filter = mac_add_filter;
    m->parent.rm_mac_filter = mac_rm_filter;
    m->parent.set_speed = mac_set_speed;
    m->parent.set_duplex = mac_set_duplex;
    m->parent.set_link = mac_set_link;
    m->parent.set_promiscuous = mac_set_promiscuous;
    m->parent.set_all_multicast = mac_set_all_multicast;
    m->parent.enable_flow_ctrl = mac_enable_flow_ctrl;
    m->parent.set_peer_pause_ability = mac_set_peer_pause;
    m->parent.del = mac_del;
    m->rx_done = xSemaphoreCreateBinary();
    if (!m->rx_done ||
        xTaskCreate(rx_task, "w5500_lwip_rx", cfg->rx_task_stack ? cfg->rx_task_stack : 4096, m,
                    cfg->rx_task_prio ? cfg->rx_task_prio : 15, &m->rx_task) != pdPASS) {
        if (m->rx_done) {
            vSemaphoreDelete(m->rx_done);
        }
        free(m);
        return NULL;
    }
    return &m->parent;
}

/* ========================================================================= */
/* PHY (thin wrapper over the core PHY API)                                  */
/* ========================================================================= */

typedef struct {
    esp_eth_phy_t parent;
    esp_eth_mediator_t *eth;
    w5500_handle_t dev;
    eth_link_t link;
    eth_speed_t fixed_speed;
    eth_duplex_t fixed_duplex;
    bool autoneg;
    uint32_t addr;
} wphy_t;

static w5500_phy_mode_t fixed_mode(wphy_t *p)
{
    if (p->fixed_speed == ETH_SPEED_100M) {
        return p->fixed_duplex == ETH_DUPLEX_FULL ? W5500_PHY_100_FULL : W5500_PHY_100_HALF;
    }
    return p->fixed_duplex == ETH_DUPLEX_FULL ? W5500_PHY_10_FULL : W5500_PHY_10_HALF;
}

static esp_err_t phy_set_mediator(esp_eth_phy_t *phy, esp_eth_mediator_t *eth)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    p->eth = eth;
    return ESP_OK;
}

static esp_err_t phy_report_link(wphy_t *p, eth_link_t link)
{
    if (p->link == link) {
        return ESP_OK;
    }
    p->link = link;
    return p->eth->on_state_changed(p->eth, ETH_STATE_LINK, (void *)(uintptr_t)link);
}

static esp_err_t phy_get_link(esp_eth_phy_t *phy)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    w5500_phy_status_t st;
    ESP_RETURN_ON_ERROR(w5500_phy_get_status(p->dev, &st), TAG, "PHY status");
    eth_link_t link = st.link_up ? ETH_LINK_UP : ETH_LINK_DOWN;
    if (link == p->link) {
        return ESP_OK;
    }
    if (link == ETH_LINK_UP) {
        eth_speed_t speed = st.speed_100 ? ETH_SPEED_100M : ETH_SPEED_10M;
        eth_duplex_t duplex = st.full_duplex ? ETH_DUPLEX_FULL : ETH_DUPLEX_HALF;
        ESP_RETURN_ON_ERROR(p->eth->on_state_changed(p->eth, ETH_STATE_SPEED, (void *)(uintptr_t)speed), TAG, "speed");
        ESP_RETURN_ON_ERROR(p->eth->on_state_changed(p->eth, ETH_STATE_DUPLEX, (void *)(uintptr_t)duplex), TAG, "duplex");
        ESP_RETURN_ON_ERROR(p->eth->on_state_changed(p->eth, ETH_STATE_PAUSE, (void *)0), TAG, "pause");
    }
    return phy_report_link(p, link);
}

static esp_err_t phy_set_link(esp_eth_phy_t *phy, eth_link_t link)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    return phy_report_link(p, link);
}

static esp_err_t phy_reset(esp_eth_phy_t *phy)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    return w5500_phy_reset(p->dev);
}

static esp_err_t phy_reset_hw(esp_eth_phy_t *phy)
{
    return ESP_OK;                   /* RSTn belongs to the core driver */
}

static esp_err_t phy_init(esp_eth_phy_t *phy)
{
    return ESP_OK;                   /* the core already configured the chip */
}

static esp_err_t phy_deinit(esp_eth_phy_t *phy)
{
    return ESP_OK;                   /* don't power the PHY down: the hardware sockets share it */
}

static esp_err_t phy_autonego_ctrl(esp_eth_phy_t *phy, eth_phy_autoneg_cmd_t cmd, bool *stat)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    ESP_RETURN_ON_FALSE(stat, ESP_ERR_INVALID_ARG, TAG, "NULL stat");
    switch (cmd) {
    case ESP_ETH_PHY_AUTONEGO_G_STAT: {
        w5500_phy_status_t st;
        ESP_RETURN_ON_ERROR(w5500_phy_get_status(p->dev, &st), TAG, "PHY status");
        p->autoneg = st.configured_by_pins || st.mode == W5500_PHY_AUTO || st.mode == W5500_PHY_100_HALF_AUTO;
        break;
    }
    case ESP_ETH_PHY_AUTONEGO_RESTART:
        if (!p->autoneg) {
            break;                   /* nothing to restart */
        }
        /* fall through */
    case ESP_ETH_PHY_AUTONEGO_EN:
        ESP_RETURN_ON_ERROR(w5500_phy_set_mode(p->dev, W5500_PHY_AUTO), TAG, "AN on");
        p->autoneg = true;
        break;
    case ESP_ETH_PHY_AUTONEGO_DIS:
        ESP_RETURN_ON_ERROR(w5500_phy_set_mode(p->dev, fixed_mode(p)), TAG, "AN off");
        p->autoneg = false;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }
    *stat = p->autoneg;
    return ESP_OK;
}

static esp_err_t phy_set_speed(esp_eth_phy_t *phy, eth_speed_t speed)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    ESP_RETURN_ON_FALSE(speed == ETH_SPEED_10M || speed == ETH_SPEED_100M, ESP_ERR_INVALID_ARG, TAG, "speed");
    p->fixed_speed = speed;
    phy_report_link(p, ETH_LINK_DOWN);
    return w5500_phy_set_mode(p->dev, fixed_mode(p));
}

static esp_err_t phy_set_duplex(esp_eth_phy_t *phy, eth_duplex_t duplex)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    p->fixed_duplex = duplex;
    phy_report_link(p, ETH_LINK_DOWN);
    return w5500_phy_set_mode(p->dev, fixed_mode(p));
}

static esp_err_t phy_pwrctl(esp_eth_phy_t *phy, bool enable)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    if (!enable) {
        phy_report_link(p, ETH_LINK_DOWN);
        return w5500_phy_set_mode(p->dev, W5500_PHY_POWER_DOWN);
    }
    return w5500_phy_set_mode(p->dev, p->autoneg ? W5500_PHY_AUTO : fixed_mode(p));
}

static esp_err_t phy_set_addr(esp_eth_phy_t *phy, uint32_t addr)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    p->addr = addr;
    return ESP_OK;
}

static esp_err_t phy_get_addr(esp_eth_phy_t *phy, uint32_t *addr)
{
    wphy_t *p = __containerof(phy, wphy_t, parent);
    *addr = p->addr;
    return ESP_OK;
}

static esp_err_t phy_adv_pause(esp_eth_phy_t *phy, uint32_t ability)
{
    return ability ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t phy_loopback(esp_eth_phy_t *phy, bool enable)
{
    return enable ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

static esp_err_t phy_del(esp_eth_phy_t *phy)
{
    free(__containerof(phy, wphy_t, parent));
    return ESP_OK;
}

static esp_eth_phy_t *wphy_new(w5500_handle_t dev)
{
    wphy_t *p = calloc(1, sizeof(*p));
    ESP_RETURN_ON_FALSE(p, NULL, TAG, "no mem");
    p->dev = dev;
    p->link = ETH_LINK_DOWN;
    p->fixed_speed = ETH_SPEED_100M;
    p->fixed_duplex = ETH_DUPLEX_FULL;
    p->autoneg = true;
    p->addr = 1;
    p->parent.set_mediator = phy_set_mediator;
    p->parent.reset = phy_reset;
    p->parent.reset_hw = phy_reset_hw;
    p->parent.init = phy_init;
    p->parent.deinit = phy_deinit;
    p->parent.autonego_ctrl = phy_autonego_ctrl;
    p->parent.get_link = phy_get_link;
    p->parent.set_link = phy_set_link;
    p->parent.pwrctl = phy_pwrctl;
    p->parent.set_addr = phy_set_addr;
    p->parent.get_addr = phy_get_addr;
    p->parent.advertise_pause_ability = phy_adv_pause;
    p->parent.loopback = phy_loopback;
    p->parent.set_speed = phy_set_speed;
    p->parent.set_duplex = phy_set_duplex;
    p->parent.del = phy_del;
    return &p->parent;
}

/* ========================================================================= */
/* netif                                                                     */
/* ========================================================================= */

typedef struct {
    esp_eth_netif_glue_handle_t glue;
    esp_eth_mac_t *mac;
    esp_eth_phy_t *phy;
} netif_ctx_t;

esp_err_t w5500_netif_new(w5500_handle_t h, const w5500_netif_config_t *cfg,
                          esp_netif_t **out_netif, esp_eth_handle_t *out_eth)
{
    ESP_RETURN_ON_FALSE(h && out_netif && out_eth, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(h->cfg.tx_buf_kb[NETIF_SOCK] >= 2 && h->cfg.rx_buf_kb[NETIF_SOCK] >= 2, ESP_ERR_INVALID_STATE,
                        TAG, "socket 0 needs >= 2 KB TX and RX buffer for full-size frames (4+ KB RX recommended)");
    static const w5500_netif_config_t defaults = {0};
    if (!cfg) {
        cfg = &defaults;
    }
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init");
    esp_err_t r = esp_event_loop_create_default();
    ESP_RETURN_ON_FALSE(r == ESP_OK || r == ESP_ERR_INVALID_STATE, r, TAG, "event loop");

    esp_err_t ret = ESP_OK;
    esp_eth_handle_t eth = NULL;
    esp_netif_t *netif = NULL;
    ESP_RETURN_ON_FALSE(!h->netif_ctx, ESP_ERR_INVALID_STATE, TAG, "hybrid interface already created");
    netif_ctx_t *ctx = calloc(1, sizeof(*ctx));
    ESP_RETURN_ON_FALSE(ctx, ESP_ERR_NO_MEM, TAG, "no mem");
    h->sock[NETIF_SOCK].reserved = true;     /* keep socket 0 out of W5500_SOCK_ANY allocation */
    ctx->mac = wmac_new(h, cfg);
    ctx->phy = wphy_new(h);
    ESP_GOTO_ON_FALSE(ctx->mac && ctx->phy, ESP_ERR_NO_MEM, err, TAG, "MAC/PHY create");

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(ctx->mac, ctx->phy);
    ESP_GOTO_ON_ERROR(esp_eth_driver_install(&eth_cfg, &eth), err, TAG, "driver install");
    uint8_t mac[6];
    w5500_get_mac(h, mac);
    ESP_GOTO_ON_ERROR(esp_eth_ioctl(eth, ETH_CMD_S_MAC_ADDR, mac), err, TAG, "set MAC");

    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
    netif = esp_netif_new(&ncfg);
    ESP_GOTO_ON_FALSE(netif, ESP_FAIL, err, TAG, "esp_netif_new");
    ctx->glue = esp_eth_new_netif_glue(eth);
    ESP_GOTO_ON_FALSE(ctx->glue, ESP_FAIL, err, TAG, "netif glue");
    ESP_GOTO_ON_ERROR(esp_netif_attach(netif, ctx->glue), err, TAG, "attach");
    if (cfg->hostname) {
        ESP_GOTO_ON_ERROR(esp_netif_set_hostname(netif, cfg->hostname), err, TAG, "hostname");
    }
    ESP_GOTO_ON_ERROR(esp_eth_ioctl(eth, ETH_CMD_G_MAC_ADDR, mac), err, TAG, "get MAC");
    ESP_LOGI(TAG, "lwIP interface on W5500 socket 0 (MACRAW), MAC %02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    h->netif_ctx = ctx;
    *out_netif = netif;
    *out_eth = eth;
    return ESP_OK;

err:
    if (ctx->glue) {
        esp_eth_del_netif_glue(ctx->glue);
    }
    if (netif) {
        esp_netif_destroy(netif);
    }
    if (eth) {
        esp_eth_driver_uninstall(eth);
    }
    if (ctx->mac) {
        ctx->mac->del(ctx->mac);
    }
    if (ctx->phy) {
        ctx->phy->del(ctx->phy);
    }
    free(ctx);
    h->sock[NETIF_SOCK].reserved = false;
    return ret;
}

esp_err_t w5500_netif_start(esp_eth_handle_t eth)
{
    return esp_eth_start(eth);
}

esp_err_t w5500_netif_stop(esp_eth_handle_t eth)
{
    return esp_eth_stop(eth);
}

esp_err_t w5500_netif_del(w5500_handle_t h, esp_netif_t *netif, esp_eth_handle_t eth)
{
    ESP_RETURN_ON_FALSE(h && netif && eth && h->netif_ctx, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    netif_ctx_t *ctx = h->netif_ctx;
    esp_eth_stop(eth);                       /* fails harmlessly if already stopped */
    esp_eth_del_netif_glue(ctx->glue);
    esp_netif_destroy(netif);
    ESP_RETURN_ON_ERROR(esp_eth_driver_uninstall(eth), TAG, "uninstall");   /* closes socket 0 */
    ctx->mac->del(ctx->mac);
    ctx->phy->del(ctx->phy);
    free(ctx);
    h->netif_ctx = NULL;
    h->sock[NETIF_SOCK].reserved = false;
    return ESP_OK;
}
