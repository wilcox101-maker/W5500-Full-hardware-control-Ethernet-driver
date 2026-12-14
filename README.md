# W5500-Full-hardware-control-Ethernet-driver

Fully flexed W5500 module ENET driver.

An ESP-IDF driver for the **WIZnet W5500** that uses the chip as designed. Its **hardwired TCP/IP engine and 8 hardware sockets** carry the traffic, and the ESP32 talks to it over SPI.

An optional **hybrid mode** runs ESP-IDF's lwIP stack on socket 0 at the same time, so `esp_http_client`, `esp-mqtt`, `esp-tls` and BSD sockets work too, while sockets 1–7 stay on the hardware stack.

> **Status:** builds cleanly on ESP-IDF v5.5 (ESP32-C5, ESP32-S3) and v6.1.1 (ESP32, ESP32-S3, ESP32-C3, ESP32-C5, ESP32-C6). The protocol code passes 149 host unit tests under AddressSanitizer and UBSan. **Not yet tested on hardware.** See [docs/VERIFICATION.md](docs/VERIFICATION.md) and [docs/HARDWARE_TEST_PLAN.md](docs/HARDWARE_TEST_PLAN.md).

## Features

| Area | What you get |
|---|---|
| Hardware sockets | All 8: TCP (client/server), UDP (unicast, broadcast, multicast with IGMP v1/v2), IPRAW (any IP protocol), MACRAW (socket 0) |
| I/O model | Blocking with timeouts, non-blocking (`W5500_NONBLOCK`), `w5500_poll()` across sockets, per-socket event callbacks |
| TCP | Accept, connect (blocking or non-blocking), send/recv, flush, half-close (`shutdown`), graceful disconnect, keep-alive (auto and manual), MSS, no-delayed-ACK |
| Chip control | Per-socket buffer layout (0/1/2/4/8/16 KB, 16 KB per direction), retransmission timing/count, ping block, force ARP, INTLEVEL, TTL/TOS/fragment, SEND_MAC |
| PHY | Auto-negotiation, fixed 10/100 half/full, power-down, hand back to PMODE pins, link events |
| Interrupts | INTn (falling edge) or polling; socket events (CON, DISCON, RECV, TIMEOUT, SEND_OK), IP conflict, ICMP unreachable |
| Services (host-side, over hardware sockets) | DHCP client (ARP conflict probe, DECLINE, RELEASE, renew/rebind, NTP and domain options), DNS (cache, secondary server), SNTP, ping, TLS client (mbedTLS 4 + certificate bundle) |
| Hybrid | `esp_eth` MAC/PHY on socket 0 → `esp_netif`/lwIP alongside the hardware sockets |
| Diagnostics | Raw access to every register block and buffer, full register dump, socket table |

Not included: Wake-on-LAN, PPPoE.

## Layout

```
components/w5500_native/     the component (this is what you add to a project)
  include/                   public API: w5500.h, w5500_socket.h, w5500_net.h, w5500_tls.h, w5500_netif.h
  src/                       implementation; w5500_proto.c is pure C and unit-tested on the host
  Kconfig                    component options (TX overlap, SEND_OK busy-poll window)
examples/demo/               DHCP, DNS, ping, SNTP, HTTPS, poll-driven TCP+UDP echo, optional hybrid
test/host/                   host unit tests (make -C test/host)
docs/                        API, architecture, verification, hardware test plan, comparison
.github/workflows/ci.yml     host tests + ESP-IDF build matrix
```

## Requirements

- **ESP-IDF v5.5 or later.** v5.5 is the primary target (the Poseidon baseline); v6.x is supported too. The TLS code picks its RNG by mbedTLS version: an explicit CTR-DRBG on mbedTLS 3 (IDF 5.5), PSA on mbedTLS 4 (IDF 6). The `esp_eth` MAC/PHY interface the netif glue implements is the same on both.
- A W5500 module on any general-purpose SPI host. Mini/Lite modules are 3.3 V only. Budget about 132 mA for the module.

## Quick start

```bash
git clone https://github.com/wilcox101-maker/W5500-Full-hardware-control-Ethernet-driver.git
cd W5500-Full-hardware-control-Ethernet-driver/examples/demo
idf.py set-target esp32s3
idf.py menuconfig      # "W5500 native example": pins, SPI clock, DHCP/static, hybrid mode
idf.py build flash monitor
```

Default ESP32-S3 wiring, using the FSPI IO_MUX pins (none of them strapping, flash or PSRAM pins):

| W5500 | SCLK | MOSI | MISO | SCSn | INTn | RSTn |
|---|---|---|---|---|---|---|
| GPIO | 12 | 11 | 13 | 10 | 4 | 5 |

### Using the component in your project

Add the component to your project's `main/idf_component.yml`:

```yaml
dependencies:
  w5500_native:
    git: https://github.com/wilcox101-maker/W5500-Full-hardware-control-Ethernet-driver.git
    path: components/w5500_native
```

Then in your code:

```c
#include "w5500.h"
#include "w5500_socket.h"
#include "w5500_net.h"

w5500_config_t cfg = W5500_DEFAULT_CONFIG();
cfg.sclk_gpio = 12; cfg.mosi_gpio = 11; cfg.miso_gpio = 13; cfg.cs_gpio = 10;
cfg.int_gpio = 4;   cfg.rst_gpio = 5;
w5500_handle_t eth;
ESP_ERROR_CHECK(w5500_new(&cfg, &eth));
ESP_ERROR_CHECK(w5500_dhcp_start(eth, NULL));
ESP_ERROR_CHECK(w5500_dhcp_wait_bound(eth, 30000));

uint8_t ip[4];
int sn;
ESP_ERROR_CHECK(w5500_dns_resolve(eth, "example.com", NULL, ip, 5000));
ESP_ERROR_CHECK(w5500_sock_open(eth, W5500_SOCK_ANY, W5500_SOCK_TCP, 0, NULL, &sn));
ESP_ERROR_CHECK(w5500_tcp_connect(eth, sn, ip, 80, 10000));
w5500_tcp_send(eth, sn, "GET / HTTP/1.0\r\n\r\n", 18, NULL, 5000);
/* w5500_tcp_recv() until it returns ESP_OK with 0 bytes (EOF) */
w5500_tcp_disconnect(eth, sn, 2000);
```

## Testing

```bash
make -C test/host                           # 149 checks, ASan + UBSan
cd examples/demo && idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ci.hybrid" build
```

CI runs the host tests and builds the example for ESP32, ESP32-S3, ESP32-C3, ESP32-C5 and ESP32-C6 in several configurations.

## Documentation

- [docs/API.md](docs/API.md): every public function, grouped by header
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): layers, the event task, locking, TX/RX paths, hybrid mode
- [docs/VERIFICATION.md](docs/VERIFICATION.md): what has been verified, how, and what hasn't
- [docs/HARDWARE_TEST_PLAN.md](docs/HARDWARE_TEST_PLAN.md): bring-up checklist
- [test_apps/w5500_native](test_apps/w5500_native/README.md): on-target Unity tests (run these first on new hardware)
- [docs/COMPARISON.md](docs/COMPARISON.md): how this compares with Espressif's `w5500` driver, WIZnet's `wsm_driver` and ioLibrary, and the roadmap
- [CHANGELOG.md](CHANGELOG.md)

## License

Apache-2.0. See [LICENSE](LICENSE).
