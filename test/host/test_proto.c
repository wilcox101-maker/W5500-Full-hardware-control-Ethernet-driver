/*
 * Host unit tests for src/w5500_proto.c (DHCP, DNS, NTP, checksum, IPv4 parsing).
 * Build and run: make -C test/host   (uses AddressSanitizer + UBSan)
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "w5500_proto.h"

static int failures, checks;

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const uint8_t MAC[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

/* ---------------- IPv4 parsing ---------------- */

static void test_ip_from_str(void)
{
    uint8_t ip[4] = {9, 9, 9, 9};
    CHECK(w5500_proto_ip_from_str("192.168.1.50", ip) && ip[0] == 192 && ip[1] == 168 && ip[2] == 1 && ip[3] == 50);
    CHECK(w5500_proto_ip_from_str("0.0.0.0", ip) && !ip[0] && !ip[3]);
    CHECK(w5500_proto_ip_from_str("255.255.255.255", ip) && ip[0] == 255 && ip[3] == 255);

    const char *bad[] = {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "1.2.3.4x", "1..2.3", " 1.2.3.4",
                         "1.2.3.", "a.b.c.d", "1.2.3.1000", "example.com"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint8_t keep[4] = {7, 7, 7, 7};
        CHECK(!w5500_proto_ip_from_str(bad[i], keep));
        CHECK(keep[0] == 7 && keep[1] == 7 && keep[2] == 7 && keep[3] == 7);   /* untouched on failure */
    }
    CHECK(!w5500_proto_ip_from_str(NULL, ip));
}

/* ---------------- checksum ---------------- */

static void test_checksum(void)
{
    /* RFC 1071 section 3 example: words 0001 f203 f4f5 f6f7 sum to 0xddf2 -> checksum 0x220d */
    const uint8_t rfc[] = {0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
    CHECK(w5500_proto_inet_checksum(rfc, sizeof(rfc)) == 0x220d);

    /* A packet carrying its own checksum verifies to 0 (odd length exercises the pad byte) */
    uint8_t icmp[8 + 33] = {8, 0, 0, 0, 0x12, 0x34, 0x00, 0x01};
    for (size_t i = 8; i < sizeof(icmp); i++) {
        icmp[i] = (uint8_t)('a' + i % 26);
    }
    uint16_t ck = w5500_proto_inet_checksum(icmp, sizeof(icmp));
    icmp[2] = ck >> 8;
    icmp[3] = ck & 0xFF;
    CHECK(w5500_proto_inet_checksum(icmp, sizeof(icmp)) == 0);
}

/* ---------------- NTP ---------------- */

static void test_ntp(void)
{
    uint8_t b[8];
    w5500_proto_us_to_ntp(0, b);                        /* Unix epoch = NTP 2208988800 = 0x83AA7E80 */
    CHECK(b[0] == 0x83 && b[1] == 0xAA && b[2] == 0x7E && b[3] == 0x80);
    CHECK(!b[4] && !b[5] && !b[6] && !b[7]);

    w5500_proto_us_to_ntp(1500000, b);                  /* 1.5 s: fraction 0x80000000 */
    CHECK(b[3] == 0x81 && b[4] == 0x80 && !b[5] && !b[6] && !b[7]);

    const int64_t samples[] = {0, 1, 999999, 1000000, 1765300000123456LL, 2000000000999999LL};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        w5500_proto_us_to_ntp(samples[i], b);
        int64_t back = w5500_proto_ntp_to_us(b);
        int64_t diff = back - samples[i];
        CHECK(diff >= -1 && diff <= 0);                 /* truncation loses < 1 us */
    }

    /* client 1 s slow, symmetric 40 ms path, 2 ms server processing */
    int64_t t1 = 1000000000, t2 = t1 + 1000000 + 20000, t3 = t2 + 2000, t4 = t1 + 42000;
    CHECK(w5500_proto_ntp_offset(t1, t2, t3, t4) == 1000000);
}

/* ---------------- DHCP ---------------- */

static size_t opt_find(const uint8_t *m, size_t len, uint8_t code, const uint8_t **val)
{
    size_t i = W5500_DHCP_FIXED_LEN + 4;
    while (i < len && m[i] != 255) {
        if (m[i] == 0) {
            i++;
            continue;
        }
        uint8_t l = m[i + 1];
        if (m[i] == code) {
            *val = &m[i + 2];
            return l;
        }
        i += 2u + l;
    }
    return 0;
}

static void test_dhcp_build(void)
{
    uint8_t m[W5500_DHCP_MSG_MAX];
    const uint8_t *v;

    size_t len = w5500_proto_dhcp_build(m, 0xA1B2C3D4, MAC, W5500_DHCPDISCOVER, NULL, NULL, NULL, "esp-w5500", NULL);
    CHECK(len >= 300 && len <= W5500_DHCP_MSG_MAX);
    CHECK(m[0] == 1 && m[1] == 1 && m[2] == 6);
    CHECK(m[4] == 0xA1 && m[5] == 0xB2 && m[6] == 0xC3 && m[7] == 0xD4);
    CHECK(m[10] == 0x80);                               /* BROADCAST: no ciaddr yet */
    CHECK(!memcmp(&m[28], MAC, 6));
    CHECK(w5500_proto_be32(&m[W5500_DHCP_FIXED_LEN]) == W5500_DHCP_MAGIC);
    CHECK(opt_find(m, len, 53, &v) == 1 && v[0] == W5500_DHCPDISCOVER);
    CHECK(opt_find(m, len, 61, &v) == 7 && v[0] == 1 && !memcmp(&v[1], MAC, 6));
    CHECK(opt_find(m, len, 12, &v) == 9 && !memcmp(v, "esp-w5500", 9));
    CHECK(opt_find(m, len, 55, &v) >= 6);
    CHECK(opt_find(m, len, 50, &v) == 0 && opt_find(m, len, 54, &v) == 0);

    const uint8_t ci[4] = {192, 168, 1, 50}, srv[4] = {192, 168, 1, 1};
    len = w5500_proto_dhcp_build(m, 1, MAC, W5500_DHCPREQUEST, ci, NULL, NULL, NULL, "w5500-hw");
    CHECK(m[10] == 0 && !memcmp(&m[12], ci, 4));       /* renewing: ciaddr set, no BROADCAST */
    CHECK(opt_find(m, len, 61, &v) == 9 && v[0] == 0 && !memcmp(&v[1], "w5500-hw", 8));
    CHECK(opt_find(m, len, 12, &v) == 0);

    len = w5500_proto_dhcp_build(m, 1, MAC, W5500_DHCPREQUEST, NULL, ci, srv, NULL, NULL);
    CHECK(opt_find(m, len, 50, &v) == 4 && !memcmp(v, ci, 4));
    CHECK(opt_find(m, len, 54, &v) == 4 && !memcmp(v, srv, 4));

    /* over-long strings are clipped, never overflow the 576-byte message */
    char longname[200];
    memset(longname, 'x', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = 0;
    len = w5500_proto_dhcp_build(m, 1, MAC, W5500_DHCPREQUEST, NULL, ci, srv, longname, longname);
    CHECK(len <= W5500_DHCP_MSG_MAX);
    CHECK(opt_find(m, len, 12, &v) == 32);
}

/* Build a server reply the way a real server would */
static size_t make_reply(uint8_t *m, uint32_t xid, const uint8_t mac[6], uint8_t type, bool magic)
{
    memset(m, 0, W5500_DHCP_MSG_MAX);
    m[0] = 2; m[1] = 1; m[2] = 6;
    m[4] = xid >> 24; m[5] = xid >> 16; m[6] = xid >> 8; m[7] = xid;
    m[16] = 192; m[17] = 168; m[18] = 1; m[19] = 77;   /* yiaddr */
    memcpy(&m[28], mac, 6);
    uint8_t *p = &m[W5500_DHCP_FIXED_LEN];
    if (magic) {
        *p++ = 0x63; *p++ = 0x82; *p++ = 0x53; *p++ = 0x63;
    } else {
        p += 4;
    }
    *p++ = 53; *p++ = 1; *p++ = type;
    *p++ = 0;                                           /* PAD */
    *p++ = 54; *p++ = 4; *p++ = 192; *p++ = 168; *p++ = 1; *p++ = 1;
    *p++ = 51; *p++ = 4; *p++ = 0; *p++ = 1; *p++ = 0x51; *p++ = 0x80;    /* 86400 s */
    *p++ = 58; *p++ = 4; *p++ = 0; *p++ = 0; *p++ = 0xA8; *p++ = 0xC0;    /* 43200 s */
    *p++ = 59; *p++ = 4; *p++ = 0; *p++ = 1; *p++ = 0x27; *p++ = 0x50;    /* 75600 s */
    *p++ = 1;  *p++ = 4; *p++ = 255; *p++ = 255; *p++ = 255; *p++ = 0;
    *p++ = 3;  *p++ = 4; *p++ = 192; *p++ = 168; *p++ = 1; *p++ = 1;
    *p++ = 6;  *p++ = 8; *p++ = 1; *p++ = 1; *p++ = 1; *p++ = 1; *p++ = 8; *p++ = 8; *p++ = 8; *p++ = 8;
    *p++ = 15; *p++ = 3; *p++ = 'l'; *p++ = 'a'; *p++ = 'n';
    *p++ = 42; *p++ = 4; *p++ = 192; *p++ = 168; *p++ = 1; *p++ = 2;
    *p++ = 255;
    size_t len = (size_t)(p - m);
    return len < 300 ? 300 : len;
}

static void test_dhcp_parse(void)
{
    uint8_t m[W5500_DHCP_MSG_MAX];
    w5500_dhcp_reply_t r;
    size_t len = make_reply(m, 0xCAFEBABE, MAC, W5500_DHCPACK, true);
    CHECK(w5500_proto_dhcp_parse(m, len, 0xCAFEBABE, MAC, &r));
    CHECK(r.msg_type == W5500_DHCPACK);
    CHECK(r.yiaddr[0] == 192 && r.yiaddr[3] == 77);
    CHECK(r.server[3] == 1 && r.mask[2] == 255 && r.mask[3] == 0 && r.router[3] == 1);
    CHECK(r.dns[0] == 1 && r.dns2[0] == 8);
    CHECK(r.ntp[3] == 2);
    CHECK(!strcmp(r.domain, "lan"));
    CHECK(r.lease == 86400 && r.t1 == 43200 && r.t2 == 75600);

    CHECK(!w5500_proto_dhcp_parse(m, len, 0xCAFEBABF, MAC, &r));               /* other xid */
    const uint8_t other[6] = {0x02, 0, 0, 0, 0, 1};
    CHECK(!w5500_proto_dhcp_parse(m, len, 0xCAFEBABE, other, &r));             /* other client */
    CHECK(!w5500_proto_dhcp_parse(m, 200, 0xCAFEBABE, MAC, &r));               /* runt */
    len = make_reply(m, 5, MAC, W5500_DHCPACK, false);
    CHECK(!w5500_proto_dhcp_parse(m, len, 5, MAC, &r));                         /* no magic */
    len = make_reply(m, 5, MAC, W5500_DHCPNAK, true);
    CHECK(w5500_proto_dhcp_parse(m, len, 5, MAC, &r) && r.msg_type == W5500_DHCPNAK);

    /* truncated option at the end of the datagram: keep what was parsed, don't read past len */
    len = make_reply(m, 6, MAC, W5500_DHCPOFFER, true);
    size_t cut = W5500_DHCP_FIXED_LEN + 4 + 3 + 1 + 6 + 2;   /* inside the lease option */
    uint8_t *heap = malloc(cut);                              /* exact size so ASan sees overreads */
    memcpy(heap, m, cut);
    CHECK(w5500_proto_dhcp_parse(heap, cut, 6, MAC, &r) && r.msg_type == W5500_DHCPOFFER && r.lease == 0);
    free(heap);
}

/* ---------------- DNS ---------------- */

static void test_dns_build(void)
{
    uint8_t m[W5500_DNS_MSG_MAX];
    size_t len = w5500_proto_dns_build(m, 0x1234, "example.com");
    static const uint8_t q[] = {7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1};
    CHECK(len == 12 + sizeof(q));
    CHECK(m[0] == 0x12 && m[1] == 0x34 && m[2] == 0x01 && m[5] == 1);
    CHECK(!memcmp(&m[12], q, sizeof(q)));
    CHECK(w5500_proto_dns_build(m, 1, "example.com.") == len);      /* trailing dot = same query */

    char label64[80];
    memset(label64, 'a', 64);
    strcpy(label64 + 64, ".com");
    CHECK(w5500_proto_dns_build(m, 1, label64) == 0);
    CHECK(w5500_proto_dns_build(m, 1, "") == 0);
    CHECK(w5500_proto_dns_build(m, 1, "a..b") == 0);
    CHECK(w5500_proto_dns_build(m, 1, ".com") == 0);
}

/* response: question "www.example.com", CNAME -> example.com (compressed), A 93.184.215.14 TTL 300 */
static size_t make_dns(uint8_t *m, uint16_t id, uint8_t rcode, bool with_a)
{
    size_t i = 0;
    m[i++] = id >> 8; m[i++] = id & 0xFF;
    m[i++] = 0x81; m[i++] = 0x80 | rcode;               /* QR RD RA */
    m[i++] = 0; m[i++] = 1;                             /* QD */
    m[i++] = 0; m[i++] = with_a ? 2 : 1;                /* AN */
    m[i++] = 0; m[i++] = 0; m[i++] = 0; m[i++] = 0;
    static const uint8_t qname[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    memcpy(&m[i], qname, sizeof(qname));
    i += sizeof(qname);
    m[i++] = 0; m[i++] = 1; m[i++] = 0; m[i++] = 1;
    /* answer 1: www.example.com (ptr 0x0c) CNAME example.com (ptr to offset 16) */
    m[i++] = 0xC0; m[i++] = 0x0C;
    m[i++] = 0; m[i++] = 5; m[i++] = 0; m[i++] = 1;
    m[i++] = 0; m[i++] = 0; m[i++] = 0x0E; m[i++] = 0x10;   /* TTL 3600 */
    m[i++] = 0; m[i++] = 2; m[i++] = 0xC0; m[i++] = 16;
    if (with_a) {
        /* answer 2: example.com (ptr 16) A */
        m[i++] = 0xC0; m[i++] = 16;
        m[i++] = 0; m[i++] = 1; m[i++] = 0; m[i++] = 1;
        m[i++] = 0; m[i++] = 0; m[i++] = 0x01; m[i++] = 0x2C;   /* TTL 300 */
        m[i++] = 0; m[i++] = 4; m[i++] = 93; m[i++] = 184; m[i++] = 215; m[i++] = 14;
    }
    return i;
}

static void test_dns_parse(void)
{
    uint8_t m[W5500_DNS_MSG_MAX];
    uint8_t ip[4] = {0};
    uint32_t ttl = 0;
    size_t len = make_dns(m, 0xBEEF, 0, true);
    CHECK(w5500_proto_dns_parse(m, len, 0xBEEF, ip, &ttl) == W5500_DNS_OK);
    CHECK(ip[0] == 93 && ip[1] == 184 && ip[2] == 215 && ip[3] == 14 && ttl == 300);

    CHECK(w5500_proto_dns_parse(m, len, 0xBEEE, ip, &ttl) == W5500_DNS_BAD_PACKET);   /* other id */
    m[2] &= 0x7F;
    CHECK(w5500_proto_dns_parse(m, len, 0xBEEF, ip, &ttl) == W5500_DNS_BAD_PACKET);   /* a query */
    len = make_dns(m, 1, 3, false);
    CHECK(w5500_proto_dns_parse(m, len, 1, ip, &ttl) == W5500_DNS_NXDOMAIN);
    len = make_dns(m, 1, 2, false);
    CHECK(w5500_proto_dns_parse(m, len, 1, ip, &ttl) == W5500_DNS_SERVER_FAIL);
    len = make_dns(m, 1, 0, false);
    CHECK(w5500_proto_dns_parse(m, len, 1, ip, &ttl) == W5500_DNS_NO_ADDRESS);         /* CNAME only */

    /* every truncation of a valid reply must be rejected safely (ASan checks the reads) */
    len = make_dns(m, 7, 0, true);
    for (size_t cut = 0; cut < len; cut++) {
        uint8_t *heap = malloc(cut ? cut : 1);
        memcpy(heap, m, cut);
        w5500_dns_result_t r = w5500_proto_dns_parse(heap, cut, 7, ip, &ttl);
        CHECK(r != W5500_DNS_OK);
        free(heap);
    }
    /* compression loop / reserved label type must not hang or overread */
    len = make_dns(m, 8, 0, true);
    m[12] = 0x80;                                       /* reserved label type 10xxxxxx */
    CHECK(w5500_proto_dns_parse(m, len, 8, ip, &ttl) == W5500_DNS_BAD_PACKET);
}

static unsigned sum8(const uint8_t *k)
{
    unsigned t = 0;
    for (int i = 0; i < 8; i++) {
        t += k[i];
    }
    return t;
}

static void test_buf_layout(void)
{
    /* W5500 datasheet v1.1.0, 4.2 pp.52-53: sizes 0/1/2/4/8/16 KB, total <= 16 KB per direction */
    const uint8_t def[8] = {2, 2, 2, 2, 2, 2, 2, 2};
    const uint8_t one16[8] = {16, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t last16[8] = {0, 0, 0, 0, 0, 0, 0, 16};
    const uint8_t zero[8] = {0};
    const uint8_t over[8] = {4, 2, 2, 2, 2, 2, 2, 2};        /* 18 KB */
    const uint8_t bad3[8] = {3, 2, 2, 2, 2, 2, 2, 1};        /* 3 is not a valid size */
    const uint8_t bad32[8] = {32, 0, 0, 0, 0, 0, 0, 0};
    CHECK(w5500_proto_buf_layout_ok(def));
    CHECK(w5500_proto_buf_layout_ok(one16));
    CHECK(w5500_proto_buf_layout_ok(last16));
    CHECK(w5500_proto_buf_layout_ok(zero));
    CHECK(!w5500_proto_buf_layout_ok(over));
    CHECK(!w5500_proto_buf_layout_ok(bad3));
    CHECK(!w5500_proto_buf_layout_ok(bad32));
    CHECK(!w5500_proto_buf_layout_ok(NULL));

    /* Every preset is valid and uses the full 16 KB each way (no idle memory) */
    const uint8_t want_single[8] = {8, 2, 1, 1, 1, 1, 1, 1};
    const uint8_t want_hybrid[8] = {4, 2, 2, 2, 2, 2, 1, 1};
    int n = 0;
    for (int p = 0; p < 16; p++) {
        uint8_t tx[8], rx[8];
        if (!w5500_proto_buf_preset(p, tx, rx)) {
            continue;
        }
        n++;
        CHECK(w5500_proto_buf_layout_ok(tx) && w5500_proto_buf_layout_ok(rx));
        CHECK(sum8(tx) == 16 && sum8(rx) == 16);
        CHECK(tx[0] >= 2 && rx[0] >= 2);                     /* socket 0 can carry a full frame */
        if (p == 1) {
            CHECK(memcmp(tx, want_single, 8) == 0);
        }
        if (p == 3) {
            CHECK(memcmp(tx, want_hybrid, 8) == 0);
        }
    }
    CHECK(n == 4);
    uint8_t tx[8], rx[8];
    CHECK(!w5500_proto_buf_preset(-1, tx, rx));
    CHECK(!w5500_proto_buf_preset(4, tx, rx));
    CHECK(!w5500_proto_buf_preset(0, NULL, rx));
}

int main(void)
{
    test_buf_layout();
    test_ip_from_str();
    test_checksum();
    test_ntp();
    test_dhcp_build();
    test_dhcp_parse();
    test_dns_build();
    test_dns_parse();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
