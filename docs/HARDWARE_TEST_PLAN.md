# Hardware test plan

Run on an ESP32-S3 with a W5500 module on the default pins (SCLK 12, MOSI 11, MISO 13, CS 10, INT 4, RST 5), connected to a router running DHCP. Use the `examples/demo` project unless noted. Record results in an issue or in `docs/VERIFICATION.md`.

Build and flash: `cd examples/demo && idf.py set-target esp32s3 && idf.py -p <port> flash monitor`

## 1. Bring-up (default config)

| # | Check | Expected log / result |
|---|---|---|
| 1.1 | Chip detected | `W5500 v0x04  MAC ...  SPI 20000000 Hz mode 0  INTn` |
| 1.2 | Link | `link up 100M full-duplex` |
| 1.3 | DHCP | `DHCP bound <ip> mask ... gw ... dns ... lease N s` |
| 1.4 | Ping gateway | 4 × `ping <gw> seq=N time=X ms` |
| 1.5 | SNTP | `SNTP: clock set from ... (offset ... ms, rtt ... ms)`, then a correct UTC time |
| 1.6 | HTTPS over a hardware socket | `TLS session with example.com:443 (TLSv1.x, ...)`, then `HTTP/1.1 200 OK` |
| 1.7 | Register dump | Plausible values: SHAR = MAC, SIPR = DHCP IP, PHYCFGR bit 0 = 1 |
| 1.8 | Socket table (after 30 s) | Two TCP sockets in LISTEN on port 7, one UDP socket |

If 1.1 fails (`VERSIONR=0x00` or `0xff`), check wiring, the CS pin, 3.3 V and GND first, then lower `CONFIG_W5500_SPI_CLOCK_MHZ` to 8.

## 2. Echo servers (from a PC on the same LAN)

| # | Command | Expected |
|---|---|---|
| 2.1 | `nc <ip> 7`, type lines | Each line echoed |
| 2.2 | Two `nc` sessions at once | Both echo (two listening sockets) |
| 2.3 | `nc -u <ip> 7` | Datagrams echoed |
| 2.4 | `head -c 10M /dev/urandom \| nc -q1 <ip> 7 \| wc -c` | Close to 10485760; note the time taken |
| 2.5 | Ctrl-C a client | `echo: socket N closed`, and the socket returns to LISTEN |

## 3. Link handling

| # | Action | Expected |
|---|---|---|
| 3.1 | Unplug the cable for 5 s | `link down`; DHCP lost after expiry or immediately (`event: DHCP lost`) |
| 3.2 | Plug back in | `link up`, `DHCP bound`, echo works again |
| 3.3 | Unplug during the 2.4 transfer | Transfer stops; the socket returns `ESP_ERR_INVALID_STATE` promptly (not after ~1.6 s of retries) |

## 4. Interrupt vs polling

| # | Config | Expected |
|---|---|---|
| 4.1 | `CONFIG_W5500_INT_GPIO=-1` | Everything in sections 1–2 still works; latency higher (about one poll period) |
| 4.2 | Compare 2.4 timings, INT vs polling | Record both |
| 4.3 | `CONFIG_W5500_NATIVE_TCP_TX_OVERLAP=y` | 2.4 completes with correct byte count; compare the timing |

## 5. DHCP edge cases

| # | Action | Expected |
|---|---|---|
| 5.1 | Reserve the offered IP on another device (static IP clash) | `offered address ... is in use - declining`, then a different lease |
| 5.2 | Lease renewal: set a short lease (e.g. 120 s) on the router | `DHCP renewed` at about T1 |
| 5.3 | Reboot without power cycling, check the router | Old lease released (DHCPRELEASE on stop only applies when `w5500_dhcp_stop` is called) |

## 6. Hybrid mode (`CONFIG_W5500_HYBRID=y`)

| # | Check | Expected |
|---|---|---|
| 6.1 | Two addresses | Hardware IP (client-id `w5500-hw`) and a different lwIP IP |
| 6.2 | `esp_http_client` | `status 200` over lwIP |
| 6.3 | Ping both addresses from a PC | Both answer (the hardware stack replies itself; lwIP replies via socket 0) |
| 6.4 | Echo on the hardware IP while lwIP traffic runs | Both work |

## 7. Other chips (optional)

Build and run section 1 on an ESP32 (SCLK/MOSI/MISO/CS 14/13/19/15) and an ESP32-C3 or C6 (6/7/2/10).

ESP32-C5 (Node:Buoy) defaults are SCLK 6, MOSI 8, MISO 9, CS 10, INT 4, RST 5. The C5's SPI2 IO_MUX data pins
(GPIO2 = MTMS, GPIO7) are strapping pins, so MOSI/MISO go through the GPIO matrix instead; 20 MHz is well within
that path. Avoid GPIO2, 3, 7 and 25-28 (strapping), 13-14 (USB-JTAG) and 16-22 (flash/PSRAM).

## 8. Node:Buoy bench (ESP32-C5 + blue W5500 module)

Run `test_apps/w5500_native` first (its README): `[chip]`, `[spi]`, `[sock]` and `[phy]` with the module alone,
then `[net]` with a cable. Steps 8.1-8.3 and 8.8 are covered there; 8.4-8.7 use `examples/buoy_netif`.

Module: the common blue W5500 board with a 2x5 header (GND/INT/RST/GND/5V | SCLK/CS/MOSI/MISO/3V3), onboard 3.3 V
regulator, 25 MHz crystal. Feed it from **5V or 3V3, never both** (5V keeps its ~130 mA off the C5's 3.3 V rail).
Connect both GNDs. Firmware: `examples/buoy_netif` (IDF 5.5).

| Module | C5 GPIO |
|---|---|
| SCLK / MOSI / MISO / CS | 6 / 5 / 4 / 10 |
| INT / RST | 9 / 8 |

| # | Step | Pass |
|---|---|---|
| 8.1 | Boot log | `VERSIONR 0x04`, `SPI 8 MHz` |
| 8.2 | Hardware reset (RST 8), then repeat with `CONFIG_BUOY_RST_GPIO=-1` | Both come up |
| 8.3 | Link | `link up`, PHY 100M FD on a switch |
| 8.4 | DHCP | `IP ... (DHCP)` within 12 s |
| 8.5 | Unplug the router, reboot | Static fallback `192.168.137.50` after 12 s |
| 8.6 | Browse to `http://<ip>/` | Status page with link, chip version and SNTP time |
| 8.7 | Wi-Fi alongside, 30 min | No resets or watchdog hits, page still answers |
| 8.8 | SPI clock 20 then 33 MHz | Record the highest stable clock on dupont leads |
