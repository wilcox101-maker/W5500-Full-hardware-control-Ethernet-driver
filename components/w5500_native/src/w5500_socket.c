/*
 * W5500 native driver - hardware socket layer (TCP / UDP / IPRAW / MACRAW).
 * Command sequences follow the W5500 datasheet and WIZnet ioLibrary socket.c.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "w5500_priv.h"
#include "w5500_socket.h"

static const char *TAG = "w5500.sock";

#define CMD_TIMEOUT_US      10000
#define OPEN_TIMEOUT_US     10000
#define CLOSE_TIMEOUT_US    10000
#define WAIT_SLICE_MS       20        /* re-check status registers at least this often */

#define SB(s)               W5500_BSB_SREG(s)

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static int64_t deadline_from(uint32_t timeout_ms)
{
    return (timeout_ms == W5500_WAIT_FOREVER) ? INT64_MAX : esp_timer_get_time() + (int64_t)timeout_ms * 1000;
}

static bool expired(int64_t deadline)
{
    return esp_timer_get_time() >= deadline;
}

/* Wait (bounded by WAIT_SLICE_MS) for any of bits; returns the bits seen, without clearing them.
 * Callers re-check the chip registers after every slice, so a missed event only costs latency.
 * A LINKDOWN flag left over from a link flap is dropped once the link is back, otherwise every
 * later wait would return at once and spin. */
static EventBits_t wait_slice(w5500_dev_t *d, int sn, EventBits_t bits, int64_t deadline)
{
    w5500_sock_t *s = &d->sock[sn];
    if (d->link_up) {
        xEventGroupClearBits(s->events, W5500_EVB_LINKDOWN);
    }
    int64_t now = esp_timer_get_time();
    if (now >= deadline) {
        return xEventGroupGetBits(s->events) & bits;
    }
    int64_t left_ms = (deadline - now + 999) / 1000;
    uint32_t ms = left_ms < WAIT_SLICE_MS ? (uint32_t)left_ms : WAIT_SLICE_MS;
    return xEventGroupWaitBits(s->events, bits, pdFALSE, pdFALSE, w5500_ticks_ceil(ms)) & bits;
}

static esp_err_t sock_cmd(w5500_dev_t *d, int sn, uint8_t cmd)
{
    ESP_RETURN_ON_ERROR(w5500_wr8(d, SB(sn), W5500_Sn_CR, cmd), TAG, "Sn_CR");
    int64_t start = esp_timer_get_time();
    uint8_t v = cmd;
    while (v) {
        ESP_RETURN_ON_ERROR(w5500_rd8(d, SB(sn), W5500_Sn_CR, &v), TAG, "Sn_CR");
        if (v && esp_timer_get_time() - start > CMD_TIMEOUT_US) {
            ESP_LOGE(TAG, "socket %d: command 0x%02x not accepted", sn, cmd);
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

static esp_err_t sock_sr(w5500_dev_t *d, int sn, uint8_t *sr)
{
    return w5500_rd8(d, SB(sn), W5500_Sn_SR, sr);
}

static esp_err_t wait_sr(w5500_dev_t *d, int sn, uint8_t want, int64_t budget_us)
{
    int64_t start = esp_timer_get_time();
    uint8_t sr = 0xFF;
    do {
        ESP_RETURN_ON_ERROR(sock_sr(d, sn, &sr), TAG, "Sn_SR");
        if (sr == want) {
            return ESP_OK;
        }
    } while (esp_timer_get_time() - start < budget_us);
    return ESP_ERR_TIMEOUT;
}

static esp_err_t check_sn(w5500_dev_t *d, int sn)
{
    ESP_RETURN_ON_FALSE(d, ESP_ERR_INVALID_ARG, TAG, "NULL handle");
    ESP_RETURN_ON_FALSE(sn >= 0 && sn < W5500_SOCK_NUM, ESP_ERR_INVALID_ARG, TAG, "socket %d out of range", sn);
    ESP_RETURN_ON_FALSE(d->sock[sn].in_use, ESP_ERR_INVALID_STATE, TAG, "socket %d not open", sn);
    return ESP_OK;
}

static inline void lock(w5500_dev_t *d, int sn)
{
    xSemaphoreTake(d->sock[sn].lock, portMAX_DELAY);
}

static inline void unlock(w5500_dev_t *d, int sn)
{
    xSemaphoreGive(d->sock[sn].lock);
}

static inline void clear_ev(w5500_dev_t *d, int sn, EventBits_t bits)
{
    xEventGroupClearBits(d->sock[sn].events, bits);
}

static uint16_t buf_bytes(uint8_t kb)
{
    return (uint16_t)(kb * 1024u);
}

static bool ip_valid_unicast(const uint8_t ip[4])
{
    bool zero = !ip[0] && !ip[1] && !ip[2] && !ip[3];
    bool bcast = ip[0] == 255 && ip[1] == 255 && ip[2] == 255 && ip[3] == 255;
    return !zero && !bcast;
}

#ifdef CONFIG_W5500_NATIVE_SENDOK_SPIN_US
#define SENDOK_SPIN_US      CONFIG_W5500_NATIVE_SENDOK_SPIN_US
#else
#define SENDOK_SPIN_US      2000      /* > one 1518-byte frame at 10 Mbps (~1.2 ms) */
#endif
#define SETTLE_TIMEOUT_US   50000

/* Poll Sn_IR.SEND_OK directly for up to spin_us. A frame takes ~125 us at 100 Mbps, far less than
 * a trip through INTn + the event task (or a whole poll period without INTn), so this keeps
 * datagram/MACRAW throughput independent of the interrupt path. Clears only the bit it consumes.
 * Returns ESP_OK on SEND_OK, ESP_ERR_NOT_FINISHED if still pending (TIMEOUT is forwarded to the
 * socket's event bits for the caller's normal handling). */
esp_err_t w5500_wait_sendok_direct(w5500_dev_t *d, int sn, uint32_t spin_us)
{
    w5500_sock_t *so = &d->sock[sn];
    int64_t start = esp_timer_get_time();
    do {
        if (xEventGroupGetBits(so->events) & W5500_EVB_SENDOK) {
            clear_ev(d, sn, W5500_EVB_SENDOK);   /* the event task got there first */
            return ESP_OK;
        }
        uint8_t ir = 0;
        ESP_RETURN_ON_ERROR(w5500_rd8(d, SB(sn), W5500_Sn_IR, &ir), TAG, "Sn_IR");
        if (ir & W5500_SnIR_SENDOK) {
            w5500_wr8(d, SB(sn), W5500_Sn_IR, W5500_SnIR_SENDOK);
            return ESP_OK;
        }
        if (ir & W5500_SnIR_TIMEOUT) {
            w5500_wr8(d, SB(sn), W5500_Sn_IR, W5500_SnIR_TIMEOUT);
            xEventGroupSetBits(so->events, W5500_EVB_TIMEOUT);
            return ESP_ERR_NOT_FINISHED;
        }
    } while (esp_timer_get_time() - start < (int64_t)spin_us);
    return ESP_ERR_NOT_FINISHED;
}

/* Before CLOSE: let an in-flight SEND finish so CLOSE does not race it (same precaution as
 * Espressif's esp-eth-drivers WIZnet MAC). Bounded; gives up quietly. */
void w5500_settle_tx(w5500_dev_t *d, int sn)
{
    w5500_sock_t *so = &d->sock[sn];
    if (!so->sending) {
        return;
    }
    int64_t start = esp_timer_get_time();
    while (esp_timer_get_time() - start < SETTLE_TIMEOUT_US) {
        if (w5500_wait_sendok_direct(d, sn, SENDOK_SPIN_US) == ESP_OK ||
            (xEventGroupGetBits(so->events) & W5500_EVB_TIMEOUT)) {
            break;
        }
    }
    so->sending = false;
}

/* hard close without touching ownership */
static esp_err_t hw_close(w5500_dev_t *d, int sn)
{
    w5500_settle_tx(d, sn);
    esp_err_t ret = sock_cmd(d, sn, W5500_SnCR_CLOSE);
    w5500_wr8(d, SB(sn), W5500_Sn_IR, 0xFF);
    clear_ev(d, sn, W5500_EVB_ALL | W5500_EVB_LINKDOWN);
    d->sock[sn].sending = false;
    d->sock[sn].shut_wr = false;
    d->sock[sn].listening = false;
    if (ret == ESP_OK) {
        ret = wait_sr(d, sn, W5500_SR_CLOSED, CLOSE_TIMEOUT_US);
    }
    return ret;
}

/* ------------------------------------------------------------------------- */
/* open / close                                                              */
/* ------------------------------------------------------------------------- */

/* Give the socket back. Its callback goes too, so the next owner never receives events meant for
 * the previous one. */
static void release_socket(w5500_dev_t *d, int sn)
{
    d->sock[sn].cb = NULL;
    d->sock[sn].cb_arg = NULL;
    d->sock[sn].in_use = false;
}

static int alloc_socket(w5500_dev_t *d, int sn, w5500_sock_type_t type)
{
    int got = -1;
    xSemaphoreTake(d->alloc_lock, portMAX_DELAY);
    int first = (sn >= 0) ? sn : 0;
    int last = (sn >= 0) ? sn : ((type == W5500_SOCK_MACRAW) ? 0 : W5500_SOCK_NUM - 1);
    for (int s = first; s <= last; s++) {
        if (sn < 0 && d->sock[s].reserved) {
            continue;
        }
        if (!d->sock[s].in_use && d->cfg.tx_buf_kb[s] && d->cfg.rx_buf_kb[s]) {
            got = s;
            break;
        }
    }
    if (got >= 0) {
        d->sock[got].in_use = true;
    }
    xSemaphoreGive(d->alloc_lock);
    return got;
}

static uint16_t next_port(w5500_dev_t *d)
{
    xSemaphoreTake(d->alloc_lock, portMAX_DELAY);
    uint16_t p = d->next_port++;
    if (d->next_port == 0 || d->next_port < 49152) {
        d->next_port = 49152;
    }
    xSemaphoreGive(d->alloc_lock);
    return p;
}

esp_err_t w5500_sock_open(w5500_handle_t d, int sn, w5500_sock_type_t type, uint16_t local_port,
                          const w5500_sock_opts_t *opts, int *out_sn)
{
    ESP_RETURN_ON_FALSE(d && out_sn, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    ESP_RETURN_ON_FALSE(type >= W5500_SOCK_TCP && type <= W5500_SOCK_MACRAW, ESP_ERR_INVALID_ARG, TAG, "bad type");
    ESP_RETURN_ON_FALSE(sn == W5500_SOCK_ANY || (sn >= 0 && sn < W5500_SOCK_NUM), ESP_ERR_INVALID_ARG, TAG, "bad socket");
    ESP_RETURN_ON_FALSE(type != W5500_SOCK_MACRAW || sn == 0 || sn == W5500_SOCK_ANY, ESP_ERR_INVALID_ARG, TAG,
                        "MACRAW is only available on socket 0");
    static const w5500_sock_opts_t defaults = {0};
    const w5500_sock_opts_t *o = opts ? opts : &defaults;
    ESP_RETURN_ON_FALSE(type != W5500_SOCK_IPRAW || o->ip_proto != 0, ESP_ERR_INVALID_ARG, TAG,
                        "IPRAW needs opts->ip_proto");
    ESP_RETURN_ON_FALSE(!(o->block_unicast || o->igmp_v1) || o->multicast, ESP_ERR_INVALID_ARG, TAG,
                        "block_unicast / igmp_v1 need multicast");

    int s = alloc_socket(d, sn, type);
    ESP_RETURN_ON_FALSE(s >= 0, ESP_ERR_NOT_FOUND, TAG, "no free socket with buffer memory%s",
                        sn >= 0 ? " (requested socket busy or has 0 KB)" : "");

    esp_err_t ret = ESP_OK;
    lock(d, s);
    ESP_GOTO_ON_ERROR(hw_close(d, s), fail, TAG, "pre-close");

    uint8_t mr = (uint8_t)type;
    uint8_t want_sr = W5500_SR_CLOSED;
    switch (type) {
    case W5500_SOCK_TCP:
        want_sr = W5500_SR_INIT;
        ESP_GOTO_ON_FALSE(d->ip[0] | d->ip[1] | d->ip[2] | d->ip[3], ESP_ERR_INVALID_STATE, fail, TAG,
                          "TCP needs a source IP (set one or run DHCP)");
        if (o->no_delayed_ack) {
            mr |= W5500_SnMR_ND;
        }
        break;
    case W5500_SOCK_UDP:
        want_sr = W5500_SR_UDP;
        if (o->block_broadcast) {
            mr |= W5500_SnMR_BCASTB;
        }
        if (o->multicast) {
            ESP_GOTO_ON_FALSE(o->mcast_ip[0] >= 224 && o->mcast_ip[0] <= 239 && o->mcast_port, ESP_ERR_INVALID_ARG,
                              fail, TAG, "multicast needs a 224.0.0.0/4 group and a port");
            mr |= W5500_SnMR_MULTI;
            if (o->igmp_v1) {
                mr |= W5500_SnMR_ND;
            }
            if (o->block_unicast) {
                mr |= W5500_SnMR_UCASTB;
            }
            /* group MAC 01:00:5e + low 23 bits of the group address; IGMP join is sent on OPEN */
            uint8_t gmac[6] = {0x01, 0x00, 0x5e, (uint8_t)(o->mcast_ip[1] & 0x7F), o->mcast_ip[2], o->mcast_ip[3]};
            ESP_GOTO_ON_ERROR(w5500_xfer(d, SB(s), W5500_Sn_DHAR, true, gmac, 6), fail, TAG, "DHAR");
            ESP_GOTO_ON_ERROR(w5500_xfer(d, SB(s), W5500_Sn_DIPR, true, (void *)o->mcast_ip, 4), fail, TAG, "DIPR");
            ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(s), W5500_Sn_DPORT, o->mcast_port), fail, TAG, "DPORT");
        }
        break;
    case W5500_SOCK_IPRAW:
        want_sr = W5500_SR_IPRAW;
        ESP_GOTO_ON_ERROR(w5500_wr8(d, SB(s), W5500_Sn_PROTO, o->ip_proto), fail, TAG, "Sn_PROTO");
        break;
    case W5500_SOCK_MACRAW:
        want_sr = W5500_SR_MACRAW;
        if (o->mac_filter) {
            mr |= W5500_SnMR_MULTI;      /* MFEN */
        }
        if (o->block_multicast) {
            mr |= W5500_SnMR_ND;         /* MMB */
        }
        if (o->block_ipv6) {
            mr |= W5500_SnMR_UCASTB;     /* MIP6B */
        }
        if (o->block_broadcast) {
            mr |= W5500_SnMR_BCASTB;
        }
        break;
    }

    if (type == W5500_SOCK_TCP || type == W5500_SOCK_UDP) {
        if (local_port == 0) {
            local_port = next_port(d);
        }
        ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(s), W5500_Sn_PORT, local_port), fail, TAG, "Sn_PORT");
    }
    /* always written: a reused socket must not inherit the previous owner's MSS (0 = chip default) */
    ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(s), W5500_Sn_MSSR, o->mss), fail, TAG, "Sn_MSSR");
    ESP_GOTO_ON_ERROR(w5500_wr8(d, SB(s), W5500_Sn_TTL, o->ttl ? o->ttl : 128), fail, TAG, "Sn_TTL");
    ESP_GOTO_ON_ERROR(w5500_wr8(d, SB(s), W5500_Sn_TOS, o->tos), fail, TAG, "Sn_TOS");
    ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(s), W5500_Sn_FRAG, o->frag ? o->frag : 0x4000), fail, TAG, "Sn_FRAG");
    ESP_GOTO_ON_ERROR(w5500_wr8(d, SB(s), W5500_Sn_MR, mr), fail, TAG, "Sn_MR");
    ESP_GOTO_ON_ERROR(sock_cmd(d, s, W5500_SnCR_OPEN), fail, TAG, "OPEN");
    ESP_GOTO_ON_ERROR(wait_sr(d, s, want_sr, OPEN_TIMEOUT_US), fail, TAG, "socket %d did not open", s);
    if (type == W5500_SOCK_TCP) {
        ESP_GOTO_ON_ERROR(w5500_wr8(d, SB(s), W5500_Sn_KPALVTR, o->keepalive_5s), fail, TAG, "Sn_KPALVTR");
    }
    d->sock[s].type = (uint8_t)type;
    d->sock[s].local_port = local_port;
    d->sock[s].sending = false;
    d->sock[s].shut_wr = false;
    d->sock[s].listening = false;
    clear_ev(d, s, W5500_EVB_ALL | W5500_EVB_LINKDOWN);
    unlock(d, s);
    *out_sn = s;
    ESP_LOGD(TAG, "socket %d open type %d port %u", s, type, local_port);
    return ESP_OK;

fail:
    hw_close(d, s);
    release_socket(d, s);
    unlock(d, s);
    return ret;
}

esp_err_t w5500_sock_close(w5500_handle_t d, int sn)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "close");
    lock(d, sn);
    esp_err_t ret = hw_close(d, sn);
    release_socket(d, sn);
    unlock(d, sn);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* TCP                                                                       */
/* ------------------------------------------------------------------------- */

static bool sr_can_send(uint8_t sr)
{
    return sr == W5500_SR_ESTABLISHED || sr == W5500_SR_CLOSE_WAIT;
}

/* States in which more data may still arrive from the peer */
static bool sr_may_receive(uint8_t sr)
{
    return sr == W5500_SR_ESTABLISHED || sr == W5500_SR_FIN_WAIT;
}

esp_err_t w5500_tcp_listen(w5500_handle_t d, int sn)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "listen");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    uint8_t sr = 0;
    ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
    ESP_GOTO_ON_FALSE(sr == W5500_SR_INIT, ESP_ERR_INVALID_STATE, out, TAG, "socket %d in %s, need INIT",
                      sn, w5500_sock_status_str(sr));
    clear_ev(d, sn, W5500_EVB_ALL | W5500_EVB_LINKDOWN);
    ESP_GOTO_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_LISTEN), out, TAG, "LISTEN");
    ESP_GOTO_ON_ERROR(wait_sr(d, sn, W5500_SR_LISTEN, OPEN_TIMEOUT_US), out, TAG, "socket %d did not listen", sn);
    d->sock[sn].listening = true;
out:
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_tcp_get_peer(w5500_handle_t d, int sn, uint8_t ip[4], uint16_t *port)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "peer");
    if (ip) {
        ESP_RETURN_ON_ERROR(w5500_xfer(d, SB(sn), W5500_Sn_DIPR, false, ip, 4), TAG, "DIPR");
    }
    if (port) {
        ESP_RETURN_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_DPORT, port), TAG, "DPORT");
    }
    return ESP_OK;
}

esp_err_t w5500_tcp_accept(w5500_handle_t d, int sn, uint8_t peer_ip[4], uint16_t *peer_port, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "accept");
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_ERR_TIMEOUT;
    lock(d, sn);
    for (;;) {
        uint8_t sr = 0;
        ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
        if (sr == W5500_SR_ESTABLISHED || sr == W5500_SR_CLOSE_WAIT) {
            clear_ev(d, sn, W5500_EVB_CON);
            d->sock[sn].listening = false;
            ret = ESP_OK;
            break;
        }
        if (sr != W5500_SR_LISTEN && sr != W5500_SR_SYNRECV) {
            ret = ESP_ERR_INVALID_STATE;
            ESP_LOGW(TAG, "socket %d: accept in state %s", sn, w5500_sock_status_str(sr));
            break;
        }
        if (expired(deadline)) {
            break;
        }
        /* a listening socket survives link loss, so keep waiting */
        clear_ev(d, sn, W5500_EVB_LINKDOWN);
        wait_slice(d, sn, W5500_EVB_CON | W5500_EVB_DISCON | W5500_EVB_TIMEOUT, deadline);
    }
out:
    unlock(d, sn);
    if (ret == ESP_OK) {
        ret = w5500_tcp_get_peer(d, sn, peer_ip, peer_port);
    }
    return ret;
}

esp_err_t w5500_tcp_connect_result(w5500_handle_t d, int sn)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "connect_result");
    uint8_t sr = 0;
    ESP_RETURN_ON_ERROR(sock_sr(d, sn, &sr), TAG, "SR");
    if (sr == W5500_SR_ESTABLISHED) {
        return ESP_OK;
    }
    if (sr == W5500_SR_CLOSED || (xEventGroupGetBits(d->sock[sn].events) & W5500_EVB_TIMEOUT)) {
        return ESP_FAIL;
    }
    if (!d->link_up) {
        return ESP_FAIL;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t w5500_tcp_connect(w5500_handle_t d, int sn, const uint8_t ip[4], uint16_t port, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "connect");
    ESP_RETURN_ON_FALSE(ip && ip_valid_unicast(ip) && port, ESP_ERR_INVALID_ARG, TAG, "bad destination");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    ESP_RETURN_ON_FALSE(d->link_up, ESP_ERR_INVALID_STATE, TAG, "link down");
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    uint8_t sr = 0;
    ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
    ESP_GOTO_ON_FALSE(sr == W5500_SR_INIT, ESP_ERR_INVALID_STATE, out, TAG, "socket %d in %s, need INIT",
                      sn, w5500_sock_status_str(sr));
    ESP_GOTO_ON_ERROR(w5500_xfer(d, SB(sn), W5500_Sn_DIPR, true, (void *)ip, 4), out, TAG, "DIPR");
    ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_DPORT, port), out, TAG, "DPORT");
    clear_ev(d, sn, W5500_EVB_ALL | W5500_EVB_LINKDOWN);
    ESP_GOTO_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_CONNECT), out, TAG, "CONNECT");
    if (timeout_ms == W5500_NONBLOCK) {
        ret = ESP_ERR_TIMEOUT;          /* in progress */
        goto out;
    }
    for (;;) {
        ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
        if (sr == W5500_SR_ESTABLISHED) {
            break;
        }
        EventBits_t ev = xEventGroupGetBits(d->sock[sn].events);
        if ((ev & W5500_EVB_TIMEOUT) || sr == W5500_SR_CLOSED) {
            ret = ESP_ERR_TIMEOUT;      /* ARP or SYN retries exhausted, or RST from peer */
            ESP_LOGD(TAG, "socket %d: connect to " W5500_IPSTR ":%u failed", sn, W5500_IP2STR(ip), port);
            break;
        }
        if (!d->link_up) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        if (expired(deadline)) {
            ret = ESP_ERR_TIMEOUT;
            break;
        }
        wait_slice(d, sn, W5500_EVB_CON | W5500_EVB_TIMEOUT | W5500_EVB_DISCON | W5500_EVB_LINKDOWN, deadline);
    }
out:
    unlock(d, sn);
    return ret;
}

/* Wait for the SEND_OK of the SEND in flight (caller holds the socket lock) */
static esp_err_t wait_prev_send(w5500_dev_t *d, int sn, int64_t deadline)
{
    w5500_sock_t *so = &d->sock[sn];
    if (so->sending && w5500_wait_sendok_direct(d, sn, SENDOK_SPIN_US) == ESP_OK) {
        so->sending = false;
    }
    while (so->sending) {
        EventBits_t ev = xEventGroupGetBits(so->events);
        if (ev & W5500_EVB_SENDOK) {
            clear_ev(d, sn, W5500_EVB_SENDOK);
            so->sending = false;
            break;
        }
        if (ev & W5500_EVB_TIMEOUT) {
            so->sending = false;
            ESP_LOGW(TAG, "socket %d: retransmission timeout, connection closed by chip", sn);
            return ESP_FAIL;
        }
        uint8_t sr = 0;
        ESP_RETURN_ON_ERROR(sock_sr(d, sn, &sr), TAG, "SR");
        if (sr == W5500_SR_CLOSED) {
            so->sending = false;
            return ESP_FAIL;
        }
        if (!d->link_up) {
            return ESP_ERR_INVALID_STATE;
        }
        if (expired(deadline)) {
            return ESP_ERR_TIMEOUT;
        }
        wait_slice(d, sn, W5500_EVB_SENDOK | W5500_EVB_TIMEOUT | W5500_EVB_LINKDOWN, deadline);
    }
    return ESP_OK;
}

esp_err_t w5500_tcp_send(w5500_handle_t d, int sn, const void *buf, size_t len, size_t *sent, uint32_t timeout_ms)
{
    if (sent) {
        *sent = 0;
    }
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "send");
    ESP_RETURN_ON_FALSE(buf || len == 0, ESP_ERR_INVALID_ARG, TAG, "NULL buf");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    w5500_sock_t *so = &d->sock[sn];
    const uint8_t *p = buf;
    size_t done = 0;
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    ESP_GOTO_ON_FALSE(!so->shut_wr, ESP_ERR_INVALID_STATE, out, TAG, "socket %d: send after shutdown", sn);
    clear_ev(d, sn, W5500_EVB_LINKDOWN);
    while (done < len) {
        uint8_t sr = 0;
        ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
        ESP_GOTO_ON_FALSE(sr_can_send(sr), ESP_ERR_INVALID_STATE, out, TAG, "socket %d: send in state %s",
                          sn, w5500_sock_status_str(sr));
        ESP_GOTO_ON_FALSE(d->link_up, ESP_ERR_INVALID_STATE, out, TAG, "socket %d: link down", sn);
        uint16_t fsr = 0;
        ESP_GOTO_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_TX_FSR, &fsr), out, TAG, "FSR");
        if (fsr == 0) {
            /* space frees as the peer ACKs; there is no interrupt for that, so poll in slices */
            if (expired(deadline)) {
                ret = ESP_ERR_TIMEOUT;
                break;
            }
            wait_slice(d, sn, W5500_EVB_TIMEOUT | W5500_EVB_LINKDOWN, deadline);
            continue;
        }
        uint16_t n = (len - done) < fsr ? (uint16_t)(len - done) : fsr;
        uint16_t wr = 0;
#if CONFIG_W5500_NATIVE_TCP_TX_OVERLAP
        ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_TX_WR, &wr), out, TAG, "TX_WR");
        /* Copy into the free part of the ring beyond TX_WR while the previous SEND may still be on
         * the wire (the chip only transmits up to TX_WR), then commit once SEND_OK arrives. */
        ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_TXBUF(sn), wr, true, (void *)(p + done), n), out, TAG, "TX buf");
        ret = wait_prev_send(d, sn, deadline);
        if (ret != ESP_OK) {
            break;          /* data written past TX_WR is simply not committed */
        }
#else
        /* WIZnet ioLibrary order: previous SEND_OK first, then write and commit */
        ret = wait_prev_send(d, sn, deadline);
        if (ret != ESP_OK) {
            break;
        }
        ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_TX_WR, &wr), out, TAG, "TX_WR");
        ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_TXBUF(sn), wr, true, (void *)(p + done), n), out, TAG, "TX buf");
#endif
        ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_TX_WR, (uint16_t)(wr + n)), out, TAG, "TX_WR");
        clear_ev(d, sn, W5500_EVB_SENDOK);
        ESP_GOTO_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_SEND), out, TAG, "SEND");
        so->sending = true;
        done += n;
        if (sent) {
            *sent = done;
        }
    }
    if (ret == ESP_ERR_TIMEOUT && done > 0) {
        ret = ESP_OK;       /* partial send: report progress through *sent */
    }
out:
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_tcp_flush(w5500_handle_t d, int sn, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "flush");
    lock(d, sn);
    esp_err_t ret = wait_prev_send(d, sn, deadline_from(timeout_ms));
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_tcp_recv(w5500_handle_t d, int sn, void *buf, size_t len, size_t *received, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(received, ESP_ERR_INVALID_ARG, TAG, "NULL received");
    *received = 0;
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "recv");
    ESP_RETURN_ON_FALSE(buf && len, ESP_ERR_INVALID_ARG, TAG, "empty buffer");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    clear_ev(d, sn, W5500_EVB_LINKDOWN);
    for (;;) {
        clear_ev(d, sn, W5500_EVB_RECV);
        uint16_t rsr = 0;
        uint8_t sr = 0;
        ESP_GOTO_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &rsr), out, TAG, "RSR");
        if (rsr) {
            /* pending data is readable in any state, including after the peer closed */
            uint16_t n = len < rsr ? (uint16_t)len : rsr;
            uint16_t rd = 0;
            ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_RX_RD, &rd), out, TAG, "RX_RD");
            ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_RXBUF(sn), rd, false, buf, n), out, TAG, "RX buf");
            ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_RX_RD, (uint16_t)(rd + n)), out, TAG, "RX_RD");
            ESP_GOTO_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_RECV), out, TAG, "RECV");
            *received = n;
            break;
        }
        ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
        if (!sr_may_receive(sr)) {
            if (sr == W5500_SR_CLOSED && (xEventGroupGetBits(d->sock[sn].events) & W5500_EVB_TIMEOUT)) {
                ret = ESP_FAIL;          /* aborted: retransmission timeout */
            } else if (sr == W5500_SR_INIT || sr == W5500_SR_LISTEN || sr == W5500_SR_SYNSENT ||
                       sr == W5500_SR_SYNRECV) {
                ret = ESP_ERR_INVALID_STATE;
            }
            /* CLOSE_WAIT / TIME_WAIT / LAST_ACK / CLOSING / CLOSED: peer finished -> EOF */
            break;
        }
        if (!d->link_up) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        if (expired(deadline)) {
            ret = ESP_ERR_TIMEOUT;
            break;
        }
        wait_slice(d, sn, W5500_EVB_RECV | W5500_EVB_DISCON | W5500_EVB_TIMEOUT | W5500_EVB_LINKDOWN, deadline);
    }
out:
    unlock(d, sn);
    return ret;
}

static esp_err_t send_fin(w5500_dev_t *d, int sn, int64_t deadline)
{
    uint8_t sr = 0;
    ESP_RETURN_ON_ERROR(sock_sr(d, sn, &sr), TAG, "SR");
    if (!sr_can_send(sr)) {
        return ESP_OK;               /* nothing to close gracefully */
    }
    esp_err_t r = wait_prev_send(d, sn, deadline);
    if (r != ESP_OK && r != ESP_ERR_TIMEOUT) {
        return r;
    }
    clear_ev(d, sn, W5500_EVB_DISCON | W5500_EVB_TIMEOUT);
    ESP_RETURN_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_DISCON), TAG, "DISCON");
    d->sock[sn].shut_wr = true;
    return ESP_OK;
}

esp_err_t w5500_tcp_shutdown(w5500_handle_t d, int sn, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "shutdown");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    lock(d, sn);
    esp_err_t ret = d->sock[sn].shut_wr ? ESP_OK : send_fin(d, sn, deadline_from(timeout_ms));
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_tcp_disconnect(w5500_handle_t d, int sn, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "disconnect");
    int64_t deadline = deadline_from(timeout_ms);
    lock(d, sn);
    if (!d->sock[sn].shut_wr) {
        send_fin(d, sn, deadline);
    }
    uint8_t sr = 0;
    while (!expired(deadline) && d->link_up) {
        if (sock_sr(d, sn, &sr) != ESP_OK || sr == W5500_SR_CLOSED) {
            break;
        }
        if (xEventGroupGetBits(d->sock[sn].events) & (W5500_EVB_DISCON | W5500_EVB_TIMEOUT)) {
            break;
        }
        wait_slice(d, sn, W5500_EVB_DISCON | W5500_EVB_TIMEOUT | W5500_EVB_LINKDOWN, deadline);
    }
    esp_err_t ret = hw_close(d, sn);
    release_socket(d, sn);
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_tcp_send_keepalive(w5500_handle_t d, int sn)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "keepalive");
    lock(d, sn);
    uint8_t sr = 0;
    esp_err_t ret = sock_sr(d, sn, &sr);
    if (ret == ESP_OK) {
        ret = (sr == W5500_SR_ESTABLISHED) ? sock_cmd(d, sn, W5500_SnCR_SEND_KEEP) : ESP_ERR_INVALID_STATE;
    }
    unlock(d, sn);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* Multi-socket wait and callbacks                                           */
/* ------------------------------------------------------------------------- */

static uint8_t eval_ready(w5500_dev_t *d, int sn, uint8_t want)
{
    w5500_sock_t *so = &d->sock[sn];
    if (!so->in_use) {
        return W5500_POLL_ERR;
    }
    uint8_t rev = 0, sr = 0;
    uint16_t rsr = 0, fsr = 0;
    if (sock_sr(d, sn, &sr) != ESP_OK) {
        return W5500_POLL_ERR;
    }
    EventBits_t ev = xEventGroupGetBits(so->events);
    if (so->type == W5500_SOCK_TCP) {
        if (want & W5500_POLL_READ) {
            if (w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &rsr) == ESP_OK && rsr) {
                rev |= W5500_POLL_READ;
            } else if (so->listening && (sr == W5500_SR_ESTABLISHED || sr == W5500_SR_CLOSE_WAIT)) {
                rev |= W5500_POLL_READ;  /* connection ready to accept */
            } else if (!so->listening && sr != W5500_SR_INIT && sr != W5500_SR_SYNSENT &&
                       sr != W5500_SR_SYNRECV && !sr_may_receive(sr)) {
                rev |= W5500_POLL_READ;  /* EOF */
            }
        }
        if ((want & W5500_POLL_WRITE) && sr_can_send(sr) && !so->shut_wr &&
            (!so->sending || (ev & W5500_EVB_SENDOK)) &&
            w5500_rd16_stable(d, SB(sn), W5500_Sn_TX_FSR, &fsr) == ESP_OK && fsr) {
            rev |= W5500_POLL_WRITE;
        }
        if ((ev & W5500_EVB_TIMEOUT) || (!d->link_up && sr != W5500_SR_LISTEN) ||
            (sr == W5500_SR_CLOSED && !so->shut_wr)) {
            rev |= W5500_POLL_ERR;
        }
    } else {
        if ((want & W5500_POLL_READ) && w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &rsr) == ESP_OK && rsr) {
            rev |= W5500_POLL_READ;
        }
        if ((want & W5500_POLL_WRITE) && w5500_rd16_stable(d, SB(sn), W5500_Sn_TX_FSR, &fsr) == ESP_OK && fsr) {
            rev |= W5500_POLL_WRITE;
        }
        if (sr == W5500_SR_CLOSED) {
            rev |= W5500_POLL_ERR;
        }
    }
    return rev;
}

esp_err_t w5500_poll(w5500_handle_t d, w5500_pollfd_t *fds, int nfds, uint32_t timeout_ms, int *ready)
{
    ESP_RETURN_ON_FALSE(d && fds && nfds > 0 && ready, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    EventBits_t mask = 0;
    for (int i = 0; i < nfds; i++) {
        ESP_RETURN_ON_FALSE(fds[i].sn >= 0 && fds[i].sn < W5500_SOCK_NUM, ESP_ERR_INVALID_ARG, TAG, "bad socket");
        mask |= W5500_DEVB_SOCK(fds[i].sn);
    }
    int64_t deadline = deadline_from(timeout_ms);
    for (;;) {
        xEventGroupClearBits(d->dev_events, mask);
        int n = 0;
        for (int i = 0; i < nfds; i++) {
            fds[i].revents = eval_ready(d, fds[i].sn, fds[i].events);
            if (fds[i].revents) {
                n++;
            }
        }
        if (n || expired(deadline)) {
            *ready = n;
            return n ? ESP_OK : ESP_ERR_TIMEOUT;
        }
        int64_t left_ms = (deadline - esp_timer_get_time() + 999) / 1000;
        uint32_t ms = left_ms < WAIT_SLICE_MS ? (uint32_t)left_ms : WAIT_SLICE_MS;
        xEventGroupWaitBits(d->dev_events, mask, pdFALSE, pdFALSE, w5500_ticks_ceil(ms));
    }
}

esp_err_t w5500_sock_set_callback(w5500_handle_t d, int sn, w5500_sock_cb_t cb, void *arg)
{
    ESP_RETURN_ON_FALSE(d && sn >= 0 && sn < W5500_SOCK_NUM, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    d->sock[sn].cb = NULL;          /* never call a half-updated pair */
    d->sock[sn].cb_arg = arg;
    d->sock[sn].cb = cb;
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* UDP / IPRAW / MACRAW                                                      */
/* ------------------------------------------------------------------------- */

static esp_err_t dgram_send(w5500_dev_t *d, int sn, const void *buf, size_t len, const uint8_t ip[4],
                            uint16_t port, const uint8_t *dest_mac, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "sendto");
    uint8_t type = d->sock[sn].type;
    ESP_RETURN_ON_FALSE(type != W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "use w5500_tcp_send for TCP");
    ESP_RETURN_ON_FALSE(buf && len, ESP_ERR_INVALID_ARG, TAG, "empty datagram");
    ESP_RETURN_ON_FALSE(len <= buf_bytes(d->cfg.tx_buf_kb[sn]), ESP_ERR_INVALID_SIZE, TAG,
                        "datagram %u > socket %d TX buffer %u", (unsigned)len, sn, buf_bytes(d->cfg.tx_buf_kb[sn]));
    if (type == W5500_SOCK_UDP) {
        ESP_RETURN_ON_FALSE(ip && port, ESP_ERR_INVALID_ARG, TAG, "UDP needs ip and port");
    } else if (type == W5500_SOCK_IPRAW) {
        ESP_RETURN_ON_FALSE(ip, ESP_ERR_INVALID_ARG, TAG, "IPRAW needs ip");
    }
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    uint16_t fsr = 0;
    for (;;) {
        ESP_GOTO_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_TX_FSR, &fsr), out, TAG, "FSR");
        if (fsr >= len) {
            break;
        }
        ESP_GOTO_ON_FALSE(!expired(deadline), ESP_ERR_TIMEOUT, out, TAG, "socket %d: TX buffer full", sn);
        clear_ev(d, sn, W5500_EVB_SENDOK);
        wait_slice(d, sn, W5500_EVB_SENDOK, deadline);
    }
    if (type == W5500_SOCK_UDP || type == W5500_SOCK_IPRAW) {
        ESP_GOTO_ON_ERROR(w5500_xfer(d, SB(sn), W5500_Sn_DIPR, true, (void *)ip, 4), out, TAG, "DIPR");
    }
    if (type == W5500_SOCK_UDP) {
        ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_DPORT, port), out, TAG, "DPORT");
    }
    if (dest_mac) {
        ESP_GOTO_ON_ERROR(w5500_xfer(d, SB(sn), W5500_Sn_DHAR, true, (void *)dest_mac, 6), out, TAG, "DHAR");
    }
    uint16_t wr = 0;
    ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_TX_WR, &wr), out, TAG, "TX_WR");
    ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_TXBUF(sn), wr, true, (void *)buf, len), out, TAG, "TX buf");
    ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_TX_WR, (uint16_t)(wr + len)), out, TAG, "TX_WR");
    clear_ev(d, sn, W5500_EVB_SENDOK | W5500_EVB_TIMEOUT);
    ESP_GOTO_ON_ERROR(sock_cmd(d, sn, dest_mac ? W5500_SnCR_SEND_MAC : W5500_SnCR_SEND), out, TAG, "SEND");
    if (w5500_wait_sendok_direct(d, sn, SENDOK_SPIN_US) == ESP_OK) {
        goto out;                        /* fast path: no interrupt round-trip */
    }
    for (;;) {
        EventBits_t ev = xEventGroupGetBits(d->sock[sn].events);
        if (ev & W5500_EVB_SENDOK) {
            break;
        }
        if (ev & W5500_EVB_TIMEOUT) {
            /* UDP/IPRAW: ARP for the destination failed; the socket stays open */
            clear_ev(d, sn, W5500_EVB_TIMEOUT);
            ret = ESP_ERR_TIMEOUT;
            ESP_LOGD(TAG, "socket %d: ARP timeout for " W5500_IPSTR, sn, W5500_IP2STR(ip));
            break;
        }
        ESP_GOTO_ON_FALSE(!expired(deadline), ESP_ERR_TIMEOUT, out, TAG, "socket %d: SEND_OK timeout", sn);
        wait_slice(d, sn, W5500_EVB_SENDOK | W5500_EVB_TIMEOUT, deadline);
    }
out:
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_sendto(w5500_handle_t d, int sn, const void *buf, size_t len, const uint8_t ip[4], uint16_t port,
                       uint32_t timeout_ms)
{
    return dgram_send(d, sn, buf, len, ip, port, NULL, timeout_ms);
}

esp_err_t w5500_udp_sendto_mac(w5500_handle_t d, int sn, const void *buf, size_t len, const uint8_t ip[4],
                               uint16_t port, const uint8_t dest_mac[6], uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(dest_mac, ESP_ERR_INVALID_ARG, TAG, "NULL MAC");
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "sendto_mac");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_UDP, ESP_ERR_INVALID_STATE, TAG, "SEND_MAC is UDP only");
    return dgram_send(d, sn, buf, len, ip, port, dest_mac, timeout_ms);
}

/* Discard everything pending (used when a packet-info header is inconsistent) */
static void flush_rx(w5500_dev_t *d, int sn)
{
    uint16_t wr = 0;
    if (w5500_rd16(d, SB(sn), W5500_Sn_RX_WR, &wr) == ESP_OK) {
        w5500_wr16(d, SB(sn), W5500_Sn_RX_RD, wr);
        sock_cmd(d, sn, W5500_SnCR_RECV);
    }
}

esp_err_t w5500_recvfrom(w5500_handle_t d, int sn, void *buf, size_t len, size_t *received,
                         uint8_t src_ip[4], uint16_t *src_port, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(received, ESP_ERR_INVALID_ARG, TAG, "NULL received");
    *received = 0;
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "recvfrom");
    ESP_RETURN_ON_FALSE(buf && len, ESP_ERR_INVALID_ARG, TAG, "empty buffer");
    uint8_t type = d->sock[sn].type;
    ESP_RETURN_ON_FALSE(type != W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "use w5500_tcp_recv for TCP");
    const uint16_t hdr_len = (type == W5500_SOCK_UDP) ? W5500_UDP_HDR_LEN
                           : (type == W5500_SOCK_IPRAW) ? W5500_IPRAW_HDR_LEN : W5500_MACRAW_HDR_LEN;
    const uint16_t rx_max = buf_bytes(d->cfg.rx_buf_kb[sn]);
    int64_t deadline = deadline_from(timeout_ms);
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    uint16_t rsr = 0;
    for (;;) {
        clear_ev(d, sn, W5500_EVB_RECV);
        ESP_GOTO_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &rsr), out, TAG, "RSR");
        if (rsr >= hdr_len) {
            break;
        }
        uint8_t sr = 0;
        ESP_GOTO_ON_ERROR(sock_sr(d, sn, &sr), out, TAG, "SR");
        ESP_GOTO_ON_FALSE(sr != W5500_SR_CLOSED, ESP_ERR_INVALID_STATE, out, TAG, "socket %d closed", sn);
        if (expired(deadline)) {
            ret = ESP_ERR_TIMEOUT;
            goto out;
        }
        wait_slice(d, sn, W5500_EVB_RECV, deadline);
    }

    uint16_t rd = 0;
    uint8_t hdr[W5500_UDP_HDR_LEN];
    ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_RX_RD, &rd), out, TAG, "RX_RD");
    ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_RXBUF(sn), rd, false, hdr, hdr_len), out, TAG, "RX hdr");
    uint16_t dlen;
    if (type == W5500_SOCK_UDP) {
        dlen = ((uint16_t)hdr[6] << 8) | hdr[7];
        if (src_ip) {
            memcpy(src_ip, hdr, 4);
        }
        if (src_port) {
            *src_port = ((uint16_t)hdr[4] << 8) | hdr[5];
        }
    } else if (type == W5500_SOCK_IPRAW) {
        dlen = ((uint16_t)hdr[4] << 8) | hdr[5];
        if (src_ip) {
            memcpy(src_ip, hdr, 4);
        }
        if (src_port) {
            *src_port = 0;
        }
    } else {
        uint16_t total = ((uint16_t)hdr[0] << 8) | hdr[1];
        dlen = total >= 2 ? total - 2 : 0;
        if (src_port) {
            *src_port = 0;
        }
    }
    if (dlen == 0 || dlen > rx_max || (uint32_t)dlen + hdr_len > rsr) {
        ESP_LOGW(TAG, "socket %d: inconsistent packet header (len %u, pending %u) - flushing", sn, dlen, rsr);
        flush_rx(d, sn);
        ret = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }
    uint16_t n = dlen < len ? dlen : (uint16_t)len;
    ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_RXBUF(sn), (uint16_t)(rd + hdr_len), false, buf, n), out, TAG, "RX data");
    ESP_GOTO_ON_ERROR(w5500_wr16(d, SB(sn), W5500_Sn_RX_RD, (uint16_t)(rd + hdr_len + dlen)), out, TAG, "RX_RD");
    ESP_GOTO_ON_ERROR(sock_cmd(d, sn, W5500_SnCR_RECV), out, TAG, "RECV");
    *received = n;
    if (n < dlen) {
        ret = ESP_ERR_INVALID_SIZE;      /* truncated: tail discarded */
    }
out:
    unlock(d, sn);
    return ret;
}

esp_err_t w5500_peek_len(w5500_handle_t d, int sn, size_t *len)
{
    ESP_RETURN_ON_FALSE(len, ESP_ERR_INVALID_ARG, TAG, "NULL len");
    *len = 0;
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "peek");
    uint8_t type = d->sock[sn].type;
    ESP_RETURN_ON_FALSE(type != W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "peek is for datagram sockets");
    const uint16_t hdr_len = (type == W5500_SOCK_UDP) ? W5500_UDP_HDR_LEN
                           : (type == W5500_SOCK_IPRAW) ? W5500_IPRAW_HDR_LEN : W5500_MACRAW_HDR_LEN;
    esp_err_t ret = ESP_OK;
    lock(d, sn);
    uint16_t rsr = 0, rd = 0;
    uint8_t hdr[W5500_UDP_HDR_LEN];
    ESP_GOTO_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &rsr), out, TAG, "RSR");
    if (rsr < hdr_len) {
        goto out;
    }
    ESP_GOTO_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_RX_RD, &rd), out, TAG, "RX_RD");
    ESP_GOTO_ON_ERROR(w5500_xfer(d, W5500_BSB_RXBUF(sn), rd, false, hdr, hdr_len), out, TAG, "RX hdr");
    if (type == W5500_SOCK_UDP) {
        *len = ((uint16_t)hdr[6] << 8) | hdr[7];
    } else if (type == W5500_SOCK_IPRAW) {
        *len = ((uint16_t)hdr[4] << 8) | hdr[5];
    } else {
        uint16_t total = ((uint16_t)hdr[0] << 8) | hdr[1];
        *len = total >= 2 ? total - 2 : 0;
    }
out:
    unlock(d, sn);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* Introspection / runtime options                                           */
/* ------------------------------------------------------------------------- */

esp_err_t w5500_sock_get_info(w5500_handle_t d, int sn, w5500_sock_info_t *info)
{
    ESP_RETURN_ON_FALSE(d && info && sn >= 0 && sn < W5500_SOCK_NUM, ESP_ERR_INVALID_ARG, TAG, "invalid args");
    memset(info, 0, sizeof(*info));
    ESP_RETURN_ON_ERROR(sock_sr(d, sn, &info->status), TAG, "SR");
    ESP_RETURN_ON_ERROR(w5500_rd16(d, SB(sn), W5500_Sn_PORT, &info->local_port), TAG, "PORT");
    ESP_RETURN_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_TX_FSR, &info->tx_free), TAG, "FSR");
    ESP_RETURN_ON_ERROR(w5500_rd16_stable(d, SB(sn), W5500_Sn_RX_RSR, &info->rx_pending), TAG, "RSR");
    info->tx_kb = d->cfg.tx_buf_kb[sn];
    info->rx_kb = d->cfg.rx_buf_kb[sn];
    return ESP_OK;
}

const char *w5500_sock_status_str(uint8_t st)
{
    switch (st) {
    case W5500_SR_CLOSED:      return "CLOSED";
    case W5500_SR_INIT:        return "INIT";
    case W5500_SR_LISTEN:      return "LISTEN";
    case W5500_SR_SYNSENT:     return "SYNSENT";
    case W5500_SR_SYNRECV:     return "SYNRECV";
    case W5500_SR_ESTABLISHED: return "ESTABLISHED";
    case W5500_SR_FIN_WAIT:    return "FIN_WAIT";
    case W5500_SR_CLOSING:     return "CLOSING";
    case W5500_SR_TIME_WAIT:   return "TIME_WAIT";
    case W5500_SR_CLOSE_WAIT:  return "CLOSE_WAIT";
    case W5500_SR_LAST_ACK:    return "LAST_ACK";
    case W5500_SR_UDP:           return "UDP";
    case W5500_SR_IPRAW:         return "IPRAW";
    case W5500_SR_MACRAW:        return "MACRAW";
    default:                     return "?";
    }
}

esp_err_t w5500_sock_set_ttl(w5500_handle_t d, int sn, uint8_t ttl)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "ttl");
    return w5500_wr8(d, SB(sn), W5500_Sn_TTL, ttl);
}

esp_err_t w5500_sock_set_tos(w5500_handle_t d, int sn, uint8_t tos)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "tos");
    return w5500_wr8(d, SB(sn), W5500_Sn_TOS, tos);
}

esp_err_t w5500_sock_set_keepalive(w5500_handle_t d, int sn, uint8_t period_5s)
{
    ESP_RETURN_ON_ERROR(check_sn(d, sn), TAG, "keepalive");
    ESP_RETURN_ON_FALSE(d->sock[sn].type == W5500_SOCK_TCP, ESP_ERR_INVALID_STATE, TAG, "not TCP");
    return w5500_wr8(d, SB(sn), W5500_Sn_KPALVTR, period_5s);
}
