# API reference

All functions return `esp_err_t` unless noted. Timeouts are in milliseconds:

- `W5500_NONBLOCK` (0) never waits, and `ESP_ERR_TIMEOUT` means "would block".
- `W5500_WAIT_FOREVER` waits indefinitely.

IPv4 addresses are `uint8_t[4]` in network order (`{192,168,1,50}`). Use `W5500_IPSTR` and `W5500_IP2STR(ip)` to print them.

Every call is thread-safe. Calls on the same socket are serialised; different sockets run concurrently.

## w5500.h: device, configuration, PHY, events, diagnostics

| Function | Purpose |
|---|---|
| `w5500_new(cfg, &h)` | Reset (RSTn pulse and soft reset), check VERSIONR = 0x04, apply the buffer layout, MAC and interrupt masks, start the event task |
| `w5500_del(h)` | Stop DHCP and SNTP, close sockets, free everything (call `w5500_netif_del` first in hybrid mode) |
| `w5500_soft_reset(h)` | MR.RST, then re-apply the stored configuration; all sockets are closed |
| `w5500_set_mac` / `w5500_get_mac` | SHAR (default: the ESP32's eFuse Ethernet MAC) |
| `w5500_set_ip` / `w5500_get_ip` | SIPR / SUBR / GAR (NULL leaves a field unchanged) |
| `w5500_set_dns` / `w5500_get_dns` | Primary and secondary DNS servers for the resolver |
| `w5500_set_retry(h, rtr_100us, rcr)` | Retransmission timeout and retry count (defaults 2000 = 200 ms, 8) |
| `w5500_set_ping_block` | MR.PB: don't answer ICMP echo |
| `w5500_set_force_arp` | MR.FARP: ARP before every send |
| `w5500_set_int_level` | INTLEVEL: minimum INTn de-assert interval |
| `w5500_phy_set_mode(h, mode)` | `W5500_PHY_AUTO`, `_10_HALF`, `_10_FULL`, `_100_HALF`, `_100_FULL`, `_100_HALF_AUTO`, `_POWER_DOWN` |
| `w5500_phy_use_pins` | Hand PHY configuration back to the PMODE[2:0] straps |
| `w5500_phy_reset` | Pulse the PHY reset, keeping the current mode |
| `w5500_phy_get_status` | Link, speed, duplex, mode |
| `w5500_wait_link(h, ms)` | Block until the link is up |
| `w5500_set_event_cb` | Chip events: `LINK_UP/DOWN`, `IP_CONFLICT`, `UNREACHABLE` (with UIPR/UPORTR), `DHCP_BOUND/LOST` |
| `w5500_raw_read` / `w5500_raw_write(h, bsb, offset, buf, len)` | Any block: 0 = common, 4n+1/2/3 = socket n registers / TX buffer / RX buffer |
| `w5500_dump_regs` | Log all common and socket registers |
| `w5500_get_version` (`uint8_t`) | VERSIONR |
| `w5500_get_unreachable` | Last ICMP-unreachable destination |
| `w5500_ip_from_str` | Strict "a.b.c.d" parser |
| `w5500_buf_preset(preset, tx, rx)` | Fill a layout with a preset (see "Socket buffer sizing") |
| `w5500_set_buffers(h, tx, rx)` | Re-split the socket memory at runtime; every socket closed, or `ESP_ERR_INVALID_STATE` |
| `w5500_get_buffers(h, tx, rx)` | Current layout |

`w5500_config_t` fields:

- **SPI:** host, pins, `clock_hz` (up to 80 MHz), `spi_mode` (0 or 3), `init_spi_bus`, `exclusive_bus`.
- **Pins:** `int_gpio`, `rst_gpio` (-1 = not used).
- **Event task:** `poll_period_ms`, `link_check_ms`, task stack and priority.
- **Buffers:** `tx_buf_kb[8]`, `rx_buf_kb[8]` (see "Socket buffer sizing" below; `w5500_buf_preset` fills them).
- **MAC:** `mac` (NULL = eFuse).
- **Defaults:** start from `W5500_DEFAULT_CONFIG()`.

### Socket buffer sizing

The chip has 16 KB of TX and 16 KB of RX memory. Each socket gets 0, 1, 2, 4, 8 or 16 KB per direction, each
direction totals at most 16 KB, and the reset layout is 2 KB x 8. The memory is assigned sequentially from socket 0
to socket 7 (W5500 datasheet v1.1.0, 3.3 p.31 and 4.2 pp.52-53), so resizing one socket moves every later socket's
window. That is why `w5500_set_buffers` needs every socket closed (the hybrid interface stopped, no DHCP/DNS/SNTP/ping
in progress), as WIZnet's ioLibrary does by setting sizes only in `wizchip_init` after a software reset. The
host never addresses buffer memory absolutely: each socket's TX/RX block is selected by its own BSB and the 16-bit
pointer wraps at that socket's size, so no driver state depends on the window positions.

| Preset | TX = RX (KB, sockets 0-7) | Use |
|---|---|---|
| `W5500_BUF_BALANCED` | 2/2/2/2/2/2/2/2 | Reset layout; many light connections (telemetry, MQTT) |
| `W5500_BUF_SINGLE_STREAM` | 8/2/1/1/1/1/1/1 | One bulk transfer on socket 0 (HTTP download/upload) plus light sockets |
| `W5500_BUF_NETIF_ONLY` | 16/0/0/0/0/0/0/0 | lwIP on socket 0 only (`examples/buoy_netif`) |
| `W5500_BUF_HYBRID` | 4/2/2/2/2/2/1/1 | lwIP on socket 0 plus hardware sockets 1-7 |

Every preset uses all 16 KB each way. TX and RX may differ: copy a preset and edit it (for example 8 KB TX / 2 KB RX
for an uploader). Sizing rules of thumb:

- **TCP:** at least 2 x MSS (MSS 1460 bytes, so 4 KB) to keep a full window in flight; 8 KB or more for bulk transfers.
- **UDP:** a datagram must fit the TX buffer (`w5500_sendto` returns `ESP_ERR_INVALID_SIZE` otherwise).
- **MACRAW / hybrid socket 0:** at least 2 KB each way, to hold one full Ethernet frame plus its 2-byte header.
- **0 KB:** the socket is never picked by `W5500_SOCK_ANY`; use it to give memory to the others.

## w5500_socket.h: hardware sockets

| Function | Purpose |
|---|---|
| `w5500_sock_open(h, sn, type, port, opts, &sn)` | `sn = W5500_SOCK_ANY` picks a free socket. Type is `TCP`, `UDP`, `IPRAW` or `MACRAW` (socket 0 only). `opts` NULL means defaults |
| `w5500_sock_close` | Immediate close (no FIN); drops the socket's callback |
| `w5500_tcp_listen` / `w5500_tcp_accept` | Passive open. No accept queue: the listening socket becomes the connection |
| `w5500_tcp_connect` | Active open; `W5500_NONBLOCK` returns after CONNECT |
| `w5500_tcp_connect_result` | `ESP_OK` established, `ESP_ERR_TIMEOUT` in progress, `ESP_FAIL` failed |
| `w5500_tcp_send(h, sn, buf, len, &sent, ms)` | Queue data and issue SEND without waiting for completion. A partial send returns `ESP_OK` with `*sent < len` |
| `w5500_tcp_flush` | Wait for the last SEND_OK |
| `w5500_tcp_recv` | `ESP_OK` with 0 bytes = EOF (FIN or RST). `ESP_FAIL` = chip retransmission timeout |
| `w5500_tcp_shutdown` | Send FIN and keep receiving |
| `w5500_tcp_disconnect` | Flush, FIN, wait for the peer, release the socket |
| `w5500_tcp_send_keepalive` | SEND_KEEP |
| `w5500_tcp_get_peer` | Sn_DIPR / Sn_DPORT |
| `w5500_sendto` | UDP datagram, IPRAW payload or MACRAW frame. Reports ARP failure as `ESP_ERR_TIMEOUT` |
| `w5500_udp_sendto_mac` | SEND_MAC (no ARP) |
| `w5500_recvfrom` | One datagram/packet/frame. Truncated → `ESP_ERR_INVALID_SIZE` (data returned) |
| `w5500_peek_len` | Length of the next datagram without consuming it |
| `w5500_poll(h, fds, n, ms, &ready)` | `W5500_POLL_READ` / `_WRITE`, revents add `_ERR` |
| `w5500_sock_set_callback` | `W5500_SOCK_EVT_CON/DISCON/RECV/TIMEOUT/SENDOK/LINKDOWN`, called from the event task |
| `w5500_sock_get_info` | Sn_SR, port, TX free, RX pending, buffer sizes |
| `w5500_sock_status_str` (`const char *`) | Sn_SR as text |
| `w5500_sock_set_ttl` / `_tos` / `_keepalive` | Runtime IP/TCP options |

`w5500_sock_opts_t` fields:

- **TCP:** `no_delayed_ack`, `mss`, `keepalive_5s`.
- **UDP:** `block_broadcast`, `multicast`, `igmp_v1`, `block_unicast`, `mcast_ip`, `mcast_port`.
- **IPRAW:** `ip_proto`.
- **MACRAW:** `mac_filter`, `block_multicast`, `block_ipv6`.
- **All IP sockets:** `ttl`, `tos`, `frag`.

## w5500_net.h: DHCP, DNS, SNTP, ping

| Function | Purpose |
|---|---|
| `w5500_dhcp_start(h, cfg)` | Background client. `cfg` may be NULL; fields are `hostname`, `client_id`, `retry_timeout_ms`, `max_retries`, `skip_conflict_check` |
| `w5500_dhcp_stop` | Sends DHCPRELEASE if bound |
| `w5500_dhcp_wait_bound` | Block until bound |
| `w5500_dhcp_get_info` | IP, mask, gateway, DNS 1/2, server, NTP, domain, lease/T1/T2 |
| `w5500_dns_resolve(h, name, server, ip, ms)` | A record. `server` NULL = primary, then secondary. Cached for the TTL, clamped to 30 s–1 h |
| `w5500_dns_cache_clear` (`void`) | |
| `w5500_sntp_sync(h, server, ms, &offset_us)` | One query; sets the system clock. `server` NULL = the DHCP NTP server, else pool.ntp.org |
| `w5500_sntp_start` / `w5500_sntp_stop` | Periodic sync task (interval ≥ 15 s) |
| `w5500_sntp_synced` (`bool`) | True once a sync has succeeded |
| `w5500_ping(h, ip, seq, payload, ms, &rtt)` | ICMP echo over IPRAW |

## w5500_tls.h: TLS client

| Function | Purpose |
|---|---|
| `w5500_tls_connect(h, host, port, cfg, &t)` | DNS, TCP and handshake. `cfg` fields: `ca_pem`, `use_crt_bundle`, `skip_verify` (testing only), `sni`, `timeout_ms`, `local_port` |
| `w5500_tls_write` | Writes the whole buffer |
| `w5500_tls_read` | `ESP_OK` with 0 bytes = session closed |
| `w5500_tls_close` | close_notify, then TCP disconnect |
| `w5500_tls_get_socket` (`int`) / `w5500_tls_pending` (`size_t`) | For use with `w5500_poll` |

Certificate checks need the real time, so run SNTP before connecting.

## w5500_netif.h: hybrid lwIP mode

| Function | Purpose |
|---|---|
| `w5500_netif_new(h, cfg, &netif, &eth)` | Reserve socket 0, install `esp_eth` on it and attach an `esp_netif` (DHCP client on by default) |
| `w5500_netif_start` / `_stop` | `esp_eth_start` / `esp_eth_stop` |
| `w5500_netif_del(h, netif, eth)` | Tear down and release socket 0 |

lwIP and the hardware stack share the MAC address but must use different IPv4 addresses. If both use DHCP, give the hardware client a distinct `client_id`.

## Kconfig (component)

| Option | Default | Meaning |
|---|---|---|
| `W5500_NATIVE_TCP_TX_OVERLAP` | n | Copy the next TCP chunk while the previous SEND is in flight (experimental) |
| `W5500_NATIVE_SENDOK_SPIN_US` | 2000 | Busy-poll window for SEND_OK before falling back to events |
