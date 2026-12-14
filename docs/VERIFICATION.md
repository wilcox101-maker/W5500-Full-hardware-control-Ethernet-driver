# Verification record

What has been checked, how, and what hasn't. Last updated for v3.0.0 (December 2026).

## Sources the implementation was checked against

| Item | Source |
|---|---|
| Register addresses and bit values (common and socket) | WIZnet ioLibrary_Driver `Ethernet/W5500/w5500.h` (every offset and bit cross-checked) |
| Socket command sequences (open, listen, connect, send, recv, disconnect, close) | ioLibrary `Ethernet/socket.c` |
| PHY mode change and reset sequence; power-down = OPMDC `110` | ioLibrary `wizchip_conf.c` (`wizphy_setphyconf`, `wizphy_reset`) |
| `Sn_PROTO` at socket offset 0x0014 (reserved in the datasheet map) | WIZnet application note "How to implement IPRAW for W5500" |
| UDP / IPRAW / MACRAW packet-info header layouts | ioLibrary `recvfrom()` |
| DHCP conflict check (ARP probe via UDP send while SIPR = 0.0.0.0) | ioLibrary `Internet/DHCP/dhcp.c` `check_DHCP_leasedIP()` |
| Reset timing, TX-done polling, CLOSE vs SEND, Sn_SR offset | espressif/esp-eth-drivers W5500 / wiznet_common history |
| `esp_eth` MAC/PHY interface, netif glue, buffer ownership | ESP-IDF v6.1.1 and release/v5.5 `components/esp_eth` (identical MAC/PHY vtables) |
| mbedTLS API (no `ssl_conf_rng` in v4; CTR-DRBG + `ssl_conf_rng` in v3; BIO, error codes) | the mbedTLS commits pinned by ESP-IDF v6.1.1 (4.x) and release/v5.5 (3.6) |

There is no published W5500 errata sheet. ioLibrary's "erratum 1" workaround in `close()` is W5300-only.

## Automated checks (all passing)

| Check | Result |
|---|---|
| Host unit tests, `make -C test/host` (ASan + UBSan, `-Werror`) | 149 checks, 0 failures |
| `idf.py build`, ESP-IDF v5.5 and v6.1.1, component compiled with `-Wall -Wextra -Wshadow` | see the matrices below |

| Target | Config | Result | App image | Partition free |
|---|---|---|---|---|
| esp32s3 | default (DHCP, INTn) | 0 errors, 0 warnings | 0x7E420 | 51% |
| esp32s3 | hybrid (lwIP on socket 0) | 0 errors, 0 warnings | 0xB0E10 | 31% |
| esp32s3 | polling, static IP, TX overlap, no spin | 0 errors, 0 warnings | 0x7D5B0 | 51% |
| esp32 | default | 0 errors, 0 warnings | 0x76150 | 54% |
| esp32c3 | default | 0 errors, 0 warnings | 0x80260 | 50% |
| esp32c6 | hybrid | 0 errors, 0 warnings | 0xBED90 | 25% |
| esp32c5 | default | 0 errors, 0 warnings | 0x85A00 | 48% |
| esp32c5 | hybrid | 0 errors, 0 warnings | 0xBDE30 | 26% |

ESP-IDF release/v5.5 (a45de8cc, 2026-12-09), the Poseidon baseline:

| Example | Target | Config | Result | App image | Partition free |
|---|---|---|---|---|---|
| demo | esp32c5 | default | 0 errors, 0 warnings | 0x86910 | 47% |
| demo | esp32c5 | hybrid | 0 errors, 0 warnings | 0xC1100 | 25% |
| demo | esp32s3 | default | 0 errors, 0 warnings | 0x80390 | 50% |
| demo | esp32s3 | hybrid | 0 errors, 0 warnings | 0xB3690 | 30% |
| demo | esp32s3 | polling, static IP, TX overlap, no spin | 0 errors, 0 warnings | 0x7F500 | 50% |
| buoy_netif | esp32c5 | default (Buoy bench pins, Wi-Fi on) | 0 errors, 0 warnings | 0x1051B0 | 30% of 1.5 MB |
| buoy_netif | esp32c5 | poll_nowifi (INT -1, no Wi-Fi, no fallback) | 0 errors, 0 warnings | 0x800A0 | 66% of 1.5 MB |

`buoy_netif` on v6.1.1 (esp32c5): default 0x1077F0 (30%), poll_nowifi 0x75B60 (69%), 0 warnings.

## Defects found and fixed in the review sweep

| # | Defect | Effect | Fix |
|---|---|---|---|
| 1 | Soft-reset wait used `vTaskDelay(pdMS_TO_TICKS(1))`, which is 0 ticks at the default 100 Hz tick | Busy loop; reset timeout could expire after a few ms of SPI reads | Time-based wait with 1-tick sleeps |
| 2 | Event task waited `pdMS_TO_TICKS(poll_period_ms)`; a period under 10 ms gives 0 ticks | Event task spins and starves lower-priority tasks (watchdog risk) | `w5500_ticks_ceil()`, minimum 1 tick |
| 3 | RSTn release wait could undershoot by up to a tick | Possible early SPI access after reset | `w5500_ticks_min()`, never shorter than requested |
| 4 | Datagram and MACRAW sends waited for SEND_OK only through the event task | Without INTn, about one poll period per frame; poor throughput (same class as esp-eth-drivers `c45be33`) | Bounded direct busy-poll of `Sn_IR.SEND_OK` |
| 5 | CLOSE could be issued while a TCP SEND was in flight | CLOSE/SEND race (seen upstream on WIZnet chips) | `w5500_settle_tx()` before CLOSE |
| 6 | A per-socket callback survived close | The next owner of that socket number would get the old owner's events | Callbacks are cleared on release; hybrid mode re-registers on every open |
| 7 | `Sn_MSSR` written only when a custom MSS was given | A reused socket inherited the previous owner's MSS | Always written (0 = chip default) |
| 8 | A `LINKDOWN` flag left over from a link flap | Later waits returned at once and spun until their timeout | `wait_slice()` drops LINKDOWN once the link is back |
| 9 | `w5500_ip_from_str` partially wrote the output on failure | Garbage address left in the caller's buffer | Parses into a temporary; output untouched on failure |
| 10 | Pipelined TCP send overlapped buffer writes with the SEND in flight, an order no reference implementation uses | Unverified chip behaviour | Default is now ioLibrary order; overlap is opt-in (`CONFIG_W5500_NATIVE_TCP_TX_OVERLAP`) |
| 11 | Example: `SPI3_HOST` on chips with only SPI2 | Build failure on ESP32-C3/C6 | Uses `SOC_SPI_PERIPH_NUM` |
| 12 | Example: missing `mbedtls` requirement for `esp_crt_bundle.h` in hybrid mode | Build failure | Added to `REQUIRES` |
| 13 | Component name `w5500` collided with Espressif's registry component | Ambiguous dependency resolution | Renamed to `w5500_native` |

## On-target test app (desk-checked, not yet run)

`test_apps/w5500_native` (15 Unity tests). Source basis, W5500 datasheet v1.1.0: VERSIONR fixed 0x04 (4.1, p.43);
MR.RST cleared after S/W reset (4.1, p.32); RSTn low >= 500 us (TRC) and PLL lock <= 1 ms (TPL) (5.5.1, p.60);
Sn_TX/RXBUF_SIZE values 0/1/2/4/8/16, reset 2, sum <= 16 KB, allocated sequentially from socket 0 (3.3 p.31,
4.2 pp.52-53); PHYCFGR RST/OPMD/OPMDC/DPX/SPD/LNK (4.1, pp.42-43); SPI modes 0/3, 33.3 MHz guaranteed (5.5.4, p.61).
Cross-check: esp-eth-drivers `w5500/src/esp_eth_phy_w5500.c` uses the same 500 us / 1 ms reset timing (this driver
waits 10 ms after release); its test app uses the same Unity + pytest-embedded structure.

| Build | Result |
|---|---|
| IDF release/v5.5, esp32c5, default (INT 9, RST 8) | 0 errors, 0 warnings, 0x48740 |
| IDF release/v5.5, esp32c5, poll_norst (INT -1, RST -1) | 0 errors, 0 warnings, 0x48650 |
| IDF v6.1.1, esp32c5 default / esp32s3 poll_norst | 0 errors, 0 warnings |

## Not yet verified (needs hardware)

A bench step for any item below first states its **source basis**: the datasheet, ioLibrary or ESP-IDF code it
rests on, and how another driver handles it (AGENTS.md rule 4).

- Everything at runtime. No W5500 has run this code yet.
- Whether the W5500 delivers peer data after `w5500_tcp_shutdown()` (FIN_WAIT).
- Hybrid mode: whether MACRAW on socket 0 receives lwIP's traffic while sockets 1–7 run on the hardware stack.
- The DHCP ARP-probe conflict check on a real network (the method comes from WIZnet's DHCP).
- TX overlap mode (`CONFIG_W5500_NATIVE_TCP_TX_OVERLAP`).
- Throughput and latency figures.
- TLS on IDF 5.5 (the CTR-DRBG path) builds but has not completed a handshake on hardware.
- CI builds on the `espressif/idf:release-v5.5` and `release-v6.1` images (release branches); the local matrices used release/v5.5 and the v6.1.1 tag.
