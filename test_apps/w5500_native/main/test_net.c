/*
 * W5500 on-target tests that need a cable to a network with DHCP and Internet access: [net].
 * Each test brings the link and a DHCP lease up itself, so any one can run alone.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include "unity.h"
#include "w5500.h"
#include "w5500_socket.h"
#include "w5500_net.h"
#include "test_common.h"

#define LINK_TIMEOUT_MS  10000
#define DHCP_TIMEOUT_MS  20000

static w5500_handle_t net_up(w5500_dhcp_info_t *info)
{
    w5500_config_t cfg = test_w5500_config();
    w5500_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_new(&cfg, &h));
    TEST_ASSERT_EQUAL_MESSAGE(ESP_OK, w5500_wait_link(h, LINK_TIMEOUT_MS), "no link: check the cable");
    w5500_dhcp_config_t dcfg = {.hostname = "w5500-test"};
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dhcp_start(h, &dcfg));
    TEST_ASSERT_EQUAL_MESSAGE(ESP_OK, w5500_dhcp_wait_bound(h, DHCP_TIMEOUT_MS), "no DHCP lease");
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dhcp_get_info(h, info));
    printf("lease " W5500_IPSTR " gw " W5500_IPSTR " dns " W5500_IPSTR " for %lu s\n", W5500_IP2STR(info->ip),
           W5500_IP2STR(info->gateway), W5500_IP2STR(info->dns), (unsigned long)info->lease_s);
    return h;
}

static void net_down(w5500_handle_t h)
{
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dhcp_stop(h));                   /* sends RELEASE */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_del(h));
}

TEST_CASE("DHCP: lease with address, mask, gateway and DNS; SIPR matches", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    TEST_ASSERT_NOT_EQUAL(0, info.ip[0]);
    TEST_ASSERT_NOT_EQUAL(0, info.netmask[0]);
    TEST_ASSERT_NOT_EQUAL(0, info.lease_s);
    uint8_t ip[4], mask[4], gw[4];
    TEST_ASSERT_EQUAL(ESP_OK, w5500_get_ip(h, ip, mask, gw));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(info.ip, ip, 4);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(info.gateway, gw, 4);
    net_down(h);
}

TEST_CASE("ping the gateway (IPRAW/ICMP)", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    int ok = 0;
    for (uint16_t seq = 1; seq <= 4; seq++) {
        uint32_t rtt = 0;
        if (w5500_ping(h, info.gateway, seq, 32, 2000, &rtt) == ESP_OK) {
            printf("reply seq %u: %lu ms\n", seq, (unsigned long)rtt);
            ok++;
        }
    }
    net_down(h);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(3, ok);                         /* allow one lost reply */
}

TEST_CASE("DNS resolve (cache hit on the second call)", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    uint8_t a[4] = {0}, b[4] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dns_resolve(h, CONFIG_TEST_NET_DNS_HOST, NULL, a, 5000));
    printf(CONFIG_TEST_NET_DNS_HOST " = " W5500_IPSTR "\n", W5500_IP2STR(a));
    TEST_ASSERT_NOT_EQUAL(0, a[0]);
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dns_resolve(h, CONFIG_TEST_NET_DNS_HOST, NULL, b, 1));   /* cached */
    TEST_ASSERT_EQUAL_HEX8_ARRAY(a, b, 4);
    TEST_ASSERT_NOT_EQUAL(ESP_OK, w5500_dns_resolve(h, "no-such-host.invalid", NULL, b, 5000));
    net_down(h);
}

TEST_CASE("SNTP one-shot sync", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    int64_t offset_us = 0;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sntp_sync(h, CONFIG_TEST_NET_NTP_SERVER, 10000, &offset_us));
    printf("clock offset %lld ms\n", (long long)(offset_us / 1000));
    TEST_ASSERT_TRUE(w5500_sntp_synced(h));
    net_down(h);
}

TEST_CASE("TCP: HTTP HEAD over a hardware socket, then graceful close", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    uint8_t ip[4];
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dns_resolve(h, CONFIG_TEST_NET_DNS_HOST, NULL, ip, 5000));
    int sn = -1;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_TCP, 0, NULL, &sn));
    TEST_ASSERT_EQUAL(ESP_OK, w5500_tcp_connect(h, sn, ip, CONFIG_TEST_NET_TCP_PORT, 5000));

    const char req[] = "HEAD / HTTP/1.1\r\nHost: " CONFIG_TEST_NET_DNS_HOST "\r\nConnection: close\r\n\r\n";
    size_t sent = 0;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_tcp_send(h, sn, req, sizeof(req) - 1, &sent, 5000));
    TEST_ASSERT_EQUAL(sizeof(req) - 1, sent);

    char buf[256] = {0};
    size_t got = 0;
    TEST_ASSERT_EQUAL(ESP_OK, w5500_tcp_recv(h, sn, buf, sizeof(buf) - 1, &got, 5000));
    printf("%.*s\n", (int)(strchr(buf, '\r') ? strchr(buf, '\r') - buf : (long)got), buf);
    TEST_ASSERT_EQUAL(0, strncmp(buf, "HTTP/1.", 7));
    w5500_tcp_disconnect(h, sn, 3000);                               /* peer may already have closed */
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_close(h, sn));
    net_down(h);
}

TEST_CASE("poll: two TCP connections and a UDP socket in one wait", "[net]")
{
    w5500_dhcp_info_t info;
    w5500_handle_t h = net_up(&info);
    uint8_t ip[4];
    TEST_ASSERT_EQUAL(ESP_OK, w5500_dns_resolve(h, CONFIG_TEST_NET_DNS_HOST, NULL, ip, 5000));
    int t[2], u = -1;
    const char req[] = "HEAD / HTTP/1.1\r\nHost: " CONFIG_TEST_NET_DNS_HOST "\r\nConnection: close\r\n\r\n";
    for (int i = 0; i < 2; i++) {
        size_t sent;
        TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_TCP, 0, NULL, &t[i]));
        TEST_ASSERT_EQUAL(ESP_OK, w5500_tcp_connect(h, t[i], ip, CONFIG_TEST_NET_TCP_PORT, 5000));
        TEST_ASSERT_EQUAL(ESP_OK, w5500_tcp_send(h, t[i], req, sizeof(req) - 1, &sent, 5000));
    }
    TEST_ASSERT_EQUAL(ESP_OK, w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_UDP, 40500, NULL, &u));

    w5500_pollfd_t fds[3] = {{.sn = t[0], .events = W5500_POLL_READ}, {.sn = t[1], .events = W5500_POLL_READ},
                             {.sn = u, .events = W5500_POLL_READ}};
    bool seen[2] = {false, false};
    for (int round = 0; round < 10 && !(seen[0] && seen[1]); round++) {
        int ready = 0;
        if (w5500_poll(h, fds, 3, 5000, &ready) != ESP_OK) {
            break;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].revents & W5500_POLL_READ) {
                char b[128];
                size_t got = 0;
                w5500_tcp_recv(h, t[i], b, sizeof(b), &got, 0);
                seen[i] = seen[i] || got > 0;
            }
        }
        TEST_ASSERT_EQUAL(0, fds[2].revents & W5500_POLL_READ);      /* nothing sent to the UDP port */
    }
    for (int i = 0; i < 2; i++) {
        w5500_sock_close(h, t[i]);
    }
    w5500_sock_close(h, u);
    net_down(h);
    TEST_ASSERT_TRUE(seen[0] && seen[1]);
}
