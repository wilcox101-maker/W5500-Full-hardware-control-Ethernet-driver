/*
 * WIZnet W5500 native driver - hardware socket API (TCP, UDP, IPRAW, MACRAW).
 * SPDX-License-Identifier: Apache-2.0
 *
 * Every call is thread-safe. Calls on the same socket are serialised; different sockets run
 * concurrently.
 *
 * Timeouts are in ms:
 *   W5500_NONBLOCK (0)      - never wait; ESP_ERR_TIMEOUT means "would block"
 *   W5500_WAIT_FOREVER      - wait indefinitely
 * Blocking calls on TCP sockets return ESP_ERR_INVALID_STATE promptly when the Ethernet link
 * drops (they don't wait out the chip's retransmission timer).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "w5500.h"

#ifdef __cplusplus
extern "C" {
#endif

#define W5500_SOCK_ANY       (-1)
#define W5500_NONBLOCK       0u
#define W5500_WAIT_FOREVER   UINT32_MAX

typedef enum {
    W5500_SOCK_TCP    = 1,
    W5500_SOCK_UDP    = 2,
    W5500_SOCK_IPRAW  = 3,
    W5500_SOCK_MACRAW = 4,    /*!< socket 0 only */
} w5500_sock_type_t;

/** Per-socket options applied at open. Zero-initialise for defaults. */
typedef struct {
    /* TCP */
    bool no_delayed_ack;          /*!< Sn_MR.ND: ACK every segment immediately */
    uint16_t mss;                 /*!< Sn_MSSR, 0 = chip default (1460) */
    uint8_t keepalive_5s;         /*!< Sn_KPALVTR: auto keep-alive period in 5 s units, 0 = off */
    /* UDP */
    bool block_broadcast;         /*!< Sn_MR.BCASTB (UDP and MACRAW) */
    bool multicast;               /*!< Sn_MR.MULTI: join mcast_ip:mcast_port via IGMP on open */
    bool igmp_v1;                 /*!< Sn_MR.MC: IGMPv1 instead of v2 (multicast only) */
    bool block_unicast;           /*!< Sn_MR.UCASTB (multicast only) */
    uint8_t mcast_ip[4];
    uint16_t mcast_port;
    /* IPRAW */
    uint8_t ip_proto;             /*!< Sn_PROTO, e.g. 1 = ICMP (opening ICMP disables the HW ping reply) */
    /* MACRAW */
    bool mac_filter;              /*!< Sn_MR.MFEN: own unicast + broadcast (+ multicast) only */
    bool block_multicast;         /*!< Sn_MR.MMB */
    bool block_ipv6;              /*!< Sn_MR.MIP6B */
    /* IP header (all IP sockets) */
    uint8_t ttl;                  /*!< Sn_TTL, 0 = chip default (128) */
    uint8_t tos;                  /*!< Sn_TOS */
    uint16_t frag;                /*!< Sn_FRAG, 0 = chip default (0x4000, DF set) */
} w5500_sock_opts_t;

/** Open a hardware socket. sn = W5500_SOCK_ANY picks a free one. local_port 0 = auto (49152+). */
esp_err_t w5500_sock_open(w5500_handle_t h, int sn, w5500_sock_type_t type, uint16_t local_port,
                          const w5500_sock_opts_t *opts, int *out_sn);
/** Immediate close (no FIN for TCP - use w5500_tcp_disconnect for a graceful close). */
esp_err_t w5500_sock_close(w5500_handle_t h, int sn);

/* ---------------- TCP ---------------- */

/** Passive open. The W5500 has no accept queue: the listening socket itself becomes the
 *  connection. Open more listening sockets on the same port to serve several clients. */
esp_err_t w5500_tcp_listen(w5500_handle_t h, int sn);
/** Wait until a client connects to a listening socket. peer_ip/peer_port may be NULL. */
esp_err_t w5500_tcp_accept(w5500_handle_t h, int sn, uint8_t peer_ip[4], uint16_t *peer_port, uint32_t timeout_ms);
/** Active open. Fails with ESP_ERR_TIMEOUT when the chip's ARP/SYN retries run out or the peer
 *  refuses. With W5500_NONBLOCK it returns ESP_ERR_TIMEOUT after issuing CONNECT; use
 *  w5500_poll() for WRITE readiness and w5500_tcp_connect_result() to collect the outcome. */
esp_err_t w5500_tcp_connect(w5500_handle_t h, int sn, const uint8_t ip[4], uint16_t port, uint32_t timeout_ms);
/** After a non-blocking connect: ESP_OK = established, ESP_ERR_TIMEOUT = still in progress,
 *  ESP_FAIL = failed. */
esp_err_t w5500_tcp_connect_result(w5500_handle_t h, int sn);
/** Queue data for transmission. Data is copied into the chip's TX buffer and SEND is issued;
 *  the call does not wait for the chip to finish transmitting (pipelined, as the datasheet
 *  allows: the next SEND waits for the previous SEND_OK). *sent = bytes accepted.
 *  W5500_NONBLOCK: accepts what fits now (possibly 0 -> ESP_ERR_TIMEOUT). */
esp_err_t w5500_tcp_send(w5500_handle_t h, int sn, const void *buf, size_t len, size_t *sent, uint32_t timeout_ms);
/** Wait until every queued segment has been handed to the wire (last SEND_OK). */
esp_err_t w5500_tcp_flush(w5500_handle_t h, int sn, uint32_t timeout_ms);
/** Receive up to len bytes. ESP_OK with *received = 0 means EOF: the peer closed (FIN), or
 *  reset the connection - the W5500 reports both as DISCON. ESP_FAIL means the chip gave up
 *  after its retransmission retries (Sn_IR.TIMEOUT). */
esp_err_t w5500_tcp_recv(w5500_handle_t h, int sn, void *buf, size_t len, size_t *received, uint32_t timeout_ms);
/** Half-close: flush, then send FIN (DISCON) but keep the socket so remaining data from the
 *  peer can still be read with w5500_tcp_recv until EOF. Then call w5500_sock_close. */
esp_err_t w5500_tcp_shutdown(w5500_handle_t h, int sn, uint32_t timeout_ms);
/** Graceful close: flush, FIN, wait for the peer, then release the socket. */
esp_err_t w5500_tcp_disconnect(w5500_handle_t h, int sn, uint32_t timeout_ms);
/** Send a keep-alive probe now (SEND_KEEP; use with keepalive_5s = 0). */
esp_err_t w5500_tcp_send_keepalive(w5500_handle_t h, int sn);
esp_err_t w5500_tcp_get_peer(w5500_handle_t h, int sn, uint8_t ip[4], uint16_t *port);

/* ---------------- UDP / IPRAW / MACRAW ---------------- */

/** UDP: datagram to ip:port. IPRAW: IP payload to ip (port ignored). MACRAW: full Ethernet
 *  frame (ip/port ignored). len must fit the socket's TX buffer. Waits for SEND_OK so that an
 *  ARP failure is reported (ESP_ERR_TIMEOUT). */
esp_err_t w5500_sendto(w5500_handle_t h, int sn, const void *buf, size_t len,
                       const uint8_t ip[4], uint16_t port, uint32_t timeout_ms);
/** UDP only: SEND_MAC - send to dest_mac without ARP. */
esp_err_t w5500_udp_sendto_mac(w5500_handle_t h, int sn, const void *buf, size_t len,
                               const uint8_t ip[4], uint16_t port, const uint8_t dest_mac[6], uint32_t timeout_ms);
/** Receive one datagram/packet/frame. src_ip/src_port may be NULL (not filled for MACRAW).
 *  A datagram longer than len is truncated: the first len bytes are returned, the rest is
 *  discarded and ESP_ERR_INVALID_SIZE is returned. */
esp_err_t w5500_recvfrom(w5500_handle_t h, int sn, void *buf, size_t len, size_t *received,
                         uint8_t src_ip[4], uint16_t *src_port, uint32_t timeout_ms);
/** Length of the next pending datagram/packet/frame without consuming it (0 = none). */
esp_err_t w5500_peek_len(w5500_handle_t h, int sn, size_t *len);

/* ---------------- Multi-socket wait ---------------- */

#define W5500_POLL_READ    0x01   /*!< data/datagram pending, EOF, or (listening) a connection arrived */
#define W5500_POLL_WRITE   0x02   /*!< TX space and no SEND in flight; for a connecting socket: established */
#define W5500_POLL_ERR     0x04   /*!< (revents only) socket aborted/closed or link down */

typedef struct {
    int sn;
    uint8_t events;               /*!< W5500_POLL_READ | W5500_POLL_WRITE */
    uint8_t revents;              /*!< filled by w5500_poll */
} w5500_pollfd_t;

/** Wait until at least one socket is ready, like poll(2). *ready = number of entries with
 *  revents != 0. Returns ESP_ERR_TIMEOUT when nothing became ready. */
esp_err_t w5500_poll(w5500_handle_t h, w5500_pollfd_t *fds, int nfds, uint32_t timeout_ms, int *ready);

/* ---------------- Per-socket event callback ---------------- */

#define W5500_SOCK_EVT_CON       0x01   /*!< connection established */
#define W5500_SOCK_EVT_DISCON    0x02   /*!< FIN or RST received */
#define W5500_SOCK_EVT_RECV      0x04   /*!< data received */
#define W5500_SOCK_EVT_TIMEOUT   0x08   /*!< ARP or TCP retransmission timeout */
#define W5500_SOCK_EVT_SENDOK    0x10   /*!< SEND completed */
#define W5500_SOCK_EVT_LINKDOWN  0x20   /*!< Ethernet link lost */

/** Called from the driver's event task with an OR of W5500_SOCK_EVT_*. Don't call blocking
 *  socket functions on the same socket from inside it; hand off to a task instead. */
typedef void (*w5500_sock_cb_t)(w5500_handle_t h, int sn, uint8_t events, void *arg);
esp_err_t w5500_sock_set_callback(w5500_handle_t h, int sn, w5500_sock_cb_t cb, void *arg);

/* ---------------- Introspection / runtime options ---------------- */

typedef struct {
    uint8_t status;               /*!< Sn_SR value, e.g. 0x17 = ESTABLISHED; see w5500_sock_status_str() */
    uint16_t local_port;
    uint16_t tx_free;
    uint16_t rx_pending;
    uint8_t tx_kb, rx_kb;
} w5500_sock_info_t;

esp_err_t w5500_sock_get_info(w5500_handle_t h, int sn, w5500_sock_info_t *info);
const char *w5500_sock_status_str(uint8_t status);

esp_err_t w5500_sock_set_ttl(w5500_handle_t h, int sn, uint8_t ttl);
esp_err_t w5500_sock_set_tos(w5500_handle_t h, int sn, uint8_t tos);
esp_err_t w5500_sock_set_keepalive(w5500_handle_t h, int sn, uint8_t period_5s);

#ifdef __cplusplus
}
#endif
