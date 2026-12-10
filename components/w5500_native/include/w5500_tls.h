/*
 * WIZnet W5500 native driver - TLS client over a hardware TCP socket (mbedTLS 3 on ESP-IDF
 * v5.5, mbedTLS 4 / PSA on v6). The W5500 has no crypto: the ESP32 runs TLS, the W5500 carries the
 * TCP stream.
 *
 * Certificate validity checks need the real time: run w5500_sntp_sync() (or set the clock
 * another way) before connecting, otherwise verification fails with "certificate not yet valid".
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "w5500.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *ca_pem;           /*!< NUL-terminated PEM CA chain, or NULL */
    bool use_crt_bundle;          /*!< verify with the ESP x509 certificate bundle
                                       (CONFIG_MBEDTLS_CERTIFICATE_BUNDLE) */
    bool skip_verify;             /*!< INSECURE: no server authentication. Testing only. */
    const char *sni;              /*!< server name for SNI/verification; NULL = host */
    uint32_t timeout_ms;          /*!< connect + handshake timeout, 0 = 15000 */
    uint16_t local_port;          /*!< 0 = auto */
} w5500_tls_config_t;

typedef struct w5500_tls_s *w5500_tls_handle_t;

/** Resolve host (DNS), open a hardware TCP socket, connect and complete the TLS handshake.
 *  On verification failure the reason is logged. */
esp_err_t w5500_tls_connect(w5500_handle_t h, const char *host, uint16_t port, const w5500_tls_config_t *cfg,
                            w5500_tls_handle_t *out);
/** Write all of buf. */
esp_err_t w5500_tls_write(w5500_tls_handle_t t, const void *buf, size_t len, uint32_t timeout_ms);
/** Read up to len bytes. ESP_OK with *got = 0 means the peer closed the TLS session. */
esp_err_t w5500_tls_read(w5500_tls_handle_t t, void *buf, size_t len, size_t *got, uint32_t timeout_ms);
/** Send close_notify, close the TCP connection, free everything. */
esp_err_t w5500_tls_close(w5500_tls_handle_t t);
/** Underlying hardware socket number (for w5500_poll READ readiness - note TLS may buffer data
 *  internally, so also call w5500_tls_pending()). */
int w5500_tls_get_socket(w5500_tls_handle_t t);
size_t w5500_tls_pending(w5500_tls_handle_t t);

#ifdef __cplusplus
}
#endif
