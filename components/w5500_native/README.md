# w5500_native

An ESP-IDF component for the WIZnet W5500 that uses the chip's hardwired TCP/IP stack and all 8 hardware sockets:

- TCP, UDP (including multicast with IGMP), IPRAW and MACRAW sockets
- Non-blocking I/O, `w5500_poll()` and per-socket callbacks
- DHCP, DNS, SNTP and ping
- A TLS client built on mbedTLS 4
- Optional hybrid mode that runs lwIP on socket 0, so `esp_http_client`, `esp-mqtt` and BSD sockets also work

Requires ESP-IDF v6.0 or later.

```c
#include "w5500.h"
#include "w5500_socket.h"
#include "w5500_net.h"
```

Full documentation, the example project, tests and the verification record are in the repository:
https://github.com/wilcox101-maker/W5500-Full-hardware-control-Ethernet-driver

Status: builds cleanly for ESP32, ESP32-S3, ESP32-C3 and ESP32-C6 on ESP-IDF v6.1.1; not yet tested on hardware.
