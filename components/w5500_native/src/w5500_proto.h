/*
 * W5500 native driver - pure protocol helpers (DHCP, DNS, NTP, ICMP checksum, IPv4 parsing).
 * No ESP-IDF or FreeRTOS dependencies, so the same code is unit-tested on the host
 * (test/host) and compiled into the firmware.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- DHCP (RFC 2131 / 2132) ---------------- */

#define W5500_DHCP_MSG_MAX      576
#define W5500_DHCP_FIXED_LEN    236
#define W5500_DHCP_MAGIC        0x63825363u

enum {
    W5500_DHCPDISCOVER = 1, W5500_DHCPOFFER, W5500_DHCPREQUEST, W5500_DHCPDECLINE,
    W5500_DHCPACK, W5500_DHCPNAK, W5500_DHCPRELEASE,
};

typedef struct {
    uint8_t msg_type;
    uint8_t yiaddr[4];
    uint8_t server[4];
    uint8_t mask[4];
    uint8_t router[4];
    uint8_t dns[4];
    uint8_t dns2[4];
    uint8_t ntp[4];
    char domain[64];
    uint32_t lease, t1, t2;
} w5500_dhcp_reply_t;

/** Build a client message into m (W5500_DHCP_MSG_MAX bytes). ciaddr NULL = no address yet
 *  (BROADCAST flag set); req_ip/server_id/hostname may be NULL; client_id NULL or "" = hardware
 *  type 1 + MAC. Returns the length to send (>= 300, the BOOTP minimum). */
size_t w5500_proto_dhcp_build(uint8_t *m, uint32_t xid, const uint8_t mac[6], uint8_t type,
                              const uint8_t ciaddr[4], const uint8_t req_ip[4], const uint8_t server_id[4],
                              const char *hostname, const char *client_id);

/** Parse a server reply. Returns false unless it is a BOOTREPLY for this xid and MAC with the
 *  magic cookie and a message-type option. */
bool w5500_proto_dhcp_parse(const uint8_t *m, size_t len, uint32_t xid, const uint8_t mac[6],
                            w5500_dhcp_reply_t *r);

/* ---------------- DNS (RFC 1035, A records) ---------------- */

#define W5500_DNS_MSG_MAX       512

typedef enum {
    W5500_DNS_OK = 0,
    W5500_DNS_NXDOMAIN,       /* authoritative "no such name" */
    W5500_DNS_NO_ADDRESS,     /* valid answer without an A record */
    W5500_DNS_SERVER_FAIL,    /* SERVFAIL / REFUSED / other rcode: try another server */
    W5500_DNS_BAD_PACKET,     /* not our reply or malformed: keep waiting */
} w5500_dns_result_t;

/** Build a recursive A query into m (W5500_DNS_MSG_MAX bytes). Returns 0 for an invalid name. */
size_t w5500_proto_dns_build(uint8_t *m, uint16_t id, const char *name);
w5500_dns_result_t w5500_proto_dns_parse(const uint8_t *m, size_t len, uint16_t id, uint8_t out[4], uint32_t *ttl);

/* ---------------- NTP (RFC 4330) ---------------- */

#define W5500_NTP_UNIX_DELTA    2208988800ULL   /* seconds 1900-01-01 -> 1970-01-01 */

/** Unix time in microseconds <-> 64-bit NTP timestamp (big-endian, 8 bytes). Valid for NTP
 *  era 0 (until 2036-02-07). */
void w5500_proto_us_to_ntp(int64_t unix_us, uint8_t b[8]);
int64_t w5500_proto_ntp_to_us(const uint8_t b[8]);

/** Clock offset from the four NTP timestamps (microseconds): ((t2-t1)+(t3-t4))/2. */
int64_t w5500_proto_ntp_offset(int64_t t1, int64_t t2, int64_t t3, int64_t t4);

/* ---------------- misc ---------------- */

/** RFC 1071 Internet checksum. */
uint16_t w5500_proto_inet_checksum(const uint8_t *p, size_t len);

/** Strict "a.b.c.d" parser (no leading/trailing junk, each part 0-255). Returns true on success. */
bool w5500_proto_ip_from_str(const char *str, uint8_t ip[4]);

uint32_t w5500_proto_be32(const uint8_t *b);

/* ---------- Socket buffer layout (W5500 datasheet v1.1.0, 3.3 p.31 and 4.2 pp.52-53) ---------- */
/* Each socket gets 0, 1, 2, 4, 8 or 16 KB per direction; the 8 sizes in a direction total <= 16 KB.
 * The chip assigns the memory sequentially from socket 0 to socket 7. */
#define W5500_PROTO_SOCK_NUM     8
#define W5500_PROTO_BUF_TOTAL_KB 16
bool w5500_proto_buf_layout_ok(const uint8_t kb[W5500_PROTO_SOCK_NUM]);
/* Fill tx/rx with a named preset (values of w5500_buf_preset_t); false for an unknown preset. */
bool w5500_proto_buf_preset(int preset, uint8_t tx[W5500_PROTO_SOCK_NUM], uint8_t rx[W5500_PROTO_SOCK_NUM]);

#ifdef __cplusplus
}
#endif
