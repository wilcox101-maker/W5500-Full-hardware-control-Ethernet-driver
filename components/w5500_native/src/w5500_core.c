/*
 * W5500 native driver - core: SPI transport, reset/setup, event task, configuration, PHY, PPPoE.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "w5500_priv.h"
#include "w5500_proto.h"
#include "w5500_net.h"
#include "w5500_socket.h"
#include "esp_random.h"

static const char *TAG = "w5500";

#define W5500_LOCK_TIMEOUT_MS       100
#define W5500_POLLING_XFER_MAX      32
#define W5500_XFER_CHUNK            2048      /* keep each DMA transfer well under max_transfer_sz */
#define W5500_RSTN_ASSERT_US        500       /* datasheet minimum */
#define W5500_RSTN_RELEASE_MS       10        /* PLL lock + internal init */
#define W5500_SW_RESET_TIMEOUT_MS   100
#define W5500_PHY_RESET_US          1000

/* ------------------------------------------------------------------------- */
/* SPI transport                                                             */
/* ------------------------------------------------------------------------- */

static esp_err_t xfer_once(w5500_dev_t *d, uint8_t bsb, uint16_t off, bool write, uint8_t *data, size_t len)
{
    spi_transaction_t t = {
        .cmd = off,
        .addr = ((uint32_t)bsb << 3) | (write ? W5500_CTRL_WRITE : W5500_CTRL_READ) | W5500_CTRL_OM_VDM,
        .length = 8 * len,
    };
    if (len <= 4) {
        if (write) {
            t.flags = SPI_TRANS_USE_TXDATA;
            memcpy(t.tx_data, data, len);
        } else {
            t.flags = SPI_TRANS_USE_RXDATA;
        }
    } else if (write) {
        t.tx_buffer = data;
    } else {
        t.rx_buffer = data;
    }
    esp_err_t ret = (len <= W5500_POLLING_XFER_MAX) ? spi_device_polling_transmit(d->spi, &t)
                                                    : spi_device_transmit(d->spi, &t);
    if (ret == ESP_OK && !write && len <= 4) {
        memcpy(data, t.rx_data, len);
    }
    return ret;
}

esp_err_t w5500_xfer(w5500_dev_t *d, uint8_t bsb, uint16_t off, bool write, void *data, size_t len)
{
    uint8_t *p = data;
    if (xSemaphoreTake(d->spi_lock, pdMS_TO_TICKS(W5500_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ESP_OK;
    while (len > 0 && ret == ESP_OK) {
        size_t n = len > W5500_XFER_CHUNK ? W5500_XFER_CHUNK : len;
        ret = xfer_once(d, bsb, off, write, p, n);
        off = (uint16_t)(off + n);   /* socket buffers: the chip masks the offset into the ring */
        p += n;
        len -= n;
    }
    xSemaphoreGive(d->spi_lock);
    return ret;
}

esp_err_t w5500_rd8(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint8_t *v)
{
    return w5500_xfer(d, bsb, off, false, v, 1);
}

esp_err_t w5500_wr8(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint8_t v)
{
    return w5500_xfer(d, bsb, off, true, &v, 1);
}

esp_err_t w5500_rd16(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t *v)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(w5500_xfer(d, bsb, off, false, b, 2), TAG, "rd16");
    *v = ((uint16_t)b[0] << 8) | b[1];
    return ESP_OK;
}

/* Datasheet: read changing 16-bit counters (FSR/RSR) until two reads agree */
esp_err_t w5500_rd16_stable(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t *v)
{
    uint16_t a = 0, b = 0;
    ESP_RETURN_ON_ERROR(w5500_rd16(d, bsb, off, &a), TAG, "rd16s");
    for (int i = 0; i < 8; i++) {
        ESP_RETURN_ON_ERROR(w5500_rd16(d, bsb, off, &b), TAG, "rd16s");
        if (a == b) {
            break;
        }
        a = b;
    }
    *v = b;
    return ESP_OK;
}

esp_err_t w5500_wr16(w5500_dev_t *d, uint8_t bsb, uint16_t off, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    return w5500_xfer(d, bsb, off, true, b, 2);
}

static inline esp_err_t cw(w5500_dev_t *d, uint16_t off, const void *buf, size_t len)
{
    return w5500_xfer(d, W5500_BSB_COMMON, off, true, (void *)buf, len);
}

static inline esp_err_t cr(w5500_dev_t *d, uint16_t off, void *buf, size_t len)
{
    return w5500_xfer(d, W5500_BSB_COMMON, off, false, buf, len);
}

/* ------------------------------------------------------------------------- */
/* Events                                                                    */
/* ------------------------------------------------------------------------- */

void w5500_post_event(w5500_dev_t *d, w5500_event_t ev, const void *data)
{
    w5500_event_cb_t cb = d->evt_cb;
    if (cb) {
        cb(d, ev, data, d->evt_arg);
    }
}

static void IRAM_ATTR w5500_isr(void *arg)
{
    w5500_dev_t *d = arg;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(d->task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void handle_common_ir(w5500_dev_t *d, uint8_t ir)
{
    if (ir & W5500_IR_CONFLICT) {
        ESP_LOGW(TAG, "IP conflict: another host answers ARP for " W5500_IPSTR, W5500_IP2STR(d->ip));
        w5500_post_event(d, W5500_EVT_IP_CONFLICT, NULL);
    }
    if (ir & W5500_IR_UNREACH) {
        w5500_unreach_t u = {0};
        w5500_get_unreachable(d, &u);
        ESP_LOGD(TAG, "ICMP unreachable " W5500_IPSTR ":%u", W5500_IP2STR(u.ip), u.port);
        w5500_post_event(d, W5500_EVT_UNREACHABLE, &u);
    }
}

static void check_link(w5500_dev_t *d)
{
    uint8_t phy = 0;
    if (w5500_rd8(d, W5500_BSB_COMMON, W5500_PHYCFGR, &phy) != ESP_OK) {
        return;
    }
    bool up = phy & W5500_PHY_LNK;
    if (up == d->link_up) {
        return;
    }
    d->link_up = up;
    if (up) {
        xEventGroupSetBits(d->dev_events, W5500_DEVB_LINK);
        ESP_LOGI(TAG, "link up %s %s-duplex", (phy & W5500_PHY_SPD) ? "100M" : "10M",
                 (phy & W5500_PHY_DPX) ? "full" : "half");
        w5500_post_event(d, W5500_EVT_LINK_UP, NULL);
    } else {
        xEventGroupClearBits(d->dev_events, W5500_DEVB_LINK);
        ESP_LOGI(TAG, "link down");
        w5500_sockets_link_down(d);
        w5500_post_event(d, W5500_EVT_LINK_DOWN, NULL);
    }
}

static void w5500_task(void *arg)
{
    w5500_dev_t *d = arg;
    int64_t last_link = 0;
    while (!d->task_exit) {
        ulTaskNotifyTake(pdTRUE, w5500_ticks_ceil(d->cfg.poll_period_ms));
        if (d->task_exit) {
            break;
        }
        /* Drain until both interrupt summaries read zero: INTn is edge-triggered here, so an event
         * that arrives while we're processing would otherwise produce no new edge. */
        for (int pass = 0; pass < 16; pass++) {
            uint8_t sir = 0, ir = 0;
            if (w5500_rd8(d, W5500_BSB_COMMON, W5500_SIR, &sir) != ESP_OK ||
                w5500_rd8(d, W5500_BSB_COMMON, W5500_IR, &ir) != ESP_OK) {
                break;
            }
            ir &= (W5500_IR_CONFLICT | W5500_IR_UNREACH);
            if (sir == 0 && ir == 0) {
                break;
            }
            for (int s = 0; s < W5500_SOCK_NUM; s++) {
                if (!(sir & (1 << s))) {
                    continue;
                }
                uint8_t sn_ir = 0;
                if (w5500_rd8(d, W5500_BSB_SREG(s), W5500_Sn_IR, &sn_ir) == ESP_OK && sn_ir) {
                    w5500_wr8(d, W5500_BSB_SREG(s), W5500_Sn_IR, sn_ir);   /* write-1-to-clear */
                    sn_ir &= W5500_EVB_ALL;
                    xEventGroupSetBits(d->sock[s].events, sn_ir);
                    xEventGroupSetBits(d->dev_events, W5500_DEVB_SOCK(s));
                    w5500_sock_t *so = &d->sock[s];
                    if (so->cb && so->in_use) {
                        so->cb(d, s, sn_ir, so->cb_arg);
                    }
                }
            }
            if (ir) {
                w5500_wr8(d, W5500_BSB_COMMON, W5500_IR, ir);
                handle_common_ir(d, ir);
            }
        }
        int64_t now = esp_timer_get_time();
        if (now - last_link >= (int64_t)d->cfg.link_check_ms * 1000) {
            last_link = now;
            check_link(d);
        }
    }
    xSemaphoreGive(d->task_done);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------- */
/* Reset / setup                                                             */
/* ------------------------------------------------------------------------- */

static void hw_reset(w5500_dev_t *d)
{
    if (d->cfg.rst_gpio < 0) {
        return;
    }
    gpio_reset_pin(d->cfg.rst_gpio);
    gpio_set_direction(d->cfg.rst_gpio, GPIO_MODE_OUTPUT);
    gpio_set_level(d->cfg.rst_gpio, 0);
    esp_rom_delay_us(W5500_RSTN_ASSERT_US);
    gpio_set_level(d->cfg.rst_gpio, 1);
    vTaskDelay(w5500_ticks_min(W5500_RSTN_RELEASE_MS));   /* never shorter than requested */
}

static esp_err_t phy_write_mode(w5500_dev_t *d, uint8_t cfg)
{
    /* writing with RST = 0 holds the PHY in reset; then release (WIZnet ioLibrary sequence) */
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_PHYCFGR, cfg & ~W5500_PHY_RST), TAG, "phy cfg");
    esp_rom_delay_us(W5500_PHY_RESET_US);
    return w5500_wr8(d, W5500_BSB_COMMON, W5500_PHYCFGR, cfg | W5500_PHY_RST);
}

static esp_err_t chip_setup(w5500_dev_t *d)
{
    /* soft reset */
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_MR, W5500_MR_RST), TAG, "MR");
    uint8_t mr = W5500_MR_RST;
    int64_t reset_start = esp_timer_get_time();
    while (mr & W5500_MR_RST) {
        if (esp_timer_get_time() - reset_start > (int64_t)W5500_SW_RESET_TIMEOUT_MS * 1000) {
            break;
        }
        vTaskDelay(1);      /* one tick, whatever CONFIG_FREERTOS_HZ is */
        ESP_RETURN_ON_ERROR(w5500_rd8(d, W5500_BSB_COMMON, W5500_MR, &mr), TAG, "MR");
    }
    ESP_RETURN_ON_FALSE(!(mr & W5500_MR_RST), ESP_ERR_TIMEOUT, TAG, "soft reset timed out");

    ESP_RETURN_ON_ERROR(w5500_rd8(d, W5500_BSB_COMMON, W5500_VERSIONR, &d->version), TAG, "VERSIONR");
    ESP_RETURN_ON_FALSE(d->version == W5500_CHIP_VERSION, ESP_ERR_INVALID_VERSION, TAG,
                        "VERSIONR=0x%02x (expected 0x04): check wiring, CS, SPI mode/clock", d->version);

    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_SREG(s), W5500_Sn_TXBUF_SIZE, d->cfg.tx_buf_kb[s]), TAG, "TXBUF");
        ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_SREG(s), W5500_Sn_RXBUF_SIZE, d->cfg.rx_buf_kb[s]), TAG, "RXBUF");
        ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_SREG(s), W5500_Sn_IMR, W5500_SnIR_ALL), TAG, "Sn_IMR");
        ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_SREG(s), W5500_Sn_IR, 0xFF), TAG, "Sn_IR");
    }
    ESP_RETURN_ON_ERROR(cw(d, W5500_SHAR, d->mac, 6), TAG, "SHAR");
    ESP_RETURN_ON_ERROR(cw(d, W5500_SIPR, d->ip, 4), TAG, "SIPR");
    ESP_RETURN_ON_ERROR(cw(d, W5500_SUBR, d->mask, 4), TAG, "SUBR");
    ESP_RETURN_ON_ERROR(cw(d, W5500_GAR, d->gw, 4), TAG, "GAR");
    ESP_RETURN_ON_ERROR(w5500_wr16(d, W5500_BSB_COMMON, W5500_RTR, d->rtr), TAG, "RTR");
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_RCR, d->rcr), TAG, "RCR");
    ESP_RETURN_ON_ERROR(w5500_wr16(d, W5500_BSB_COMMON, W5500_INTLEVEL, d->intlevel), TAG, "INTLEVEL");
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_MR, d->mr_flags), TAG, "MR flags");
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_IMR,
                                  W5500_IR_CONFLICT | W5500_IR_UNREACH), TAG, "IMR");
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_IR, 0xFF), TAG, "IR");
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_SIMR, 0xFF), TAG, "SIMR");
    if (d->phy_cfg) {
        ESP_RETURN_ON_ERROR(phy_write_mode(d, d->phy_cfg), TAG, "PHY mode");
    }
    return ESP_OK;
}

static bool buf_layout_ok(const uint8_t kb[W5500_SOCK_NUM])
{
    return w5500_proto_buf_layout_ok(kb);
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

static void dev_free(w5500_dev_t *d)
{
    if (d->isr_added) {
        gpio_isr_handler_remove(d->cfg.int_gpio);
        gpio_reset_pin(d->cfg.int_gpio);
    }
    if (d->bus_acquired) {
        spi_device_release_bus(d->spi);
    }
    if (d->spi) {
        spi_bus_remove_device(d->spi);
    }
    if (d->bus_inited) {
        spi_bus_free(d->cfg.spi_host);
    }
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        if (d->sock[s].lock) {
            vSemaphoreDelete(d->sock[s].lock);
        }
        if (d->sock[s].events) {
            vEventGroupDelete(d->sock[s].events);
        }
    }
    if (d->spi_lock) {
        vSemaphoreDelete(d->spi_lock);
    }
    if (d->alloc_lock) {
        vSemaphoreDelete(d->alloc_lock);
    }
    if (d->dev_events) {
        vEventGroupDelete(d->dev_events);
    }
    if (d->task_done) {
        vSemaphoreDelete(d->task_done);
    }
    if (d->dns_lock) {
        vSemaphoreDelete(d->dns_lock);
    }
    free(d);
}

esp_err_t w5500_new(const w5500_config_t *config, w5500_handle_t *out)
{
    ESP_RETURN_ON_FALSE(config && out, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(config->cs_gpio >= 0, ESP_ERR_INVALID_ARG, TAG, "cs_gpio required");
    ESP_RETURN_ON_FALSE(config->clock_hz > 0 && config->clock_hz <= 80 * 1000 * 1000, ESP_ERR_INVALID_ARG,
                        TAG, "SPI clock must be 1 Hz..80 MHz");
    ESP_RETURN_ON_FALSE(config->spi_mode == 0 || config->spi_mode == 3, ESP_ERR_INVALID_ARG, TAG,
                        "W5500 supports SPI mode 0 or 3");
    ESP_RETURN_ON_FALSE(buf_layout_ok(config->tx_buf_kb) && buf_layout_ok(config->rx_buf_kb), ESP_ERR_INVALID_ARG,
                        TAG, "buffer sizes must be 0/1/2/4/8/16 KB and total <= 16 KB per direction");

    esp_err_t ret = ESP_OK;
    w5500_dev_t *d = calloc(1, sizeof(*d));
    ESP_RETURN_ON_FALSE(d, ESP_ERR_NO_MEM, TAG, "no mem");
    d->cfg = *config;
    if (d->cfg.poll_period_ms == 0) {
        d->cfg.poll_period_ms = (d->cfg.int_gpio >= 0) ? 100 : 10;
    }
    if (d->cfg.link_check_ms == 0) {
        d->cfg.link_check_ms = 250;
    }
    d->rtr = 2000;
    d->rcr = 8;
    d->next_port = 49152 + (esp_random() % 8192);

    d->spi_lock = xSemaphoreCreateMutex();
    d->alloc_lock = xSemaphoreCreateMutex();
    d->dev_events = xEventGroupCreate();
    d->task_done = xSemaphoreCreateBinary();
    d->dns_lock = xSemaphoreCreateMutex();
    ESP_GOTO_ON_FALSE(d->spi_lock && d->alloc_lock && d->dev_events && d->task_done && d->dns_lock,
                      ESP_ERR_NO_MEM, err, TAG, "no mem");
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        d->sock[s].lock = xSemaphoreCreateMutex();
        d->sock[s].events = xEventGroupCreate();
        ESP_GOTO_ON_FALSE(d->sock[s].lock && d->sock[s].events, ESP_ERR_NO_MEM, err, TAG, "no mem");
    }

    if (config->mac) {
        memcpy(d->mac, config->mac, 6);
    } else {
        ESP_GOTO_ON_ERROR(esp_read_mac(d->mac, ESP_MAC_ETH), err, TAG, "read eFuse MAC");
    }

    if (config->init_spi_bus) {
        spi_bus_config_t bus = {
            .mosi_io_num = config->mosi_gpio,
            .miso_io_num = config->miso_gpio,
            .sclk_io_num = config->sclk_gpio,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = W5500_XFER_CHUNK + 16,
        };
        ESP_GOTO_ON_ERROR(spi_bus_initialize(config->spi_host, &bus, SPI_DMA_CH_AUTO), err, TAG, "SPI bus init");
        d->bus_inited = true;
    }
    /* W5500 frame: 16-bit offset (SPI "command" phase), 8-bit control (SPI "address" phase), data */
    spi_device_interface_config_t dev = {
        .command_bits = 16,
        .address_bits = 8,
        .mode = config->spi_mode,
        .clock_speed_hz = config->clock_hz,
        .spics_io_num = config->cs_gpio,
        .queue_size = 4,
    };
    ESP_GOTO_ON_ERROR(spi_bus_add_device(config->spi_host, &dev, &d->spi), err, TAG, "SPI add device");
    if (config->exclusive_bus) {
        ESP_GOTO_ON_ERROR(spi_device_acquire_bus(d->spi, portMAX_DELAY), err, TAG, "acquire bus");
        d->bus_acquired = true;
    }

    hw_reset(d);
    ESP_GOTO_ON_ERROR(chip_setup(d), err, TAG, "chip setup");
    check_link(d);          /* initial link state, before any socket call relies on it */

    ESP_GOTO_ON_FALSE(xTaskCreate(w5500_task, "w5500", d->cfg.task_stack ? d->cfg.task_stack : 4096, d,
                                  d->cfg.task_prio ? d->cfg.task_prio : 12, &d->task) == pdPASS,
                      ESP_ERR_NO_MEM, err, TAG, "task create");

    if (config->int_gpio >= 0) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << config->int_gpio,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        ESP_GOTO_ON_ERROR(gpio_config(&io), err_task, TAG, "INT gpio");
        esp_err_t r = gpio_install_isr_service(0);
        ESP_GOTO_ON_FALSE(r == ESP_OK || r == ESP_ERR_INVALID_STATE, r, err_task, TAG, "ISR service");
        ESP_GOTO_ON_ERROR(gpio_isr_handler_add(config->int_gpio, w5500_isr, d), err_task, TAG, "ISR add");
        d->isr_added = true;
    }

    ESP_LOGI(TAG, "W5500 v0x%02x  MAC %02x:%02x:%02x:%02x:%02x:%02x  SPI %d Hz mode %u  %s",
             d->version, d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5],
             config->clock_hz, config->spi_mode, config->int_gpio >= 0 ? "INTn" : "polled");
    *out = d;
    return ESP_OK;

err_task:
    d->task_exit = true;
    xTaskNotifyGive(d->task);
    xSemaphoreTake(d->task_done, portMAX_DELAY);
err:
    dev_free(d);
    return ret;
}

esp_err_t w5500_del(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    w5500_net_free(h);      /* stops DHCP and SNTP, frees the DNS cache */
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        if (h->sock[s].in_use) {
            w5500_wr8(h, W5500_BSB_SREG(s), W5500_Sn_CR, W5500_SnCR_CLOSE);
        }
    }
    h->task_exit = true;
    xTaskNotifyGive(h->task);
    xSemaphoreTake(h->task_done, portMAX_DELAY);
    dev_free(h);
    return ESP_OK;
}

void w5500_sockets_link_down(w5500_dev_t *d)
{
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        w5500_sock_t *so = &d->sock[s];
        if (!so->in_use) {
            continue;
        }
        xEventGroupSetBits(so->events, W5500_EVB_LINKDOWN);
        xEventGroupSetBits(d->dev_events, W5500_DEVB_SOCK(s));
        if (so->cb) {
            so->cb(d, s, W5500_EVB_LINKDOWN, so->cb_arg);
        }
    }
}

void w5500_sockets_reset_state(w5500_dev_t *d)
{
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        d->sock[s].in_use = false;
        d->sock[s].sending = false;
        /* wake any waiter: it will see the socket closed */
        xEventGroupSetBits(d->sock[s].events, W5500_EVB_DISCON | W5500_EVB_TIMEOUT);
    }
}

esp_err_t w5500_soft_reset(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    w5500_sockets_reset_state(h);
    ESP_RETURN_ON_ERROR(chip_setup(h), TAG, "chip setup");
    h->link_up = false;
    xEventGroupClearBits(h->dev_events, W5500_DEVB_LINK);
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

esp_err_t w5500_set_mac(w5500_handle_t h, const uint8_t mac[6])
{
    ESP_RETURN_ON_FALSE(h && mac, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(!(mac[0] & 0x01), ESP_ERR_INVALID_ARG, TAG, "multicast MAC not allowed");
    ESP_RETURN_ON_ERROR(cw(h, W5500_SHAR, mac, 6), TAG, "SHAR");
    memcpy(h->mac, mac, 6);
    return ESP_OK;
}

esp_err_t w5500_get_mac(w5500_handle_t h, uint8_t mac[6])
{
    ESP_RETURN_ON_FALSE(h && mac, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    memcpy(mac, h->mac, 6);
    return ESP_OK;
}

esp_err_t w5500_set_ip(w5500_handle_t h, const uint8_t ip[4], const uint8_t netmask[4], const uint8_t gw[4])
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    if (ip) {
        ESP_RETURN_ON_ERROR(cw(h, W5500_SIPR, ip, 4), TAG, "SIPR");
        memcpy(h->ip, ip, 4);
    }
    if (netmask) {
        ESP_RETURN_ON_ERROR(cw(h, W5500_SUBR, netmask, 4), TAG, "SUBR");
        memcpy(h->mask, netmask, 4);
    }
    if (gw) {
        ESP_RETURN_ON_ERROR(cw(h, W5500_GAR, gw, 4), TAG, "GAR");
        memcpy(h->gw, gw, 4);
    }
    return ESP_OK;
}

esp_err_t w5500_get_ip(w5500_handle_t h, uint8_t ip[4], uint8_t netmask[4], uint8_t gw[4])
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    if (ip) {
        memcpy(ip, h->ip, 4);
    }
    if (netmask) {
        memcpy(netmask, h->mask, 4);
    }
    if (gw) {
        memcpy(gw, h->gw, 4);
    }
    return ESP_OK;
}

esp_err_t w5500_set_dns(w5500_handle_t h, const uint8_t primary[4], const uint8_t secondary[4])
{
    ESP_RETURN_ON_FALSE(h && primary, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    memcpy(h->dns, primary, 4);
    if (secondary) {
        memcpy(h->dns2, secondary, 4);
    } else {
        memset(h->dns2, 0, 4);
    }
    return ESP_OK;
}

esp_err_t w5500_get_dns(w5500_handle_t h, uint8_t primary[4], uint8_t secondary[4])
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    if (primary) {
        memcpy(primary, h->dns, 4);
    }
    if (secondary) {
        memcpy(secondary, h->dns2, 4);
    }
    return ESP_OK;
}

esp_err_t w5500_set_retry(w5500_handle_t h, uint16_t rtr_100us, uint8_t rcr)
{
    ESP_RETURN_ON_FALSE(h && rtr_100us, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_ERROR(w5500_wr16(h, W5500_BSB_COMMON, W5500_RTR, rtr_100us), TAG, "RTR");
    ESP_RETURN_ON_ERROR(w5500_wr8(h, W5500_BSB_COMMON, W5500_RCR, rcr), TAG, "RCR");
    h->rtr = rtr_100us;
    h->rcr = rcr;
    return ESP_OK;
}

static esp_err_t set_mr_flag(w5500_dev_t *d, uint8_t flag, bool on)
{
    uint8_t v = on ? (d->mr_flags | flag) : (d->mr_flags & ~flag);
    ESP_RETURN_ON_ERROR(w5500_wr8(d, W5500_BSB_COMMON, W5500_MR, v), TAG, "MR");
    d->mr_flags = v;
    return ESP_OK;
}

esp_err_t w5500_set_ping_block(w5500_handle_t h, bool block)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    return set_mr_flag(h, W5500_MR_PB, block);
}

esp_err_t w5500_set_force_arp(w5500_handle_t h, bool force)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    return set_mr_flag(h, W5500_MR_FARP, force);
}

esp_err_t w5500_set_int_level(w5500_handle_t h, uint16_t level)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    ESP_RETURN_ON_ERROR(w5500_wr16(h, W5500_BSB_COMMON, W5500_INTLEVEL, level), TAG, "INTLEVEL");
    h->intlevel = level;
    return ESP_OK;
}

esp_err_t w5500_set_event_cb(w5500_handle_t h, w5500_event_cb_t cb, void *arg)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    h->evt_arg = arg;
    h->evt_cb = cb;
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* PHY                                                                       */
/* ------------------------------------------------------------------------- */

esp_err_t w5500_phy_set_mode(w5500_handle_t h, w5500_phy_mode_t mode)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    ESP_RETURN_ON_FALSE(mode <= W5500_PHY_AUTO && mode != 5, ESP_ERR_INVALID_ARG, TAG, "invalid PHY mode");
    uint8_t cfg = W5500_PHY_OPMD | (uint8_t)(mode << W5500_PHY_OPMDC_SHIFT);
    ESP_RETURN_ON_ERROR(phy_write_mode(h, cfg), TAG, "PHY mode");
    h->phy_cfg = cfg;
    return ESP_OK;
}

esp_err_t w5500_phy_use_pins(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    ESP_RETURN_ON_ERROR(phy_write_mode(h, 0), TAG, "PHY pins");
    h->phy_cfg = 0;
    return ESP_OK;
}

esp_err_t w5500_phy_reset(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    uint8_t cfg = 0;
    ESP_RETURN_ON_ERROR(w5500_rd8(h, W5500_BSB_COMMON, W5500_PHYCFGR, &cfg), TAG, "PHYCFGR");
    return phy_write_mode(h, cfg & (W5500_PHY_OPMD | W5500_PHY_OPMDC_MASK));
}

esp_err_t w5500_phy_get_status(w5500_handle_t h, w5500_phy_status_t *st)
{
    ESP_RETURN_ON_FALSE(h && st, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    uint8_t cfg = 0;
    ESP_RETURN_ON_ERROR(w5500_rd8(h, W5500_BSB_COMMON, W5500_PHYCFGR, &cfg), TAG, "PHYCFGR");
    st->link_up = cfg & W5500_PHY_LNK;
    st->speed_100 = cfg & W5500_PHY_SPD;
    st->full_duplex = cfg & W5500_PHY_DPX;
    st->configured_by_pins = !(cfg & W5500_PHY_OPMD);
    st->mode = (w5500_phy_mode_t)((cfg & W5500_PHY_OPMDC_MASK) >> W5500_PHY_OPMDC_SHIFT);
    return ESP_OK;
}

esp_err_t w5500_wait_link(w5500_handle_t h, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    EventBits_t b = xEventGroupWaitBits(h->dev_events, W5500_DEVB_LINK, pdFALSE, pdTRUE, w5500_ms_to_ticks(timeout_ms));
    return (b & W5500_DEVB_LINK) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* ------------------------------------------------------------------------- */
/* Raw access & diagnostics                                                  */
/* ------------------------------------------------------------------------- */

esp_err_t w5500_raw_read(w5500_handle_t h, uint8_t bsb, uint16_t offset, void *buf, size_t len)
{
    ESP_RETURN_ON_FALSE(h && buf && len && bsb <= 0x1F, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    return w5500_xfer(h, bsb, offset, false, buf, len);
}

esp_err_t w5500_raw_write(w5500_handle_t h, uint8_t bsb, uint16_t offset, const void *buf, size_t len)
{
    ESP_RETURN_ON_FALSE(h && buf && len && bsb <= 0x1F, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    return w5500_xfer(h, bsb, offset, true, (void *)buf, len);
}

esp_err_t w5500_dump_regs(w5500_handle_t h)
{
    ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    uint8_t common[W5500_COMMON_LEN];
    uint8_t sreg[W5500_SREG_LEN];
    ESP_RETURN_ON_ERROR(cr(h, 0, common, sizeof(common)), TAG, "common");
    ESP_LOGI(TAG, "common registers 0x0000-0x%04x:", W5500_COMMON_LEN - 1);
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, common, sizeof(common), ESP_LOG_INFO);
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        ESP_RETURN_ON_ERROR(w5500_xfer(h, W5500_BSB_SREG(s), 0, false, sreg, sizeof(sreg)), TAG, "sreg");
        ESP_LOGI(TAG, "socket %d (%s):", s, w5500_sock_status_str(sreg[W5500_Sn_SR]));
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, sreg, sizeof(sreg), ESP_LOG_INFO);
    }
    return ESP_OK;
}

uint8_t w5500_get_version(w5500_handle_t h)
{
    return h ? h->version : 0;
}

esp_err_t w5500_get_unreachable(w5500_handle_t h, w5500_unreach_t *out)
{
    ESP_RETURN_ON_FALSE(h && out, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_ERROR(cr(h, W5500_UIPR, out->ip, 4), TAG, "UIPR");
    return w5500_rd16(h, W5500_BSB_COMMON, W5500_UPORTR, &out->port);
}

esp_err_t w5500_ip_from_str(const char *str, uint8_t ip[4])
{
    return w5500_proto_ip_from_str(str, ip) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

/* ------------------------------------------------------------------------- */
/* Socket buffer layout                                                      */
/* ------------------------------------------------------------------------- */

_Static_assert(W5500_SOCK_NUM == W5500_PROTO_SOCK_NUM, "socket count");

esp_err_t w5500_buf_preset(w5500_buf_preset_t preset, uint8_t tx_kb[W5500_SOCK_NUM], uint8_t rx_kb[W5500_SOCK_NUM])
{
    ESP_RETURN_ON_FALSE(w5500_proto_buf_preset((int)preset, tx_kb, rx_kb), ESP_ERR_INVALID_ARG, TAG,
                        "unknown preset %d", (int)preset);
    return ESP_OK;
}

esp_err_t w5500_get_buffers(w5500_handle_t h, uint8_t tx_kb[W5500_SOCK_NUM], uint8_t rx_kb[W5500_SOCK_NUM])
{
    ESP_RETURN_ON_FALSE(h && tx_kb && rx_kb, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    memcpy(tx_kb, h->cfg.tx_buf_kb, W5500_SOCK_NUM);
    memcpy(rx_kb, h->cfg.rx_buf_kb, W5500_SOCK_NUM);
    return ESP_OK;
}

/* Like WIZnet's ioLibrary (wizchip_init: sizes are set after a S/W reset, so with every socket closed),
 * the layout is only changed with all sockets closed: the chip allocates sequentially from socket 0
 * (datasheet 3.3, 4.2), so resizing one socket moves every later socket's window. */
esp_err_t w5500_set_buffers(w5500_handle_t h, const uint8_t tx_kb[W5500_SOCK_NUM], const uint8_t rx_kb[W5500_SOCK_NUM])
{
    ESP_RETURN_ON_FALSE(h && tx_kb && rx_kb, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(buf_layout_ok(tx_kb) && buf_layout_ok(rx_kb), ESP_ERR_INVALID_ARG, TAG,
                        "buffer sizes must be 0/1/2/4/8/16 KB, total <= 16 KB per direction");
    ESP_RETURN_ON_FALSE(!h->netif_ctx || (tx_kb[0] >= 2 && rx_kb[0] >= 2), ESP_ERR_INVALID_ARG, TAG,
                        "hybrid interface needs >= 2 KB each way on socket 0");

    esp_err_t ret = ESP_OK;
    xSemaphoreTake(h->alloc_lock, portMAX_DELAY);    /* no socket can be opened meanwhile */
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        if (h->sock[s].in_use) {
            ESP_LOGE(TAG, "set_buffers: socket %d is open", s);
            ret = ESP_ERR_INVALID_STATE;
            goto out;
        }
        uint8_t sr = 0xFF;
        ret = w5500_rd8(h, W5500_BSB_SREG(s), W5500_Sn_SR, &sr);
        if (ret != ESP_OK) {
            goto out;
        }
        if (sr != W5500_SR_CLOSED) {                 /* chip disagrees with our bookkeeping: refuse */
            ESP_LOGE(TAG, "set_buffers: socket %d Sn_SR=0x%02x, not CLOSED", s, sr);
            ret = ESP_ERR_INVALID_STATE;
            goto out;
        }
    }
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        ret = w5500_wr8(h, W5500_BSB_SREG(s), W5500_Sn_TXBUF_SIZE, tx_kb[s]);
        if (ret == ESP_OK) {
            ret = w5500_wr8(h, W5500_BSB_SREG(s), W5500_Sn_RXBUF_SIZE, rx_kb[s]);
        }
        if (ret != ESP_OK) {
            goto out;
        }
    }
    memcpy(h->cfg.tx_buf_kb, tx_kb, W5500_SOCK_NUM);
    memcpy(h->cfg.rx_buf_kb, rx_kb, W5500_SOCK_NUM);
    ESP_LOGI(TAG, "buffers TX %u/%u/%u/%u/%u/%u/%u/%u RX %u/%u/%u/%u/%u/%u/%u/%u KB", tx_kb[0], tx_kb[1], tx_kb[2],
             tx_kb[3], tx_kb[4], tx_kb[5], tx_kb[6], tx_kb[7], rx_kb[0], rx_kb[1], rx_kb[2], rx_kb[3], rx_kb[4],
             rx_kb[5], rx_kb[6], rx_kb[7]);
out:
    xSemaphoreGive(h->alloc_lock);
    return ret;
}
