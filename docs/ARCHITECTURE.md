# Architecture

```
 application
   │  w5500_socket.h        w5500_net.h          w5500_tls.h        w5500_netif.h (hybrid)
   ▼                        DHCP/DNS/SNTP/ping   mbedTLS BIO        esp_eth MAC/PHY → esp_netif/lwIP
 ┌──────────────────────────────────────────────────────────────────────────────────────────────┐
 │ w5500_socket.c  socket ownership, per-socket locks, TCP/UDP/IPRAW/MACRAW command sequences,   │
 │                 poll, callbacks                                                              │
 │ w5500_proto.c   pure DHCP/DNS/NTP/checksum code (host-tested)                                │
 │ w5500_core.c    SPI transport, reset/setup, event task, PHY, configuration, raw access       │
 └──────────────────────────────────────────────────────────────────────────────────────────────┘
   │ SPI (16-bit offset + 8-bit control + data, VDM mode, CS-framed)
   ▼
 W5500: hardwired TCP/IP, 8 sockets, 16 KB TX + 16 KB RX, 10/100 PHY
```

## SPI transport

- **Frame format:** each transfer is one ESP-IDF SPI transaction. The 16-bit offset goes in the *command* phase and the 8-bit control byte (BSB, R/W, OM = VDM) in the *address* phase, followed by the data. Transfers of 4 bytes or fewer use the transaction's inline buffers.
- **Polling vs DMA:** transfers of 32 bytes or fewer use polling; longer ones use queued DMA.
- **Chunking:** large transfers are split into 2 KB pieces. The chip masks socket-buffer offsets into its ring, so a transfer may wrap the ring without special handling.
- **Locking:** one mutex serialises SPI transactions. With `exclusive_bus` the driver holds the bus (`spi_device_acquire_bus`) for its lifetime.
- **Counters:** 16-bit counters that change under the chip (`Sn_TX_FSR`, `Sn_RX_RSR`) are read until two consecutive reads agree, as the datasheet requires.

## Event task

One FreeRTOS task per device. It wakes on an INTn falling edge (via the GPIO ISR) or every `poll_period_ms`, then:

1. **Drains the interrupt summaries.** It re-reads SIR and IR until both are zero. INTn is edge-triggered on the ESP32 side, so an event that arrives mid-drain would otherwise produce no new edge.
2. **Handles socket events.** For each socket flagged in SIR it reads `Sn_IR`, writes the bits back to clear them, and sets the matching bits in that socket's event group. It also sets the device-level "socket activity" bit that `w5500_poll` waits on, then calls the socket's callback.
3. **Handles chip events.** It clears IR and reports IP conflicts and ICMP-unreachable alerts through the event callback.
4. **Checks the link.** Every `link_check_ms` it reads PHYCFGR. On link loss it wakes every waiting socket call (`LINKDOWN`) so blocking TCP calls return promptly.

Blocking API calls never depend on the event task alone. They wait on event bits in slices of at most 20 ms and re-read the chip's status registers after every slice, so a missed interrupt costs latency, never correctness.

## Socket lifecycle and locking

- **Allocation:** under `alloc_lock`. `in_use` marks ownership; `reserved` keeps socket 0 out of `W5500_SOCK_ANY` in hybrid mode.
- **One mutex per socket:** two tasks can use different sockets at once, but calls on the same socket are serialised.
- **Release:** closing a socket clears its callback, so the next owner never receives the previous owner's events.
- **Per-open settings:** Sn_MSSR, Sn_TTL, Sn_TOS and Sn_FRAG are rewritten on every open, so a reused socket inherits nothing from its previous owner.

## TX paths

- **TCP:** `w5500_tcp_send` copies up to `Sn_TX_FSR` bytes into the ring at `Sn_TX_WR`, commits `Sn_TX_WR` and issues SEND without waiting for completion. The *next* SEND first waits for the previous SEND_OK, as the datasheet allows only one SEND in flight per socket.
  - By default the driver waits for SEND_OK *before* copying the next chunk (WIZnet ioLibrary order).
  - With `CONFIG_W5500_NATIVE_TCP_TX_OVERLAP` it copies first and commits after SEND_OK, overlapping SPI time with transmission (experimental).
- **UDP / IPRAW / MACRAW:** synchronous. After SEND the driver busy-polls `Sn_IR.SEND_OK` for up to `CONFIG_W5500_NATIVE_SENDOK_SPIN_US` before falling back to event waits. A frame takes about 125 µs at 100 Mbps, far less than an interrupt round-trip, so throughput does not depend on INTn. An ARP failure surfaces as `Sn_IR.TIMEOUT` and returns `ESP_ERR_TIMEOUT`.
- **Close:** any SEND still in flight is allowed to finish (bounded at 50 ms) before CLOSE, the same precaution Espressif's WIZnet MAC takes.

## RX paths

- **TCP:** read `min(len, Sn_RX_RSR)` bytes at `Sn_RX_RD`, advance it, then issue RECV.
- **Datagrams:** the chip prefixes each one with packet info: UDP 8 bytes (IP, port, length), IPRAW 6 bytes (IP, length), MACRAW 2 bytes (length including the header).
  - An inconsistent header flushes the ring (`Sn_RX_RD = Sn_RX_WR`, RECV) and returns `ESP_ERR_INVALID_RESPONSE`. Espressif's driver recovers the same way.

## Services

- **DHCP:** runs in its own task and borrows a socket only while exchanging messages.
  - Before using an offered address it ARP-probes it, while SIPR is still 0.0.0.0. A UDP send to the address completes only if another host answers ARP, which is how WIZnet's ioLibrary does it. If one does, it sends DHCPDECLINE.
- **DNS:** results are cached (8 entries, TTL-bound), with fallback to the secondary server.
- **SNTP:** computes the clock offset from all four NTP timestamps.
- **Ping:** uses an IPRAW socket with Sn_PROTO = 1.
- **Pure protocol code:** packet builders and parsers live in `w5500_proto.c`, with no ESP-IDF dependencies, and are covered by `test/host`.

## TLS

mbedTLS with a BIO on a hardware TCP socket. On mbedTLS 4 (ESP-IDF v6) randomness comes from PSA, which ESP-IDF initialises at startup. On mbedTLS 3 (ESP-IDF v5.5) the client seeds its own CTR-DRBG from the entropy source and passes it to `mbedtls_ssl_conf_rng`; the switch is `MBEDTLS_VERSION_MAJOR`. Verification uses the ESP x509 certificate bundle or a caller-supplied CA.

## Hybrid mode

`w5500_netif_new` reserves socket 0, opens it in MACRAW mode and wraps it in an `esp_eth` MAC and PHY:

- **RX:** the MAC registers a socket callback; its RX task drains frames with `w5500_peek_len` and `w5500_recvfrom` and hands them to lwIP.
- **TX:** goes through `w5500_sendto` on socket 0.
- **PHY:** a thin wrapper over the core PHY API. It never powers the PHY down on deinit, because the hardware sockets share it.
- **Addressing:** lwIP and the hardware stack share the MAC but need distinct IPv4 addresses. The chip handles frames for SIPR itself; other frames reach socket 0.
