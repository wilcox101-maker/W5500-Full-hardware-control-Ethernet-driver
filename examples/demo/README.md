# w5500_native demo

On boot the demo, in order:

1. Brings up the W5500 and waits for the link.
2. Gets an address by DHCP, or uses a static IP.
3. Pings the gateway.
4. Sets the clock over SNTP.
5. Fetches `https://example.com/` over a hardware TCP socket with TLS.
6. Runs a TCP + UDP echo server on port 7 from a single task using `w5500_poll()`.

With **Hybrid mode** enabled, it also brings up lwIP on socket 0 and makes an `esp_http_client` request over it.

```bash
idf.py set-target esp32s3
idf.py menuconfig        # "W5500 native example": pins, SPI clock, static IP, hybrid mode
idf.py -p <port> flash monitor
```

Test the echo server from a PC with `nc <ip> 7` (TCP) or `nc -u <ip> 7` (UDP).

The `sdkconfig.ci.*` files are the CI build variants. Use them with `-D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ci.<name>"`.

See `docs/HARDWARE_TEST_PLAN.md` in the repository for the full bring-up checklist.
