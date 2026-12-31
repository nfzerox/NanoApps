/* earpods.c — Apple Lightning EarPods (and other CS46L05 Lightning headsets, product 0x00E1)
 * on the iPod nano 7G, firmware 1.1.2 (39A10023).
 *
 * Stock firmware only accepts the two Lightning-to-30-pin adapters (Apple product 1/2) on its
 * MikeyBus (the digital audio bus on the Lightning data lanes) and shows "This accessory is not
 * supported" for headphones. This module:
 *   - accepts product 0x00E1 in the accessory check;
 *   - brings up the EarPods' CS46L05 codec the way iOS does (sequence from the iPhone 7 iOS
 *     10.3.3 kernelcache: AppleCSCodecMikeyBus / AppleCS46L0xDevice / AppleMikeyBusCSMikey),
 *     switches the nano's CS42L81 to a 24-bit 48 kHz stereo MikeyBus layout and routes the audio
 *     player to MikeyBusOut;
 *   - drives the EarPods' own volume from the nano's volume (side buttons and the on-screen bar),
 *     on iOS's hpSetVolume scale, and maps the inline + / - buttons to volume (centre ignored);
 *   - pauses on unplug and switches back to the 3.5 mm jack; re-plugging works;
 *   - keeps playing when the screen locks (the stock lock path treats any MikeyBus accessory as a
 *     video adapter and pauses it);
 *   - picks the EarPods up when the nano boots with them plugged in, and mutes the
 *     "not supported" popup.
 *
 * Opt out: create /Data/earpods.off (or /Apps/Data/earpods.off) and reboot. Every patch is
 * applied only over the exact stock bytes of 39A10023, so other firmware is left alone.
 * Adapted from olievans123/nano7-untethered.
 *
 * Public entry points (silver_resident.c): hb_earpods_fix() at boot (idempotent), and
 * hb_earpods_ui_poll() from the UI task's touch hook. */
#include "hb_sdk.h"
#include <string.h>
#include "hb_heap.h"
#include "hb_silver_uitask.h"
#include "compat_fixes.h"

#define EARPODS_OFF_PATH     "/Data/earpods.off"
#define EARPODS_OFF_ALT_PATH "/Apps/Data/earpods.off"
#define DISKMODE_INSTANCE 0x08812c40u /* live TDiskModeCntlr*, 0 when not in disk mode */
#define FW_LO 0x08000000u
#define FW_HI 0x08700000u
#define TRAMP_OF(t) ((uint32_t)(uintptr_t)(t) | 1u)

/* ---- firmware addresses (39A10023) ---- */
#define ACC_PROD_CMP     0x08025392u /* accept task 0x08025358: "cmp r0,#2" on the product id      */
#define TS_WRITE         0x083db320u /* TriStar write reg(reg, val)                                */
#define TS_STATE         0x0891424cu /* TriStar state (+0 type, +2 vbus mode)                       */
#define TS_ID_SEM        0x08914264u /* TriStarIDProcessTask semaphore                             */
#define TS_STATUS        0x08914270u /* raw TriStar status bytes                                   */
#define TS_CONDET        0x084011f3u /* int ts_condet(void): accessory physically plugged in       */
#define TS_VBUS_PRESENT  0x08019629u /* int ts_vbus_present(void): USB / charger                   */
#define TS_REID          0x08013741u /* int ts_reid(void): TriStar hardware re-ID                  */
#define TS_SEND_ID74     0x080195b9u /* int ts_send_id74(void): Apple boot ID command 0x74          */
#define TS_ACC_PWR_OFF   0x083f6fe5u /* int ts_acc_pwr_off(uint32_t off)                            */
#define TS_ALERT_CTX     0x0842a995u /* uint32_t ts_alert_ctx(void)                                 */
#define TS_ALERT_SET     0x0842a985u /* void ts_alert_set(ctx, show): the stock unplug popup close  */
#define TS_DETACH_LR     0x0801922bu /* ts_write return address in the TriStar detach handler      */
#define ACC_REJECT_LR    0x0802539bu /* ts_write return address when the accept check drops lanes */
#define ACC_ALERT_SHOW   0x083ae17cu /* void acc_alert_show(self, show, screen_id, layout_id)       */
#define ACC_INFO_BLOCK   0x08ae77a0u /* accessory info (BE vendor @+0xd, product @+0x10)           */
#define ACC_STATE_BYTE   0x08918558u /* MikeyBus state: 3 = link up, 4 = audio streaming           */
#define ACC_FLAGS        0x08a944ccu /* +0xb1: accessory accepted                                  */
#define MB_CH_COUNT      0x0891855cu /* MikeyBus audio channel count                               */
#define MB_TX_SEQ        0x0891859cu /* MikeyBus bulk TX seq (stock never resets it on unplug)     */
#define MB_SLEEP_FN      0x0854fb1cu /* screen lock: MikeyBus teardown                             */
#define MB_SLEEP_INNER   0x084e0d35u
#define MB_DISP_FN       0x08550274u /* screen lock: 30-pin display GPIO                           */
#define MB_DISP_GPIO     0x08037b67u
#define MB_SET_STATE     0x0841aaa5u /* int mb_set_state(uint32_t)                                 */
#define MB_PKT_ALLOC     0x08428519u /* uint8_t *mb_pkt_alloc(void)                                */
#define MB_PKT_SUBMIT    0x0842854du /* void mb_pkt_submit(uint8_t *)                              */
#define MB_RXBUF         0x08ae6f58u /* last RX control packet                                     */
#define MB_ACK           0x0812c108u /* RX task: ACK the control packet in MB_RXBUF               */
#define MB_GOTACK        0x08195afcu /* TX task: the accessory ACKed seq                           */
#define OS_SEM_POST      0x08427a61u
#define OS_SLEEP_MS      0x0842b1ddu /* void os_sleep_ms(ms, 0)                                    */
#define OS_TASK_ALLOC    0x083d4e28u /* ARM: t = alloc(); name(t, s); init(t, prio, stack, size,  */
#define OS_TASK_NAME     0x083d3cc4u /*      entry); start(t)                                      */
#define OS_TASK_INIT     0x083d26ccu
#define OS_TASK_START    0x083d2700u
#define AUDIO_PLAYER     0x0841bfb5u /* void *audio_player(void)                                   */
#define AUDIO_SETVOL     0x083a9bcfu /* audio_player_set_volume(player, vol, route)                */
#define AUDIO_SET_ROUTE  0x0824dd13u /* audio_player_set_route(player, route, 0): 0 HP, 1 MikeyBus */
#define AUDIO_TASK_PAUSE 0x0824de55u
#define MP_GLOBAL        0x088132f8u /* MediaPlayer singleton                                      */
#define MP_VTABLE        0x087a1af0u /* vt+0x110 Pause(mp, fade), state byte at +0x79 (1 = playing)*/
#define MP_LOCK_PAUSE_LR 0x0826762du /* the lock-time Pause call in the media controller           */
#define CODEC_EN_SLOT    0x0890c3dcu /* RAM vtable slot for audio_codec_enable(dev, en)            */
#define CODEC_EN_STOCK   0x080d0409u
#define CODEC_REG_READ   0x08429fffu
#define CODEC_REG_WRITE  0x08429fb9u
#define CODEC_REG_RMW    0x08417e65u
#define VOL_SET          0x081e47a8u /* volume manager set(mgr, route, vol, ...)                   */
#define VOLMGR_GLOBAL    0x08812ce0u /* volume manager singleton                                   */
#define VOLMGR_VTABLE    0x087a04b0u

static const uint8_t TS_WRITE_STOCK[10]  = { 0x38,0xb5,0x8d,0xf8,0x00,0x00,0x8d,0xf8,0x01,0x10 };
static const uint8_t ACC_ALERT_STOCK[12] = { 0x2d,0xe9,0xf0,0x41,0x0c,0x00,0x8c,0xb0,0x16,0x46,0x1d,0x46 };
static const uint8_t MB_SLEEP_STOCK[10]  = { 0x05,0x48,0x10,0xb5,0x00,0x24,0x90,0xf8,0xb1,0x00 };
static const uint8_t MB_DISP_STOCK[10]   = { 0x10,0xb5,0x00,0x24,0x02,0x28,0x01,0xd3,0x01,0x20 };
static const uint8_t MB_ACK_STOCK[12]    = { 0x1c,0xb5,0x00,0x20,0x00,0x90,0x01,0x90,0x8d,0xf8,0x01,0x00 };
static const uint8_t MB_GOTACK_STOCK[10] = { 0x38,0xb5,0x05,0x46,0x69,0x46,0x4f,0xf4,0xa4,0x60 };
static const uint8_t ROUTE_STOCK[10]   = { 0x70,0xb5,0x04,0x46,0x34,0x20,0x0d,0x46,0x16,0x46 };
static const uint8_t VOL_SET_STOCK[10]   = { 0x2d,0xe9,0xf0,0x47,0x04,0x46,0x00,0x20,0x02,0x29 };

static uint8_t s_ts_write_tramp[32]  __attribute__((aligned(8)));
static uint8_t s_acc_alert_tramp[32] __attribute__((aligned(8)));
static uint8_t s_mb_sleep_tramp[32]  __attribute__((aligned(8)));
static uint8_t s_mb_disp_tramp[32]   __attribute__((aligned(8)));
static uint8_t s_mb_ack_tramp[32]    __attribute__((aligned(8)));
static uint8_t s_mb_gotack_tramp[32] __attribute__((aligned(8)));
static uint8_t s_vol_set_tramp[32]   __attribute__((aligned(8)));
static uint8_t s_route_tramp[32]     __attribute__((aligned(8)));

typedef uint32_t (*volmax_fn)(void *mgr);
typedef void (*sleep_fn)(uint32_t, uint32_t);
#define SLEEP_MS(ms) ((sleep_fn)OS_SLEEP_MS)((ms), 0u)

static uint8_t s_on;                         /* EarPods support enabled this boot             */
static volatile uint8_t s_mb_routed;         /* audio player routed to MikeyBusOut            */
static volatile uint8_t s_audio_ready;       /* codec bring-up finished                       */
static volatile uint8_t s_unplug_pause_req;  /* pause the MediaPlayer from a safe task        */
static volatile uint32_t s_mb_ack_cnt;       /* ACKs received from the accessory              */
static volatile uint8_t s_btn_bits;          /* remote interrupt bits (DetectIrStatus1)       */
static volatile uint8_t s_task_on;
static uint8_t s_task_stack[4096] __attribute__((aligned(8)));

/* CS46L05 ep 0x11 init block (149 bytes, AppleCS46L0xDevice) */
static const uint8_t k_cs46_ep11_blob[149] = {
    0x2b,0x5c,0x35,0x53,0x2a,0x48,0x1e,0x5e,0x45,0x1b,0x11,0x3f,0x3a,0x18,0x53,0x35,
    0x0c,0x2e,0x4c,0x3b,0x35,0x21,0x1c,0x56,0x57,0x3b,0x2e,0x30,0x41,0x55,0x2d,0x04,
    0x4d,0x30,0x44,0x13,0x02,0x0e,0x62,0x11,0x4c,0x2f,0x2e,0x0d,0x2c,0x2c,0x4f,0x3c,
    0x50,0x2e,0x24,0x12,0x09,0x60,0x48,0x4e,0x16,0x2f,0x40,0x4f,0x4f,0x30,0x21,0x03,
    0x1b,0x14,0x3f,0x38,0x4e,0x19,0x38,0x5d,0x54,0x4d,0x57,0x58,0x0d,0x24,0x22,0x49,
    0x47,0x13,0x15,0x5f,0x0d,0x49,0x2e,0x00,0x59,0x34,0x4c,0x06,0x09,0x4e,0x54,0x53,
    0x02,0x5a,0x5a,0x0f,0x10,0x04,0x13,0x07,0x15,0x0d,0x3f,0x0d,0x12,0x31,0x4b,0x3c,
    0x01,0x36,0x56,0x47,0x59,0x21,0x5d,0x14,0x05,0x4f,0x39,0x2c,0x2d,0x47,0x38,0x24,
    0x36,0x1f,0x2f,0x04,0x20,0x60,0x38,0x13,0x59,0x4a,0x38,0x48,0x45,0x48,0x1d,0x2c,
    0x14,0x0f,0x5b,0x30,0x44
};

static int acc_is_earpods(void)
{
    const volatile uint8_t *b = (const volatile uint8_t *)ACC_INFO_BLOCK;
    return b[0x0d] == 0x05u && b[0x0e] == 0xacu && b[0x10] == 0x00u && b[0x11] == 0xe1u;
}

/* accept product 0xE1: "cmp r0,#2" (0x08025392) -> "cmp r0,#0xe1" */
static int acc_unlock(void)
{
    volatile uint8_t *p = (volatile uint8_t *)ACC_PROD_CMP;
    if (p[0] == 0xe1 && p[1] == 0x28) return 1;
    if (p[0] != 0x02 || p[1] != 0x28 || ((volatile uint8_t *)0x0802538e)[0] != 0x01) return 0;
    p[0] = 0xe1;
    hb_icache_invalidate(ACC_PROD_CMP & ~31u, 32u);
    return 1;
}

/* ---- MediaPlayer ---- */
static int mp_is_playing(void)
{
    void *mp = *(void *volatile *)MP_GLOBAL;
    return mp && *(volatile uint32_t *)mp == MP_VTABLE && *(volatile uint8_t *)((uint8_t *)mp + 0x79) == 1u;
}

static void mp_pause(void)
{
    void *mp = *(void *volatile *)MP_GLOBAL;
    if (!mp || *(volatile uint32_t *)mp != MP_VTABLE) return;
    if (*(volatile uint8_t *)((uint8_t *)mp + 0x79) == 1u) {
        void *const *vt = *(void *const *const *)mp;
        ((void (*)(void *, int32_t))vt[0x110 / 4])(mp, 0);
    }
}

/* The lock-time Pause (media controller 0x08264cc4 -> 0x082675fc -> Pause at lr 0x0826762d) is
 * skipped while the EarPods play; every other Pause caller goes through. */
static uint32_t s_mp_pause_orig;
static uint32_t mp_pause_hook(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    if (lr == MP_LOCK_PAUSE_LR && s_mb_routed && acc_is_earpods()) return 0;
    return ((uint32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t))s_mp_pause_orig)(a, b, c, d);
}

/* ---- audio route ---- */
static void set_route(uint32_t en)
{
    void *player = ((void *(*)(void))AUDIO_PLAYER)();
    if (en) {
        if (!player) return;
        s_unplug_pause_req = 0;
        s_mb_routed = 1;
        ((void (*)(void *, uint32_t, uint32_t))AUDIO_SET_ROUTE)(player, 1u, 0u);
        ((void (*)(void *, uint32_t, uint32_t))AUDIO_SETVOL)(player, 0xffu, 1u);
    } else {
        s_audio_ready = 0;
        s_mb_routed = 0;
        if (mp_is_playing()) {
            if (player) ((void (*)(void *, int32_t))AUDIO_TASK_PAUSE)(player, 0);
            s_unplug_pause_req = 1;
        }
        if (!player) return;
        ((void (*)(void *, uint32_t, uint32_t))AUDIO_SET_ROUTE)(player, 0u, 0u);
    }
}

/* ---- MikeyBus packets ---- */
static int mb_send_pkt(uint8_t sub, const uint8_t *payload, uint32_t len)
{
    if (len < 2u || len > 160u) return 0;
    uint8_t *p = ((uint8_t *(*)(void))MB_PKT_ALLOC)();
    if (!p) return 0;
    p[3] = sub;
    p[5] = 0u;
    memcpy(p + 6, payload, len);
    uint32_t ack0 = s_mb_ack_cnt;
    ((void (*)(uint8_t *))MB_PKT_SUBMIT)(p);
    for (uint32_t w = 0; w < 30u; w++) {
        SLEEP_MS(2u);
        if (s_mb_ack_cnt != ack0) return 1;
    }
    return 0;
}

/* CS46L05 register access: [len, cmd, ep, data...]; cmd = reg << 2 | 3 to write, | 1 to read */
static int cs46(uint8_t ep, uint8_t cmd, const uint8_t *data, uint32_t dlen)
{
    uint8_t buf[160];
    if (dlen + 3u > sizeof buf) return 0;
    buf[0] = (uint8_t)(dlen + 3u);
    buf[1] = cmd;
    buf[2] = ep;
    if (dlen && data) memcpy(buf + 3, data, dlen);
    return mb_send_pkt(0xffu, buf, dlen + 3u);
}
static int cs46_1(uint8_t ep, uint8_t cmd, uint8_t v) { return cs46(ep, cmd, &v, 1u); }

/* ---- volume ----
 * MikeyBusOut is a fixed-level line out to the firmware, so the volume is set on the EarPods'
 * CS46L05 (iOS AppleCS46L0xAudio::hpSetVolume): mute = HpAnaVol (ep 0x06 reg 4) 0x40 and
 * HpDigVol (reg 6) 0x19; otherwise HpDigVol 0 and HpAnaVol 0x41 + v/2 for v < 26, else
 * (v + 0xb4) & 0x7f, v = 0..75. v is the nano's volume over its route maximum. */
static volatile uint8_t s_ana = 0x6au, s_dig = 0x00u;
static void *s_vol_mgr;

static void *vol_mgr(void)
{
    if (s_vol_mgr) return s_vol_mgr;
    void *m = *(void *volatile *)VOLMGR_GLOBAL;
    if (m && *(volatile uint32_t *)m == VOLMGR_VTABLE) s_vol_mgr = m;
    return s_vol_mgr;
}

static void vol_compute(uint32_t vol, uint32_t max)
{
    if (!max) return;
    if (vol > max) vol = max;
    if (vol == 0u) { s_ana = 0x40u; s_dig = 0x19u; return; }
    uint32_t v = (vol * 75u + max / 2u) / max;
    if (v == 0u) v = 1u;
    s_ana = (uint8_t)((v < 26u) ? (0x41u + v / 2u) : ((v + 0xb4u) & 0x7fu));
    s_dig = 0x00u;
}

static void vol_from_mgr(void *m)
{
    vol_compute(*(volatile uint32_t *)((uint8_t *)m + 0x6c),
                ((volmax_fn)(*(void *const *const *)m)[0x84 / 4])(m));
}

static void vol_send(void)
{
    const uint8_t a[2] = { s_ana, s_ana }, g[2] = { s_dig, s_dig };
    cs46(0x06u, 0x13u, a, 2u);
    cs46(0x06u, 0x1bu, g, 2u);
}

typedef int (*vol_set_fn)(void *mgr, uint32_t route, uint32_t vol, uint32_t a3, uint32_t a4, uint32_t a5);
static int vol_set_hook(void *mgr, uint32_t route, uint32_t vol, uint32_t a3, uint32_t a4, uint32_t a5)
{
    int r = ((vol_set_fn)TRAMP_OF(s_vol_set_tramp))(mgr, route, vol, a3, a4, a5);
    if (mgr && s_on) {
        s_vol_mgr = mgr;
        vol_from_mgr(mgr);
        if (s_audio_ready && s_mb_routed && acc_is_earpods() && *(volatile uint8_t *)ACC_STATE_BYTE == 4u)
            vol_send();
    }
    return r;
}

/* inline + / - : step the nano's volume (32-step scale, like its side buttons) with the HUD */
static void vol_step(int32_t delta)
{
    void *mgr = vol_mgr();
    if (!mgr) return;
    void *const *vt = *(void *const *const *)mgr;
    uint32_t cur = *(volatile uint32_t *)((uint8_t *)mgr + 0x6c);
    uint32_t max = ((volmax_fn)vt[0x88 / 4])(mgr);          /* respects the volume limit */
    if (!max) max = ((volmax_fn)vt[0x84 / 4])(mgr);
    int32_t nv = (int32_t)cur + delta;
    if (nv < 0) nv = 0;
    if ((uint32_t)nv > max) nv = (int32_t)max;
    ((void (*)(void *, uint32_t, uint32_t))vt[0x74 / 4])(mgr, (uint32_t)nv, 1u);
}

/* ---- CS42L81 MikeyBus layout ----
 * 24-bit 48 kHz stereo with the bulk slots where iOS's v1.0 driver puts them (0x425 / 0x446).
 * The stock slot table and channel formats are saved first and restored on unplug, so the next
 * plug-in starts clean. */
#define MB_SLOT_LO 0x407u
#define MB_SLOT_HI 0x448u
static uint8_t s_mb_saved[MB_SLOT_HI - MB_SLOT_LO + 1u + 3u];
static uint8_t s_mb_saved_ok, s_mb_layout_on;

static void mb_layout_save(void)
{
    int (*rd)(uint32_t, uint8_t *) = (int (*)(uint32_t, uint8_t *))CODEC_REG_READ;
    for (uint32_t r = MB_SLOT_LO; r <= MB_SLOT_HI; r++) rd(r, &s_mb_saved[r - MB_SLOT_LO]);
    uint8_t *x = &s_mb_saved[MB_SLOT_HI - MB_SLOT_LO + 1u];
    rd(0x529u, &x[0]); rd(0x52au, &x[1]); rd(0x54fu, &x[2]);
    s_mb_saved_ok = 1;
}

static void mb_layout_restore(void)
{
    int (*wr)(uint32_t, uint32_t) = (int (*)(uint32_t, uint32_t))CODEC_REG_WRITE;
    if (s_mb_saved_ok) {
        if (*(volatile uint8_t *)ACC_STATE_BYTE == 0u)
            for (uint32_t r = MB_SLOT_LO; r <= MB_SLOT_HI; r++) wr(r, s_mb_saved[r - MB_SLOT_LO]);
        const uint8_t *x = &s_mb_saved[MB_SLOT_HI - MB_SLOT_LO + 1u];
        wr(0x529u, x[0]); wr(0x52au, x[1]); wr(0x54fu, x[2]);
    }
    *(volatile uint8_t *)MB_CH_COUNT = 0u;
    s_mb_layout_on = 0;
}

static void mb_layout_stereo(void)
{
    int (*wr)(uint32_t, uint32_t) = (int (*)(uint32_t, uint32_t))CODEC_REG_WRITE;
    int (*rmw)(uint32_t, uint32_t, uint32_t) = (int (*)(uint32_t, uint32_t, uint32_t))CODEC_REG_RMW;
    if (!s_mb_layout_on) mb_layout_save();
    s_mb_layout_on = 1;
    rmw(0x529u, 0x3fu, 0x2cu);          /* ch0: 24-bit 48 kHz */
    rmw(0x52au, 0x3fu, 0x2cu);          /* ch1 */
    rmw(0x54fu, 0xf0u, 0x00u);
    wr(0x401u, 0x10u);                  /* broadcast prep */
    wr(0x402u, 0x00u);
    wr(0x403u, 0x09u);                  /* 9 downlink blocks */
    wr(0x404u, 0x02u);                  /* 2 uplink blocks   */
    wr(0x405u, 0x00u);
    wr(0x406u, 0x00u);
    for (uint32_t ch = 0; ch < 10u; ch++) {        /* downlink: ch0/ch1 480 bytes, rest 0 */
        uint32_t r = 0x407u + ch * 3u;
        uint16_t sz = (ch < 2u) ? 480u : 0u;
        wr(r, ch); wr(r + 1u, (uint32_t)(sz >> 8)); wr(r + 2u, (uint32_t)(sz & 0xffu));
    }
    wr(0x425u, 0xfeu); wr(0x426u, 0x00u); wr(0x427u, 0xa0u);   /* downlink bulk, 160 bytes */
    for (uint32_t i = 0; i < 10u; i++) {
        uint32_t r = 0x428u + i * 3u;
        wr(r, 0x0au + i); wr(r + 1u, 0x00u); wr(r + 2u, 0x00u);
    }
    wr(0x446u, 0xffu); wr(0x447u, 0x00u); wr(0x448u, 0xa0u);   /* uplink bulk */
    wr(0x401u, 0x12u);                  /* broadcast commit */
}

/* ---- codec bring-up, on audio_codec_enable(4 = MikeyBus, 1) ---- */
static void btn_task_start(void);
static int codec_en_hook(uint32_t dev, uint32_t en)
{
    int start = (dev == 4u && en == 1u && s_on && acc_is_earpods());
    if (dev == 4u && en == 0u) s_audio_ready = 0;
    if (start) {
        s_audio_ready = 0;
        /* IOMikeyBusDevice: SetConfiguration(1), SetPower(1) */
        { const uint8_t p[] = { 0x03, 0x07, 0x01 }; mb_send_pkt(0x00u, p, 3u); }
        SLEEP_MS(30u);
        { const uint8_t p[] = { 0x03, 0x1f, 0x01 }; mb_send_pkt(0x00u, p, 3u); }
        SLEEP_MS(20u);
        /* AppleCS46L0xDevice::start: ChipCfg = 2 (hold), WakeCfg bit 1 cleared */
        cs46_1(0x00u, 0x03u, 0x02u);
        cs46(0x0cu, 0x01u, 0, 0u);
        SLEEP_MS(15u);
        {
            const volatile uint8_t *rx = (const volatile uint8_t *)MB_RXBUF;
            if (rx[6] == 0x02u && rx[7] == 0x0cu) {
                uint8_t wd[2] = { (uint8_t)(rx[8] & 0xfdu), rx[9] };
                cs46(0x0cu, 0x03u, wd, 2u);
            }
        }
        { const uint8_t d[] = { 0x00, 0x00, 0x8c }; cs46(0x0eu, 0x71u, d, 3u); }
        SLEEP_MS(20u);
        cs46_1(0x0fu, 0x43u, 0xa6u);       /* HsSwCfg: CTIA headset switch closed */
        cs46_1(0x0fu, 0x07u, 0x00u);       /* HsDetCtrl2 */
        cs46_1(0x00u, 0x63u, 0xccu);       /* 48 kHz */
        cs46_1(0x07u, 0x03u, 0x04u);       /* mixer: 24-bit */
        cs46_1(0x07u, 0x43u, 0xc4u);       /* MixerInSel: MikeyBus ch0/ch1 */
        { const uint8_t d[] = { 0x00, 0x01 }; cs46(0x07u, 0x53u, d, 2u); }
        cs46_1(0x06u, 0x03u, 0x38u);       /* HpCfg: power on */
        /* nano side: MikeyBus to 24-bit 48 kHz stereo */
        mb_layout_stereo();
        SLEEP_MS(120u);
        *(volatile uint8_t *)ACC_STATE_BYTE = 4u;
        *(volatile uint8_t *)MB_CH_COUNT = 2u;
    }
    int r = ((int (*)(uint32_t, uint32_t))CODEC_EN_STOCK)(dev, en);   /* starts the audio stream */
    if (dev == 4u && en == 0u && s_mb_layout_on) mb_layout_restore();
    if (start) {
        cs46_1(0x00u, 0x03u, 0x02u);
        cs46_1(0x00u, 0x63u, 0xccu);
        cs46_1(0x08u, 0x03u, 0x06u);       /* EQ: unity biquads */
        {
            uint8_t eq[60];
            memset(eq, 0, sizeof eq);
            eq[0] = 0x40u; eq[20] = 0x40u; eq[40] = 0x40u;
            cs46(0x08u, 0x73u, eq, sizeof eq);
        }
        cs46_1(0x08u, 0x03u, 0x07u);
        cs46_1(0x07u, 0x03u, 0x04u);
        cs46_1(0x07u, 0x17u, 0x00u);
        cs46_1(0x07u, 0x1fu, 0x00u);
        cs46_1(0x07u, 0x43u, 0xc4u);
        { const uint8_t d[] = { 0x00, 0x01 }; cs46(0x07u, 0x53u, d, 2u); }
        cs46(0x11u, 0x07u, k_cs46_ep11_blob, sizeof k_cs46_ep11_blob);
        { const uint8_t d[] = { 0x00,0x00,0x0c,0x01,0xca }; cs46(0x11u, 0x73u, d, 5u); }
        { const uint8_t d[] = { 0x0c,0x00,0x01,0x01,0x00 }; cs46(0x11u, 0x73u, d, 5u); }
        { const uint8_t d[] = { 0x30,0x00,0x08,0x01,0x30 }; cs46(0x11u, 0x73u, d, 5u); }
        { const uint8_t d[] = { 0x00,0x00,0x0c,0x01,0x00 }; cs46(0x11u, 0x73u, d, 5u); }
        cs46(0x11u, 0x03u, k_cs46_ep11_blob, sizeof k_cs46_ep11_blob);
        cs46_1(0x06u, 0x03u, 0x38u);
        cs46_1(0x06u, 0x07u, 0x00u);
        cs46_1(0x00u, 0x27u, 0xa1u);
        if (vol_mgr()) vol_from_mgr(s_vol_mgr);        /* start at the nano's current volume */
        vol_send();
        cs46_1(0x00u, 0x03u, 0x00u);       /* StartAudio: release ChipCfg hold */
        s_audio_ready = 1;
        btn_task_start();
    }
    return r;
}

/* ---- boot with the EarPods already plugged in ----
 * The stock ID ran (and rejected them) before slot B loaded. Close any popup with the stock
 * unplug call, power the accessory off and run the ID again. */
static void boot_reattach(void)
{
    int boot_acc = ((int (*)(void))TS_CONDET)() && !((int (*)(void))TS_VBUS_PRESENT)();
    if (boot_acc && !*(volatile uint32_t *)DISKMODE_INSTANCE)
        ((void (*)(uint32_t, uint32_t))TS_ALERT_SET)(((uint32_t (*)(void))TS_ALERT_CTX)(), 0u);
    SLEEP_MS(600u);
    int condet = ((int (*)(void))TS_CONDET)();
    int vbus = ((int (*)(void))TS_VBUS_PRESENT)();
    uint8_t ts_type = *(volatile uint8_t *)TS_STATE;
    uint8_t vbus_mode = *(volatile uint8_t *)(TS_STATE + 2u);
    uint8_t acc_ok = *(volatile uint8_t *)(ACC_FLAGS + 0xb1u);
    if (*(volatile uint32_t *)DISKMODE_INSTANCE) return;
    if (!condet || vbus || vbus_mode != 0u) return;
    if (acc_ok != 0u || s_mb_routed) return;
    ((void (*)(uint32_t, uint32_t))TS_ALERT_SET)(((uint32_t (*)(void))TS_ALERT_CTX)(), 0u);
    ((int (*)(uint32_t))MB_SET_STATE)(0u);
    ((int (*)(uint32_t))TS_ACC_PWR_OFF)(1u);
    SLEEP_MS(200u);
    *(volatile uint8_t *)MB_TX_SEQ = 0u;
    int is_mb_acc = (ts_type == 1u || ts_type == 5u || ts_type == 6u || ts_type == 7u);
    if (is_mb_acc && *(volatile uint32_t *)TS_STATUS != 0u) {
        ((void (*)(void *))OS_SEM_POST)((void *)TS_ID_SEM);
    } else {
        ((int (*)(void))TS_REID)();
        SLEEP_MS(400u);
        if (*(volatile uint32_t *)TS_STATUS == 0u && *(volatile uint8_t *)(ACC_FLAGS + 0xb1u) == 0u)
            ((int (*)(void))TS_SEND_ID74)();
    }
}

/* ---- EarPodsTask: boot re-attach, unplug pause, inline + / - buttons ----
 * Remote init as iOS's AppleMikeyBusCSMikey; DetectIrStatus1 (ep 0x10 reg 0x3c, cleared on read):
 * bit 1 = "+", bit 0 = "-", bit 4 = released. The centre button is ignored. */
static void earpods_task(void)
{
    boot_reattach();
    uint8_t inited = 0;
    int8_t held = 0;
    uint32_t next_rep = 0, held_since = 0;
    for (;;) {
        hb_dock_ui_poll();
        if (s_unplug_pause_req) { s_unplug_pause_req = 0; mp_pause(); }
        int live = s_audio_ready && s_mb_routed && acc_is_earpods() && *(volatile uint8_t *)ACC_STATE_BYTE == 4u;
        if (!live) { inited = 0; held = 0; s_btn_bits = 0; SLEEP_MS(100u); continue; }
        if (!inited) {
            int ok = cs46_1(0x10u, 0x0bu, 0x20u);                     /* HpDetectCtrl */
            if (ok) { ok = cs46(0x10u, 0xe1u, 0, 0u); SLEEP_MS(8u); }
            ok = ok && cs46_1(0x10u, 0x0bu, 0xe0u);
            ok = ok && cs46_1(0x0fu, 0x43u, 0xa6u);                     /* CTIA switch */
            ok = ok && cs46_1(0x0fu, 0x07u, 0x00u);
            ok = ok && cs46_1(0x10u, 0x13u, 0x3cu);                     /* Mikey comparators */
            ok = ok && cs46_1(0x10u, 0x17u, 0x8fu);
            ok = ok && cs46_1(0x10u, 0x0fu, 0x5fu);
            if (ok) SLEEP_MS(35u);
            ok = ok && s_audio_ready && cs46_1(0x10u, 0x03u, 0xc1u);    /* HsBias */
            ok = ok && cs46_1(0x10u, 0x03u, 0xe1u);
            if (ok) SLEEP_MS(15u);
            if (ok && s_audio_ready) { ok = cs46(0x10u, 0xf1u, 0, 0u); SLEEP_MS(8u); }   /* clear */
            if (ok && s_audio_ready) { ok = cs46(0x10u, 0xf5u, 0, 0u); SLEEP_MS(8u); }
            if (ok && s_audio_ready) { ok = cs46(0x0fu, 0xf1u, 0, 0u); SLEEP_MS(8u); }
            ok = ok && s_audio_ready && cs46_1(0x10u, 0xfbu, 0x60u);    /* unmask */
            ok = ok && cs46_1(0x10u, 0xffu, 0xdcu);
            if (!ok) { held = 0; s_btn_bits = 0; SLEEP_MS(200u); continue; }
            s_btn_bits = 0; held = 0; inited = 1;
        }
        if (!cs46(0x10u, 0xf1u, 0, 0u)) {         /* link gone: back off, don't fill the TX pool */
            inited = 0; held = 0; s_btn_bits = 0;
            SLEEP_MS(200u);
            continue;
        }
        SLEEP_MS(8u);
        uint8_t ir = s_btn_bits;
        uint32_t now = hb_time_uptime_ms();
        if (ir) {
            s_btn_bits = 0;
            if (ir & 0x02u)      { vol_step(+8); held = +1; held_since = now; next_rep = now + 500u; }
            else if (ir & 0x01u) { vol_step(-8); held = -1; held_since = now; next_rep = now + 500u; }
            if (ir & 0x10u) held = 0;
        } else if (held) {
            if (now - held_since > 6000u) held = 0;
            else if ((int32_t)(now - next_rep) >= 0) { vol_step(held > 0 ? +8 : -8); next_rep = now + 140u; }
        }
        SLEEP_MS(32u);
    }
}

static void btn_task_start(void)
{
    if (s_task_on || !s_on) return;
    s_task_on = 1;
    void *t = ((void *(*)(void))OS_TASK_ALLOC)();
    if (!t) return;
    ((void (*)(void *, const char *))OS_TASK_NAME)(t, "EarPodsTask");
    ((void (*)(void *, uint32_t, void *, uint32_t, void (*)(void)))OS_TASK_INIT)
        (t, 8u, s_task_stack, sizeof s_task_stack, earpods_task);
    ((void (*)(void *))OS_TASK_START)(t);
}

/* ---- hooks ---- */
static void acc_alert_hook(void *self, uint32_t show, uint32_t screen_id, uint32_t layout_id)
{
    /* "This accessory is not supported" (0x0dad098e, portrait / landscape layouts) */
    if (show && screen_id == 0x0dad098eu && (layout_id == 0x0dad081au || layout_id == 0x0dad081bu))
        return;
    ((void (*)(void *, uint32_t, uint32_t, uint32_t))TRAMP_OF(s_acc_alert_tramp))(self, show, screen_id, layout_id);
}

/* screen lock: the stock code tears the MikeyBus link down and toggles a 30-pin display GPIO */
static int mb_sleep_hook(void)
{
    if (acc_is_earpods() || s_mb_routed) return 0;
    if (!*(volatile uint8_t *)(ACC_FLAGS + 0xb1u)) return 19;
    ((void (*)(void))MB_SLEEP_INNER)();
    return 0;
}

static int mb_disp_state_hook(uint32_t state)
{
    uint8_t on = (state >= 2u) ? 1u : 0u;
    volatile uint8_t *fl = (volatile uint8_t *)ACC_FLAGS;
    if (fl[0xe0u] == on) return 0;
    fl[0xe0u] = on;
    if (!fl[0xb1u]) return 19;
    if (acc_is_earpods() || s_mb_routed) return 0;
    ((void (*)(uint32_t))MB_DISP_GPIO)(on);
    return 0;
}

/* audio_player_set_route: while the accessory is in use, "iPod" (route 0, the jack) means the
 * accessory. That covers picking iPod in the output list with Bluetooth connected, and Bluetooth
 * turning off. Our own switch back to the jack clears s_mb_routed first, so it passes through. */
static void route_hook(void *player, uint32_t route, uint32_t arg)
{
    if (route == 0u && s_on && s_mb_routed && ((int (*)(void))TS_CONDET)() && acc_is_earpods() &&
        *(volatile uint8_t *)(ACC_FLAGS + 0xb1u) == 1u)
        route = 1u;
    ((void (*)(void *, uint32_t, uint32_t))TRAMP_OF(s_route_tramp))(player, route, arg);
}

/* TriStar writes: a real unplug (detach handler or a rejection) switches back to the jack;
 * the MikeyBus TX sequence is reset so the next plug-in's GetDeviceInfo is answered. */
static int ts_write_hook(uint32_t reg, uint32_t val)
{
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    int r = ((int (*)(uint32_t, uint32_t))TRAMP_OF(s_ts_write_tramp))(reg, val);
    if ((reg & 0xffu) == 0x01u && (val & 0xffu) == 0x00u && (lr == TS_DETACH_LR || lr == ACC_REJECT_LR)) {
        *(volatile uint8_t *)MB_TX_SEQ = 0u;
        if (s_mb_routed) set_route(0u);
        hb_dock_on_detach();
    } else if ((reg & 0xffu) == 0x01u && (val & 0xffu) == 0x0bu &&
               !s_mb_routed && *(volatile uint8_t *)ACC_STATE_BYTE < 3u) {
        *(volatile uint8_t *)MB_TX_SEQ = 0u;
        s_unplug_pause_req = 0;
    }
    return r;
}

/* the accessory ACKed one of our packets; once the EarPods are accepted and the link is up,
 * route the player to them */
static void mb_gotack_hook(uint32_t seq)
{
    s_mb_ack_cnt++;
    ((void (*)(uint32_t))TRAMP_OF(s_mb_gotack_tramp))(seq);
    if (s_on && !s_mb_routed && seq >= 0x04u && *(volatile uint8_t *)(ACC_FLAGS + 0xb1u) == 1u &&
        *(volatile uint8_t *)ACC_STATE_BYTE == 3u && acc_is_earpods())
        set_route(1u);
}

/* RX control packets: collect the remote's interrupt status (poll reply 0xf2 / unsolicited 0xf0) */
static int mb_ack_hook(void)
{
    const uint8_t *rx = (const uint8_t *)MB_RXBUF;
    if (rx[2] == 0xffu && rx[7] == 0x10u && (rx[6] == 0xf2u || rx[6] == 0xf0u) && rx[8])
        s_btn_bits |= rx[8];
    return ((int (*)(void))TRAMP_OF(s_mb_ack_tramp))();
}

/* UI task (touch hook): pause after an unplug and keep the route in step with the link */
void hb_earpods_ui_poll(void)
{
    if (!s_on) return;
    if (s_unplug_pause_req) { s_unplug_pause_req = 0; mp_pause(); }
    if (*(volatile uint32_t *)DISKMODE_INSTANCE) return;
    uint8_t acc_ok = *(volatile uint8_t *)(ACC_FLAGS + 0xb1u);
    uint8_t mb_st  = *(volatile uint8_t *)ACC_STATE_BYTE;
    if (!s_mb_routed && acc_ok == 1u && mb_st == 3u && acc_is_earpods()) set_route(1u);
    else if (s_mb_routed && (acc_ok == 0u || mb_st == 0u)) set_route(0u);
}

/* ---- install ----
 * Kernel SVC #70 selectors 0/1 disable / restore IRQ+FIQ. Several hooked prologues straddle an
 * I-cache line, so the patches are written with interrupts off and the L1 I-cache is evicted by
 * running a temporary 1 MB NOP sled (cache maintenance by SVC only cleans the D-cache); without
 * this a driver task could run a half-patched prologue at boot. */
static inline uint32_t irq_disable(void)
{
    register uint32_t r0  __asm__("r0")  = 0u;
    register uint32_t r12 __asm__("r12") = 0u;
    __asm__ volatile("svc #70" : "+r"(r0), "+r"(r12) : : "r1", "r2", "r3", "cc", "memory");
    return r0;
}
static inline void irq_restore(uint32_t flags)
{
    register uint32_t r0  __asm__("r0")  = flags;
    register uint32_t r12 __asm__("r12") = 1u;
    __asm__ volatile("svc #70" : "+r"(r0), "+r"(r12) : : "r1", "r2", "r3", "cc", "memory");
}

static void patch(uint32_t fn, void *hook, uint8_t *tramp, const uint8_t *stock, uint32_t n)
{
    if (!memcmp((const void *)fn, stock, n)) hb_silver_patch_function_stock(fn, hook, tramp, stock, n);
}

int hb_earpods_fix(void)
{
    static uint8_t installed;
    if (installed) return s_on ? 2 : 0;
    installed = 1;
    if (hb_fs_exists(EARPODS_OFF_PATH) || hb_fs_exists(EARPODS_OFF_ALT_PATH)) return 0;
    /* every hook site must hold the stock bytes, or nothing is changed */
    if (memcmp((const void *)TS_WRITE, TS_WRITE_STOCK, 10) || memcmp((const void *)MB_ACK, MB_ACK_STOCK, 12) ||
        memcmp((const void *)MB_GOTACK, MB_GOTACK_STOCK, 10) || memcmp((const void *)VOL_SET, VOL_SET_STOCK, 10) ||
        *(volatile uint32_t *)CODEC_EN_SLOT != CODEC_EN_STOCK)
        return 0;

    uint32_t sled_bytes = 1024u * 1024u;
    void *sled_raw = hb_os_alloc(sled_bytes + 32u);
    if (!sled_raw) { sled_bytes = 512u * 1024u; sled_raw = hb_os_alloc(sled_bytes + 32u); }
    uint32_t *sled = 0;
    if (sled_raw) {
        sled = (uint32_t *)(((uintptr_t)sled_raw + 31u) & ~(uintptr_t)31u);
        uint32_t nwords = sled_bytes / 4u;
        for (uint32_t i = 0; i + 1u < nwords; i++) sled[i] = 0xE1A00000u;   /* ARM mov r0, r0 */
        sled[nwords - 1u] = 0xE12FFF1Eu;                                     /* ARM bx lr      */
        hb_icache_invalidate((uint32_t)(uintptr_t)sled, sled_bytes);
    }

    uint32_t flags = irq_disable();
    if (acc_unlock()) {
        s_on = 1;
        patch(AUDIO_SET_ROUTE & ~1u, (void *)&route_hook, s_route_tramp, ROUTE_STOCK, 10);
        patch(VOL_SET, (void *)&vol_set_hook, s_vol_set_tramp, VOL_SET_STOCK, 10);
        patch(TS_WRITE, (void *)&ts_write_hook, s_ts_write_tramp, TS_WRITE_STOCK, 10);
        patch(MB_ACK, (void *)&mb_ack_hook, s_mb_ack_tramp, MB_ACK_STOCK, 12);
        patch(MB_GOTACK, (void *)&mb_gotack_hook, s_mb_gotack_tramp, MB_GOTACK_STOCK, 10);
        patch(ACC_ALERT_SHOW, (void *)&acc_alert_hook, s_acc_alert_tramp, ACC_ALERT_STOCK, 12);
        patch(MB_SLEEP_FN, (void *)&mb_sleep_hook, s_mb_sleep_tramp, MB_SLEEP_STOCK, 10);
        patch(MB_DISP_FN, (void *)&mb_disp_state_hook, s_mb_disp_tramp, MB_DISP_STOCK, 10);
        volatile uint32_t *pslot = (volatile uint32_t *)(MP_VTABLE + 0x110u);
        uint32_t cur = *pslot;
        if ((cur & ~1u) >= FW_LO && (cur & ~1u) < FW_HI) {
            s_mp_pause_orig = cur;
            *pslot = (uint32_t)(uintptr_t)(void *)mp_pause_hook | 1u;
        }
        *(volatile uint32_t *)CODEC_EN_SLOT = (uint32_t)(uintptr_t)(void *)codec_en_hook | 1u;
    }
    __asm__ volatile("dsb sy\n\tisb sy" : : : "memory");
    if (sled) ((void (*)(void))(uintptr_t)sled)();
    __asm__ volatile("isb sy" : : : "memory");
    irq_restore(flags);
    if (sled_raw) hb_os_free(sled_raw);

    if (s_on) btn_task_start();        /* boot re-attach, unplug pause, remote buttons */
    return s_on ? 1 : 0;
}
