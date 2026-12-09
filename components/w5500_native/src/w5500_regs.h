/*
 * WIZnet W5500 register map.
 * Source: W5500 Datasheet v1.1.0, cross-checked against WIZnet ioLibrary_Driver
 * (Ethernet/W5500/w5500.h). Sn_PROTO (0x0014) is listed as reserved in the datasheet but is
 * documented in WIZnet's "How to implement IPRAW for W5500" application note.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>

/* SPI control phase */
#define W5500_CTRL_READ             (0 << 2)
#define W5500_CTRL_WRITE            (1 << 2)
#define W5500_CTRL_OM_VDM           (0x00)

/* Block select (BSB[4:0]) */
#define W5500_BSB_COMMON            (0x00)
#define W5500_BSB_SREG(s)           (((s) << 2) + 1)
#define W5500_BSB_TXBUF(s)          (((s) << 2) + 2)
#define W5500_BSB_RXBUF(s)          (((s) << 2) + 3)

/* ---------------- Common registers (offsets) ---------------- */
#define W5500_MR                    0x0000
#define W5500_GAR                   0x0001  /* 4 */
#define W5500_SUBR                  0x0005  /* 4 */
#define W5500_SHAR                  0x0009  /* 6 */
#define W5500_SIPR                  0x000F  /* 4 */
#define W5500_INTLEVEL              0x0013  /* 2 */
#define W5500_IR                    0x0015
#define W5500_IMR                   0x0016
#define W5500_SIR                   0x0017
#define W5500_SIMR                  0x0018
#define W5500_RTR                   0x0019  /* 2, unit 100 us */
#define W5500_RCR                   0x001B
#define W5500_PTIMER                0x001C
#define W5500_PMAGIC                0x001D
#define W5500_PHAR                  0x001E  /* 6 */
#define W5500_PSID                  0x0024  /* 2 */
#define W5500_PMRU                  0x0026  /* 2 */
#define W5500_UIPR                  0x0028  /* 4 */
#define W5500_UPORTR                0x002C  /* 2 */
#define W5500_PHYCFGR               0x002E
#define W5500_VERSIONR              0x0039
#define W5500_COMMON_LEN            0x003A

/* MR */
#define W5500_MR_RST                0x80
#define W5500_MR_PB                 0x10    /* ping block */
#define W5500_MR_FARP               0x02    /* force ARP */

/* IR / IMR */
#define W5500_IR_CONFLICT           0x80
#define W5500_IR_UNREACH            0x40

/* PHYCFGR */
#define W5500_PHY_RST               0x80    /* 0 = reset, write 1 to release */
#define W5500_PHY_OPMD              0x40    /* 1 = configure by OPMDC */
#define W5500_PHY_OPMDC_SHIFT       3
#define W5500_PHY_OPMDC_MASK        (0x07 << W5500_PHY_OPMDC_SHIFT)
#define W5500_PHY_DPX               0x04
#define W5500_PHY_SPD               0x02
#define W5500_PHY_LNK               0x01

#define W5500_CHIP_VERSION          0x04

/* ---------------- Socket registers (offsets) ---------------- */
#define W5500_Sn_MR                 0x0000
#define W5500_Sn_CR                 0x0001
#define W5500_Sn_IR                 0x0002
#define W5500_Sn_SR                 0x0003
#define W5500_Sn_PORT               0x0004  /* 2 */
#define W5500_Sn_DHAR               0x0006  /* 6 */
#define W5500_Sn_DIPR               0x000C  /* 4 */
#define W5500_Sn_DPORT              0x0010  /* 2 */
#define W5500_Sn_MSSR               0x0012  /* 2 */
#define W5500_Sn_PROTO              0x0014  /* IPRAW protocol number */
#define W5500_Sn_TOS                0x0015
#define W5500_Sn_TTL                0x0016
#define W5500_Sn_RXBUF_SIZE         0x001E
#define W5500_Sn_TXBUF_SIZE         0x001F
#define W5500_Sn_TX_FSR             0x0020  /* 2 */
#define W5500_Sn_TX_RD              0x0022  /* 2 */
#define W5500_Sn_TX_WR              0x0024  /* 2 */
#define W5500_Sn_RX_RSR             0x0026  /* 2 */
#define W5500_Sn_RX_RD              0x0028  /* 2 */
#define W5500_Sn_RX_WR              0x002A  /* 2 */
#define W5500_Sn_IMR                0x002C
#define W5500_Sn_FRAG               0x002D  /* 2 */
#define W5500_Sn_KPALVTR            0x002F
#define W5500_SREG_LEN              0x0030

/* Sn_MR */
#define W5500_SnMR_CLOSE            0x00
#define W5500_SnMR_TCP              0x01
#define W5500_SnMR_UDP              0x02
#define W5500_SnMR_IPRAW            0x03
#define W5500_SnMR_MACRAW           0x04
#define W5500_SnMR_UCASTB           0x10    /* UDP+MULTI: block unicast; MACRAW: block IPv6 (MIP6B) */
#define W5500_SnMR_ND               0x20    /* TCP: no delayed ACK; UDP+MULTI: IGMPv1 (MC); MACRAW: block multicast (MMB) */
#define W5500_SnMR_BCASTB           0x40    /* UDP / MACRAW: block broadcast */
#define W5500_SnMR_MULTI            0x80    /* UDP: multicast; MACRAW: MAC filter (MFEN) */

/* Sn_CR */
#define W5500_SnCR_OPEN             0x01
#define W5500_SnCR_LISTEN           0x02
#define W5500_SnCR_CONNECT          0x04
#define W5500_SnCR_DISCON           0x08
#define W5500_SnCR_CLOSE            0x10
#define W5500_SnCR_SEND             0x20
#define W5500_SnCR_SEND_MAC         0x21
#define W5500_SnCR_SEND_KEEP        0x22
#define W5500_SnCR_RECV             0x40

/* Sn_IR / Sn_IMR */
#define W5500_SnIR_SENDOK           0x10
#define W5500_SnIR_TIMEOUT          0x08
#define W5500_SnIR_RECV             0x04
#define W5500_SnIR_DISCON           0x02
#define W5500_SnIR_CON              0x01
#define W5500_SnIR_ALL              0x1F

/* Sn_SR */
#define W5500_SR_CLOSED           0x00
#define W5500_SR_INIT             0x13
#define W5500_SR_LISTEN           0x14
#define W5500_SR_SYNSENT          0x15
#define W5500_SR_SYNRECV          0x16
#define W5500_SR_ESTABLISHED      0x17
#define W5500_SR_FIN_WAIT         0x18
#define W5500_SR_CLOSING          0x1A
#define W5500_SR_TIME_WAIT        0x1B
#define W5500_SR_CLOSE_WAIT       0x1C
#define W5500_SR_LAST_ACK         0x1D
#define W5500_SR_UDP                0x22
#define W5500_SR_IPRAW              0x32
#define W5500_SR_MACRAW             0x42

/* RX packet-info header sizes */
#define W5500_UDP_HDR_LEN           8       /* IP(4) port(2) len(2) */
#define W5500_IPRAW_HDR_LEN         6       /* IP(4) len(2) */
#define W5500_MACRAW_HDR_LEN        2       /* len(2), includes itself */
