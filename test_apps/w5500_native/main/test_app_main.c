/*
 * W5500 native driver - on-target test app (Unity menu, ESP-IDF v5.5 and v6.x).
 *
 * Pattern from espressif/esp-eth-drivers w5500/test_apps (Unity runner + pytest-embedded).
 * Groups: [chip] [spi] [phy] [sock] need only the module; [net] needs a cable to a DHCP network.
 * Run interactively with `idf.py flash monitor` (menu), or all of a group with pytest (see README).
 * SPDX-License-Identifier: Apache-2.0
 */
#include "unity.h"
#include "test_common.h"

w5500_config_t test_w5500_config(void)
{
    w5500_config_t cfg = W5500_DEFAULT_CONFIG();
    cfg.spi_host = SPI2_HOST;
    cfg.sclk_gpio = CONFIG_TEST_W5500_SCLK_GPIO;
    cfg.mosi_gpio = CONFIG_TEST_W5500_MOSI_GPIO;
    cfg.miso_gpio = CONFIG_TEST_W5500_MISO_GPIO;
    cfg.cs_gpio = CONFIG_TEST_W5500_CS_GPIO;
    cfg.int_gpio = CONFIG_TEST_W5500_INT_GPIO;
    cfg.rst_gpio = CONFIG_TEST_W5500_RST_GPIO;
    cfg.clock_hz = CONFIG_TEST_W5500_SPI_CLOCK_MHZ * 1000 * 1000;
    return cfg;
}

void app_main(void)
{
    printf("W5500 on-target tests: SPI %d MHz, INT %d, RST %d\n", CONFIG_TEST_W5500_SPI_CLOCK_MHZ,
           CONFIG_TEST_W5500_INT_GPIO, CONFIG_TEST_W5500_RST_GPIO);
    unity_run_menu();
}
