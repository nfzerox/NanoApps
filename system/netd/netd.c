/*
 * netd.c — Bluetooth PAN (BNEP PANU) network daemon for iPod nano 7G.
 *
 * Threads:
 *   - Bluetooth stack thread: delivers L2CAP callbacks (connect/disconnect/
 *     receive/write-complete) with the stack lock held. Callbacks only copy data,
 *     update state under s_lock and signal the manager; they never block.
 *   - netd manager thread: connection state machine, reconnect backoff, BNEP
 *     setup, the single-write-in-flight TX pump and stall/BT-off detection.
 *   - lwIP tcpip thread: IP, TCP, UDP, DHCP, DNS.
 *   - Callers of the API (the app's UI task).
 *
 * Lock order: the Bluetooth stack lock may be held when s_lock is taken (in
 * callbacks); therefore never call an fw_l2cap_* function while holding s_lock.
 */
#include "lwip/opt.h"
#include "lwip/tcpip.h"
#include "lwip/api.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/pbuf.h"
#include "netif/ethernet.h"

#include "hb_net.h"
#include "fw.h"
#include "bnep.h"
#include "netd_log.h"
#include "netd_tls.h"

void netd_rand_seed(u32_t seed);

/* ---- ABI checks: hb_net.h mirrors lwIP's socket values -------------------- */

_Static_assert(HB_AF_INET == AF_INET, "AF_INET");
_Static_assert(HB_SOCK_STREAM == SOCK_STREAM && HB_SOCK_DGRAM == SOCK_DGRAM, "SOCK_*");
_Static_assert(HB_IPPROTO_TCP == IPPROTO_TCP && HB_IPPROTO_UDP == IPPROTO_UDP, "IPPROTO_*");
_Static_assert(HB_SOL_SOCKET == SOL_SOCKET, "SOL_SOCKET");
_Static_assert(HB_SO_REUSEADDR == SO_REUSEADDR && HB_SO_KEEPALIVE == SO_KEEPALIVE, "SO_*");
_Static_assert(HB_SO_SNDTIMEO == SO_SNDTIMEO && HB_SO_RCVTIMEO == SO_RCVTIMEO, "SO_*TIMEO");
_Static_assert(HB_SO_ERROR == SO_ERROR && HB_TCP_NODELAY == TCP_NODELAY, "SO_ERROR");
_Static_assert(HB_MSG_PEEK == MSG_PEEK && HB_MSG_DONTWAIT == MSG_DONTWAIT, "MSG_*");
_Static_assert(HB_SHUT_RD == SHUT_RD && HB_SHUT_WR == SHUT_WR && HB_SHUT_RDWR == SHUT_RDWR, "SHUT");
_Static_assert(HB_POLLIN == POLLIN && HB_POLLOUT == POLLOUT && HB_POLLERR == POLLERR, "POLL");
_Static_assert(HB_POLLNVAL == POLLNVAL && HB_POLLHUP == POLLHUP, "POLL");
_Static_assert(HB_EAGAIN == EAGAIN && HB_ENOMEM == ENOMEM && HB_EINVAL == EINVAL, "errno");
_Static_assert(HB_EBADF == EBADF && HB_EINPROGRESS == EINPROGRESS, "errno");
_Static_assert(HB_EALREADY == EALREADY && HB_EISCONN == EISCONN, "errno");
_Static_assert(HB_ENOTCONN == ENOTCONN && HB_ECONNREFUSED == ECONNREFUSED, "errno");
_Static_assert(HB_ECONNRESET == ECONNRESET && HB_ECONNABORTED == ECONNABORTED, "errno");
_Static_assert(HB_ETIMEDOUT == ETIMEDOUT && HB_EHOSTUNREACH == EHOSTUNREACH, "errno");
_Static_assert(HB_ENETDOWN == ENETDOWN && HB_ENOTSUP == EOPNOTSUPP, "errno");
_Static_assert(HB_ENOENT == ENOENT, "errno");
_Static_assert(sizeof(hb_sockaddr_in_t) == sizeof(struct sockaddr_in), "sockaddr_in");
_Static_assert(sizeof(hb_timeval_t) == sizeof(struct timeval), "timeval");
_Static_assert(sizeof(hb_pollfd_t) == sizeof(struct pollfd), "pollfd");

/* ---- Tunables -------------------------------------------------------------- */

#define NETD_PRIO                 0x3a
#define NETD_L2CAP_IN_MTU         BNEP_MIN_MTU
#define NETD_CONNECT_TIMEOUT_MS   40000u
#define NETD_SETUP_RETRY_MS       3000u
#define NETD_SETUP_ATTEMPTS       3u
#define NETD_DHCP_TIMEOUT_MS      60000u
#define NETD_TX_STALL_MS          8000u
#define NETD_BACKOFF_MIN_MS       2000u
#define NETD_BACKOFF_MAX_MS       60000u
/* A phone that has not answered for a while is most likely not in range (or its
 * hotspot is off). After this many failed attempts in a row, retry only every few
 * minutes instead of every minute: each attempt wakes the Bluetooth stack and holds
 * the manager thread for up to the connect timeout. */
#define NETD_FAIL_STREAK_SLOW     6u
#define NETD_BACKOFF_SLOW_MS      300000u
#define NETD_TICK_MS              200u
#define NETD_TXQ                  16u
#define NETD_FRAME_MAX            1600u
#define NETD_PKT_MAX              (NETD_FRAME_MAX + 16u)
#define NETD_LOG_ENTRIES          48u

/* ---- State ----------------------------------------------------------------- */

typedef struct {
    uint16_t len;
    uint8_t  data[NETD_PKT_MAX];
} netd_txslot_t;

static const hb_netd_host_t *s_host;
static int        s_verified;
static fw_mutex_t s_lock;
static fw_cond_t  s_cond;
static fw_thread_t s_thread;
static int        s_thread_started;
static int        s_lwip_started;

/* Everything below is protected by s_lock. */
static volatile uint32_t s_state = HB_NET_OFF;
static int        s_enabled;             /* user wants a connection           */
static uint8_t    s_phone[6];
static uint8_t    s_local[6];
static uint16_t   s_cid;                 /* current channel, 0 = none         */
static int        s_l2cap_open;          /* connect confirmed                 */
static int        s_link_lost;           /* disconnect indication received    */
static uint32_t   s_cfm_result;
static int        s_cfm_seen;
static uint16_t   s_out_mtu;
static int        s_setup_rsp_seen;
static uint32_t   s_setup_sent_at;
static uint16_t   s_setup_rsp;
static int        s_bnep_up;
static uint32_t   s_state_since;
static uint32_t   s_retry_at;
static uint32_t   s_backoff;
static uint32_t   s_attempts;
static uint32_t   s_fail_streak;     /* failed attempts since the link was last up */
static uint32_t   s_last_error;
static uint32_t   s_last_status;
static uint32_t   s_up_since;

static netd_txslot_t s_txq[NETD_TXQ];
static uint32_t   s_tx_head, s_tx_count;
static int        s_tx_inflight;
static uint32_t   s_tx_inflight_since;
static uint32_t   s_rx_frames, s_tx_frames, s_rx_dropped, s_tx_dropped;

static hb_net_log_entry_t s_log[NETD_LOG_ENTRIES];
static uint32_t   s_log_next, s_log_count;
static fw_mutex_t s_log_lock;

static struct netif s_netif;
static volatile int s_fatal;

/* RX scratch: only the Bluetooth stack thread uses it. */
static uint8_t    s_rx_frame[NETD_FRAME_MAX];
/* TX scratch: only the tcpip thread uses these. */
static uint8_t    s_tx_frame[NETD_FRAME_MAX];
static uint8_t    s_tx_pkt[NETD_PKT_MAX];

static fw_l2cap_params_t s_params;

/* ---- Logging --------------------------------------------------------------- */

void netd_log(const char *tag, uint32_t a, uint32_t b)
{
    if (s_host && s_host->trace)
        s_host->trace(tag, a, b);
    fw_mutex_lock(&s_log_lock);
    hb_net_log_entry_t *e = &s_log[s_log_next];
    e->ms = fw_now_ms();
    unsigned i = 0;
    for (; i < sizeof e->tag - 1 && tag[i]; i++)
        e->tag[i] = tag[i];
    for (; i < sizeof e->tag; i++)
        e->tag[i] = 0;
    e->a = a;
    e->b = b;
    s_log_next = (s_log_next + 1) % NETD_LOG_ENTRIES;
    if (s_log_count < NETD_LOG_ENTRIES)
        s_log_count++;
    fw_mutex_unlock(&s_log_lock);
}

void netd_assert_failed(const char *msg, int line, const char *file)
{
    (void)msg;
    (void)file;
    s_fatal = 1;
    NETD_LOG("ASSERT", (uint32_t)line, 0);
    /* lwIP state is no longer trustworthy: park this thread forever. The rest
     * of the OS keeps running; get_status() reports the link as down. */
    for (;;)
        fw_sleep_ms(60000);
}

/* ---- Small helpers --------------------------------------------------------- */

static void mcopy(void *d, const void *s, uint32_t n)
{
    uint8_t *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    while (n--)
        *dd++ = *ss++;
}

static void mzero(void *d, uint32_t n)
{
    uint8_t *dd = (uint8_t *)d;
    while (n--)
        *dd++ = 0;
}

static void set_state_locked(uint32_t st)
{
    if (s_state != st) {
        s_state = st;
        s_state_since = fw_now_ms();
        NETD_LOG("STATE", st, s_cid);
    }
}

/* Queue one BNEP packet for transmission. Returns 0 when dropped. */
static int txq_push(const uint8_t *pkt, uint32_t len, int signal)
{
    int ok = 0;
    fw_mutex_lock(&s_lock);
    if (len <= NETD_PKT_MAX && s_tx_count < NETD_TXQ && s_cid != 0) {
        netd_txslot_t *slot = &s_txq[(s_tx_head + s_tx_count) % NETD_TXQ];
        mcopy(slot->data, pkt, len);
        slot->len = (uint16_t)len;
        s_tx_count++;
        ok = 1;
        if (signal)
            fw_cond_signal(&s_cond);
    } else {
        s_tx_dropped++;
    }
    fw_mutex_unlock(&s_lock);
    return ok;
}

static void txq_clear_locked(void)
{
    s_tx_head = 0;
    s_tx_count = 0;
    s_tx_inflight = 0;
}

/* ---- Bluetooth callbacks (stack thread, stack lock held) -------------------- */

static void on_connect_cfm(uint32_t cid, uint32_t a1, uint32_t a2, uint32_t result)
{
    NETD_LOG("L2CFM", (cid & 0xffffu) | (result << 16), (a1 & 0xffffu) | (a2 << 16));
    fw_mutex_lock(&s_lock);
    /* Callbacks are per channel and netd opens one channel at a time, so this
     * confirm is ours even if the argument order differs from BLUEmagic's. */
    if (s_cid != 0) {
        s_cfm_seen = 1;
        s_cfm_result = result;
        /* (cid, our in-MTU, peer's MTU, result): the peer's MTU bounds our writes. */
        uint16_t peer = (uint16_t)a2;
        s_out_mtu = (peer >= 48 && peer <= 4096) ? peer : (uint16_t)a1;
        if (result == 0)
            s_l2cap_open = 1;
        fw_cond_signal(&s_cond);
    }
    fw_mutex_unlock(&s_lock);
}

static void on_disconnect_ind(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    (void)a3;
    NETD_LOG("L2DISC", a0, (a1 & 0xffffu) | (a2 << 16));
    fw_mutex_lock(&s_lock);
    /* Per-channel callback: with one channel open it is always ours. */
    if (s_cid != 0) {
        s_link_lost = 1;
        fw_cond_signal(&s_cond);
    }
    fw_mutex_unlock(&s_lock);
}

static void on_write_cfm(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    fw_mutex_lock(&s_lock);
    if (s_tx_inflight) {
        s_tx_inflight = 0;
        s_tx_head = (s_tx_head + 1) % NETD_TXQ;
        s_tx_count--;
        s_tx_frames++;
        fw_cond_signal(&s_cond);
    }
    fw_mutex_unlock(&s_lock);
    /* Record the raw argument layout a few times to confirm it on hardware. */
    static uint32_t logged;
    if (logged < 3) {
        logged++;
        NETD_LOG("WRCFM", a0, (a1 & 0xffffu) | (a3 << 16));
        (void)a2;
    }
}

static void on_recv(uint32_t cid, uint8_t *buf, uint32_t len)
{
    uint16_t our_cid;
    int up;
    uint8_t local[6], remote[6];
    fw_mutex_lock(&s_lock);
    our_cid = s_cid;
    up = s_bnep_up;
    mcopy(local, s_local, 6);
    mcopy(remote, s_phone, 6);
    fw_mutex_unlock(&s_lock);

    if ((uint16_t)cid != our_cid || our_cid == 0 || !buf || len == 0 || len > 4096) {
        NETD_LOG("RXBAD", cid, len);
        return;
    }
    size_t flen = 0;
    bnep_ctrl_t ctrl;
    bnep_rx_kind_t kind = bnep_parse(buf, len, local, remote, s_rx_frame, sizeof s_rx_frame,
                                     &flen, &ctrl);
    if (kind == BNEP_RX_CONTROL) {
        if (ctrl.type == BNEP_CTRL_SETUP_RSP) {
            fw_mutex_lock(&s_lock);
            s_setup_rsp_seen = 1;
            s_setup_rsp = ctrl.value;
            fw_cond_signal(&s_cond);
            fw_mutex_unlock(&s_lock);
        } else {
            NETD_LOG("BNCTRL", ctrl.type, ctrl.value);
        }
        if (ctrl.reply_len)
            txq_push(ctrl.reply, ctrl.reply_len, 1);
        return;
    }
    if (kind != BNEP_RX_FRAME || !up) {
        fw_mutex_lock(&s_lock);
        s_rx_dropped++;
        fw_mutex_unlock(&s_lock);
        return;
    }
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)flen, PBUF_POOL);
    if (!p || pbuf_take(p, s_rx_frame, (u16_t)flen) != ERR_OK ||
        s_netif.input(p, &s_netif) != ERR_OK) {
        if (p)
            pbuf_free(p);
        fw_mutex_lock(&s_lock);
        s_rx_dropped++;
        fw_mutex_unlock(&s_lock);
        return;
    }
    fw_mutex_lock(&s_lock);
    s_rx_frames++;
    fw_mutex_unlock(&s_lock);
}

/* ---- lwIP network interface (tcpip thread) ---------------------------------- */

static err_t netif_linkoutput(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    uint8_t local[6], remote[6];
    int up;
    fw_mutex_lock(&s_lock);
    up = s_bnep_up;
    mcopy(local, s_local, 6);
    mcopy(remote, s_phone, 6);
    fw_mutex_unlock(&s_lock);
    if (!up || p->tot_len > sizeof s_tx_frame) {
        fw_mutex_lock(&s_lock);
        s_tx_dropped++;
        fw_mutex_unlock(&s_lock);
        return ERR_OK;      /* dropped; TCP retransmits */
    }
    u16_t flen = pbuf_copy_partial(p, s_tx_frame, p->tot_len, 0);
    size_t plen = bnep_encode_frame(s_tx_frame, flen, local, remote, s_tx_pkt, sizeof s_tx_pkt);
    if (plen == 0) {
        fw_mutex_lock(&s_lock);
        s_tx_dropped++;
        fw_mutex_unlock(&s_lock);
        return ERR_OK;
    }
    txq_push(s_tx_pkt, (uint32_t)plen, 1);
    return ERR_OK;
}

static err_t netif_init_cb(struct netif *netif)
{
    netif->name[0] = 'b';
    netif->name[1] = 't';
    netif->hwaddr_len = ETH_HWADDR_LEN;
    mcopy(netif->hwaddr, s_local, 6);
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    netif->output = etharp_output;
    netif->linkoutput = netif_linkoutput;
#if LWIP_NETIF_HOSTNAME
    netif->hostname = "ipod-nano";
#endif
    return ERR_OK;
}

static void tcpip_link_up(void *arg)
{
    uint32_t mtu = (uint32_t)(uintptr_t)arg;
    s_netif.mtu = (u16_t)mtu;
    netif_set_up(&s_netif);
    netif_set_link_up(&s_netif);
    dhcp_start(&s_netif);
}

/* Runs on the lwIP thread when unloading; never returns. */
extern void netd_sys_tcpip_exit(void);
extern int  netd_sys_tcpip_done(void);
extern int  netd_sys_shutdown(void);

static void tcpip_quit_cb(void *arg)
{
    (void)arg;
    UNLOCK_TCPIP_CORE();     /* the lwIP thread holds the core lock while it runs callbacks */
    netd_sys_tcpip_exit();
}

static void tcpip_link_down(void *arg)
{
    (void)arg;
    dhcp_release_and_stop(&s_netif);
    netif_set_link_down(&s_netif);
    netif_set_down(&s_netif);
}

static fw_cond_t s_init_cond;
static volatile int s_init_done;

static void tcpip_init_done(void *arg)
{
    (void)arg;
    ip4_addr_t zero;
    ip4_addr_set_zero(&zero);
    netif_add(&s_netif, &zero, &zero, &zero, NULL, netif_init_cb, tcpip_input);
    netif_set_default(&s_netif);
    fw_mutex_lock(&s_lock);
    s_init_done = 1;
    fw_cond_signal(&s_init_cond);
    fw_mutex_unlock(&s_lock);
}

static int lwip_start(void)
{
    if (s_lwip_started)
        return 1;
    fw_cond_init(&s_init_cond);
    tcpip_init(tcpip_init_done, NULL);
    fw_mutex_lock(&s_lock);
    uint32_t t0 = fw_now_ms();
    while (!s_init_done && fw_now_ms() - t0 < 5000)
        fw_cond_wait_ms(&s_init_cond, &s_lock, 500);
    int ok = s_init_done;
    fw_mutex_unlock(&s_lock);
    if (!ok) {
        NETD_LOG("LWIPFAIL", 0, 0);
        return 0;
    }
    s_lwip_started = 1;
    return 1;
}

static int dhcp_has_address(void)
{
    return dhcp_supplied_address(&s_netif) != 0;
}

/* ---- Manager thread ---------------------------------------------------------- */

/* Tear down the current channel (if any) and schedule a retry. */
static void link_fail(uint32_t reason, uint32_t status)
{
    uint16_t cid;
    int was_up;
    fw_mutex_lock(&s_lock);
    cid = s_cid;
    was_up = s_bnep_up;
    s_cid = 0;
    s_l2cap_open = 0;
    s_link_lost = 0;
    s_cfm_seen = 0;
    s_setup_rsp_seen = 0;
    s_bnep_up = 0;
    txq_clear_locked();
    s_last_error = reason;
    s_last_status = status;
    if (s_backoff < NETD_BACKOFF_MIN_MS)
        s_backoff = NETD_BACKOFF_MIN_MS;
    s_retry_at = fw_now_ms() + s_backoff;
    s_fail_streak++;
    if (s_fail_streak >= NETD_FAIL_STREAK_SLOW)
        s_backoff = NETD_BACKOFF_SLOW_MS;
    else
        s_backoff = s_backoff * 2 > NETD_BACKOFF_MAX_MS ? NETD_BACKOFF_MAX_MS : s_backoff * 2;
    set_state_locked(s_enabled ? HB_NET_RETRY : HB_NET_OFF);
    fw_mutex_unlock(&s_lock);

    NETD_LOG("FAIL", reason, status);
    if (was_up)
        tcpip_callback(tcpip_link_down, NULL);
    if (cid != 0 && reason != HB_NET_FAIL_LINK_LOST && reason != HB_NET_FAIL_BT_OFF)
        fw_l2cap_disconnect(cid);
}

static void start_connect(void)
{
    uint8_t phone[6];
    fw_mutex_lock(&s_lock);
    mcopy(phone, s_phone, 6);
    s_attempts++;
    s_cfm_seen = 0;
    s_l2cap_open = 0;
    s_link_lost = 0;
    s_setup_rsp_seen = 0;
    set_state_locked(HB_NET_CONNECTING);
    fw_mutex_unlock(&s_lock);

    uint8_t local[6];
    if (fw_local_bdaddr(local) == 0) {
        fw_mutex_lock(&s_lock);
        mcopy(s_local, local, 6);
        fw_mutex_unlock(&s_lock);
    }

    mzero(&s_params, sizeof s_params);
    s_params.in_mtu = NETD_L2CAP_IN_MTU;
    s_params.flush_timeout = 0xffff;

    /* The stack may call back before Connect returns, so publish the CID the
     * callbacks check under the stack lock: hold it across the call. */
    uint16_t cid = 0;
    uint32_t r;
    if (!fw_stack_enter()) {
        r = FW_ERR_STACK_DOWN;
    } else {
        fw_mutex_lock(&s_lock);
        s_cid = 0xffff;   /* placeholder until Connect writes the real CID */
        fw_mutex_unlock(&s_lock);
        r = fw_l2cap_connect(on_connect_cfm, on_disconnect_ind, on_recv, BNEP_PSM, phone,
                             &s_params, &cid, fw_policy_for(BNEP_UUID_PANU));
        fw_mutex_lock(&s_lock);
        s_cid = (r == FW_OK) ? cid : 0;
        fw_mutex_unlock(&s_lock);
        fw_stack_unlock();
    }
    NETD_LOG("CONNECT", r, cid);
    if (r != FW_OK)
        link_fail(r == FW_ERR_STACK_DOWN ? HB_NET_FAIL_BT_OFF : HB_NET_FAIL_CONNECT, r);
}

static void send_setup_request(void)
{
    uint8_t req[8];
    size_t n = bnep_encode_setup_req(req, sizeof req);
    s_setup_sent_at = fw_now_ms();
    txq_push(req, (uint32_t)n, 0);
}

/* Write the head of the TX queue if nothing is in flight. */
static void tx_pump(void)
{
    const uint8_t *data;
    uint16_t len, cid;
    fw_mutex_lock(&s_lock);
    if (s_tx_inflight || s_tx_count == 0 || s_cid == 0 || !s_l2cap_open) {
        fw_mutex_unlock(&s_lock);
        return;
    }
    netd_txslot_t *slot = &s_txq[s_tx_head];
    data = slot->data;
    len = slot->len;
    cid = s_cid;
    s_tx_inflight = 1;
    s_tx_inflight_since = fw_now_ms();
    fw_mutex_unlock(&s_lock);

    /* The slot stays queued until on_write_cfm: the stack may reference it. */
    uint32_t r = fw_l2cap_write(on_write_cfm, cid, data, len);
    if (r == FW_OK)
        return;

    fw_mutex_lock(&s_lock);
    if (s_tx_inflight && s_cid == cid) {
        s_tx_inflight = 0;
        if (r != FW_ERR_WRITE_PENDING) {
            s_tx_head = (s_tx_head + 1) % NETD_TXQ;
            s_tx_count--;
            s_tx_dropped++;
        }
    }
    fw_mutex_unlock(&s_lock);
    if (r == FW_ERR_STACK_DOWN)
        link_fail(HB_NET_FAIL_BT_OFF, r);
    else if (r == FW_ERR_BAD_CID || r == FW_ERR_BAD_STATE)
        link_fail(HB_NET_FAIL_LINK_LOST, r);
    else if (r != FW_ERR_WRITE_PENDING)
        NETD_LOG("TXERR", r, len);
}

static void manager_step(void)
{
    uint32_t now = fw_now_ms();
    uint32_t state, since;
    int enabled, lost, cfm_seen, open, rsp_seen, inflight;
    uint32_t cfm_result, inflight_since;
    uint16_t rsp, out_mtu;

    fw_mutex_lock(&s_lock);
    state = s_state;
    since = s_state_since;
    enabled = s_enabled;
    lost = s_link_lost;
    cfm_seen = s_cfm_seen;
    cfm_result = s_cfm_result;
    open = s_l2cap_open;
    rsp_seen = s_setup_rsp_seen;
    rsp = s_setup_rsp;
    out_mtu = s_out_mtu;
    inflight = s_tx_inflight;
    inflight_since = s_tx_inflight_since;
    fw_mutex_unlock(&s_lock);

    if (!enabled) {
        if (state != HB_NET_OFF)
            link_fail(HB_NET_FAIL_NONE, 0);   /* disconnects any open channel */
        fw_mutex_lock(&s_lock);
        set_state_locked(HB_NET_OFF);
        s_backoff = 0;
        s_fail_streak = 0;
        fw_mutex_unlock(&s_lock);
        return;
    }

    int busy = state == HB_NET_CONNECTING || state == HB_NET_SETUP ||
               state == HB_NET_DHCP || state == HB_NET_UP;
    if (busy && !fw_stack_running()) {
        link_fail(HB_NET_FAIL_BT_OFF, 0);
        return;
    }
    if (busy && lost) {
        link_fail(HB_NET_FAIL_LINK_LOST, 0);
        return;
    }
    if (busy && inflight && now - inflight_since > NETD_TX_STALL_MS) {
        link_fail(HB_NET_FAIL_TX_STALL, now - inflight_since);
        return;
    }

    switch (state) {
    case HB_NET_OFF:
    case HB_NET_RETRY:
    case HB_NET_WAIT_BT:
        if (!fw_stack_running()) {
            fw_mutex_lock(&s_lock);
            set_state_locked(HB_NET_WAIT_BT);
            fw_mutex_unlock(&s_lock);
            return;
        }
        if (state == HB_NET_RETRY && (int32_t)(now - s_retry_at) < 0)
            return;
        start_connect();
        return;

    case HB_NET_CONNECTING:
        if (cfm_seen && cfm_result != 0) {
            link_fail(HB_NET_FAIL_CONNECT, cfm_result);
        } else if (open) {
            NETD_LOG("L2OPEN", out_mtu, 0);
            fw_mutex_lock(&s_lock);
            set_state_locked(HB_NET_SETUP);
            fw_mutex_unlock(&s_lock);
            send_setup_request();
        } else if (now - since > NETD_CONNECT_TIMEOUT_MS) {
            link_fail(HB_NET_FAIL_TIMEOUT, 0);
        }
        return;

    case HB_NET_SETUP: {
        if (rsp_seen) {
            if (rsp != BNEP_SETUP_SUCCESS) {
                link_fail(HB_NET_FAIL_SETUP, rsp);
                return;
            }
            uint32_t mtu = out_mtu > 15 ? out_mtu - 15u : 1500u;
            if (mtu > 1500)
                mtu = 1500;
            if (mtu < 576)
                mtu = 576;
            fw_mutex_lock(&s_lock);
            s_bnep_up = 1;
            set_state_locked(HB_NET_DHCP);
            fw_mutex_unlock(&s_lock);
            NETD_LOG("BNEPUP", mtu, 0);
            tcpip_callback(tcpip_link_up, (void *)(uintptr_t)mtu);
            return;
        }
        if (now - since > NETD_SETUP_RETRY_MS * NETD_SETUP_ATTEMPTS)
            link_fail(HB_NET_FAIL_SETUP, 0xffff);
        else if (now - s_setup_sent_at >= NETD_SETUP_RETRY_MS)
            send_setup_request();     /* the spec allows retransmission */
        return;
    }

    case HB_NET_DHCP:
        if (dhcp_has_address()) {
            fw_mutex_lock(&s_lock);
            s_up_since = now;
            s_backoff = 0;
            s_fail_streak = 0;
            s_last_error = HB_NET_FAIL_NONE;
            set_state_locked(HB_NET_UP);
            fw_mutex_unlock(&s_lock);
            NETD_LOG("IPUP", ip4_addr_get_u32(netif_ip4_addr(&s_netif)), 0);
        } else if (now - since > NETD_DHCP_TIMEOUT_MS) {
            link_fail(HB_NET_FAIL_DHCP, 0);
        }
        return;

    case HB_NET_UP:
        if (!dhcp_has_address()) {
            fw_mutex_lock(&s_lock);
            set_state_locked(HB_NET_DHCP);
            fw_mutex_unlock(&s_lock);
        }
        return;

    default:
        return;
    }
}

static volatile int s_quit;        /* unloading: the manager thread leaves its loop */
static volatile int s_mgr_done;

static void *manager_thread(void *arg)
{
    (void)arg;
    NETD_LOG("MGRSTART", 0, 0);
    for (;;) {
        fw_mutex_lock(&s_lock);
        if (!s_fatal && s_tx_count == 0 && !s_quit)
            fw_cond_wait_ms(&s_cond, &s_lock, NETD_TICK_MS);
        fw_mutex_unlock(&s_lock);
        if (s_quit)
            break;
        if (s_fatal) {
            fw_sleep_ms(1000);
            continue;
        }
        manager_step();
        tx_pump();
        /* If writes keep completing, give the stack a moment before the next. */
        fw_mutex_lock(&s_lock);
        int more = s_tx_count != 0 && s_tx_inflight;
        if (more)
            fw_cond_wait_ms(&s_cond, &s_lock, 20);
        fw_mutex_unlock(&s_lock);
    }
    /* Detach first so the OS reaps this thread, then say we are done: from here on only
     * the return into the OS is left to run from this image. */
    NETD_LOG("MGREXIT", 0, 0);
    fw_thread_detach(&s_thread);
    s_mgr_done = 1;
    return NULL;
}

/* ---- API --------------------------------------------------------------------- */

static int api_start(const uint8_t phone[6])
{
    if (!s_verified)
        return -HB_ENOTSUP;
    if (!phone)
        return -HB_EINVAL;
    if (!lwip_start())
        return -HB_ENOMEM;
    fw_mutex_lock(&s_lock);
    int same = s_enabled;
    for (unsigned i = 0; i < 6 && same; i++)
        same = s_phone[i] == phone[i];
    if (!same) {
        mcopy(s_phone, phone, 6);
        s_enabled = 1;
        s_attempts = 0;
        s_fail_streak = 0;
        s_backoff = 0;
        s_retry_at = fw_now_ms();
        if (s_state == HB_NET_OFF)
            set_state_locked(HB_NET_RETRY);
    }
    fw_cond_signal(&s_cond);
    fw_mutex_unlock(&s_lock);
    NETD_LOG("START", ((uint32_t)phone[4] << 8) | phone[5], same);
    if (!s_thread_started) {
        if (!fw_thread_create(&s_thread, NETD_PRIO, manager_thread, NULL)) {
            NETD_LOG("THRFAIL", 0, 0);
            return -HB_ENOMEM;
        }
        fw_thread_set_name(&s_thread, "netd");
        s_thread_started = 1;
    }
    return 0;
}

static void api_stop(void)
{
    fw_mutex_lock(&s_lock);
    s_enabled = 0;
    fw_cond_signal(&s_cond);
    fw_mutex_unlock(&s_lock);
    NETD_LOG("STOP", 0, 0);
}

static void api_get_status(hb_net_status_t *out)
{
    if (!out)
        return;
    mzero(out, sizeof *out);
    fw_mutex_lock(&s_lock);
    out->state = s_verified ? (s_fatal ? HB_NET_RETRY : s_state) : HB_NET_UNSUPPORTED;
    out->last_error = s_last_error;
    out->last_status = s_last_status;
    out->attempts = s_attempts;
    mcopy(out->local_addr, s_local, 6);
    mcopy(out->phone_addr, s_phone, 6);
    out->rx_frames = s_rx_frames;
    out->tx_frames = s_tx_frames;
    out->rx_dropped = s_rx_dropped;
    out->tx_dropped = s_tx_dropped;
    out->up_ms = s_state == HB_NET_UP ? fw_now_ms() - s_up_since : 0;
    int up = s_state == HB_NET_UP;
    fw_mutex_unlock(&s_lock);
    out->fw_failures = fw_verify_failures();
    if (up && s_lwip_started) {
        out->ip = ip4_addr_get_u32(netif_ip4_addr(&s_netif));
        out->netmask = ip4_addr_get_u32(netif_ip4_netmask(&s_netif));
        out->gateway = ip4_addr_get_u32(netif_ip4_gw(&s_netif));
        out->mtu = s_netif.mtu;
        for (unsigned i = 0; i < 2; i++) {
            const ip_addr_t *d = dns_getserver((u8_t)i);
            out->dns[i] = d ? ip4_addr_get_u32(ip_2_ip4(d)) : 0;
        }
    }
}

static uint32_t api_read_log(hb_net_log_entry_t *out, uint32_t max)
{
    if (!out || max == 0)
        return 0;
    fw_mutex_lock(&s_log_lock);
    uint32_t n = s_log_count < max ? s_log_count : max;
    uint32_t first = (s_log_next + NETD_LOG_ENTRIES - n) % NETD_LOG_ENTRIES;
    for (uint32_t i = 0; i < n; i++)
        out[i] = s_log[(first + i) % NETD_LOG_ENTRIES];
    fw_mutex_unlock(&s_log_lock);
    return n;
}

#define SOCK_RET(expr) do { int _r = (expr); return _r < 0 ? -(netd_errno ? netd_errno : EIO) : _r; } while (0)
#define NEED_LWIP()    do { if (!s_lwip_started) return -HB_ENETDOWN; } while (0)

static int api_resolve(const char *host, uint32_t *out_ip)
{
    NEED_LWIP();
    if (!host || !out_ip)
        return -HB_EINVAL;
    ip_addr_t addr;
    err_t e = netconn_gethostbyname(host, &addr);
    if (e != ERR_OK)
        return e == ERR_VAL ? -HB_ENOENT : -HB_EHOSTUNREACH;
    *out_ip = ip4_addr_get_u32(ip_2_ip4(&addr));
    return 0;
}

/* Non-blocking lookups: lwIP's resolver runs on the tcpip thread and calls dns_found()
 * with the answer; the caller polls api_resolve_nb() with the same name. Two names can
 * be in flight; finished ones stay until their slot is reused. */
#define RESOLVE_SLOTS 2
#define RESOLVE_NAME_MAX 64
enum { RS_FREE, RS_PENDING, RS_DONE, RS_FAIL };
static struct {
    volatile uint8_t state;
    uint32_t         ip;
    char             name[RESOLVE_NAME_MAX];
} s_res[RESOLVE_SLOTS];
static uint8_t s_res_next;

static void dns_found(const char *name, const ip_addr_t *addr, void *arg)
{
    int i = (int)(uintptr_t)arg;
    (void)name;
    if (addr && IP_IS_V4(addr)) {
        s_res[i].ip = ip4_addr_get_u32(ip_2_ip4(addr));
        s_res[i].state = RS_DONE;
    } else {
        s_res[i].state = RS_FAIL;
    }
}

static int api_resolve_nb(const char *host, uint32_t *out_ip)
{
    int i, n;
    ip_addr_t addr;
    err_t e;
    NEED_LWIP();
    if (!host || !*host || !out_ip)
        return -HB_EINVAL;
    for (n = 0; host[n]; n++) { }
    if (n >= RESOLVE_NAME_MAX)
        return -HB_EINVAL;
    for (i = 0; i < RESOLVE_SLOTS; i++) {
        int k = 0;
        if (s_res[i].state == RS_FREE)
            continue;
        while (host[k] && host[k] == s_res[i].name[k]) k++;
        if (host[k] != s_res[i].name[k])
            continue;
        if (s_res[i].state == RS_PENDING)
            return -HB_EAGAIN;
        if (s_res[i].state == RS_DONE) {
            *out_ip = s_res[i].ip;
            return 0;
        }
        s_res[i].state = RS_FREE;             /* failed: the next call asks again */
        return -HB_ENOENT;
    }
    for (i = 0; i < RESOLVE_SLOTS && s_res[i].state == RS_PENDING; i++) { }
    if (i == RESOLVE_SLOTS)
        return -HB_EAGAIN;                    /* both slots busy */
    i = s_res_next;
    if (s_res[i].state == RS_PENDING)
        i = !i;
    s_res_next = (uint8_t)!i;
    for (n = 0; host[n]; n++) s_res[i].name[n] = host[n];
    s_res[i].name[n] = 0;
    s_res[i].state = RS_PENDING;
    LOCK_TCPIP_CORE();
    e = dns_gethostbyname(host, &addr, dns_found, (void *)(uintptr_t)i);
    UNLOCK_TCPIP_CORE();
    if (e == ERR_OK) {                        /* cached, or a dotted address */
        s_res[i].ip = ip4_addr_get_u32(ip_2_ip4(&addr));
        s_res[i].state = RS_DONE;
        *out_ip = s_res[i].ip;
        return 0;
    }
    if (e == ERR_INPROGRESS)
        return -HB_EAGAIN;
    s_res[i].state = RS_FREE;
    return e == ERR_VAL ? -HB_ENOENT : -HB_EHOSTUNREACH;
}

static int api_socket(int domain, int type, int protocol)
{
    NEED_LWIP();
    SOCK_RET(lwip_socket(domain, type, protocol));
}
static int api_close(int s)          { NEED_LWIP(); SOCK_RET(lwip_close(s)); }
static int api_connect(int s, const hb_sockaddr_in_t *a)
{
    NEED_LWIP();
    SOCK_RET(lwip_connect(s, (const struct sockaddr *)a, sizeof *a));
}
static int api_bind(int s, const hb_sockaddr_in_t *a)
{
    NEED_LWIP();
    SOCK_RET(lwip_bind(s, (const struct sockaddr *)a, sizeof *a));
}
static int api_listen(int s, int backlog) { NEED_LWIP(); SOCK_RET(lwip_listen(s, backlog)); }
static int api_accept(int s, hb_sockaddr_in_t *a)
{
    NEED_LWIP();
    socklen_t len = sizeof *a;
    SOCK_RET(lwip_accept(s, (struct sockaddr *)a, a ? &len : NULL));
}
static int api_send(int s, const void *b, uint32_t n, int f) { NEED_LWIP(); SOCK_RET(lwip_send(s, b, n, f)); }
static int api_recv(int s, void *b, uint32_t n, int f)       { NEED_LWIP(); SOCK_RET(lwip_recv(s, b, n, f)); }
static int api_sendto(int s, const void *b, uint32_t n, int f, const hb_sockaddr_in_t *to)
{
    NEED_LWIP();
    SOCK_RET(lwip_sendto(s, b, n, f, (const struct sockaddr *)to, to ? sizeof *to : 0));
}
static int api_recvfrom(int s, void *b, uint32_t n, int f, hb_sockaddr_in_t *from)
{
    NEED_LWIP();
    socklen_t len = sizeof *from;
    SOCK_RET(lwip_recvfrom(s, b, n, f, (struct sockaddr *)from, from ? &len : NULL));
}
static int api_shutdown(int s, int how) { NEED_LWIP(); SOCK_RET(lwip_shutdown(s, how)); }
static int api_setsockopt(int s, int level, int opt, const void *v, uint32_t len)
{
    NEED_LWIP();
    SOCK_RET(lwip_setsockopt(s, level, opt, v, len));
}
static int api_getsockopt(int s, int level, int opt, void *v, uint32_t *len)
{
    NEED_LWIP();
    socklen_t l = len ? *len : 0;
    int r = lwip_getsockopt(s, level, opt, v, &l);
    if (len)
        *len = l;
    SOCK_RET(r);
}
static int api_set_nonblocking(int s, int on)
{
    NEED_LWIP();
    int fl = lwip_fcntl(s, F_GETFL, 0);
    if (fl < 0)
        return -(netd_errno ? netd_errno : EIO);
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    SOCK_RET(lwip_fcntl(s, F_SETFL, fl));
}
static int api_poll(hb_pollfd_t *fds, uint32_t n, int timeout_ms)
{
    NEED_LWIP();
    SOCK_RET(lwip_poll((struct pollfd *)fds, n, timeout_ms));
}
static void api_close_all(void)
{
    netd_tls_close_all();
    if (!s_lwip_started)
        return;
    for (int s = 0; s < MEMP_NUM_NETCONN; s++)
        lwip_close(s);
}

/* ---- Unloading --------------------------------------------------------------
 * Called repeatedly by the resident from its UI tick after Tethering is switched off.
 * Each call does a little and returns at once. In order: stop the link and let the
 * Bluetooth stack finish with our callbacks, close the sockets, stop the manager
 * thread, stop the lwIP thread, then destroy every OS object we created. When it
 * reports 1 no netd thread runs in the image any more and the image can be freed. */

#define NETD_UNL_STAGE_MS   5000u
#define NETD_UNL_QUIET_MS   500u     /* for the stack to finish with the closed channel */
#define NETD_UNL_SETTLE_MS  300u     /* for exiting threads to leave the image */

static uint32_t s_unl_stage;
static uint32_t s_unl_t0;
static uint32_t s_unl_quiet_at;

static int api_unload(void)
{
    uint32_t now = fw_now_ms();
    switch (s_unl_stage) {
    case 0:
        api_stop();
        s_unl_t0 = now;
        s_unl_quiet_at = 0;
        s_unl_stage = 1;
        return 0;

    case 1: {
        fw_mutex_lock(&s_lock);
        int quiet = s_state == HB_NET_OFF && s_cid == 0 && !s_tx_inflight && !s_l2cap_open;
        fw_mutex_unlock(&s_lock);
        if (!quiet) {
            s_unl_quiet_at = 0;
            if (now - s_unl_t0 > NETD_UNL_STAGE_MS) {
                NETD_LOG("UNLTMO", 1, 0);
                s_unl_stage = 0;
                return -2;
            }
            return 0;
        }
        if (!s_unl_quiet_at)
            s_unl_quiet_at = now ? now : 1;
        if (now - s_unl_quiet_at < NETD_UNL_QUIET_MS)
            return 0;
        api_close_all();
        s_quit = 1;
        fw_mutex_lock(&s_lock);
        fw_cond_signal(&s_cond);
        fw_mutex_unlock(&s_lock);
        s_unl_t0 = now;
        s_unl_stage = 2;
        return 0;
    }

    case 2:
        if (s_mgr_done || !s_thread_started) {
            if (s_lwip_started)
                tcpip_callback(tcpip_quit_cb, NULL);
            s_unl_t0 = now;
            s_unl_stage = 3;
            return 0;
        }
        if (now - s_unl_t0 > NETD_UNL_STAGE_MS) {
            NETD_LOG("UNLTMO", 2, 0);
            s_quit = 0;                 /* the manager thread is still running: carry on */
            s_unl_stage = 0;
            return -2;
        }
        return 0;

    case 3:
        if (netd_sys_tcpip_done()) {
            s_unl_t0 = now;
            s_unl_stage = 4;
            return 0;
        }
        if (now - s_unl_t0 > NETD_UNL_STAGE_MS) {
            NETD_LOG("UNLTMO", 3, 0);
            s_unl_stage = 9;            /* the manager thread is gone: not usable again */
            return -1;
        }
        return 0;

    case 4:
        if (now - s_unl_t0 < NETD_UNL_SETTLE_MS)
            return 0;
        if (s_lwip_started)
            fw_cond_destroy(&s_init_cond);
        netd_sys_shutdown();
        fw_cond_destroy(&s_cond);
        fw_mutex_destroy(&s_lock);
        fw_mutex_destroy(&s_log_lock);
        fw_clock_shutdown();
        s_unl_stage = 5;
        return 1;

    case 5:
        return 1;
    }
    return -1;
}

static const hb_net_api_t s_api = {
    .magic = HB_NET_API_MAGIC,
    .version = HB_NET_API_VERSION,
    .size = sizeof(hb_net_api_t),
    .start = api_start,
    .stop = api_stop,
    .get_status = api_get_status,
    .read_log = api_read_log,
    .resolve = api_resolve,
    .resolve_nb = api_resolve_nb,
    .socket = api_socket,
    .close = api_close,
    .connect = api_connect,
    .bind = api_bind,
    .listen = api_listen,
    .accept = api_accept,
    .send = api_send,
    .recv = api_recv,
    .sendto = api_sendto,
    .recvfrom = api_recvfrom,
    .shutdown = api_shutdown,
    .setsockopt = api_setsockopt,
    .getsockopt = api_getsockopt,
    .set_nonblocking = api_set_nonblocking,
    .poll = api_poll,
    .close_all = api_close_all,
    .tls_open = netd_tls_open,
    .tls_handshake = netd_tls_handshake,
    .tls_send = netd_tls_send,
    .tls_recv = netd_tls_recv,
    .tls_close = netd_tls_close,
    .tls_info = netd_tls_info,
    .unload = api_unload,
};

/* ---- Entry ------------------------------------------------------------------- */

/* Called once by the resident (UI task) right after loading the image. */
__attribute__((section(".text.entry"), used, noinline))
const hb_net_api_t *payload_entry(const hb_netd_host_t *host)
{
    if (host && host->magic == HB_NETD_HOST_MAGIC && host->version >= 1)
        s_host = host;
    netd_tls_set_host(s_host);
    fw_now_ms();                      /* initialise the clock lock first */
    fw_mutex_init(&s_log_lock);
    fw_mutex_init(&s_lock);
    fw_cond_init(&s_cond);
    s_verified = fw_verify();
    NETD_LOG("NETDINIT", s_verified, fw_verify_failures());
    if (s_verified && fw_local_bdaddr(s_local) == 0)
        netd_rand_seed(((uint32_t)s_local[2] << 24) | ((uint32_t)s_local[3] << 16) |
                       ((uint32_t)s_local[4] << 8) | s_local[5]);
    return &s_api;
}
