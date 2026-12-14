/*
 * Shared helpers for the W5500 on-target tests.
 * Register offsets are from the W5500 datasheet v1.1.0 (WIZnet), sections 4.1 and 4.2.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "sdkconfig.h"
#include "w5500.h"

/* Block select (DS 2.2.2): 0 = common, 4n+1 = socket n registers, 4n+2 = socket n TX buffer */
#define T_BSB_COMMON        0x00
#define T_BSB_SREG(s)       (((s) << 2) + 1)
#define T_BSB_TXBUF(s)      (((s) << 2) + 2)

/* Common registers (DS 4.1) */
#define T_MR                0x0000
#define T_SHAR              0x0009   /* 6 bytes */
#define T_PHYCFGR           0x002E
#define T_VERSIONR          0x0039   /* always 0x04 (DS 4.1, p. 43) */

/* Socket registers (DS 4.2) */
#define T_Sn_RXBUF_SIZE     0x001E   /* reset 0x02 (DS p. 52) */
#define T_Sn_TXBUF_SIZE     0x001F   /* reset 0x02 (DS p. 53) */

/* Driver config with this app's Kconfig pins and clock. */
w5500_config_t test_w5500_config(void);

#define TEST_HAS_RST (CONFIG_TEST_W5500_RST_GPIO >= 0)
