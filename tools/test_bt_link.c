/*
 * test_bt_link.c — host test of the resident's Bluetooth serial link (SDP -> RFCOMM -> messages)
 * against a simulated device: an SDP server, an RFCOMM responder (credit-based flow control, MSC)
 * and an echo service. Run by tools/test_bt_link.py.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hb_shared.h"
#include "bt_link.h"
#include "bt_sdp.h"

hb_shared_t *hb_shared;      /* sdk/hb_bt.c reads it (no resident here) */

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); if (_a != _b) { \
    printf("FAIL %s:%d: %s == %ld, expected %ld\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)

/* ---- simulated headset -------------------------------------------------------------------- */
typedef struct {
    /* behaviour */
    int sdp_vendor;         /* offer the vendor service (else only HFP + maybe SPP) */
    int sdp_spp;
    int sdp_split;          /* answer SDP in two parts with a continuation state */
    int refuse_dlc;         /* DM the data channel */
    int silent;             /* never echo */
    int foreign_rfcomm;     /* the firmware already holds an RFCOMM channel */
    int open_delay;         /* polls before an opened channel becomes usable */
    int not_ready_writes;   /* like the firmware: "open" at once, but the first writes answer 0x194 */
    int nr_left[4];
    int drop_after_disc;    /* polls after a DISC until the device drops the RFCOMM L2CAP channel (0: keeps it) */
    int drop_in;
    int mux_was_closed;     /* like the P40i: once the multiplexer closed, no new one on this L2CAP channel */
    int mux_sabms;
    int lose_sdp;           /* ignore this many SDP requests */
    unsigned sdp_requests;

    /* L2CAP */
    int ch_state[4];        /* by psm (1, 3) */
    int ch_age[4];
    int opens[4];

    /* RFCOMM responder */
    int mux_open, dlc_open;
    uint8_t dlci;
    int credits_to_client;  /* frames we (headset) may send */
    int credits_from_client;/* frames the client may send us, as we granted */
    int got_msc_resp, got_msc_cmd, pn_seen;
    unsigned bad_frames;

    /* echo service */
    unsigned msgs;
    uint8_t last_msg[512];
    unsigned last_len;

    /* frames queued from headset to client, delivered by the loop */
    struct { uint16_t psm; uint8_t d[700]; unsigned n; } air[64];
    unsigned air_n;
    /* data waiting for credits */
    uint8_t pend[4096];
    unsigned pend_len;
} headset_t;

static headset_t H;

static void air_push(uint16_t psm, const uint8_t *d, unsigned n)
{
    if (H.air_n >= 64 || n > sizeof H.air[0].d) { printf("air overflow\n"); exit(2); }
    H.air[H.air_n].psm = psm;
    memcpy(H.air[H.air_n].d, d, n);
    H.air[H.air_n].n = n;
    H.air_n++;
}

/* RFCOMM frames from the responder side: commands and UIH carry C/R = 0, responses C/R = 1. */
static void hs_frame(uint8_t dlci, int is_resp, uint8_t ctrl, const uint8_t *info, unsigned n, int credits)
{
    uint8_t f[400];
    uint8_t addr = (uint8_t)((dlci << 2) | (is_resp ? 0x02 : 0) | 1);
    unsigned len = rfc_frame(f, sizeof f, addr, ctrl, info, n, credits);
    if (!len) { printf("frame build failed\n"); exit(2); }
    air_push(BT_PSM_RFCOMM, f, len);
}

static void hs_mcc(uint8_t type, int is_cmd, const uint8_t *v, unsigned n)
{
    uint8_t info[32];
    info[0] = (uint8_t)((type << 2) | (is_cmd ? 2 : 0) | 1);
    info[1] = (uint8_t)((n << 1) | 1);
    memcpy(info + 2, v, n);
    hs_frame(0, 0, 0xef, info, n + 2, -1);
}

static void hs_flush_pending(void)
{
    while (H.pend_len && H.credits_to_client > 0) {
        unsigned chunk = H.pend_len > 100 ? 100 : H.pend_len;   /* the device splits long data */
        hs_frame(H.dlci, 0, 0xef, H.pend, chunk, -1);
        H.credits_to_client--;
        memmove(H.pend, H.pend + chunk, H.pend_len - chunk);
        H.pend_len -= chunk;
    }
}

static void hs_echo(const uint8_t *d, unsigned n)
{
    H.msgs++;
    memcpy(H.last_msg, d, n);
    H.last_len = n;
    if (H.silent) return;
    memcpy(H.pend + H.pend_len, d, n);
    H.pend_len += n;
    hs_flush_pending();
}

static void hs_rfcomm_rx(const uint8_t *p, unsigned n)
{
    if (n < 4) { H.bad_frames++; return; }
    uint8_t addr = p[0], ctrl = p[1];
    uint8_t dlci = addr >> 2;
    int cr = (addr >> 1) & 1;
    unsigned hdr = 3, len = p[2] >> 1;
    if (!(p[2] & 1)) { len |= (unsigned)p[3] << 7; hdr = 4; }
    int pf = (ctrl & 0x10) != 0;
    uint8_t base = ctrl & ~0x10;
    int credit = (base == 0xef && pf && dlci != 0) ? 1 : 0;
    if (hdr + credit + len + 1 != n) { H.bad_frames++; printf("bad frame length\n"); return; }
    unsigned span = base == 0xef ? 2 : hdr;
    if (rfc_fcs(p, span) != p[n - 1]) { H.bad_frames++; printf("bad fcs\n"); return; }
    if (!cr && base != 0x63 && base != 0x0f) { printf("client command/UIH without C/R=1\n"); failures++; }
    const uint8_t *info = p + hdr + credit;

    if (base == 0x2f) {                                        /* SABM */
        if (dlci == 0) {
            H.mux_sabms++;
            if (H.mux_was_closed) { hs_frame(0, 1, 0x1f, 0, 0, -1); return; }       /* DM */
            H.mux_open = 1; hs_frame(0, 1, 0x73, 0, 0, -1); return;
        }
        if (!H.mux_open) { printf("SABM before mux\n"); failures++; return; }
        if (H.refuse_dlc) { hs_frame(dlci, 1, 0x1f, 0, 0, -1); return; }
        H.dlci = dlci;
        H.dlc_open = 1;
        hs_frame(dlci, 1, 0x73, 0, 0, -1);
        uint8_t msc[2] = { (uint8_t)((dlci << 2) | 3), 0x8d };
        hs_mcc(0x38, 1, msc, 2);
        return;
    }
    if (base == 0x43) {                                        /* DISC */
        if (dlci == 0) { H.mux_open = H.dlc_open = 0; H.mux_was_closed = 1; }
        else if (dlci == H.dlci) H.dlc_open = 0;
        H.drop_in = H.drop_after_disc;
        hs_frame(dlci, 1, 0x73, 0, 0, -1);
        return;
    }
    if (base != 0xef) return;
    if (dlci == 0 && !H.mux_open) { hs_frame(0, 1, 0x1f, 0, 0, -1); return; }   /* no multiplexer: DM */
    if (dlci == 0) {
        uint8_t type = info[0] >> 2;
        int is_cmd = (info[0] >> 1) & 1;
        const uint8_t *v = info + 2;
        if (type == 0x20 && is_cmd) {                          /* PN */
            H.pn_seen = 1;
            CHECK_EQ(v[1] & 0xf0, 0xf0);                       /* client asks for credit-based flow */
            H.credits_to_client = v[7];
            uint8_t r[8] = { v[0], 0xe0, v[2], 0, 200, 0, 0, 3 };   /* N1 200, 3 credits for the client */
            H.credits_from_client = 3;
            hs_mcc(0x20, 0, r, 8);
        } else if (type == 0x38) {
            if (is_cmd) { H.got_msc_cmd = 1; hs_mcc(0x38, 0, v, info[1] >> 1); }
            else H.got_msc_resp = 1;
        }
        return;
    }
    if (dlci != H.dlci || !H.dlc_open) return;
    if (credit) { H.credits_to_client += p[hdr]; hs_flush_pending(); }
    if (len) {
        if (--H.credits_from_client < 0) { printf("client sent without credits\n"); failures++; }
        hs_frame(H.dlci, 0, 0xef, 0, 0, 1);                    /* grant one back */
        H.credits_from_client++;
        hs_echo(info, len);
    }
}

static void hs_sdp_rx(const uint8_t *p, unsigned n)
{
    static const uint8_t rec_hfp[] = {
        0x35, 0x1c,
        0x09, 0x00, 0x01, 0x35, 0x06, 0x19, 0x11, 0x1e, 0x19, 0x12, 0x03,
        0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x01,
    };
    static const uint8_t rec_spp[] = {
        0x35, 0x19,
        0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01,
        0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x02,
    };
    static const uint8_t rec_vendor[] = {
        0x35, 0x27,
        0x09, 0x00, 0x01, 0x35, 0x11, 0x1c,
        0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0x7f, 0x01,
        0x09, 0x00, 0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x0c,
    };
    if (n < 5 || p[0] != 0x06) { printf("unexpected SDP PDU\n"); failures++; return; }
    unsigned plen = (p[3] << 8) | p[4];
    CHECK_EQ(plen + 5, n);
    unsigned cont_len = p[5 + 15];             /* after the 15 bytes of fixed parameters */
    uint8_t lists[256];
    unsigned ll = 0;
    unsigned body = (H.sdp_spp ? sizeof rec_spp : 0) + sizeof rec_hfp + (H.sdp_vendor ? sizeof rec_vendor : 0);
    lists[ll++] = 0x35; lists[ll++] = (uint8_t)body;
    memcpy(lists + ll, rec_hfp, sizeof rec_hfp); ll += sizeof rec_hfp;
    if (H.sdp_spp) { memcpy(lists + ll, rec_spp, sizeof rec_spp); ll += sizeof rec_spp; }
    if (H.sdp_vendor) { memcpy(lists + ll, rec_vendor, sizeof rec_vendor); ll += sizeof rec_vendor; }

    unsigned from = 0, to = ll;
    uint8_t cont[3] = { 0 };
    unsigned cl = 0;
    if (H.sdp_split) {
        if (cont_len == 0) { to = ll / 2; cont[0] = 2; cont[1] = 0xab; cont[2] = 0xcd; cl = 3; }
        else {
            CHECK_EQ(cont_len, 2);
            CHECK_EQ(p[5 + 15 + 1], 0xab);
            CHECK_EQ(p[5 + 15 + 2], 0xcd);
            from = ll / 2;
        }
    }
    if (!cl) { cont[0] = 0; cl = 1; }
    uint8_t r[512];
    unsigned k = 0, frag = to - from;
    r[k++] = 0x07; r[k++] = p[1]; r[k++] = p[2];
    unsigned rplen = 2 + frag + cl;
    r[k++] = (uint8_t)(rplen >> 8); r[k++] = (uint8_t)rplen;
    r[k++] = (uint8_t)(frag >> 8); r[k++] = (uint8_t)frag;
    memcpy(r + k, lists + from, frag); k += frag;
    memcpy(r + k, cont, cl); k += cl;
    air_push(BT_PSM_SDP, r, k);
}

/* ---- L2CAP shim --------------------------------------------------------------------------- */
static int l2_open(void *ctx, uint16_t psm)
{
    (void)ctx;
    H.opens[psm]++;
    if (H.ch_state[psm] == BT_CH_NONE) {
        H.ch_state[psm] = BT_CH_PENDING; H.ch_age[psm] = 0;
        if (psm == BT_PSM_RFCOMM) H.mux_open = H.dlc_open = H.mux_was_closed = 0;   /* a new channel */
    }
    H.nr_left[psm] = H.not_ready_writes;
    return 0;
}

static int l2_state(void *ctx, uint16_t psm)
{
    (void)ctx;
    if (psm == BT_PSM_RFCOMM && H.foreign_rfcomm && H.ch_state[psm] == BT_CH_NONE) return BT_CH_FOREIGN;
    return H.ch_state[psm];
}

static int l2_write(void *ctx, uint16_t psm, const uint8_t *p, unsigned n)
{
    (void)ctx;
    if (H.ch_state[psm] == BT_CH_PENDING) return BT_L2_NOT_READY;
    if (H.ch_state[psm] != BT_CH_OPEN) return 0x65;
    if (H.nr_left[psm] > 0) { H.nr_left[psm]--; return BT_L2_NOT_READY; }
    if (psm == BT_PSM_SDP) { H.sdp_requests++; if (H.lose_sdp > 0) { H.lose_sdp--; return 0; } hs_sdp_rx(p, n); }
    else hs_rfcomm_rx(p, n);
    return 0;
}

static bt_link_t S;
static uint32_t now;

static void reset_world(void)
{
    memset(&H, 0, sizeof H);
    H.sdp_vendor = 1;
    H.sdp_spp = 1;
    H.open_delay = 3;
    bt_l2_t l2 = { l2_open, l2_state, l2_write, 0 };
    bt_link_init(&S, &l2);
    now = 1000;
}

static void run(unsigned ms)
{
    for (unsigned t = 0; t < ms; t += 10) {
        now += 10;
        for (int psm = 0; psm < 4; psm++)
            if (H.ch_state[psm] == BT_CH_PENDING && ++H.ch_age[psm] > H.open_delay) H.ch_state[psm] = BT_CH_OPEN;
        if (H.drop_in > 0 && --H.drop_in == 0) H.ch_state[BT_PSM_RFCOMM] = BT_CH_NONE;
        /* deliver what the headset said (a copy: delivery can queue more) */
        unsigned n = H.air_n;
        static struct { uint16_t psm; uint8_t d[700]; unsigned n; } batch[64];
        memcpy(batch, H.air, sizeof H.air[0] * n);
        H.air_n = 0;
        for (unsigned i = 0; i < n; i++) bt_link_rx(&S, batch[i].psm, batch[i].d, batch[i].n, now);
        bt_link_poll(&S, now);
    }
}

/* ---- tests -------------------------------------------------------------------------------- */
static const hb_bt_service_t k_vendor = {   /* 12345678-9abc-def0-1234-56789abcXXXX */
    { 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0x00, 0x00 },
    { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00 },
};
static hb_bt_service_t k_svc[2];

static void open_default(void)
{
    k_svc[0] = k_vendor;
    hb_bt_uuid16(&k_svc[1], 0x1101);
    bt_link_open(&S, k_svc, 2, -1, -1, now);
}

static unsigned read_all(uint8_t *buf, unsigned cap)
{
    unsigned n = 0, k;
    while ((k = bt_link_read(&S, buf + n, cap - n)) > 0) n += k;
    return n;
}

static void test_fcs_vectors(void)
{
    static const uint8_t sabm0[] = { 0x03, 0x3f, 0x01 };
    static const uint8_t ua0[]   = { 0x03, 0x73, 0x01 };
    CHECK_EQ(rfc_fcs(sabm0, 3), 0x1c);       /* the textbook "03 3F 01 1C" */
    CHECK_EQ(rfc_fcs(ua0, 3), 0xd7);
}

static void test_happy_path(int split)
{
    reset_world();
    H.sdp_split = split;
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK_EQ(S.err, HB_BT_ERR_NONE);
    CHECK_EQ(S.channel, 12);                 /* vendor service (masked match) preferred over SPP (2) */
    CHECK_EQ(S.match, 0);
    CHECK(H.pn_seen);
    CHECK(S.rfc.cfc);
    CHECK_EQ(S.rfc.n1, 200);
    CHECK(H.got_msc_resp);
    CHECK(S.rfc.msc_got);
    CHECK_EQ(H.bad_frames, 0);

    /* messages go out one per frame and come back in order, more than the 3 initial credits */
    uint8_t msg[150], back[4096];
    unsigned total = 0;
    for (int i = 0; i < 6; i++) {
        unsigned n = 20u + (unsigned)i * 25u;
        for (unsigned k = 0; k < n; k++) msg[k] = (uint8_t)(i * 31 + k);
        CHECK_EQ(bt_link_write(&S, msg, n), 0);
        total += n;
    }
    run(2000);
    CHECK_EQ(H.msgs, 6);
    CHECK_EQ(H.last_len, 145);
    CHECK_EQ(bt_link_queued(&S), 0);
    unsigned got = read_all(back, sizeof back);
    CHECK_EQ(got, total);
    CHECK_EQ(back[0], 0);
    CHECK_EQ(back[got - 1], (uint8_t)(5 * 31 + 144));
    CHECK_EQ(S.tx_bytes, total);
    CHECK_EQ(S.rx_bytes, total);
    CHECK_EQ(H.bad_frames, 0);
    CHECK_EQ(H.opens[BT_PSM_SDP], 1);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 1);
}

static void test_write_limits(void)
{
    reset_world();
    uint8_t big[HB_BT_MAX_WRITE + 1];
    memset(big, 0x55, sizeof big);
    CHECK_EQ(bt_link_write(&S, big, 4), HB_BT_E_NOT_OPEN);
    open_default();
    run(3000);
    CHECK_EQ(bt_link_write(&S, big, sizeof big), HB_BT_E_TOO_BIG);
    CHECK_EQ(bt_link_write(&S, big, 0), HB_BT_E_TOO_BIG);
    H.silent = 1;
    H.credits_from_client = 0;               /* the device stops granting credits */
    S.rfc.tx_credits = 0;
    for (unsigned i = 0; i < BT_TX_SLOTS; i++) CHECK_EQ(bt_link_write(&S, big, 10), 0);
    CHECK_EQ(bt_link_write(&S, big, 10), HB_BT_E_FULL);
}

static void test_rx_overflow(void)
{
    reset_world();
    open_default();
    run(3000);
    uint8_t msg[200];
    memset(msg, 1, sizeof msg);
    for (int i = 0; i < 12; i++) { CHECK_EQ(bt_link_write(&S, msg, sizeof msg), 0); run(100); }
    CHECK_EQ(S.rx_dropped, 12 * 200 - BT_RX_FIFO);
    uint8_t back[4096];
    CHECK_EQ(read_all(back, sizeof back), BT_RX_FIFO);
}

static void test_spp_fallback(void)
{
    reset_world();
    H.sdp_vendor = 0;
    open_default();
    run(3000);
    CHECK_EQ(S.channel, 2);
    CHECK_EQ(S.match, 1);
    CHECK_EQ(S.phase, HB_BT_OPEN);
}

static void test_no_service(void)
{
    reset_world();
    H.sdp_vendor = 0;
    H.sdp_spp = 0;
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_FAILED);
    CHECK_EQ(S.err, HB_BT_ERR_NO_SERVICE);
    CHECK_EQ(S.match, -1);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 0);
}

static void test_dlc_refused(void)
{
    reset_world();
    H.refuse_dlc = 1;
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_FAILED);
    CHECK_EQ(S.err, HB_BT_ERR_RFCOMM);
    CHECK_EQ(S.detail, RFC_ERR_DLC_REFUSED);
}

static void test_foreign_rfcomm(void)
{
    reset_world();
    H.foreign_rfcomm = 1;
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_FAILED);
    CHECK_EQ(S.err, HB_BT_ERR_RFCOMM_BUSY);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 0);
}

static void test_reopen_with_known_channel(void)
{
    reset_world();
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    /* the device goes away: the channel closes */
    H.ch_state[BT_PSM_RFCOMM] = BT_CH_NONE;
    H.mux_open = H.dlc_open = 0;
    run(100);
    CHECK_EQ(S.phase, HB_BT_FAILED);
    CHECK_EQ(S.err, HB_BT_ERR_CLOSED);
    /* back, with the channel the resident remembered: no second SDP query */
    bt_link_open(&S, k_svc, 2, 12, 0, now);
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK_EQ(S.match, 0);
    CHECK_EQ(H.opens[BT_PSM_SDP], 1);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 2);
}

static void test_close_and_reopen(void)
{
    reset_world();
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    bt_link_close(&S);
    CHECK_EQ(S.phase, HB_BT_IDLE);
    CHECK_EQ(H.dlc_open, 0);                 /* DISC on the data channel... */
    CHECK_EQ(H.mux_open, 1);                 /* ...but not the multiplexer (the P40i won't take a new one) */
    /* the L2CAP channel stays up; opening again reuses it and its multiplexer */
    bt_link_open(&S, k_svc, 2, S.channel, S.match, now);
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 1);
    CHECK_EQ(H.mux_sabms, 1);
    uint8_t m[3] = { 1, 2, 3 }, back[8];
    CHECK_EQ(bt_link_write(&S, m, 3), 0);
    run(200);
    CHECK_EQ(read_all(back, sizeof back), 3);
}

/* The device drops the L2CAP channel shortly after the data channel closes, before or during the
 * next session's setup on it: that session moves to a new channel instead of failing. */
static void test_reopen_while_device_drops_channel(void)
{
    static const int delays[] = { 1, 31, 32 };         /* before setup (the 300 ms settle), and during it */
    for (unsigned d = 0; d < sizeof delays / sizeof delays[0]; d++) {
        int delay = delays[d];
        reset_world();
        H.drop_after_disc = delay;
        open_default();
        run(3000);
        CHECK_EQ(S.phase, HB_BT_OPEN);
        bt_link_close(&S);
        bt_link_open(&S, k_svc, 2, S.channel, S.match, now);
        run(5000);
        CHECK_EQ(S.phase, HB_BT_OPEN);
        CHECK_EQ(H.opens[BT_PSM_RFCOMM], 2);                /* a new channel */
        CHECK_EQ(H.ch_state[BT_PSM_RFCOMM], BT_CH_OPEN);
        uint8_t m[3] = { 4, 5, 6 }, back[8];
        CHECK_EQ(bt_link_write(&S, m, 3), 0);
        run(200);
        CHECK_EQ(read_all(back, sizeof back), 3);
    }
}

/* The device closed the multiplexer itself but kept the L2CAP channel: the reused session's PN gets
 * DM, so the multiplexer is opened again. */
static void test_reopen_after_device_closed_mux(void)
{
    reset_world();
    open_default();
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    bt_link_close(&S);
    H.mux_open = 0;
    bt_link_open(&S, k_svc, 2, S.channel, S.match, now);
    run(3000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK_EQ(H.mux_sabms, 2);
    CHECK_EQ(H.opens[BT_PSM_RFCOMM], 1);
}

/* Like the P40i: a multiplexer closed with DISC can't be reopened on the same L2CAP channel. The old
 * resident closed it on every exit, and every later open failed with "mux refused". */
static void test_device_refuses_new_mux(void)
{
    reset_world();
    open_default();
    run(3000);
    for (int i = 0; i < 3; i++) {
        bt_link_close(&S);
        CHECK_EQ(H.mux_was_closed, 0);
        bt_link_open(&S, k_svc, 2, S.channel, S.match, now);
        run(3000);
        CHECK_EQ(S.phase, HB_BT_OPEN);
    }
    CHECK_EQ(H.mux_sabms, 1);
}

/* The first SDP request on a new channel goes unanswered: ask again rather than time out. */
static void test_sdp_request_lost(void)
{
    reset_world();
    H.lose_sdp = 1;
    open_default();
    run(4000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK_EQ(H.sdp_requests, 2);
    /* never answered: still gives up, after the resends */
    reset_world();
    H.lose_sdp = 100;
    open_default();
    run(12000);
    CHECK_EQ(S.phase, HB_BT_FAILED);
    CHECK_EQ(S.err, HB_BT_ERR_SDP_TIMEOUT);
    CHECK_EQ(H.sdp_requests, 3);
}

static void test_firmware_not_ready(void)
{
    reset_world();
    H.open_delay = 0;                        /* the CCB says "open" immediately... */
    H.not_ready_writes = 6;                  /* ...but writes fail until the device accepts */
    open_default();
    run(5000);
    CHECK_EQ(S.phase, HB_BT_OPEN);
    CHECK(S.l2_not_ready >= 12);
    CHECK_EQ(H.bad_frames, 0);
}

int main(void)
{
    test_fcs_vectors();
    test_happy_path(0);
    test_happy_path(1);
    test_write_limits();
    test_rx_overflow();
    test_spp_fallback();
    test_no_service();
    test_dlc_refused();
    test_foreign_rfcomm();
    test_reopen_with_known_channel();
    test_close_and_reopen();
    test_reopen_while_device_drops_channel();
    test_reopen_after_device_closed_mux();
    test_device_refuses_new_mux();
    test_sdp_request_lost();
    test_firmware_not_ready();
    if (failures) { printf("%d check(s) failed\n", failures); return 1; }
    printf("test_bt_link: all passed\n");
    return 0;
}
