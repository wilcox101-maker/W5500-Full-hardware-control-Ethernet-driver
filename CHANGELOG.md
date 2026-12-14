# Changelog

## Unreleased
- Socket buffer layout: `w5500_set_buffers` re-splits the 32 KB at runtime (every socket closed, as in WIZnet's
  `wizchip_init`), `w5500_get_buffers`, and presets (`W5500_BUF_BALANCED`, `SINGLE_STREAM` 8/2/1/1/1/1/1/1,
  `NETIF_ONLY`, `HYBRID`), each using the full 16 KB. Layout validation moved to the host-tested proto module.
- `test_apps/w5500_native`: on-target Unity test app (IDF 5.5 and 6.x) for the blue 2x5 module on the C5 bench:
  15 tests in `[chip]` `[spi]` `[sock]` `[phy]` (module only) and `[net]` (DHCP network), with a pytest-embedded
  runner. Assertions cite the W5500 datasheet v1.1.0. Built in CI (smoke: IDF 5.5 C5).
- CI builds the example for ESP32-C5 (default and hybrid); example pin defaults for the C5 avoid its strapping pins.
- **ESP-IDF v5.5 support** (the Poseidon baseline; v6.x stays supported). The minimum is now IDF 5.5. The TLS client seeds a CTR-DRBG and calls `mbedtls_ssl_conf_rng` on mbedTLS 3; mbedTLS 4 keeps using PSA. No other code changed: the `esp_eth` MAC/PHY vtable is the same on both.
- `examples/buoy_netif`: lwIP netif only, Node:Buoy bench pins (C5: SCLK 6, MOSI 5, MISO 4, CS 10, INT 9, no RST) at 8 MHz, DHCP with a 12 s static fallback, SNTP, an HTTP status page on port 80, and Wi-Fi running alongside.
- `buoy_netif`: RST defaults to GPIO 8 for the blue 2x5-header test module (PSPE, 2026-12-09); `poll_nowifi` keeps covering RST -1.
- CI: the build matrix now covers IDF 5.5 (C5, S3, and both Buoy configs) and IDF 6.1.

## 3.0.0 (2026-12-09)

First repository release. The component is `components/w5500_native`.

### Added
- Hardware socket API: TCP, UDP (unicast/broadcast/multicast + IGMP), IPRAW, MACRAW, on all 8 sockets.
- Non-blocking I/O, `w5500_poll()`, per-socket event callbacks.
- TCP flush and half-close (`w5500_tcp_shutdown`), and non-blocking connect with `w5500_tcp_connect_result`.
- Prompt failure of blocking TCP calls on link loss, plus a LINKDOWN socket event.
- DHCP client: ARP conflict probe with DECLINE, RELEASE on stop, renew/rebind, NTP/domain/second-DNS options, configurable client ID.
- DNS resolver with TTL cache and secondary-server fallback.
- SNTP (one-shot and periodic), ping (IPRAW/ICMP).
- TLS client over hardware sockets (mbedTLS 4, certificate bundle or custom CA).
- Hybrid mode: lwIP/esp_netif on socket 0 alongside hardware sockets 1–7.
- Component Kconfig: `W5500_NATIVE_TCP_TX_OVERLAP`, `W5500_NATIVE_SENDOK_SPIN_US`.
- Pure protocol module (`w5500_proto.c`) with 149 host unit tests (ASan + UBSan).
- CI: host tests and an ESP-IDF v6.1.1 build matrix (ESP32, ESP32-S3, ESP32-C3, ESP32-C6).
- Docs: API, architecture, verification record, hardware test plan, comparison/roadmap.

### Fixed (review sweep, see docs/VERIFICATION.md)
- Tick-rounding busy loops at 100 Hz (soft reset wait, event task period, RSTn release).
- Slow datagram/MACRAW TX without INTn: SEND_OK is now busy-polled directly.
- CLOSE racing an in-flight SEND.
- Socket callbacks and MSS leaking to the next owner of a socket.
- Spin after a link flap from a stale LINKDOWN flag.
- `w5500_ip_from_str` writing partial output on failure.
- TCP TX now follows WIZnet's ioLibrary order by default; overlap is opt-in.
- Example: single-SPI-host chips, missing `mbedtls` requirement.

### Changed
- Component renamed from `w5500` to `w5500_native` to avoid clashing with `espressif/w5500`.
- `w5500_set_dns()` / `w5500_get_dns()` take primary and secondary servers.
- `w5500_dhcp_get_lease()` replaced by `w5500_dhcp_get_info()`.
- `w5500_ping()` no longer reports TTL (IPRAW strips the IP header).

### Removed
- PPPoE register API (out of scope).

## 2.0.0 (development)
- Native driver on the W5500 hardwired TCP/IP stack: sockets, DHCP, DNS, ping, PHY, interrupts, PPPoE registers.

## 1.0.0 (development, superseded)
- `esp_eth` MAC/PHY driver using socket 0 MACRAW only. Superseded by hybrid mode in 3.0.0.
