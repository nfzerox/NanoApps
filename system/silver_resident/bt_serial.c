/*
 * bt_serial.c — the resident's Bluetooth serial link (hb_bt.h): SDP + RFCOMM over the nano's L2CAP.
 *
 * The nano firmware (1.1.2, build 39A10023) has no RFCOMM client and no public L2CAP API, but its
 * Open Interface BLUEmagic stack can open an L2CAP channel to any PSM through the routine the AVRCP
 * profile uses. n7airpods (github.com/danfragoso/n7airpods, MIT) found that routine, the channel
 * table and the write path, and proved them on the device for Apple's AAP (PSM 0x1001):
 *
 *   l2cap_open  RAM 0x083d8a60  (sink, sink, sink, psm, bdaddr6, cfg24, &cid, ctx)
 *   writer      RAM 0x08415ac0  (0, cid, 0, bitstream, 0), bitstream via 0x08410556 / 0x0841057e
 *   CCB table   *(void **)0x080f2058 -> { u16 ?, u16 count, ccb *array }, 24 x 0x88 bytes:
 *               +0x00 state (2 = open), +0x02 cid, +0x04 psm, +0x2e peer BD_ADDR,
 *               +0x40 the 8-byte config the stack accepted, +0x80 cb1 (we use it to know our own)
 *
 * We open two channels to the device the nano plays to over A2DP: PSM 1 (SDP) to find the requested
 * service's RFCOMM channel, then PSM 3 (RFCOMM). bt_link.c does the protocol work; this file is the
 * glue and runs entirely on the UI task (the action hook, or an app's frame callback through
 * hb_bt_api_t.poll). The receive callbacks run on the Bluetooth task, so they only copy the payload
 * into a single-producer ring that the poll drains.
 *
 * Safety rules (n7airpods' list, which came from crashes):
 *   - Nothing here runs from a touch handler; apps call the API from their frame callback.
 *   - Every pointer the firmware keeps (callbacks, config, context) lives in this module's .bss.
 *   - Only open channels while an A2DP link to the device exists, and only when an app asks.
 *   - Never touch a channel we did not open (RFCOMM held by the firmware => fail, do not share).
 *
 * Tested on an iPod nano 7G with a Soundcore P40i (the OpenSCQ30 app uses this link).
 * SPDX-License-Identifier: MIT
 */
#include "hb_sdk.h"
#include "hb_shared.h"
#include "hb_bt.h"
#include "bt_link.h"
#include "bt_serial.h"

#define STATE_PTR_VAR 0x080f2058u
#define CCB_SIZE      0x88u
#define MAX_CCB       24u
#define AVDTP_PSM     0x0019u

#define A_L2C_OPEN    0x083d8a61u
#define A_BS_INIT     0x08410557u
#define A_BS_PUT      0x0841057fu
#define A_L2C_WRITE   0x08415ac1u

#define RAM_LO 0x08000000u
#define RAM_HI 0x0c000000u

static bt_link_t s_link;
static uint8_t s_bd[6];
static int s_have_bd;
static int s_in_poll;
static uint32_t s_last_api;             /* lease: last API call by an app */
static uint32_t s_sink_events, s_ring_drops;
static int32_t s_last_open_rc;
static uint8_t s_last_phase = 0xff;

/* The channel SDP found last, for the same device and services: reopening skips SDP. */
static uint8_t s_cache_bd[6];
static hb_bt_service_t s_cache_svc[HB_BT_MAX_SERVICES];
static unsigned s_cache_n;
static int s_cache_ch = -1, s_cache_match = -1;

/* Per-channel objects the firmware keeps pointers to. */
static uint8_t s_cfg_sdp[24] __attribute__((aligned(8)));
static uint8_t s_cfg_rfc[24] __attribute__((aligned(8)));
static uint8_t s_avdtp_cfg[8];
static uint8_t s_sinkbuf_sdp[1024] __attribute__((aligned(8)));
static uint8_t s_sinkbuf_rfc[1024] __attribute__((aligned(8)));

/* Bitstream descriptors for the writer, rotated in case the firmware references one after returning. */
#define BS_SLOTS 8u
static uint8_t s_bs[BS_SLOTS][64] __attribute__((aligned(8)));
static unsigned s_bs_slot;
/* Payload copies, rotated for the same reason (the session's own buffers are reused). */
static uint8_t s_txbuf[BS_SLOTS][704] __attribute__((aligned(8)));

/* ---- receive ring (Bluetooth task -> UI task) ---------------------------------------------- */
#define RING_SLOTS 12u
#define RING_DATA  700u
typedef struct { uint16_t psm; uint16_t len; uint8_t d[RING_DATA]; } ring_slot_t;
static ring_slot_t s_ring[RING_SLOTS];
static volatile uint32_t s_ring_w, s_ring_r;

static inline void dmb(void) { __asm__ volatile("dmb sy" : : : "memory"); }

static void ring_put(uint16_t psm, const uint8_t *p, unsigned n)
{
    uint32_t w = s_ring_w;
    if (w - s_ring_r >= RING_SLOTS || n > RING_DATA) { s_ring_drops++; return; }
    ring_slot_t *s = &s_ring[w % RING_SLOTS];
    for (unsigned i = 0; i < n; i++) s->d[i] = p[i];
    s->psm = psm;
    s->len = (uint16_t)n;
    dmb();
    s_ring_w = w + 1u;
}

/* The firmware calls the sink for several event kinds with different argument shapes; only
 * (cid, data, len, ...) with data a RAM pointer is a received payload. Nothing else is touched. */
static void *sink_common(uint16_t psm, void *a, void *b, void *c)
{
    uint32_t pb = (uint32_t)(uintptr_t)b;
    unsigned len = (unsigned)(uintptr_t)c;
    (void)a;
    s_sink_events++;
    if (pb >= RAM_LO && pb < RAM_HI && len >= 1u && len <= RING_DATA)
        ring_put(psm, (const uint8_t *)b, len);
    return psm == BT_PSM_SDP ? (void *)s_sinkbuf_sdp : (void *)s_sinkbuf_rfc;
}

__attribute__((used, noinline))
static void *sink_sdp(void *a, void *b, void *c, void *d) { (void)d; return sink_common(BT_PSM_SDP, a, b, c); }

__attribute__((used, noinline))
static void *sink_rfc(void *a, void *b, void *c, void *d) { (void)d; return sink_common(BT_PSM_RFCOMM, a, b, c); }

static uint32_t sink_addr(uint16_t psm)
{
    return ((uint32_t)(uintptr_t)(psm == BT_PSM_SDP ? (void *)&sink_sdp : (void *)&sink_rfc)) | 1u;
}

/* ---- the firmware's channel table ---------------------------------------------------------- */
static uint8_t *ccb_base(unsigned *n_out)
{
    uint8_t *st = *(uint8_t **)(uintptr_t)STATE_PTR_VAR;
    if (!st || (uint32_t)(uintptr_t)st < RAM_LO || (uint32_t)(uintptr_t)st >= RAM_HI) return 0;
    unsigned n = *(volatile uint16_t *)(st + 2);
    uint8_t *arr = *(uint8_t **)(st + 4);
    if (!arr || (uint32_t)(uintptr_t)arr < RAM_LO || (uint32_t)(uintptr_t)arr >= RAM_HI || n == 0 || n > MAX_CCB)
        return 0;
    *n_out = n;
    return arr;
}

static int bd_eq(const volatile uint8_t *a, const uint8_t *b)
{
    for (unsigned i = 0; i < 6; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static uint8_t *find_ours(uint16_t psm)
{
    unsigned n = 0;
    uint8_t *arr = ccb_base(&n);
    if (!arr) return 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t *c = arr + i * CCB_SIZE;
        if (c[0] != 2 || *(volatile uint16_t *)(c + 4) != psm) continue;
        if (*(volatile uint32_t *)(c + 0x80) != sink_addr(psm)) continue;
        if (s_have_bd && !bd_eq(c + 0x2e, s_bd)) continue;
        return c;
    }
    return 0;
}

static int foreign_open(uint16_t psm)
{
    unsigned n = 0;
    uint8_t *arr = ccb_base(&n);
    if (!arr) return 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t *c = arr + i * CCB_SIZE;
        if (c[0] != 2 || *(volatile uint16_t *)(c + 4) != psm) continue;
        if (*(volatile uint32_t *)(c + 0x80) == sink_addr(psm)) continue;
        if (s_have_bd && bd_eq(c + 0x2e, s_bd)) return 1;
    }
    return 0;
}

/* The live A2DP signalling channel: who the user is listening to, and a config the stack accepts. */
static uint8_t *find_avdtp(void)
{
    unsigned n = 0;
    uint8_t *arr = ccb_base(&n);
    if (!arr) return 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t *c = arr + i * CCB_SIZE;
        if (c[0] == 2 && *(volatile uint16_t *)(c + 4) == AVDTP_PSM) return c;
    }
    return 0;
}

/* ---- bt_l2_t ------------------------------------------------------------------------------ */
static int l2_open(void *ctx, uint16_t psm)
{
    (void)ctx;
    if (!s_have_bd) return -1;
    uint8_t *cfg = psm == BT_PSM_SDP ? s_cfg_sdp : s_cfg_rfc;
    /* l2cap_open validates cfg: [0] MTU (>= 0x80), [2] flush, [8] mode (0 or 3), and dereferences
     * +0x10 if non-null. Only the 8 bytes from a live channel go at the front; the rest stays zero. */
    for (unsigned i = 0; i < 24; i++) cfg[i] = 0;
    for (unsigned i = 0; i < 8; i++) cfg[i] = s_avdtp_cfg[i];
    void *sink = (void *)(uintptr_t)sink_addr(psm);
    uint16_t cid = 0;
    hb_trace_log("BTOPEN  ", psm, 0);
    int rc = ((int (*)(void *, void *, void *, int, void *, void *, void *, void *))A_L2C_OPEN)
             (sink, sink, sink, psm, s_bd, cfg, &cid, cfg);
    hb_trace_log("BTOPENR ", (uint32_t)rc, cid);
    s_last_open_rc = rc;
    return rc;
}

static int l2_state(void *ctx, uint16_t psm)
{
    (void)ctx;
    if (find_ours(psm)) return BT_CH_OPEN;
    if (psm == BT_PSM_RFCOMM && foreign_open(psm)) return BT_CH_FOREIGN;
    return BT_CH_NONE;
}

static int l2_write(void *ctx, uint16_t psm, const uint8_t *p, unsigned n)
{
    (void)ctx;
    uint8_t *c = find_ours(psm);
    if (!c || n > sizeof s_txbuf[0]) return -1;
    unsigned cid = *(volatile uint16_t *)(c + 2);
    unsigned slot = s_bs_slot;
    s_bs_slot = (s_bs_slot + 1u) % BS_SLOTS;
    uint8_t *bs = s_bs[slot], *buf = s_txbuf[slot];
    for (unsigned i = 0; i < sizeof s_bs[0]; i++) bs[i] = 0;
    for (unsigned i = 0; i < n; i++) buf[i] = p[i];
    if (((int (*)(void *, unsigned))A_BS_INIT)(bs, 2) != 0) return -2;
    int rc = ((int (*)(void *, const void *, int, unsigned))A_BS_PUT)(bs, buf, (int)n, 2);
    if (rc != 0) return rc;
    return ((int (*)(int, unsigned, unsigned, void *, int))A_L2C_WRITE)(0, cid, 0, bs, 0);
}

/* ---- the API -------------------------------------------------------------------------------- */
static void trace_phase(void);

/* Every API call renews the lease, but first ends a link whose lease ran out: the app that opened
 * it exited, and nothing may have polled since (the dispatch hook doesn't run while the nano sits
 * on the home screen or sleeps). Without this the next app would inherit that link, however old. */
static void touch(void)
{
    uint32_t now = hb_time_uptime_ms();
    if (s_link.phase != HB_BT_IDLE && (uint32_t)(now - s_last_api) >= HB_BT_LEASE_MS) {
        hb_trace_log("BTLEASE ", s_link.phase, now - s_last_api);
        bt_link_close(&s_link);
        trace_phase();
    }
    s_last_api = now;
}

static int same_services(const hb_bt_service_t *a, unsigned na, const hb_bt_service_t *b, unsigned nb)
{
    if (na != nb) return 0;
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (unsigned i = 0; i < na * (unsigned)sizeof *a; i++) if (x[i] != y[i]) return 0;
    return 1;
}

static void trace_phase(void)
{
    if (s_link.phase == s_last_phase) return;
    s_last_phase = s_link.phase;
    hb_trace_log("BTPH    ", s_link.phase, ((uint32_t)s_link.err << 16) | ((uint32_t)s_link.detail & 0xffffu));
}

static void forget_device(uint32_t now)
{
    if (s_link.phase != HB_BT_IDLE && s_link.phase != HB_BT_FAILED)
        bt_link_fail(&s_link, HB_BT_ERR_NO_DEVICE, 0, now);
    s_have_bd = 0;
    s_ring_r = s_ring_w;              /* drop anything still queued from the old device */
}

static void upkeep(void);

static void api_poll(void) { touch(); upkeep(); }

static int api_open(const hb_bt_service_t *svc, int count)
{
    touch();
    if (!svc || count < 1 || count > HB_BT_MAX_SERVICES) return HB_BT_E_ARG;
    upkeep();                         /* learn the current device first */
    if (!s_have_bd) return HB_BT_E_NO_DEVICE;
    if (s_link.phase != HB_BT_IDLE && s_link.phase != HB_BT_FAILED) {
        if (same_services(svc, (unsigned)count, s_link.svc, s_link.n_svc)) return 0;
        bt_link_close(&s_link);
    }
    int ch = -1, match = -1;
    if (s_cache_ch > 0 && bd_eq(s_cache_bd, s_bd) && same_services(svc, (unsigned)count, s_cache_svc, s_cache_n)) {
        ch = s_cache_ch;
        match = s_cache_match;
    }
    hb_trace_log("BTOPENQ ", (uint32_t)count, (uint32_t)ch);
    bt_link_open(&s_link, svc, (unsigned)count, ch, match, hb_time_uptime_ms());
    trace_phase();
    return 0;
}

static void api_close(void)
{
    touch();
    hb_trace_log("BTCLOSE ", s_link.phase, 0);
    bt_link_close(&s_link);
    trace_phase();
}

static void api_status(hb_bt_status_t *st)
{
    touch();
    if (!st || st->size < sizeof *st) return;
    st->phase = s_link.phase;
    st->err = s_link.err;
    st->device = (uint8_t)s_have_bd;
    st->channel = (int8_t)s_link.channel;
    st->match = (int8_t)s_link.match;
    for (unsigned i = 0; i < 6; i++) st->bd[i] = s_have_bd ? s_bd[i] : 0;
    st->detail = s_link.detail;
    st->rx_bytes = s_link.rx_bytes;
    st->tx_bytes = s_link.tx_bytes;
    st->rx_dropped = s_link.rx_dropped + s_ring_drops;
    st->tx_queued = bt_link_queued(&s_link);
}

static int api_write(const void *p, unsigned n)
{
    touch();
    return bt_link_write(&s_link, (const uint8_t *)p, n);
}

static int api_read(void *p, unsigned cap)
{
    touch();
    return (int)bt_link_read(&s_link, (uint8_t *)p, cap);
}

static const hb_bt_api_t s_api = {
    HB_BT_API_MAGIC, HB_BT_API_VERSION, sizeof(hb_bt_api_t),
    api_poll, api_open, api_close, api_status, api_write, api_read,
};

const hb_bt_api_t *bt_serial_api(void) { return &s_api; }

/* ---- upkeep --------------------------------------------------------------------------------- */
/* From the dispatch hook: nothing at all unless a link is in progress or open, so an idle
 * resident never reads the firmware's tables or the timer. */
void bt_serial_poll(void)
{
    if (s_link.phase == HB_BT_IDLE || s_link.phase == HB_BT_FAILED) return;
    upkeep();
}

static void upkeep(void)
{
    if (s_in_poll) return;
    s_in_poll = 1;
    uint32_t now = hb_time_uptime_ms();

    /* 1. which device, if any */
    uint8_t *av = find_avdtp();
    if (!av) {
        if (s_have_bd) forget_device(now);
    } else {
        const volatile uint8_t *bd = av + 0x2e;
        if (s_have_bd && !bd_eq(bd, s_bd)) forget_device(now);
        if (!s_have_bd) {
            for (unsigned i = 0; i < 6; i++) s_bd[i] = bd[i];
            s_have_bd = 1;
        }
        for (unsigned i = 0; i < 8; i++) s_avdtp_cfg[i] = av[0x40 + i];
    }

    /* 2. deliver what arrived */
    while (s_ring_r != s_ring_w) {
        dmb();
        ring_slot_t *sl = &s_ring[s_ring_r % RING_SLOTS];
        if (s_have_bd) bt_link_rx(&s_link, sl->psm, sl->d, sl->len, now);
        s_ring_r++;
    }

    /* 3. the app that opened the link is gone: close it */
    if (s_link.phase != HB_BT_IDLE && (uint32_t)(now - s_last_api) >= HB_BT_LEASE_MS) {
        hb_trace_log("BTLEASE ", s_link.phase, 0);
        bt_link_close(&s_link);
    }

    /* 4. run the protocol */
    bt_link_poll(&s_link, now);
    if (s_link.channel > 0 && s_have_bd &&
        (s_link.phase == HB_BT_RFC_OPEN || s_link.phase == HB_BT_RFC_SETUP || s_link.phase == HB_BT_OPEN)) {
        for (unsigned i = 0; i < 6; i++) s_cache_bd[i] = s_bd[i];
        for (unsigned i = 0; i < s_link.n_svc; i++) s_cache_svc[i] = s_link.svc[i];
        s_cache_n = s_link.n_svc;
        s_cache_ch = s_link.channel;
        s_cache_match = s_link.match;
    }
    trace_phase();
    s_in_poll = 0;
}

void bt_serial_init(void)
{
    static const bt_l2_t l2 = { l2_open, l2_state, l2_write, 0 };
    bt_link_init(&s_link, &l2);
}
