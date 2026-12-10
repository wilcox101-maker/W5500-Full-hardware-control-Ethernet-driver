# buoy_netif: W5500 as an lwIP netif, Node:Buoy bench setup

A drop-in for the ESP-IDF `esp_eth` W5500 netif, using this repo's driver. lwIP runs on the W5500's
socket 0 (MACRAW), which gets all 16 KB of buffer each way; the chip's hardware sockets stay unused.

Builds on ESP-IDF **v5.5** (primary) and v6.x. Default target ESP32-C5.

| What | Default (Kconfig "W5500 Buoy netif example") |
|---|---|
| SPI | SPI2, 8 MHz (dupont leads), SCLK 6, MOSI 5, MISO 4, CS 10 |
| INT / RST | INT GPIO 9; RST GPIO 8 (`-1` if not wired: soft reset only) |
| IP | DHCP; after 12 s without a lease, static 192.168.137.50/24, gw .1 |
| Services | SNTP (`pool.ntp.org`), HTTP status page on port 80 |
| Wi-Fi | started in STA mode without joining, as Buoy keeps the radio on for ESP-NOW |

```
cd examples/buoy_netif
idf.py set-target esp32c5 build flash monitor
```

Notes:
- The image is about 1 MB with Wi-Fi, so `sdkconfig.defaults` selects 4 MB flash and the large single-app partition.
- If the Wi-Fi STA later gets an address too, esp_netif's route priority prefers Wi-Fi (STA 100 over ETH 50);
  raise the Ethernet netif's `route_prio` if Ethernet should stay the default route.
- Test module: the common blue W5500 module with a 2x5 header (GND/INT/RST/GND/5V | SCLK/CS/MOSI/MISO/3V3)
  and an onboard 3.3 V regulator. Power it from 5V *or* 3V3, never both.
- CI configs: `sdkconfig.ci.default` (as above) and `sdkconfig.ci.poll_nowifi` (INT -1, RST -1, no Wi-Fi, no fallback).
- Nothing here has run on hardware yet; bench steps are in `docs/HARDWARE_TEST_PLAN.md`.
