/*
 * W5500 native driver - pure protocol helpers. Host-testable: depends only on the C library.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "w5500_proto.h"

enum {
    OPT_PAD = 0, OPT_SUBNET = 1, OPT_ROUTER = 3, OPT_DNS = 6, OPT_HOSTNAME = 12, OPT_DOMAIN = 15,
    OPT_NTP = 42, OPT_REQ_IP = 50, OPT_LEASE = 51, OPT_MSG_TYPE = 53, OPT_SERVER_ID = 54,
    OPT_PARAM_REQ = 55, OPT_MAX_SIZE = 57, OPT_T1 = 58, OPT_T2 = 59, OPT_CLIENT_ID = 61, OPT_END = 255,
};

#define DHCP_STR_MAX   32       /* hostname / client-id string limit */

uint32_t w5500_proto_be32(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static size_t bounded_len(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n]) {
        n++;
    }
    return n;
}

static uint8_t *put_opt(uint8_t *p, uint8_t code, uint8_t len, const void *data)
{
    *p++ = code;
    *p++ = len;
    memcpy(p, data, len);
    return p + len;
}

size_t w5500_proto_dhcp_build(uint8_t *m, uint32_t xid, const uint8_t mac[6], uint8_t type,
                              const uint8_t ciaddr[4], const uint8_t req_ip[4], const uint8_t server_id[4],
                              const char *hostname, const char *client_id)
{
    memset(m, 0, W5500_DHCP_MSG_MAX);
    m[0] = 1;                        /* op: BOOTREQUEST */
    m[1] = 1;                        /* htype: Ethernet */
    m[2] = 6;                        /* hlen */
    m[4] = (uint8_t)(xid >> 24);
    m[5] = (uint8_t)(xid >> 16);
    m[6] = (uint8_t)(xid >> 8);
    m[7] = (uint8_t)xid;
    if (!ciaddr) {
        m[10] = 0x80;                /* BROADCAST flag: no unicast reception before SIPR is set */
    } else {
        memcpy(&m[12], ciaddr, 4);
    }
    memcpy(&m[28], mac, 6);          /* chaddr */
    uint8_t *p = &m[W5500_DHCP_FIXED_LEN];
    *p++ = 0x63; *p++ = 0x82; *p++ = 0x53; *p++ = 0x63;
    p = put_opt(p, OPT_MSG_TYPE, 1, &type);
    size_t cl = client_id ? bounded_len(client_id, DHCP_STR_MAX) : 0;
    if (cl) {
        uint8_t cid[1 + DHCP_STR_MAX] = {0};     /* type 0: opaque string */
        memcpy(&cid[1], client_id, cl);
        p = put_opt(p, OPT_CLIENT_ID, (uint8_t)(cl + 1), cid);
    } else {
        uint8_t cid[7] = {1};                   /* type 1: Ethernet + MAC */
        memcpy(&cid[1], mac, 6);
        p = put_opt(p, OPT_CLIENT_ID, 7, cid);
    }
    if (req_ip) {
        p = put_opt(p, OPT_REQ_IP, 4, req_ip);
    }
    if (server_id) {
        p = put_opt(p, OPT_SERVER_ID, 4, server_id);
    }
    const uint8_t maxsz[2] = {W5500_DHCP_MSG_MAX >> 8, W5500_DHCP_MSG_MAX & 0xFF};
    p = put_opt(p, OPT_MAX_SIZE, 2, maxsz);
    size_t hl = hostname ? bounded_len(hostname, DHCP_STR_MAX) : 0;
    if (hl) {
        p = put_opt(p, OPT_HOSTNAME, (uint8_t)hl, hostname);
    }
    static const uint8_t params[] = {OPT_SUBNET, OPT_ROUTER, OPT_DNS, OPT_DOMAIN, OPT_NTP, OPT_LEASE, OPT_T1, OPT_T2};
    p = put_opt(p, OPT_PARAM_REQ, sizeof(params), params);
    *p++ = OPT_END;
    size_t len = (size_t)(p - m);
    return len < 300 ? 300 : len;
}

bool w5500_proto_dhcp_parse(const uint8_t *m, size_t len, uint32_t xid, const uint8_t mac[6],
                            w5500_dhcp_reply_t *r)
{
    memset(r, 0, sizeof(*r));
    if (len < W5500_DHCP_FIXED_LEN + 4 || m[0] != 2 || w5500_proto_be32(&m[4]) != xid ||
        memcmp(&m[28], mac, 6) != 0 || w5500_proto_be32(&m[W5500_DHCP_FIXED_LEN]) != W5500_DHCP_MAGIC) {
        return false;
    }
    memcpy(r->yiaddr, &m[16], 4);
    size_t i = W5500_DHCP_FIXED_LEN + 4;
    while (i < len) {
        uint8_t code = m[i++];
        if (code == OPT_PAD) {
            continue;
        }
        if (code == OPT_END || i >= len) {
            break;
        }
        uint8_t ol = m[i++];
        if (i + ol > len) {
            break;                   /* truncated option: stop, keep what we have */
        }
        const uint8_t *v = &m[i];
        switch (code) {
        case OPT_MSG_TYPE:  if (ol >= 1) r->msg_type = v[0]; break;
        case OPT_SUBNET:    if (ol >= 4) memcpy(r->mask, v, 4); break;
        case OPT_ROUTER:    if (ol >= 4) memcpy(r->router, v, 4); break;
        case OPT_DNS:
            if (ol >= 4) memcpy(r->dns, v, 4);
            if (ol >= 8) memcpy(r->dns2, v + 4, 4);
            break;
        case OPT_NTP:       if (ol >= 4) memcpy(r->ntp, v, 4); break;
        case OPT_DOMAIN: {
            size_t n = ol < sizeof(r->domain) - 1 ? ol : sizeof(r->domain) - 1;
            memcpy(r->domain, v, n);
            r->domain[n] = 0;
            break;
        }
        case OPT_SERVER_ID: if (ol >= 4) memcpy(r->server, v, 4); break;
        case OPT_LEASE:     if (ol >= 4) r->lease = w5500_proto_be32(v); break;
        case OPT_T1:        if (ol >= 4) r->t1 = w5500_proto_be32(v); break;
        case OPT_T2:        if (ol >= 4) r->t2 = w5500_proto_be32(v); break;
        default: break;
        }
        i += ol;
    }
    return r->msg_type != 0;
}

/* ------------------------------------------------------------------------- */

size_t w5500_proto_dns_build(uint8_t *m, uint16_t id, const char *name)
{
    if (!name || !*name) {
        return 0;
    }
    memset(m, 0, 12);
    m[0] = (uint8_t)(id >> 8);
    m[1] = (uint8_t)id;
    m[2] = 0x01;                     /* RD */
    m[5] = 1;                        /* QDCOUNT */
    size_t i = 12;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if (l == 0 || l > 63 || i + l + 6 > W5500_DNS_MSG_MAX) {
            return 0;
        }
        m[i++] = (uint8_t)l;
        memcpy(&m[i], p, l);
        i += l;
        p += l;
        if (*p == '.') {
            p++;
        }
    }
    m[i++] = 0;
    m[i++] = 0; m[i++] = 1;          /* QTYPE A */
    m[i++] = 0; m[i++] = 1;          /* QCLASS IN */
    return i;
}

/* Skip a (possibly compressed) name; returns the new offset, or 0 on error */
static size_t dns_skip_name(const uint8_t *m, size_t len, size_t i)
{
    while (i < len) {
        uint8_t l = m[i];
        if (l == 0) {
            return i + 1;
        }
        if ((l & 0xC0) == 0xC0) {
            return (i + 2 <= len) ? i + 2 : 0;
        }
        if (l & 0xC0) {
            return 0;                /* reserved label types */
        }
        i += (size_t)l + 1;
    }
    return 0;
}

w5500_dns_result_t w5500_proto_dns_parse(const uint8_t *m, size_t len, uint16_t id, uint8_t out[4], uint32_t *ttl)
{
    if (len < 12 || (uint16_t)((m[0] << 8) | m[1]) != id || !(m[2] & 0x80)) {
        return W5500_DNS_BAD_PACKET;
    }
    uint8_t rcode = m[3] & 0x0F;
    if (rcode == 3) {
        return W5500_DNS_NXDOMAIN;
    }
    if (rcode != 0) {
        return W5500_DNS_SERVER_FAIL;
    }
    uint16_t qd = (uint16_t)((m[4] << 8) | m[5]);
    uint16_t an = (uint16_t)((m[6] << 8) | m[7]);
    size_t i = 12;
    for (uint16_t q = 0; q < qd; q++) {
        i = dns_skip_name(m, len, i);
        if (!i || i + 4 > len) {
            return W5500_DNS_BAD_PACKET;
        }
        i += 4;
    }
    for (uint16_t a = 0; a < an; a++) {
        i = dns_skip_name(m, len, i);
        if (!i || i + 10 > len) {
            return W5500_DNS_BAD_PACKET;
        }
        uint16_t type = (uint16_t)((m[i] << 8) | m[i + 1]);
        uint16_t cls = (uint16_t)((m[i + 2] << 8) | m[i + 3]);
        uint32_t t = w5500_proto_be32(&m[i + 4]);
        uint16_t rdlen = (uint16_t)((m[i + 8] << 8) | m[i + 9]);
        i += 10;
        if (i + rdlen > len) {
            return W5500_DNS_BAD_PACKET;
        }
        if (type == 1 && cls == 1 && rdlen == 4) {
            memcpy(out, &m[i], 4);
            if (ttl) {
                *ttl = t;
            }
            return W5500_DNS_OK;
        }
        i += rdlen;                  /* CNAME etc.: the server includes the target's A record */
    }
    return W5500_DNS_NO_ADDRESS;
}

/* ------------------------------------------------------------------------- */

void w5500_proto_us_to_ntp(int64_t unix_us, uint8_t b[8])
{
    uint64_t sec = (uint64_t)(unix_us / 1000000) + W5500_NTP_UNIX_DELTA;
    uint64_t frac = ((uint64_t)(unix_us % 1000000) << 32) / 1000000;
    for (int k = 0; k < 4; k++) {
        b[k] = (uint8_t)(sec >> (24 - 8 * k));
        b[4 + k] = (uint8_t)(frac >> (24 - 8 * k));
    }
}

int64_t w5500_proto_ntp_to_us(const uint8_t b[8])
{
    uint64_t sec = w5500_proto_be32(b);
    uint64_t frac = w5500_proto_be32(b + 4);
    return (int64_t)(sec - W5500_NTP_UNIX_DELTA) * 1000000 + (int64_t)((frac * 1000000) >> 32);
}

int64_t w5500_proto_ntp_offset(int64_t t1, int64_t t2, int64_t t3, int64_t t4)
{
    return ((t2 - t1) + (t3 - t4)) / 2;
}

uint16_t w5500_proto_inet_checksum(const uint8_t *p, size_t len)
{
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint16_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len) {
        sum += (uint16_t)p[0] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

bool w5500_proto_ip_from_str(const char *str, uint8_t ip[4])
{
    if (!str || !ip) {
        return false;
    }
    uint8_t tmp[4];                  /* caller's buffer is untouched on failure */
    for (int part = 0; part < 4; part++) {
        unsigned v = 0;
        int digits = 0;
        while (*str >= '0' && *str <= '9') {
            v = v * 10 + (unsigned)(*str++ - '0');
            if (++digits > 3 || v > 255) {
                return false;
            }
        }
        if (digits == 0) {
            return false;
        }
        tmp[part] = (uint8_t)v;
        if (part < 3) {
            if (*str != '.') {
                return false;
            }
            str++;
        }
    }
    if (*str != '\0') {
        return false;
    }
    memcpy(ip, tmp, 4);
    return true;
}

/* ---------- Socket buffer layout ---------- */

bool w5500_proto_buf_layout_ok(const uint8_t kb[W5500_PROTO_SOCK_NUM])
{
    if (!kb) {
        return false;
    }
    unsigned total = 0;
    for (int s = 0; s < W5500_PROTO_SOCK_NUM; s++) {
        uint8_t v = kb[s];
        if (v != 0 && v != 1 && v != 2 && v != 4 && v != 8 && v != 16) {
            return false;
        }
        total += v;
    }
    return total <= W5500_PROTO_BUF_TOTAL_KB;
}

/* Order matches w5500_buf_preset_t in w5500.h. Every preset uses the full 16 KB each way. */
static const uint8_t s_presets[][W5500_PROTO_SOCK_NUM] = {
    {2, 2, 2, 2, 2, 2, 2, 2},       /* BALANCED: the chip's reset layout */
    {8, 2, 1, 1, 1, 1, 1, 1},       /* SINGLE_STREAM: one bulk socket (0), seven light ones */
    {16, 0, 0, 0, 0, 0, 0, 0},      /* NETIF_ONLY: lwIP on socket 0 (MACRAW), nothing else */
    {4, 2, 2, 2, 2, 2, 1, 1},       /* HYBRID: lwIP on socket 0 plus hardware sockets 1-7 */
};

bool w5500_proto_buf_preset(int preset, uint8_t tx[W5500_PROTO_SOCK_NUM], uint8_t rx[W5500_PROTO_SOCK_NUM])
{
    if (preset < 0 || preset >= (int)(sizeof(s_presets) / sizeof(s_presets[0])) || !tx || !rx) {
        return false;
    }
    memcpy(tx, s_presets[preset], W5500_PROTO_SOCK_NUM);
    memcpy(rx, s_presets[preset], W5500_PROTO_SOCK_NUM);
    return true;
}
