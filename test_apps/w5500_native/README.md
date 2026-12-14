# w5500_native on-target test app

Unity test menu for the driver on real hardware (ESP-IDF **v5.5** and v6.x). Structure follows Espressif's
[esp-eth-drivers `w5500/test_apps`](https://github.com/espressif/esp-eth-drivers/tree/master/w5500/test_apps):
a Unity runner, driven by hand from the serial monitor or by pytest-embedded.

Default wiring (Kconfig "W5500 on-target tests"): the Node:Buoy bench, ESP32-C5 + blue 2x5 W5500 module,
SPI2 at 8 MHz, SCLK 6, MOSI 5, MISO 4, CS 10, INT 9, RST 8. Power the module from 5V *or* 3V3, never both.

| Group | Needs | Tests |
|---|---|---|
| `[chip]` | module | VERSIONR = 0x04; soft reset (MR.RST self-clears, MAC restored); hardware reset (chip silent while RSTn low, SHAR = 0 after); 10x new/delete without a heap leak |
| `[spi]` | module | random 2 KB write/read through socket 7 TX memory, `CONFIG_TEST_W5500_SPI_STRESS_ROUNDS` times; prints mismatches and effective rate |
| `[sock]` | module | Sn_TX/RXBUF_SIZE read back for the default and an uneven split; runtime re-split (refused while a socket is open); invalid layouts rejected; 8 sockets open, a 9th refused, 0 KB sockets skipped |
| `[phy]` | module (cable optional) | PHYCFGR agrees with the status API; power-down (OPMDC 110) and back to auto |
| `[net]` | cable to a DHCP network with Internet | DHCP lease; ping the gateway; DNS with cache; SNTP; HTTP HEAD over a hardware TCP socket; `w5500_poll` over 2 TCP + 1 UDP |

Source basis: W5500 datasheet v1.1.0 (VERSIONR 4.1 p.43, MR 4.1 p.32, reset timing 5.5.1 p.60,
Sn_TX/RXBUF_SIZE 4.2 pp.52-53, PHYCFGR 4.1 pp.42-43, SPI clock 5.5.4 p.61), cited at each assertion.

## Run by hand
```
cd test_apps/w5500_native
idf.py set-target esp32c5 build flash monitor
```
At the menu: `[chip]` runs a group, a number runs one test, `*` runs all (needs the network for `[net]`).

## Run with pytest
```
pip install pytest-embedded-idf pytest-embedded-serial-esp
idf.py set-target esp32c5 build      # or -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ci.poll_norst"
pytest --target esp32c5 --port <PORT> -k module
pytest --target esp32c5 --port <PORT> -k network
```

## Finding the SPI clock limit
Set `CONFIG_TEST_W5500_SPI_CLOCK_MHZ` to 8, 20, 33 (and higher if it passes), rebuild, run `[spi]` and `[chip]` at
each, and record the highest clock with 0 mismatches in `docs/VERIFICATION.md`. The datasheet guarantees 33.3 MHz;
dupont leads usually fail before that.

CI configs: `sdkconfig.ci.default` (as above) and `sdkconfig.ci.poll_norst` (INT -1, RST -1: polling and soft
reset only; the hardware-reset test is skipped).
