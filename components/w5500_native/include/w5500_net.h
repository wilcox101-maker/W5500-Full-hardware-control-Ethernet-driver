/*
 * WIZnet W5500 native driver - network services built on the hardware sockets.
 * The W5500 has no hardware DHCP, DNS or NTP; WIZnet expects the host to run them over UDP
 * sockets, which is what these do. Ping uses an IPRAW/ICMP socket.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "w5500.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- DHCP client (RFC 2131) ---------------- */

typedef struct {
    const char *hostname;         /*!< option 12, may be NULL */
    const char *client_id;        /*!< option 61 as a string; NULL = hardware type + MAC. Set a
                                       distinct value when running hybrid mode (w5500_netif.h) so
                                       the server hands lwIP and the hardware stack separate leases. */
    uint32_t retry_timeout_ms;    /*!< first per-message timeout, doubled per retry; 0 = 4000 */
    uint8_t max_retries;          /*!< per state, 0 = 4 */
    bool skip_conflict_check;     /*!< skip the ARP probe of the offered address (RFC 5227 style) */
} w5500_dhcp_config_t;

typedef struct {
    uint8_t ip[4], netmask[4], gateway[4];
    uint8_t dns[4], dns2[4];
    uint8_t server[4];
    uint8_t ntp[4];               /*!< option 42, 0.0.0.0 if not offered */
    char domain[64];              /*!< option 15, "" if not offered */
    uint32_t lease_s, t1_s, t2_s;
} w5500_dhcp_info_t;

/** Start the DHCP client task. It borrows a free socket only while exchanging messages, ARP-
 *  probes the offered address and DECLINEs it if another host answers, applies IP/mask/
 *  gateway/DNS on ACK, renews at T1, rebinds at T2 and restarts on expiry or link loss.
 *  Posts W5500_EVT_DHCP_BOUND / W5500_EVT_DHCP_LOST through the event callback. */
esp_err_t w5500_dhcp_start(w5500_handle_t h, const w5500_dhcp_config_t *config);
/** Stop the client; sends DHCPRELEASE if a lease is held. */
esp_err_t w5500_dhcp_stop(w5500_handle_t h);
esp_err_t w5500_dhcp_wait_bound(w5500_handle_t h, uint32_t timeout_ms);
esp_err_t w5500_dhcp_get_info(w5500_handle_t h, w5500_dhcp_info_t *info);

/* ---------------- DNS resolver (A records) ---------------- */

/** Resolve hostname to IPv4. dns_server NULL = configured primary, falling back to the
 *  secondary. Answers are cached for their TTL (clamped to 30 s .. 1 h, 8 entries). */
esp_err_t w5500_dns_resolve(w5500_handle_t h, const char *hostname, const uint8_t dns_server[4],
                            uint8_t out_ip[4], uint32_t timeout_ms);
void w5500_dns_cache_clear(w5500_handle_t h);

/* ---------------- SNTP (RFC 4330) ---------------- */

/** Query an NTP server once and set the system clock (settimeofday). server: hostname or
 *  dotted quad; NULL = DHCP-provided NTP server, else "pool.ntp.org". offset_us may be NULL. */
esp_err_t w5500_sntp_sync(w5500_handle_t h, const char *server, uint32_t timeout_ms, int64_t *offset_us);
/** Sync now and then every interval_s in a background task. */
esp_err_t w5500_sntp_start(w5500_handle_t h, const char *server, uint32_t interval_s);
esp_err_t w5500_sntp_stop(w5500_handle_t h);
/** True once at least one sync has succeeded. */
bool w5500_sntp_synced(w5500_handle_t h);

/* ---------------- ICMP echo (ping) ---------------- */

/** Send one echo request and wait for the matching reply. rtt_ms may be NULL.
 *  Opening an ICMP IPRAW socket temporarily disables the chip's hardwired ping responder.
 *  IPRAW delivers the IP payload only (the IP header is stripped), so TTL is not available. */
esp_err_t w5500_ping(w5500_handle_t h, const uint8_t ip[4], uint16_t seq, uint16_t payload_len,
                     uint32_t timeout_ms, uint32_t *rtt_ms);

#ifdef __cplusplus
}
#endif
