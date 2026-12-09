# Comparison with existing projects, and roadmap

Surveyed December 2026.

| | **This driver** (`w5500_native`) | **espressif/w5500** ([esp-eth-drivers](https://github.com/espressif/esp-eth-drivers/tree/master/w5500)) | **wiznet/wsm_driver** ([GitHub](https://github.com/Wiznet/wsm_driver)) | **WIZnet ioLibrary** ([GitHub](https://github.com/Wiznet/ioLibrary_Driver)) |
|---|---|---|---|---|
| What it is | Native ESP-IDF driver for the hardware stack, plus optional lwIP | `esp_eth` MAC/PHY (MACRAW only) | ESP-IDF SPI/QSPI port layer for ioLibrary | Portable C driver and application protocols |
| Hardware TCP/IP sockets | Yes, own API | No (bypassed) | Yes, via ioLibrary | Yes |
| lwIP / esp_netif | Hybrid: socket 0, alongside sockets 1–7 | Yes (whole chip) | Backend *instead of* hardware sockets | No |
| BSD socket API | Via lwIP in hybrid mode | Via lwIP | Optional `--wrap` onto hardware sockets (no select/poll) | ioLibrary's own BSD-like API |
| Multi-socket wait | `w5500_poll` + per-socket callbacks | n/a | No | No (polling) |
| Thread safety | Per-socket locks, SPI lock | esp_eth | Single-threaded ioLibrary | Single-threaded |
| DHCP / DNS / SNTP | Built in (ARP conflict check, cache, secondary DNS) | lwIP's | ioLibrary's | Yes |
| TLS | Built in (mbedTLS 4 BIO) | via esp-tls | Example | No |
| Chips | W5500 | W5500 | W5500, W6300 (QSPI) | W5100/S, W5200, W5300, W5500, W6100, W6300 |
| Targets | ESP32, -S3, -C3, -C6 built in CI | All with SPI | ESP32-S3 | Any |
| Hardware-tested | **Not yet** | Yes | Yes | Yes |

## Lessons taken from these projects in the review sweep

- **Reset timing** (esp-eth-drivers `c3eb0b3`, `ba7e49c`): delays must never undershoot. `pdMS_TO_TICKS(1)` is 0 ticks at the default 100 Hz tick rate. This driver now uses tick-safe helpers everywhere (`w5500_ticks_min`, `w5500_ticks_ceil`).
- **TX completion latency** (esp-eth-drivers `c45be33`, "poor performance in 10M mode"): busy-poll SEND_OK for a bounded, speed-appropriate window instead of waiting for an interrupt round-trip. Done here (`CONFIG_W5500_NATIVE_SENDOK_SPIN_US`).
- **CLOSE racing SEND** (esp-eth-drivers WIZnet MAC stop path): let an in-flight SEND finish before CLOSE. Done here (`w5500_settle_tx`).
- **Sn_SR offset** (esp-eth-drivers `39a21e8`, Sn_SR wrongly at 0x0004): this driver already used 0x0003, which matches WIZnet's ioLibrary.
- **Corrupted MACRAW/packet-info header:** sync `RX_RD` to `RX_WR` and RECV. Same approach here.
- **ioLibrary erratum #1 in `close()`:** applies to the W5300 only (`#if _WIZCHIP_ == 5300`); WIZnet staff confirmed the W5500 doesn't have it. No workaround needed.
- **ioLibrary `send()` order:** waits for the previous SEND_OK before writing new data. This is now the default here; the overlapped variant is opt-in.

## Roadmap / opportunities not taken yet

| Item | Notes |
|---|---|
| Hardware validation | First priority: see HARDWARE_TEST_PLAN.md |
| Throughput benchmark | iperf-style TCP/UDP numbers at 10/100 Mbps, INT vs polling, overlap on/off |
| BSD socket shim over hardware sockets | wsm_driver offers `--wrap`. Here, hybrid mode already gives real BSD sockets through lwIP; a shim would add `select`/`poll` over hardware sockets |
| W6100 / W6300 | Same register model family; W6300 adds QSPI and IPv6 (wsm_driver supports W6300) |
| Application protocols on hardware sockets | HTTP server, MQTT, TFTP, mDNS examples (wsm_driver ships ioLibrary ports). In hybrid mode ESP-IDF's own implementations already work |
| TLS client certificates (mutual TLS), session resumption | Not implemented |
| Kconfig-driven default pins/config for the component | Example-level only today |
| Test app on target (pytest-embedded) | Automated on-device tests like esp-eth-drivers' `test_apps` |
| PPPoE negotiation, Wake-on-LAN | Out of scope by decision |
