/*
 * bt_rfcomm.c — minimal RFCOMM client. See bt_rfcomm.h.
 * SPDX-License-Identifier: MIT
 */
#include "bt_rfcomm.h"

/* control field */
#define CTL_SABM  0x2fu
#define CTL_UA    0x63u
#define CTL_DM    0x0fu
#define CTL_DISC  0x43u
#define CTL_UIH   0xefu
#define CTL_PF    0x10u

/* multiplexer control types (6-bit) */
#define MCC_PN    0x20u
#define MCC_MSC   0x38u
#define MCC_RPN   0x24u
#define MCC_RLS   0x14u
#define MCC_TEST  0x08u
#define MCC_FCON  0x28u
#define MCC_FCOFF 0x18u
#define MCC_NSC   0x04u

#define OUR_N1        256u
#define OUR_CREDITS   7
#define CMD_TIMEOUT_MS 3000u
#define CMD_RETRIES   3u

/* We are the initiator: our commands (and UIH) carry C/R = 1, our responses C/R = 0. */
static uint8_t addr_cmd(uint8_t dlci)  { return (uint8_t)((dlci << 2) | 0x02u | 0x01u); }
static uint8_t addr_resp(uint8_t dlci) { return (uint8_t)((dlci << 2) | 0x01u); }

uint8_t rfc_fcs(const uint8_t *p, unsigned n)
{
    uint8_t crc = 0xff;
    for (unsigned i = 0; i < n; i++) {
        crc ^= p[i];
        for (unsigned b = 0; b < 8; b++)
            crc = (crc & 1u) ? (uint8_t)((crc >> 1) ^ 0xe0u) : (uint8_t)(crc >> 1);
    }
    return (uint8_t)(0xffu - crc);
}

unsigned rfc_frame(uint8_t *out, unsigned cap, uint8_t addr, uint8_t ctrl,
                   const uint8_t *info, unsigned info_len, int credits)
{
    unsigned n = 0, len_bytes = info_len > 127u ? 2u : 1u;
    unsigned need = 2u + len_bytes + (credits >= 0 ? 1u : 0u) + info_len + 1u;
    if (need > cap || info_len > 0x7fffu) return 0;
    out[n++] = addr;
    out[n++] = (uint8_t)(credits >= 0 ? (ctrl | CTL_PF) : ctrl);
    if (len_bytes == 1u) {
        out[n++] = (uint8_t)((info_len << 1) | 1u);
    } else {
        out[n++] = (uint8_t)((info_len << 1) & 0xfeu);
        out[n++] = (uint8_t)(info_len >> 7);
    }
    /* UIH: FCS over address + control only; everything else also covers the length. */
    unsigned fcs_span = ((ctrl & ~CTL_PF) == CTL_UIH) ? 2u : n;
    uint8_t fcs = rfc_fcs(out, fcs_span);
    if (credits >= 0) out[n++] = (uint8_t)credits;
    for (unsigned i = 0; i < info_len; i++) out[n++] = info[i];
    out[n++] = fcs;
    return n;
}

static int emit(rfc_t *r, uint8_t addr, uint8_t ctrl, const uint8_t *info, unsigned len, int credits)
{
    uint8_t *buf = r->tx[r->tx_slot];
    r->tx_slot = (r->tx_slot + 1u) % RFC_TX_SLOTS;
    unsigned n = rfc_frame(buf, RFC_MAX_FRAME, addr, ctrl, info, len, credits);
    if (!n) return -1;
    int rc = r->send(r->ctx, buf, n);
    r->last_send_rc = rc;
    if (rc == 0) { r->tx_frames++; r->tx_bytes += n; }
    return rc;
}

static int send_mcc(rfc_t *r, uint8_t type, int is_cmd, const uint8_t *val, unsigned len)
{
    uint8_t info[2 + 16];
    if (len > 16u) return -1;
    info[0] = (uint8_t)((type << 2) | (is_cmd ? 0x02u : 0u) | 0x01u);
    info[1] = (uint8_t)((len << 1) | 1u);
    for (unsigned i = 0; i < len; i++) info[2 + i] = val[i];
    return emit(r, addr_cmd(0), CTL_UIH, info, 2u + len, -1);
}

static void fail(rfc_t *r, rfc_err_t e)
{
    r->state = RFC_FAILED;
    r->err = e;
}

/* Outcome of sending one command of the open sequence. */
static void sent(rfc_t *r, int rc, uint32_t now)
{
    r->t_sent = now;
    if (rc == 0) { r->later = 0; return; }
    if (rc == RFC_SEND_LATER && ++r->later_count <= RFC_LATER_MAX) { r->later = 1; return; }
    fail(r, RFC_ERR_SEND);
}

static void send_sabm(rfc_t *r, uint8_t dlci, uint32_t now)
{
    sent(r, emit(r, addr_cmd(dlci), CTL_SABM | CTL_PF, 0, 0, -1), now);
}

static void send_pn(rfc_t *r, uint32_t now);

/* The multiplexer we assumed open isn't: open it, then PN as usual. */
static void reopen_mux(rfc_t *r, uint32_t now)
{
    r->mux_assumed = 0;
    r->mux_up = 0;
    r->state = RFC_MUX_SABM;
    r->retries = 0;
    r->later = 0;
    send_sabm(r, 0, now);
}

static void send_pn(rfc_t *r, uint32_t now)
{
    uint8_t v[8];
    v[0] = r->dlci;
    v[1] = 0xf0;                       /* UIH frames, request credit-based flow control */
    v[2] = 7;                          /* priority */
    v[3] = 0;                          /* T1 */
    v[4] = (uint8_t)(OUR_N1 & 0xff);
    v[5] = (uint8_t)(OUR_N1 >> 8);
    v[6] = 0;                          /* N2 */
    v[7] = OUR_CREDITS;                /* initial credits we grant */
    sent(r, send_mcc(r, MCC_PN, 1, v, 8), now);
}

static void send_msc(rfc_t *r)
{
    uint8_t v[2] = { (uint8_t)((r->dlci << 2) | 0x03u), 0x8du };   /* RTC | RTR | DV, EA */
    if (send_mcc(r, MCC_MSC, 1, v, 2) == 0) r->msc_sent = 1;
}

void rfc_init(rfc_t *r, rfc_send_fn send, rfc_data_fn on_data, void *ctx)
{
    uint8_t *p = (uint8_t *)r;
    for (unsigned i = 0; i < sizeof *r; i++) p[i] = 0;
    r->send = send;
    r->on_data = on_data;
    r->ctx = ctx;
}

int rfc_start(rfc_t *r, uint8_t server_channel, int mux_up, uint32_t now_ms)
{
    if (server_channel < 1 || server_channel > 30) return -1;
    r->server_channel = server_channel;
    r->dlci = (uint8_t)(server_channel << 1);
    r->state = RFC_MUX_SABM;
    r->err = RFC_ERR_NONE;
    r->retries = 0;
    r->cfc = 0;
    r->n1 = 127;                       /* default until PN says otherwise */
    r->tx_credits = 0;
    r->rx_credits = 0;
    r->peer_fc = 0;
    r->msc_sent = r->msc_got = 0;
    r->later = 0;
    r->later_count = 0;
    r->mux_up = mux_up ? 1u : 0u;
    r->mux_assumed = r->mux_up;
    if (r->mux_up) {
        r->state = RFC_PN;
        send_pn(r, now_ms);
    } else {
        send_sabm(r, 0, now_ms);
    }
    return r->state == RFC_FAILED ? -1 : 0;
}

static void grant_credits_if_low(rfc_t *r)
{
    if (!r->cfc || r->state != RFC_OPEN) return;
    if (r->rx_credits > 2) return;
    int give = OUR_CREDITS - r->rx_credits;
    if (give <= 0) return;
    if (emit(r, addr_cmd(r->dlci), CTL_UIH, 0, 0, give) == 0) r->rx_credits += give;
}

static void on_mcc(rfc_t *r, const uint8_t *p, unsigned len, uint32_t now)
{
    if (len < 2) return;
    uint8_t type = (uint8_t)(p[0] >> 2);
    int is_cmd = (p[0] & 0x02u) != 0;
    unsigned vlen = p[1] >> 1;
    unsigned hdr = 2;
    if (!(p[1] & 1u)) {                /* two-byte length */
        if (len < 3) return;
        vlen = (p[1] >> 1) | ((unsigned)p[2] << 7);
        hdr = 3;
    }
    if (hdr + vlen > len) return;
    const uint8_t *v = p + hdr;

    switch (type) {
    case MCC_PN:
        if (vlen < 8) return;
        if (is_cmd) {
            /* Peer (re)negotiates: accept its N1 if smaller, keep CFC if it asks. */
            uint8_t resp[8];
            for (unsigned i = 0; i < 8; i++) resp[i] = v[i];
            unsigned n1 = (unsigned)v[4] | ((unsigned)v[5] << 8);
            if (n1 > OUR_N1) n1 = OUR_N1;
            resp[4] = (uint8_t)(n1 & 0xff);
            resp[5] = (uint8_t)(n1 >> 8);
            if ((v[1] & 0xf0u) == 0xf0u) { resp[1] = (uint8_t)((v[1] & 0x0fu) | 0xe0u); resp[7] = OUR_CREDITS; }
            else resp[7] = 0;
            send_mcc(r, MCC_PN, 0, resp, 8);
        } else if (r->state == RFC_PN && (v[0] & 0x3fu) == r->dlci) {
            r->mux_assumed = 0;         /* the multiplexer answered: it is open */
            r->cfc = (v[1] & 0xf0u) == 0xe0u;
            unsigned n1 = (unsigned)v[4] | ((unsigned)v[5] << 8);
            if (n1 < 23u) n1 = 23u;     /* RFCOMM minimum */
            if (n1 > OUR_N1) n1 = OUR_N1;
            r->n1 = (uint16_t)n1;
            if (r->cfc) {
                r->tx_credits = v[7] & 0x07u;
                r->rx_credits = OUR_CREDITS;
            }
            r->state = RFC_DLC_SABM;
            r->retries = 0;
            send_sabm(r, r->dlci, now);
        }
        break;
    case MCC_MSC:
        if (vlen < 2) return;
        if (is_cmd) {
            r->msc_got = 1;
            if (!r->cfc) r->peer_fc = (v[1] & 0x02u) != 0;
            send_mcc(r, MCC_MSC, 0, v, vlen);
        }
        break;
    case MCC_RPN:
        if (!is_cmd) return;
        if (vlen >= 8) {
            send_mcc(r, MCC_RPN, 0, v, 8);
        } else if (vlen >= 1) {
            /* a query: answer with the usual defaults (9600 8N1, no flow control) */
            uint8_t d[8] = { v[0], 0x03, 0x03, 0x00, 0x11, 0x13, 0xff, 0x3f };
            send_mcc(r, MCC_RPN, 0, d, 8);
        }
        break;
    case MCC_RLS:
    case MCC_TEST:
        if (is_cmd) send_mcc(r, type, 0, v, vlen);
        break;
    case MCC_FCON:
        if (is_cmd) { r->peer_fc = 0; send_mcc(r, MCC_FCON, 0, 0, 0); }
        break;
    case MCC_FCOFF:
        if (is_cmd) { r->peer_fc = 1; send_mcc(r, MCC_FCOFF, 0, 0, 0); }
        break;
    case MCC_NSC:
        break;
    default:
        if (is_cmd) {
            uint8_t t = p[0];
            send_mcc(r, MCC_NSC, 0, &t, 1);
        }
        break;
    }
}

void rfc_on_l2cap_data(rfc_t *r, const uint8_t *p, unsigned len, uint32_t now)
{
    if (len < 4) return;
    uint8_t addr = p[0], ctrl = p[1];
    if (!(addr & 1u)) return;                      /* EA must be set on a one-byte address */
    uint8_t dlci = (uint8_t)(addr >> 2);
    unsigned hdr = 3, info_len = p[2] >> 1;
    if (!(p[2] & 1u)) {
        if (len < 5) return;
        info_len = (p[2] >> 1) | ((unsigned)p[3] << 7);
        hdr = 4;
    }
    uint8_t base = (uint8_t)(ctrl & ~CTL_PF);
    int pf = (ctrl & CTL_PF) != 0;
    int credit_byte = (base == CTL_UIH && pf && r->cfc && dlci != 0) ? 1 : 0;
    if (hdr + (unsigned)credit_byte + info_len + 1u != len) { r->rx_bad_fcs++; return; }
    unsigned fcs_span = (base == CTL_UIH) ? 2u : hdr;
    if (rfc_fcs(p, fcs_span) != p[len - 1]) { r->rx_bad_fcs++; return; }
    r->rx_frames++;

    const uint8_t *info = p + hdr + credit_byte;

    switch (base) {
    case CTL_UA:
        if (r->state == RFC_MUX_SABM && dlci == 0) {
            r->mux_up = 1;
            r->state = RFC_PN;
            r->retries = 0;
            send_pn(r, now);
        } else if (r->state == RFC_DLC_SABM && dlci == r->dlci) {
            r->state = RFC_OPEN;
            r->retries = 0;
            send_msc(r);
        }
        break;
    case CTL_DM:
        if (dlci == 0 && r->mux_assumed) { reopen_mux(r, now); break; }
        if (dlci == 0) { r->mux_up = 0; fail(r, RFC_ERR_MUX_REFUSED); }
        else if (dlci == r->dlci) fail(r, RFC_ERR_DLC_REFUSED);
        break;
    case CTL_DISC:
        emit(r, addr_resp(dlci), CTL_UA | CTL_PF, 0, 0, -1);
        if (dlci == 0) r->mux_up = 0;
        if (dlci == 0 || dlci == r->dlci) fail(r, RFC_ERR_REMOTE_CLOSED);
        break;
    case CTL_SABM:
        /* We do not accept channels the peer opens towards us. */
        emit(r, addr_resp(dlci), CTL_DM | CTL_PF, 0, 0, -1);
        break;
    case CTL_UIH:
        if (dlci == 0) {
            on_mcc(r, info, info_len, now);
        } else if (dlci == r->dlci) {
            if (credit_byte) r->tx_credits += p[hdr];
            if (info_len) {
                if (r->cfc) r->rx_credits--;
                r->rx_bytes += info_len;
                if (r->on_data) r->on_data(r->ctx, info, info_len);
            }
            grant_credits_if_low(r);
        }
        break;
    default:
        break;
    }
}

void rfc_tick(rfc_t *r, uint32_t now)
{
    if (r->state != RFC_MUX_SABM && r->state != RFC_PN && r->state != RFC_DLC_SABM) {
        if (r->state == RFC_OPEN) grant_credits_if_low(r);
        return;
    }
    if (r->later) {
        if ((uint32_t)(now - r->t_sent) < RFC_LATER_MS) return;
    } else {
        if ((uint32_t)(now - r->t_sent) < CMD_TIMEOUT_MS) return;
        r->retries++;
        if (r->mux_assumed && r->state == RFC_PN) { reopen_mux(r, now); return; }   /* no answer on the old multiplexer */
    }
    if (r->retries > CMD_RETRIES) {
        fail(r, r->state == RFC_MUX_SABM ? RFC_ERR_MUX_TIMEOUT :
                r->state == RFC_PN ? RFC_ERR_PN_TIMEOUT : RFC_ERR_DLC_TIMEOUT);
        return;
    }
    if (r->state == RFC_MUX_SABM) send_sabm(r, 0, now);
    else if (r->state == RFC_PN) send_pn(r, now);
    else send_sabm(r, r->dlci, now);
}

int rfc_can_write(const rfc_t *r)
{
    if (r->state != RFC_OPEN) return 0;
    if (r->cfc) return r->tx_credits > 0;
    return !r->peer_fc;
}

unsigned rfc_write(rfc_t *r, const uint8_t *data, unsigned len)
{
    if (r->state != RFC_OPEN || !len) return 0;
    unsigned n1 = r->n1 ? r->n1 : 127u;
    unsigned frames = (len + n1 - 1u) / n1;
    if (r->cfc && (int)frames > r->tx_credits) return 0;
    if (!r->cfc && r->peer_fc) return 0;
    unsigned off = 0;
    while (off < len) {
        unsigned chunk = len - off > n1 ? n1 : len - off;
        int give = -1;
        if (r->cfc && r->rx_credits <= 2) { give = OUR_CREDITS - r->rx_credits; r->rx_credits += give; }
        if (emit(r, addr_cmd(r->dlci), CTL_UIH, data + off, chunk, give) != 0) {
            if (give > 0) r->rx_credits -= give;
            return off;                 /* the caller treats a short write as a failure */
        }
        if (r->cfc) r->tx_credits--;
        off += chunk;
    }
    return off;
}

void rfc_close(rfc_t *r)
{
    if (r->state == RFC_OPEN || r->state == RFC_DLC_SABM)
        emit(r, addr_cmd(r->dlci), CTL_DISC | CTL_PF, 0, 0, -1);
    if (r->state != RFC_IDLE && r->state != RFC_FAILED)
        emit(r, addr_cmd(0), CTL_DISC | CTL_PF, 0, 0, -1);
    r->state = RFC_IDLE;
    r->mux_up = 0;
}

void rfc_close_dlc(rfc_t *r)
{
    if (r->state == RFC_OPEN || r->state == RFC_DLC_SABM)
        emit(r, addr_cmd(r->dlci), CTL_DISC | CTL_PF, 0, 0, -1);
    if (r->state == RFC_MUX_SABM || r->mux_assumed) r->mux_up = 0;   /* never confirmed */
    r->state = RFC_IDLE;
}
