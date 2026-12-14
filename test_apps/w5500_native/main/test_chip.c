/*
 * W5500 on-target tests that need only the module (no network): chip, SPI, PHY, sockets.
 * Source basis: W5500 datasheet v1.1.0 (DS) - VERSIONR 4.1 p.43, MR.RST 4.1 p.32,
 * reset timing 5.5.1 p.60, Sn_TX/RXBUF_SIZE 4.2 pp.52-53, PHYCFGR 4.1 pp.42-43.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "unity.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "w5500.h"
#include "w5500_socket.h"
#include "test_common.h"

static w5500_handle_t open_dev(const w5500_config_t *cfg)
{
    w5500_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_new(cfg, &h));
    TEST_ASSERT_NOT_NULL(h);
    return h;
}

/* ---------------- [chip] ---------------- */

TEST_CASE("VERSIONR reads 0x04", "[chip]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    uint8_t v = 0;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_VERSIONR, &v, 1));
    TEST_ASSERT_EQUAL_HEX8(0x04, v);
    TEST_ASSERT_EQUAL_HEX8(0x04, w5500_get_version(h));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

TEST_CASE("soft reset: MR.RST self-clears and the MAC is restored", "[chip]")
{
    w5500_config_t cfg = test_w5500_config();
    const uint8_t mac[6] = {0x02, 0x00, 0x00, 0x55, 0x00, 0x01};   /* locally administered */
    w5500_handle_t h = open_dev(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_set_mac(h, mac));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_soft_reset(h));

    uint8_t mr = 0xFF, shar[6] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_MR, &mr, 1));
    TEST_ASSERT_EQUAL_HEX8(0, mr & 0x80);                            /* DS p.32: cleared after S/W reset */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_SHAR, shar, 6));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(mac, shar, 6);
    TEST_ASSERT_EQUAL_HEX8(0x04, w5500_get_version(h));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

TEST_CASE("hardware reset: chip silent while RSTn is low, registers at reset values after", "[chip]")
{
#if !TEST_HAS_RST
    TEST_IGNORE_MESSAGE("RST not wired (CONFIG_TEST_W5500_RST_GPIO = -1)");
#else
    w5500_config_t cfg = test_w5500_config();
    const uint8_t mac[6] = {0x02, 0xDE, 0xAD, 0xBE, 0xEF, 0x01};
    w5500_handle_t h = open_dev(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_set_mac(h, mac));

    /* Drive RSTn ourselves (the driver configured it as an output). DS 5.5.1: hold low >= 500 us (TRC);
     * PLL locks <= 1 ms after release (TPL). In reset the chip does not drive valid data. */
    gpio_set_level(CONFIG_TEST_W5500_RST_GPIO, 0);
    esp_rom_delay_us(1000);
    uint8_t v = 0;
    w5500_raw_read(h, T_BSB_COMMON, T_VERSIONR, &v, 1);
    printf("VERSIONR while RSTn low: 0x%02x\n", v);
    TEST_ASSERT_NOT_EQUAL(0x04, v);
    gpio_set_level(CONFIG_TEST_W5500_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t shar[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t zero[6] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_VERSIONR, &v, 1));
    TEST_ASSERT_EQUAL_HEX8(0x04, v);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_SHAR, shar, 6));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(zero, shar, 6);                     /* SHAR resets to 0 (DS 4.1) */

    TEST_ASSERT_EQUAL(ESP_OK, w5500_soft_reset(h));                  /* driver restores its setup */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_SHAR, shar, 6));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(mac, shar, 6);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
#endif
}

TEST_CASE("new/delete x10: no heap leak", "[chip]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);                               /* first run allocates lazy statics */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
    vTaskDelay(pdMS_TO_TICKS(50));
    size_t before = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    for (int i = 0; i < 10; i++) {
        h = open_dev(&cfg);
        TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
    }
    vTaskDelay(pdMS_TO_TICKS(50));                                   /* let deleted tasks be reaped */
    size_t after = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    printf("heap before %u after %u\n", (unsigned)before, (unsigned)after);
    TEST_ASSERT_INT_WITHIN(256, before, after);
}

/* ---------------- [spi] ---------------- */

TEST_CASE("SPI integrity: random 2 KB patterns through socket 7 TX memory", "[spi]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    const size_t n = 2048;                                           /* socket 7 has 2 KB by default */
    uint8_t *wr = heap_caps_malloc(n, MALLOC_CAP_DMA);
    uint8_t *rd = heap_caps_malloc(n, MALLOC_CAP_DMA);
    TEST_ASSERT_NOT_NULL(wr);
    TEST_ASSERT_NOT_NULL(rd);

    unsigned errors = 0;
    int64_t t0 = esp_timer_get_time();
    for (int r = 0; r < CONFIG_TEST_W5500_SPI_STRESS_ROUNDS; r++) {
        esp_fill_random(wr, n);
        TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_write(h, T_BSB_TXBUF(7), 0, wr, n));
        memset(rd, 0, n);
        TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_TXBUF(7), 0, rd, n));
        if (memcmp(wr, rd, n) != 0) {
            errors++;
        }
    }
    int64_t us = esp_timer_get_time() - t0;
    double kbps = (double)CONFIG_TEST_W5500_SPI_STRESS_ROUNDS * 2 * n * 8 / (double)us * 1000.0;
    printf("SPI %d MHz: %d rounds, %u mismatches, %.0f kbit/s effective (write+read)\n",
           CONFIG_TEST_W5500_SPI_CLOCK_MHZ, CONFIG_TEST_W5500_SPI_STRESS_ROUNDS, errors, kbps);
    free(wr);
    free(rd);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
    TEST_ASSERT_EQUAL_UINT(0, errors);
}

/* ---------------- [sock] buffer layout and allocation ---------------- */

static void check_layout(w5500_handle_t h, const uint8_t tx[8], const uint8_t rx[8])
{
    for (int s = 0; s < W5500_SOCK_NUM; s++) {
        uint8_t t = 0xFF, r = 0xFF;
        TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_SREG(s), T_Sn_TXBUF_SIZE, &t, 1));
        TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_SREG(s), T_Sn_RXBUF_SIZE, &r, 1));
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(tx[s], t, "Sn_TXBUF_SIZE");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(rx[s], r, "Sn_RXBUF_SIZE");
    }
}

TEST_CASE("buffer layout: default 2 KB x 8 and an uneven split read back", "[sock]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    const uint8_t def[8] = {2, 2, 2, 2, 2, 2, 2, 2};                /* DS pp.52-53 reset value */
    check_layout(h, def, def);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));

    const uint8_t tx[8] = {8, 2, 1, 1, 1, 1, 1, 1};                 /* sums to 16 */
    const uint8_t rx[8] = {4, 4, 2, 2, 1, 1, 1, 1};
    memcpy(cfg.tx_buf_kb, tx, 8);
    memcpy(cfg.rx_buf_kb, rx, 8);
    h = open_dev(&cfg);
    check_layout(h, tx, rx);
    /* Sn_TX_FSR is checked only on an open socket: the datasheet does not define it for a closed one */
    int sn0 = -1;
    w5500_sock_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, 0, W5500_SOCK_UDP, 40700, NULL, &sn0));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_get_info(h, 0, &info));
    TEST_ASSERT_EQUAL_UINT8(8, info.tx_kb);
    TEST_ASSERT_EQUAL_UINT16(8 * 1024, info.tx_free);                /* open, nothing queued: all free */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, sn0));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

TEST_CASE("buffer layout: invalid sizes and >16 KB totals are rejected", "[sock]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = NULL;
    cfg.tx_buf_kb[0] = 3;                                            /* not 0/1/2/4/8/16 */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, w5500_new(&cfg, &h));
    cfg = test_w5500_config();
    cfg.rx_buf_kb[0] = 4;                                            /* 4 + 7 x 2 = 18 KB > 16 (DS p.52) */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, w5500_new(&cfg, &h));
    TEST_ASSERT_NULL(h);
}

TEST_CASE("sockets: all 8 open as UDP, a 9th is refused, 0 KB sockets are skipped", "[sock]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    int sn[W5500_SOCK_NUM];
    for (int i = 0; i < W5500_SOCK_NUM; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40000 + i, NULL, &sn[i]));
    }
    int extra = -1;
    TEST_ASSERT_NOT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40100, NULL, &extra));
    for (int i = 0; i < W5500_SOCK_NUM; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, sn[i]));
    }
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));

    const uint8_t kb[8] = {4, 4, 4, 4, 0, 0, 0, 0};
    memcpy(cfg.tx_buf_kb, kb, 8);
    memcpy(cfg.rx_buf_kb, kb, 8);
    h = open_dev(&cfg);
    int got[4];
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40200 + i, NULL, &got[i]));
        TEST_ASSERT_LESS_THAN_INT(4, got[i]);
    }
    TEST_ASSERT_NOT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40300, NULL, &extra));
    for (int i = 0; i < 4; i++) {
        w5500_sock_close(h, got[i]);
    }
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

TEST_CASE("buffer layout: runtime re-split with sockets closed, refused while one is open", "[sock]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    uint8_t tx[8], rx[8], gtx[8], grx[8];

    /* Re-split to the single-stream preset: registers and the driver's view both change (DS 4.2 pp.52-53) */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_buf_preset(W5500_BUF_SINGLE_STREAM, tx, rx));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_set_buffers(h, tx, rx));
    check_layout(h, tx, rx);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_get_buffers(h, gtx, grx));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(tx, gtx, 8);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(rx, grx, 8);
    w5500_sock_info_t info;
    int s0 = -1;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, 0, W5500_SOCK_UDP, 40602, NULL, &s0));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_get_info(h, 0, &info));
    TEST_ASSERT_EQUAL_UINT16(8 * 1024, info.tx_free);                /* open socket 0: the new 8 KB window */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, s0));

    /* An open socket blocks a re-split (allocation is sequential from socket 0, DS 3.3 p.31) */
    int sn = -1;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40600, NULL, &sn));
    uint8_t btx[8], brx[8];
    TEST_ASSERT_EQUAL(ESP_OK, w5500_buf_preset(W5500_BUF_BALANCED, btx, brx));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, w5500_set_buffers(h, btx, brx));
    check_layout(h, tx, rx);                                         /* unchanged */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, sn));

    /* Invalid layout refused without touching the chip */
    const uint8_t over[8] = {16, 1, 0, 0, 0, 0, 0, 0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, w5500_set_buffers(h, over, over));
    check_layout(h, tx, rx);

    /* Back to the reset layout, and a socket still works afterwards */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_set_buffers(h, btx, brx));
    check_layout(h, btx, brx);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40601, NULL, &sn));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_get_info(h, sn, &info));
    TEST_ASSERT_EQUAL_UINT16(2 * 1024, info.tx_free);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, sn));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

/* ---------------- [phy] ---------------- */

TEST_CASE("PHY: PHYCFGR matches the status API; power-down and back", "[phy]")
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = open_dev(&cfg);
    uint8_t p = 0;
    w5500_phy_status_t st;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_PHYCFGR, &p, 1));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_phy_get_status(h, &st));
    TEST_ASSERT_EQUAL(!!(p & 0x01), st.link_up);                     /* LNK, DS p.43 */
    TEST_ASSERT_TRUE(p & 0x80);                                      /* RST bit idles at 1 */
    printf("PHYCFGR 0x%02x: link %d, %s, %s\n", p, st.link_up, st.speed_100 ? "100M" : "10M",
           st.full_duplex ? "FD" : "HD");

    TEST_ASSERT_EQUAL(ESP_OK, w5500_phy_set_mode(h, W5500_PHY_POWER_DOWN));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_PHYCFGR, &p, 1));
    TEST_ASSERT_EQUAL_HEX8(0x70, p & 0x78);                          /* OPMD=1, OPMDC=110 */
    TEST_ASSERT_EQUAL(0, p & 0x01);                                  /* no link while powered down */

    TEST_ASSERT_EQUAL(ESP_OK, w5500_phy_set_mode(h, W5500_PHY_AUTO));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_raw_read(h, T_BSB_COMMON, T_PHYCFGR, &p, 1));
    TEST_ASSERT_EQUAL_HEX8(0x78, p & 0x78);                          /* OPMD=1, OPMDC=111 */
    if (st.link_up) {
        TEST_ASSERT_EQUAL(ESP_OK, w5500_wait_link(h, 10000));        /* cable present: link returns */
    }
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}
