/*
 * bt_link.c — see bt_link.h.
 * SPDX-License-Identifier: MIT
 */
#include "bt_link.h"
#include "bt_sdp.h"

#define L2_OPEN_TIMEOUT_MS   8000u
#define L2_SETTLE_MS         300u
#define NOT_READY_BACKOFF_MS 250u
#define SDP_TIMEOUT_MS       5000u
#define SDP_RESEND_MS        1500u   /* the first request on a new channel is sometimes lost */
#define SDP_RESENDS          2u

static void zero(void *p, unsigned n) { uint8_t *b = (uint8_t *)p; for (unsigned i = 0; i < n; i++) b[i] = 0; }
static void copy(void *d, const void *s, unsigned n)
{
    uint8_t *dd = (uint8_t *)d; const uint8_t *ss = (const uint8_t *)s;
    for (unsigned i = 0; i < n; i++) dd[i] = ss[i];
}

static void set_phase(bt_link_t *s, uint8_t ph, uint32_t now)
{
    s->phase = ph;
    s->t_phase = now;
    s->t_retry = now;
}

/* Close the data channel but keep the multiplexer: the L2CAP channel stays up (the nano can't close
 * it), and the P40i refuses a new multiplexer on it once the old one was closed. */
static void close_rfcomm(bt_link_t *s)
{
    if (s->phase != HB_BT_RFC_SETUP && s->phase != HB_BT_OPEN) return;
    rfc_close_dlc(&s->rfc);
    s->mux_up = s->rfc.mux_up;
}

void bt_link_fail(bt_link_t *s, uint8_t err, int detail, uint32_t now)
{
    close_rfcomm(s);
    s->err = err;
    s->detail = detail;
    set_phase(s, HB_BT_FAILED, now);
    s->tx_r = s->tx_w = 0;
}

/* ---- RFCOMM glue -------------------------------------------------------------------------- */
static int rfc_send_cb(void *ctx, const uint8_t *p, unsigned n)
{
    bt_link_t *s = (bt_link_t *)ctx;
    int rc = s->l2.write(s->l2.ctx, BT_PSM_RFCOMM, p, n);
    s->l2_writes++;
    if (rc == BT_L2_NOT_READY) {
        s->l2_not_ready++;
        /* The channel exists before the device has accepted it. During the open sequence RFCOMM
         * resends shortly; once open, it is an error for the caller (data and credits are kept). */
        if (s->rfc.state != RFC_OPEN) return RFC_SEND_LATER;
    }
    return rc;
}

static void rfc_data_cb(void *ctx, const uint8_t *p, unsigned n)
{
    bt_link_t *s = (bt_link_t *)ctx;
    for (unsigned i = 0; i < n; i++) {
        if (s->rx_w - s->rx_r >= BT_RX_FIFO) { s->rx_dropped += n - i; break; }
        s->rx[s->rx_w++ & (BT_RX_FIFO - 1u)] = p[i];
    }
    s->rx_bytes += n;
}

static void pump_tx(bt_link_t *s)
{
    while (s->tx_r != s->tx_w && rfc_can_write(&s->rfc)) {
        unsigned slot = s->tx_r % BT_TX_SLOTS;
        unsigned n = s->tx[slot].len;
        if (rfc_write(&s->rfc, s->tx[slot].d, n) != n) return;   /* try again next poll */
        s->tx_bytes += n;
        s->tx_r++;
    }
}

/* ---- lifecycle ---------------------------------------------------------------------------- */
void bt_link_init(bt_link_t *s, const bt_l2_t *l2)
{
    zero(s, sizeof *s);
    s->l2 = *l2;
    s->channel = -1;
    s->match = -1;
}

static void begin_sdp(bt_link_t *s, uint32_t now)
{
    set_phase(s, HB_BT_SDP_OPEN, now);
    if (s->l2.state(s->l2.ctx, BT_PSM_SDP) == BT_CH_OPEN) return;    /* ours, still open */
    int rc = s->l2.open(s->l2.ctx, BT_PSM_SDP);
    if (rc) bt_link_fail(s, HB_BT_ERR_L2CAP_OPEN, rc, now);
}

static void open_rfcomm_l2(bt_link_t *s, uint32_t now)
{
    s->l2_open_issued = 1;
    s->mux_up = 0;                  /* a new channel has no multiplexer */
    int rc = s->l2.open(s->l2.ctx, BT_PSM_RFCOMM);
    if (rc) bt_link_fail(s, HB_BT_ERR_L2CAP_OPEN, rc, now);
}

static void begin_rfcomm(bt_link_t *s, uint32_t now)
{
    set_phase(s, HB_BT_RFC_OPEN, now);
    s->l2_open_issued = 0;
    int st = s->l2.state(s->l2.ctx, BT_PSM_RFCOMM);
    if (st != BT_CH_OPEN) s->mux_up = 0;
    if (st == BT_CH_FOREIGN) { bt_link_fail(s, HB_BT_ERR_RFCOMM_BUSY, 0, now); return; }
    if (st == BT_CH_OPEN || st == BT_CH_PENDING) return;
    open_rfcomm_l2(s, now);
}

void bt_link_open(bt_link_t *s, const hb_bt_service_t *svc, unsigned n, int channel, int match, uint32_t now)
{
    if (s->phase != HB_BT_IDLE && s->phase != HB_BT_FAILED) return;
    if (n > HB_BT_MAX_SERVICES) n = HB_BT_MAX_SERVICES;
    copy(s->svc, svc, n * (unsigned)sizeof *svc);
    s->n_svc = n;
    s->err = HB_BT_ERR_NONE;
    s->detail = 0;
    s->tx_r = s->tx_w = 0;
    s->rx_r = s->rx_w = 0;
    s->channel = channel > 0 && channel <= 30 ? channel : -1;
    s->match = s->channel > 0 ? match : -1;
    if (s->channel > 0) begin_rfcomm(s, now);
    else begin_sdp(s, now);
}

void bt_link_close(bt_link_t *s)
{
    close_rfcomm(s);
    s->phase = HB_BT_IDLE;
    s->err = HB_BT_ERR_NONE;
    s->tx_r = s->tx_w = 0;
    s->rx_r = s->rx_w = 0;
}

int bt_link_write(bt_link_t *s, const uint8_t *p, unsigned n)
{
    if (s->phase != HB_BT_OPEN) return HB_BT_E_NOT_OPEN;
    if (!n || n > HB_BT_MAX_WRITE) return HB_BT_E_TOO_BIG;
    if (s->tx_w - s->tx_r >= BT_TX_SLOTS) return HB_BT_E_FULL;
    unsigned slot = s->tx_w % BT_TX_SLOTS;
    copy(s->tx[slot].d, p, n);
    s->tx[slot].len = (uint16_t)n;
    s->tx_w++;
    pump_tx(s);
    return 0;
}

unsigned bt_link_read(bt_link_t *s, uint8_t *p, unsigned cap)
{
    unsigned n = 0;
    while (n < cap && s->rx_r != s->rx_w) p[n++] = s->rx[s->rx_r++ & (BT_RX_FIFO - 1u)];
    return n;
}

unsigned bt_link_queued(const bt_link_t *s) { return s->tx_w - s->tx_r; }

/* ---- receive ------------------------------------------------------------------------------ */
void bt_link_rx(bt_link_t *s, uint16_t psm, const uint8_t *p, unsigned n, uint32_t now)
{
    if (psm == BT_PSM_SDP) {
        if (s->phase != HB_BT_SDP_QUERY || !s->sdp_sent) return;
        const uint8_t *lists, *cont;
        unsigned lists_len, cont_len;
        int r = sdp_parse_response(p, n, s->sdp_tid, &lists, &lists_len, &cont, &cont_len);
        if (r == 0) return;                               /* not ours */
        if (r < 0) { bt_link_fail(s, HB_BT_ERR_SDP, 0, now); return; }
        if (s->sdp_acc_len + lists_len > sizeof s->sdp_acc) { bt_link_fail(s, HB_BT_ERR_SDP, 1, now); return; }
        copy(s->sdp_acc + s->sdp_acc_len, lists, lists_len);
        s->sdp_acc_len += lists_len;
        if (cont_len) {
            copy(s->sdp_cont, cont, cont_len);
            s->sdp_cont_len = cont_len;
            s->sdp_tid++;
            s->sdp_req_len = sdp_build_request(s->sdp_req, sizeof s->sdp_req, s->sdp_tid,
                                               s->sdp_cont, s->sdp_cont_len);
            s->sdp_sent = 0;
            s->sdp_tries = 0;
            s->t_phase = now;
            return;
        }
        int match;
        int ch = sdp_find_channel(s->sdp_acc, s->sdp_acc_len, s->svc, s->n_svc, &match);
        if (ch < 0) { bt_link_fail(s, HB_BT_ERR_NO_SERVICE, 0, now); return; }
        s->channel = ch;
        s->match = match;
        begin_rfcomm(s, now);
    } else if (psm == BT_PSM_RFCOMM) {
        if (s->phase == HB_BT_RFC_SETUP || s->phase == HB_BT_OPEN)
            rfc_on_l2cap_data(&s->rfc, p, n, now);
    }
}

/* ---- poll --------------------------------------------------------------------------------- */
void bt_link_poll(bt_link_t *s, uint32_t now)
{
    switch (s->phase) {
    case HB_BT_IDLE:
    case HB_BT_FAILED:
        return;

    case HB_BT_SDP_OPEN:
        if (s->l2.state(s->l2.ctx, BT_PSM_SDP) == BT_CH_OPEN) {
            set_phase(s, HB_BT_SDP_QUERY, now);
            s->sdp_tid = (uint16_t)(s->sdp_tid + 1u);
            s->sdp_acc_len = 0;
            s->sdp_cont_len = 0;
            s->sdp_req_len = sdp_build_request(s->sdp_req, sizeof s->sdp_req, s->sdp_tid, 0, 0);
            s->sdp_sent = 0;
            s->sdp_tries = 0;
        } else if ((uint32_t)(now - s->t_phase) >= L2_OPEN_TIMEOUT_MS) {
            bt_link_fail(s, HB_BT_ERR_L2CAP_TIMEOUT, BT_PSM_SDP, now);
        }
        return;

    case HB_BT_SDP_QUERY:
        if (s->l2.state(s->l2.ctx, BT_PSM_SDP) != BT_CH_OPEN) { bt_link_fail(s, HB_BT_ERR_CLOSED, BT_PSM_SDP, now); return; }
        if (!s->sdp_sent) {
            if ((int32_t)(now - s->t_retry) < 0) return;
            int rc = s->l2.write(s->l2.ctx, BT_PSM_SDP, s->sdp_req, s->sdp_req_len);
            s->l2_writes++;
            if (rc == 0) { s->sdp_sent = 1; s->t_phase = s->t_retry = now; }
            else if (rc == BT_L2_NOT_READY) {
                s->l2_not_ready++;
                s->t_retry = now + NOT_READY_BACKOFF_MS;
                if ((uint32_t)(now - s->t_phase) >= L2_OPEN_TIMEOUT_MS) bt_link_fail(s, HB_BT_ERR_L2CAP_TIMEOUT, BT_PSM_SDP, now);
            } else bt_link_fail(s, HB_BT_ERR_SDP, rc, now);
        } else if ((uint32_t)(now - s->t_phase) >= SDP_TIMEOUT_MS) {
            bt_link_fail(s, HB_BT_ERR_SDP_TIMEOUT, 0, now);
        } else if (s->sdp_tries < SDP_RESENDS && (uint32_t)(now - s->t_retry) >= SDP_RESEND_MS) {
            /* No answer yet: ask again, under a new transaction id so a late answer to the
             * first request is ignored rather than counted twice. */
            s->sdp_tid++;
            s->sdp_req_len = sdp_build_request(s->sdp_req, sizeof s->sdp_req, s->sdp_tid,
                                               s->sdp_cont_len ? s->sdp_cont : 0, s->sdp_cont_len);
            s->sdp_sent = 0;
            s->t_retry = now;
            s->sdp_tries++;
            s->sdp_resends++;
        }
        return;

    case HB_BT_RFC_OPEN: {
        int st = s->l2.state(s->l2.ctx, BT_PSM_RFCOMM);
        if (st == BT_CH_FOREIGN) { bt_link_fail(s, HB_BT_ERR_RFCOMM_BUSY, 0, now); return; }
        if (st == BT_CH_NONE && !s->l2_open_issued) {
            /* the channel we meant to reuse went away: open a new one */
            s->t_phase = s->t_retry = now;
            open_rfcomm_l2(s, now);
            return;
        }
        if (st == BT_CH_OPEN) {
            if ((uint32_t)(now - s->t_retry) < L2_SETTLE_MS) return;
            rfc_init(&s->rfc, rfc_send_cb, rfc_data_cb, s);
            set_phase(s, HB_BT_RFC_SETUP, now);
            if (rfc_start(&s->rfc, (uint8_t)s->channel, s->mux_up, now) != 0)
                bt_link_fail(s, HB_BT_ERR_RFCOMM, s->rfc.err ? (int)s->rfc.err : RFC_ERR_SEND, now);
        } else {
            s->t_retry = now;                               /* settle counts from "open" */
            if ((uint32_t)(now - s->t_phase) >= L2_OPEN_TIMEOUT_MS)
                bt_link_fail(s, HB_BT_ERR_L2CAP_TIMEOUT, BT_PSM_RFCOMM, now);
        }
        return;
    }

    case HB_BT_RFC_SETUP:
    case HB_BT_OPEN:
        if (s->l2.state(s->l2.ctx, BT_PSM_RFCOMM) != BT_CH_OPEN) {
            if (s->phase == HB_BT_RFC_SETUP && !s->l2_open_issued) {
                /* the device dropped the channel we were reusing: start over on a new one */
                s->rfc.state = RFC_IDLE;
                set_phase(s, HB_BT_RFC_OPEN, now);
                open_rfcomm_l2(s, now);
                return;
            }
            bt_link_fail(s, HB_BT_ERR_CLOSED, BT_PSM_RFCOMM, now);
            return;
        }
        rfc_tick(&s->rfc, now);
        if (s->rfc.state == RFC_FAILED) {
            bt_link_fail(s, s->rfc.err == RFC_ERR_REMOTE_CLOSED ? HB_BT_ERR_CLOSED : HB_BT_ERR_RFCOMM, (int)s->rfc.err, now);
            return;
        }
        if (s->phase == HB_BT_RFC_SETUP) {
            if (s->rfc.state != RFC_OPEN) return;
            set_phase(s, HB_BT_OPEN, now);
        }
        pump_tx(s);
        return;
    }
}
