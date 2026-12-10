/*
 * W5500 native driver - TLS client with a BIO on a hardware TCP socket.
 * mbedTLS 4 (ESP-IDF v6) takes randomness from PSA (initialised by ESP-IDF at startup).
 * mbedTLS 3 (ESP-IDF v5.5) needs an explicit RNG: a CTR-DRBG seeded from the entropy source.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <stdlib.h>
#include "esp_check.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"     /* MBEDTLS_ERR_NET_* codes only */
#include "mbedtls/version.h"
#if MBEDTLS_VERSION_MAJOR < 4
#define W5500_TLS_OWN_RNG 1
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#endif
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "w5500_socket.h"
#include "w5500_net.h"
#include "w5500_tls.h"

static const char *TAG = "w5500.tls";

struct w5500_tls_s {
    w5500_handle_t dev;
    int sn;
    uint32_t io_timeout_ms;          /* used by the BIO for the current operation */
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    bool ca_loaded;
#if W5500_TLS_OWN_RNG
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
#endif
};

/* ---------- BIO ---------- */

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    struct w5500_tls_s *t = ctx;
    size_t sent = 0;
    esp_err_t r = w5500_tcp_send(t->dev, t->sn, buf, len, &sent, t->io_timeout_ms);
    if (sent > 0) {
        return (int)sent;
    }
    if (r == ESP_ERR_TIMEOUT) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int bio_recv_timeout(void *ctx, unsigned char *buf, size_t len, uint32_t timeout)
{
    struct w5500_tls_s *t = ctx;
    (void)timeout;                   /* per-call timeout is t->io_timeout_ms */
    size_t got = 0;
    esp_err_t r = w5500_tcp_recv(t->dev, t->sn, buf, len, &got, t->io_timeout_ms);
    if (r == ESP_OK) {
        return got ? (int)got : MBEDTLS_ERR_SSL_CONN_EOF;
    }
    if (r == ESP_ERR_TIMEOUT) {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (r == ESP_FAIL) {
        return MBEDTLS_ERR_NET_CONN_RESET;
    }
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

static void log_mbedtls(const char *what, int err)
{
    char msg[100];
    mbedtls_strerror(err, msg, sizeof(msg));
    ESP_LOGE(TAG, "%s: -0x%04x %s", what, (unsigned)-err, msg);
}

static void tls_free(struct w5500_tls_s *t)
{
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    if (t->ca_loaded) {
        mbedtls_x509_crt_free(&t->ca);
    }
#if W5500_TLS_OWN_RNG
    mbedtls_ctr_drbg_free(&t->drbg);
    mbedtls_entropy_free(&t->entropy);
#endif
    free(t);
}

/* ---------- API ---------- */

esp_err_t w5500_tls_connect(w5500_handle_t h, const char *host, uint16_t port, const w5500_tls_config_t *cfg,
                            w5500_tls_handle_t *out)
{
    ESP_RETURN_ON_FALSE(h && host && port && cfg && out, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(cfg->ca_pem || cfg->use_crt_bundle || cfg->skip_verify, ESP_ERR_INVALID_ARG, TAG,
                        "set ca_pem, use_crt_bundle, or (testing only) skip_verify");
#if !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    ESP_RETURN_ON_FALSE(!cfg->use_crt_bundle, ESP_ERR_NOT_SUPPORTED, TAG,
                        "enable CONFIG_MBEDTLS_CERTIFICATE_BUNDLE to use the bundle");
#endif
    uint32_t tmo = cfg->timeout_ms ? cfg->timeout_ms : 15000;

    uint8_t ip[4];
    ESP_RETURN_ON_ERROR(w5500_dns_resolve(h, host, NULL, ip, tmo), TAG, "resolve %s", host);

    struct w5500_tls_s *t = calloc(1, sizeof(*t));
    ESP_RETURN_ON_FALSE(t, ESP_ERR_NO_MEM, TAG, "no mem");
    t->dev = h;
    t->sn = -1;
    t->io_timeout_ms = tmo;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
#if W5500_TLS_OWN_RNG
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->drbg);
#endif

    esp_err_t ret = ESP_FAIL;
    int rc;
#if W5500_TLS_OWN_RNG
    static const char pers[] = "w5500_tls";
    rc = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy, (const unsigned char *)pers,
                               sizeof(pers) - 1);
    if (rc != 0) {
        log_mbedtls("ctr_drbg_seed", rc);
        goto fail;
    }
#endif
    rc = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        log_mbedtls("config_defaults", rc);
        goto fail;
    }
#if W5500_TLS_OWN_RNG
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
#endif
    if (cfg->skip_verify) {
        ESP_LOGW(TAG, "certificate verification DISABLED for %s", host);
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        if (cfg->ca_pem) {
            mbedtls_x509_crt_init(&t->ca);
            t->ca_loaded = true;
            rc = mbedtls_x509_crt_parse(&t->ca, (const unsigned char *)cfg->ca_pem, strlen(cfg->ca_pem) + 1);
            if (rc != 0) {
                log_mbedtls("parse CA", rc);
                ret = ESP_ERR_INVALID_ARG;
                goto fail;
            }
            mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
        }
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        if (cfg->use_crt_bundle) {
            ESP_GOTO_ON_ERROR(esp_crt_bundle_attach(&t->conf), fail, TAG, "attach certificate bundle");
        }
#endif
    }
    mbedtls_ssl_conf_read_timeout(&t->conf, tmo);
    rc = mbedtls_ssl_setup(&t->ssl, &t->conf);
    if (rc != 0) {
        log_mbedtls("ssl_setup", rc);
        goto fail;
    }
    rc = mbedtls_ssl_set_hostname(&t->ssl, cfg->sni ? cfg->sni : host);
    if (rc != 0) {
        log_mbedtls("set_hostname", rc);
        goto fail;
    }

    ESP_GOTO_ON_ERROR(w5500_sock_open(h, W5500_SOCK_ANY, W5500_SOCK_TCP, cfg->local_port, NULL, &t->sn),
                      fail, TAG, "socket");
    ret = w5500_tcp_connect(h, t->sn, ip, port, tmo);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TCP connect to %s:%u failed: %s", host, port, esp_err_to_name(ret));
        goto fail;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, NULL, bio_recv_timeout);

    do {
        rc = mbedtls_ssl_handshake(&t->ssl);
    } while (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE);
    if (rc != 0) {
        log_mbedtls("handshake", rc);
        uint32_t flags = mbedtls_ssl_get_verify_result(&t->ssl);
        if (flags && flags != (uint32_t)-1) {
            char vbuf[256];
            mbedtls_x509_crt_verify_info(vbuf, sizeof(vbuf), "  ", flags);
            ESP_LOGE(TAG, "certificate verification failed:\n%s", vbuf);
        }
        ret = ESP_FAIL;
        goto fail;
    }
    ESP_LOGI(TAG, "TLS session with %s:%u (%s, %s) on socket %d", host, port,
             mbedtls_ssl_get_version(&t->ssl), mbedtls_ssl_get_ciphersuite(&t->ssl), t->sn);
    *out = t;
    return ESP_OK;

fail:
    if (t->sn >= 0) {
        w5500_sock_close(h, t->sn);
    }
    tls_free(t);
    return ret == ESP_OK ? ESP_FAIL : ret;
}

esp_err_t w5500_tls_write(w5500_tls_handle_t t, const void *buf, size_t len, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(t && (buf || !len), ESP_ERR_INVALID_ARG, TAG, "invalid args");
    t->io_timeout_ms = timeout_ms;
    const unsigned char *p = buf;
    size_t done = 0;
    while (done < len) {
        int rc = mbedtls_ssl_write(&t->ssl, p + done, len - done);
        if (rc > 0) {
            done += rc;
        } else if (rc == MBEDTLS_ERR_SSL_WANT_WRITE || rc == MBEDTLS_ERR_SSL_WANT_READ) {
            return ESP_ERR_TIMEOUT;
        } else {
            log_mbedtls("write", rc);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t w5500_tls_read(w5500_tls_handle_t t, void *buf, size_t len, size_t *got, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(t && buf && len && got, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    *got = 0;
    t->io_timeout_ms = timeout_ms;
    for (;;) {
        int rc = mbedtls_ssl_read(&t->ssl, buf, len);
        if (rc > 0) {
            *got = rc;
            return ESP_OK;
        }
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == MBEDTLS_ERR_SSL_CONN_EOF) {
            return ESP_OK;           /* session closed */
        }
        if (rc == MBEDTLS_ERR_SSL_TIMEOUT || rc == MBEDTLS_ERR_SSL_WANT_READ) {
            return ESP_ERR_TIMEOUT;
        }
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
        if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            continue;                /* TLS 1.3 post-handshake message; keep reading */
        }
#endif
        log_mbedtls("read", rc);
        return ESP_FAIL;
    }
}

esp_err_t w5500_tls_close(w5500_tls_handle_t t)
{
    ESP_RETURN_ON_FALSE(t, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    t->io_timeout_ms = 2000;
    mbedtls_ssl_close_notify(&t->ssl);
    w5500_tcp_disconnect(t->dev, t->sn, 2000);
    tls_free(t);
    return ESP_OK;
}

int w5500_tls_get_socket(w5500_tls_handle_t t)
{
    return t ? t->sn : -1;
}

size_t w5500_tls_pending(w5500_tls_handle_t t)
{
    return t ? mbedtls_ssl_get_bytes_avail(&t->ssl) : 0;
}
