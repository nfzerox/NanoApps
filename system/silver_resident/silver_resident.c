/* silver_resident — the resident system daemon. It stays in the OS address
 * space to host every homebrew app on the home screen.
 *
 * It is a relocatable .hbapp (/Library/resident.hbapp) that the firmware bootstrap
 * (system/disk_bootstrap) loads into its own OS-heap block, once per boot. It
 * owns NO fixed DRAM: 0x0910xxxx-0x094xxxxx is all live OS heap, so every
 * trampoline, vtable copy, timer object, flag and the trace ring lives in this
 * image's .bss, and the state apps share is one hb_shared_t (hb_shared.h)
 * passed to each app's entry.
 *
 * It installs a small set of OS hooks:
 *   - home controller action dispatch slot (vtable 0x087cb9dc, +0x190): runs in
 *     UI-task context; (re)registers the on-disk app pack (/Library/AllApps.pack)
 *     and builds the launch registry. Forwards to the original 0x082ae8dd.
 *   - raw message hook: claims our "sbitem.hb." taps and launches the app.
 *   - the resource-DB lookup trampoline: serves our compiled screen DB for our
 *     id range, forwarding everything else.
 *   - the touch manager's touch-posting entry: latches a touch mailbox the surface indev reads.
 *   - triple click Home: screenshot / screen-record.
 *   - the template's layer-creation hook: injects the app's framebuffer surface.
 *
 * On launch the resident provides the surface (framebuffer + present + touch +
 * clock); the app's statically-linked SDK runtime owns its own loop. Per-app
 * identity (ids, screen/layout, label, icon) comes from the pack's launch
 * records, so nothing here is hardcoded per app.
 */
#include "hb_sdk.h"
#include "compat_fixes.h"
#include "bt_serial.h"
#include "hb_silver_res.h"
#include "hb_silver_uitask.h"
#include "hb_silver_icon.h"
#include "hb_silver_app.h"
#include "hb_silver_gfx.h"
#include "hb_reloc.h"
#include "hb_app_api.h"
#include "hb_touch_mb.h"
#include "touch_latch.h"
#include "hb_heap.h"
#include "hb_record.h"
#include "hb_app_bundle.h"
#include "hb_app_catalog.h"
#include "hb_shared.h"
#include "hb_nettest.h"
#include "hb_sysfx.h"
#include "hb_net.h"
#include "hb_tether.h"

/* ---- netd: Bluetooth tethering daemon (system/netd) -------------------------
 * Loaded from /Library/netd.hbapp the first time an app asks for networking and
 * kept for the rest of the boot: its threads and Bluetooth callbacks must never
 * point into freed memory. Runs on the UI task (hb_net() callers). */
#define NETD_PATH "/Library/netd.hbapp"

static const hb_net_api_t *s_net_api;
static uint8_t s_net_load_failed;
static uint8_t s_tr_unload;          /* netd is shutting down; see hb_tr_unload_step() */
static uint8_t s_tr_screen_seen;     /* the Tethering screen refreshed since the last clock tick */
static int8_t  s_tr_saved_on = -1;   /* saved switch, read from disk once (hb_tr_saved_on) */
/* ---- Services netd's TLS asks of the host: the clock and physical entropy ----------- */

static int32_t hb_days_from_civil(int32_t y, int32_t m, int32_t d)
{
    int32_t era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* The iPod's clock (local time) as Unix seconds; 0 when it reads as unset. */
static uint32_t hb_host_unix_time(void)
{
    hb_rtc_time_t t;
    int32_t days;
    hb_rtc_read(&t);
    if (t.year < 2020 || t.year > 2099 || t.month < 1 || t.month > 12 || t.day_of_month < 1 ||
        t.day_of_month > 31 || t.hours > 23 || t.minutes > 59 || t.seconds > 59)
        return 0;
    days = hb_days_from_civil(t.year, t.month, t.day_of_month);
    return days < 0 ? 0 : (uint32_t)days * 86400u + (uint32_t)t.hours * 3600u +
                              (uint32_t)t.minutes * 60u + t.seconds;
}

/* There is no hardware random generator we can reach, so the TLS random generator is
 * seeded from physical noise: the accelerometer's and battery monitor's least
 * significant bits, the jitter of the microsecond counter against cache and bus
 * timing, the clock, and addresses. TLS hashes this (SHA-512) before use. */
static uint32_t s_ent_pool[8], s_ent_ctr;

static void hb_ent_absorb(uint32_t x)
{
    uint32_t i = s_ent_ctr++ & 7u;
    uint32_t v = s_ent_pool[i] ^ x;
    v = ((v << 7) | (v >> 25)) * 0x9e3779b1u;
    s_ent_pool[i] = v ^ (v >> 15) ^ s_ent_pool[(i + 3u) & 7u];
}

static void hb_host_entropy(uint8_t *out, uint32_t len)
{
    volatile uint32_t sink[16];
    int32_t acc[3];
    uint32_t i, k, last = hb_time_uptime_us();
    for (k = 0; k < 24; k++) {
        for (i = 0; i < 40; i++) {                  /* timer jitter against memory timing */
            uint32_t now = hb_time_uptime_us();
            sink[(now ^ i) & 15u] = now + i;
            hb_ent_absorb(now - last + sink[(i * 5u) & 15u]);
            last = now;
        }
        hb_accel_read_raw((int32_t *)acc);
        hb_ent_absorb((uint32_t)acc[0]); hb_ent_absorb((uint32_t)acc[1]); hb_ent_absorb((uint32_t)acc[2]);
    }
    hb_ent_absorb(hb_battery_voltage_mv());
    hb_ent_absorb(hb_host_unix_time());
    hb_ent_absorb((uint32_t)(uintptr_t)sink);
    for (i = 0; i < len; i += 4) {
        uint32_t w = 0x6a09e667u ^ i;
        for (k = 0; k < 8; k++) {
            w ^= s_ent_pool[k];
            w = (w ^ (w >> 16)) * 0x85ebca6bu;
            w = (w ^ (w >> 13)) * 0xc2b2ae35u;
            w ^= w >> 16;
        }
        hb_ent_absorb(w ^ hb_time_uptime_us());
        for (k = 0; k < 4 && i + k < len; k++)
            out[i + k] = (uint8_t)(w >> (8u * k));
    }
}

static void hb_netd_trace(const char *tag, uint32_t a, uint32_t b)
{
    hb_trace_log(tag, a, b);
}

static hb_netd_host_t s_netd_host = { HB_NETD_HOST_MAGIC, 3u, hb_netd_trace,
                                     hb_host_unix_time, hb_host_entropy, 0, hb_fs_read };

static void *s_net_arena;          /* netd's image, freed again when it unloads */

static const hb_net_api_t *hb_net_get(void)
{
    if (s_net_api || s_net_load_failed)
        return s_net_api;
    void *arena = 0;
    uint8_t *base = 0;
    uint32_t len = 0, span = 0, image = 0, version = 0;
    void *entry = hb_reloc_load_file_checked_at(NETD_PATH, 0, &arena, &len, &base, &span,
                                                &image, &version);
    if (!entry) {
        uint32_t st = hb_reloc_file_status();
        hb_trace_log("NETDLOAD", st, len);
        /* A missing file may be installed later this boot; anything else
         * (checksum, ABI, allocation) will not fix itself. */
        if ((st >> 24) != 1u && (st >> 24) != 3u)   /* 3 = no room right now: may work later */
            s_net_load_failed = 1;
        return 0;
    }
    const hb_net_api_t *api = ((hb_netd_entry_t)entry)(&s_netd_host);
    if (!api || api->magic != HB_NET_API_MAGIC || api->version < HB_NET_API_VERSION ||
        api->size < HB_NET_API_V1_SIZE) {
        /* Keep the arena: the image may already have started something. */
        hb_trace_log("NETDBAD ", (uint32_t)(uintptr_t)api, api ? api->version : 0);
        s_net_load_failed = 1;
        return 0;
    }
    hb_trace_log("NETDOK  ", (uint32_t)(uintptr_t)base, span);
    s_net_api = api;
    s_net_arena = arena;
    return api;
}

#define HB_MAX_APPS 64   /* registrar arrays + pagination cap (6/page x 10 pages) */

/* The direct-cave boot candidate leaves a read-only C6 reporter at this
 * firmware-owned address.  Guard every write with its magic so this resident
 * remains harmless when launched by an older/public bootstrap. */
#define BOOT_REPORT_BASE             0x086c9b84u
#define BOOT_REPORT_MAGIC_OFFSET     0x2cu
#define BOOT_REPORT_MAGIC            0x32505452u
#define BOOT_REPORT_RESIDENT_OFFSET  0x50u
#define BOOT_REPORT_REGISTER_OFFSET  0x54u
#define BOOT_REPORT_APP_COUNT_OFFSET 0x58u
#define BOOT_REPORT_PRELOAD_OFFSET   0x5cu
#define BOOT_REPORT_FAILMASK_OFFSET  0x60u
#define BOOT_REPORT_LAUNCH_OFFSET    0x64u
#define BOOT_REPORT_APP_ID_OFFSET    0x68u
#define BOOT_REPORT_APP_KIND_OFFSET  0x6cu
#define BOOT_REPORT_ENTRY_OFFSET     0x70u
#define BOOT_REPORT_HEAP_BOOT_FREE_OFFSET    0xa0u
#define BOOT_REPORT_HEAP_BOOT_LARGEST_OFFSET 0xa4u
#define BOOT_REPORT_LAUNCH_COUNT_OFFSET      0xa8u
#define BOOT_REPORT_LAUNCH_LOG_OFFSET        0xacu
#define BOOT_REPORT_LAUNCH_LOG_WORDS         5u
#define BOOT_REPORT_LAUNCH_LOG_CAPACITY      8u

static int hb_boot_report_live(void)
{
    return *(volatile uint32_t *)(BOOT_REPORT_BASE + BOOT_REPORT_MAGIC_OFFSET) ==
           BOOT_REPORT_MAGIC;
}

static void hb_boot_report(uint32_t offset, uint32_t value)
{
    if (!hb_boot_report_live())
        return;
    *(volatile uint32_t *)(BOOT_REPORT_BASE + offset) = value;
    __asm__ volatile("dsb sy" : : : "memory");
}

enum hb_launch_report_result {
    HB_LAUNCH_LOAD_FAILED = 1,
    HB_LAUNCH_NEW_STARTED = 2,
    HB_LAUNCH_REUSED_STARTED = 3,
    HB_LAUNCH_NEW_ENTRY_FAILED = 4,
    HB_LAUNCH_REUSED_ENTRY_FAILED = 5,
};

static uint32_t s_launch_report_count;

/* Each bounded record is: sequence, app id, result, free heap, largest block. */
static void hb_report_launch_memory(uint32_t app_id, uint32_t result)
{
    if (!hb_boot_report_live())
        return;
    uint32_t sequence = ++s_launch_report_count;
    uint32_t index = (sequence - 1u) % BOOT_REPORT_LAUNCH_LOG_CAPACITY;
    uint32_t offset = BOOT_REPORT_LAUNCH_LOG_OFFSET +
        index * BOOT_REPORT_LAUNCH_LOG_WORDS * 4u;
    hb_boot_report(BOOT_REPORT_LAUNCH_COUNT_OFFSET, sequence);
    hb_boot_report(offset + 0u, sequence);
    hb_boot_report(offset + 4u, app_id);
    hb_boot_report(offset + 8u, result);
    hb_boot_report(offset + 12u, hb_os_heap_free());
    hb_boot_report(offset + 16u, hb_os_heap_largest());
}

/* The state apps share with us (touch mailbox, aux block, Screenshot toggles,
 * trace logger). hb_shared points here from the first line of payload_entry. */
static hb_shared_t s_shared;

/* The apps come from the on-disk pack — ids, labels, and icons live in each
 * launch record, not here. Setup runs in the (proven-stable) ACTION hook; the
 * RAW-MESSAGE hook claims our taps; the icon registrar EXTENDS the bitmap cache
 * table and serves our bitmaps at appended ids past the OS range. */
static uint8_t s_hooks_patched;   /* firmware function patches applied (action_hook) */

/* The trace ring lives in our .bss and is published through the C6/98 boot
 * report for host reads. On the next boot, entry can also find
 * the PREVIOUS boot's ring by scanning DRAM (DRAM survives a panic reboot),
 * copy it here, and let action_hook write the copy to disk — one write per boot,
 * never on the UI event path. Decode with tools/decode_lasttrace.py. */
#define LASTTRACE_PATH  "/Library/lasttrace.bin"
static uint32_t s_trace_ring[HB_TRACE_BYTES / 4u] __attribute__((aligned(16)));
static uint32_t s_prev_ring[HB_TRACE_BYTES / 4u] __attribute__((aligned(16)));
static uint8_t  s_prev_found;     /* s_prev_ring holds the previous boot's ring */

static void save_last_trace(void)
{
    /* This candidate has a host-readable boot reporter, so avoid the legacy
     * one-write-per-boot trace file during the controlled untether test. */
    if (hb_boot_report_live())
        return;
    if (!s_prev_found)
        return;
    s_prev_found = 0;
    hb_fs_write(LASTTRACE_PATH, s_prev_ring, HB_TRACE_BYTES);
    s_prev_ring[0] = 0;           /* a stale copy must not win a later scan */
}

/* Our OWN screen: a precompiled resource DB (SCRN/SCST/SLst/...) for
 * HBCustom_Screen, injected into the chain so the factory can build it (the
 * template's canvas is empty, so our injected view is the only content). The DB
 * ships inside the app pack; hb_app_register_pack registers it using the object
 * + chain-node storage below. */
static uint8_t s_silverdb_obj[0x100]  __attribute__((aligned(8)));  /* resource-db object */
static uint8_t s_silverdb_node[0x100] __attribute__((aligned(8)));  /* its chain node     */
#define SILVERDB_OBJ   ((void *)s_silverdb_obj)
#define SILVERDB_NODE  ((void *)s_silverdb_node)

/* Function-patch trampolines (the callable originals): the relocated stock
 * prologue plus a jump back. Code, in our .bss — this heap block is where the
 * OS already runs every app from. */
static uint8_t s_getres_tramp[32]      __attribute__((aligned(8)));
static uint8_t s_posttouch_tramp[32]   __attribute__((aligned(8)));
static uint8_t s_dtts_tramp[24]        __attribute__((aligned(8)));
static uint8_t s_batt_level_tramp[16]  __attribute__((aligned(8)));
static uint8_t s_batt_status_tramp[16] __attribute__((aligned(8)));
#define TRAMP(t)  ((uint32_t)(uintptr_t)(t) | 1u)

/* Screen/layout ids come from each app's launch record (the bundle), so the
   resident doesn't hardcode them. The compiled resource DB (tools/screens) has one
   surface screen 229474306 / layout 229474305. */
#define OUR_ID_BASE    0x0dad8000u   /* our resource id base (above OS's range)*/

/* The screen factory reads SCRN/SCST/template from the main SilverDB
 * (the resource-DB lookup), not the UI-task chain we publish into, so our
 * screen is invisible to it. the resource getter is a direct bl, no
 * vtable slot, so we patch its entry (function trampoline) to serve our ids
 * from our injected DB. Its prologue (0x08409e86: push;mov;ldrb;mov;mov) is
 * position-independent for 10 bytes (first branch at +0x0e). */
#define ADDR_GETRESOURCE   0x08409e86u
#define GETRES_PROLOGUE0   0xb5f8u    /* 'push {r3-r7,lr}' — unpatched marker  */
static const uint8_t GETRES_STOCK[10] = {
    0xf8, 0xb5, 0x04, 0x46, 0x00, 0x78, 0x1d, 0x46, 0x0e, 0x46
};

typedef const void *(*getres_t)(void *db, uint32_t type, long id, uint32_t *size);

/* Settings -> Tethering row (see re/SETTINGS_UI.md): the stock Settings menu
 * keeps an unused conditional row (style +6, shown only when [self+0xf1] is set,
 * i.e. with a sports kit). We lend that style to a Tethering row when the flag is
 * clear, serve its label string ourselves and open the Tethering screen on tap. */
#define SET_STR_TYPE     0x53747220u              /* 'Str ' resource type */
#define SET_LABEL_ID     0x0dad11cau              /* text source of style +6 */
static const char SET_LABEL_TEXT[] = "Tethering";
static volatile uint8_t s_teth_row_on;            /* the row being built is ours */

/* Native Tethering screen: the stock Settings > Music list (MUS_* below), pushed as
 * usual, with its rows, labels and taps taken over for our instance. Each row reuses
 * one of Music's cell styles and its text is served as the 'Str' resource that style
 * asks for, only while our screen builds it. */
#define TR_TEXT           40
#define TR_ROWS           4
#define TR_MAX_PHONES     3
static char s_tr_label[TR_ROWS][TR_TEXT];
static char s_tr_value[TR_ROWS][TR_TEXT];
static void *volatile s_tr_cntlr;                   /* our Music-class instance, 0 when not on screen */
static volatile uint8_t s_tr_push;                  /* creating our instance right now */
static uint32_t s_tr_table_id = 0x0dad2005u;        /* table view id (learned from taps) */
/* Music's cell styles ask for these 'Str' ids (see re/SETTINGS_UI.md). */
#define STR_TITLE         0x0dad109du              /* "Music": the screen title */
static const char TR_TITLE[] = "Tethering";
#define STR_SW_LABEL      0x0dad10a9u
#define STR_ROW_LABEL     0x0dad10a8u
#define STR_ROW_VALUE     0x0dad10ebu
#define STR_INFO_LABEL    0x0dad10a3u
#define STR_INFO_VALUE    0x0dad110bu


__attribute__((section(".text.hook"), used, noinline))
static const void *getres_hook(void *db, uint32_t type, long id, uint32_t *size)
{
    /* serve our compiled screen's resources (our id range) from our injected DB
     * — which the main SilverDB lacks; forward everything else unchanged. */
    if ((uint32_t)id >= OUR_ID_BASE) {
        const void *r = ((getres_t)TRAMP(s_getres_tramp))(SILVERDB_OBJ, type, id, size);
        if (r)
            return r;
    }
    if (type == SET_STR_TYPE && s_tr_push && id == (long)STR_TITLE) {
        /* The navigation title is read while the screen is created. */
        if (size) *size = sizeof TR_TITLE;
        return TR_TITLE;
    }
    if (type == SET_STR_TYPE && s_tr_cntlr) {
        /* Each of our three styles asks for its own ids, so the text is chosen by id
         * (the table re-reads it when a row is pressed, outside the cell call). */
        const char *t = 0;
        if (id == (long)STR_SW_LABEL) t = s_tr_label[0];
        else if (id == (long)STR_ROW_LABEL) t = s_tr_label[1];
        else if (id == (long)STR_ROW_VALUE) t = s_tr_value[1];
        else if (id == (long)STR_INFO_LABEL) t = s_tr_label[2];
        else if (id == (long)STR_INFO_VALUE) t = s_tr_value[2];
        if (t) {
            uint32_t n = 0;
            while (t[n]) n++;
            if (size) *size = n + 1u;
            return t;
        }
    }
    if (type == SET_STR_TYPE && s_teth_row_on) {
        if (id == (long)SET_LABEL_ID) {
            if (size) *size = sizeof SET_LABEL_TEXT;
            return SET_LABEL_TEXT;
        }
    }
    return ((getres_t)TRAMP(s_getres_tramp))(db, type, id, size);
}

/* Event-path touch: hook the touch manager's touch-posting entry (called for EVERY touch event,
 * before it drains the hardware touch list). We read the raw touch list at
 * that moment and LATCH a mailbox the LVGL surface indev reads — so a tap is
 * never missed (vs polling the transient list, which only caught ~1/4 of taps).
 * Mailbox: [magic, x, y, pressed] in s_shared.touch (read by hb_touch_mb.c);
 * the sample latched is the newest one queued (touch_latch.h). */
#define ADDR_POSTTOUCH     0x084a27f6u
#define POSTTOUCH_PROLOGUE 0xe92du        /* 'stmdb sp!,{r1-r9,lr}' — unpatched   */
static const uint8_t POSTTOUCH_STOCK[12] = {
    0x2d, 0xe9, 0xfe, 0x43, 0x04, 0x46, 0x00, 0x68,
    0xd0, 0xf8, 0xc4, 0x10
};
#define TOUCH_LIST_HEAD    0x089a5298u
#define TOUCH_MB_MAGIC     HB_TOUCH_MB_MAGIC
typedef int (*posttouch_t)(void *self);

__attribute__((section(".text.hook"), used, noinline))
static int hb_posttouch_hook(void *self)
{
    volatile int32_t *mb = s_shared.touch;
    int32_t x, y, pressed;
    int r = hb_tl_pick((volatile hb_tl_word *)TOUCH_LIST_HEAD, &x, &y, &pressed);
    if (r > 0) {
        mb[1] = x;
        mb[2] = y;
        mb[3] = pressed;
        mb[0] = (int32_t)TOUCH_MB_MAGIC;
    } else if (r == 0) {
        mb[3] = 0;                                   /* no touch -> released */
        mb[0] = (int32_t)TOUCH_MB_MAGIC;
    }
    /* Every queue's newest sample, for apps that track more than one finger
     * (hb_shared_t.touch_snap). The mailbox above is unchanged. */
    for (uint32_t q = 0; q < 8u; q++)
        hb_tl_newest((volatile hb_tl_word *)(TOUCH_LIST_HEAD + q * 0x18u),
                     s_shared.touch_snap.finger[q]);
    s_shared.touch_snap.seq++;
    s_shared.touch_snap.magic = HB_TOUCH_SNAP_MAGIC;
    hb_dock_ui_poll();
    hb_earpods_ui_poll();
    return ((posttouch_t)TRAMP(s_posttouch_tramp))(self);
}

/* System-wide screenshot on triple-click Home.
 *
 * The OS already has a display-capture entry at 0x08240860: it grabs the display
 * and writes /screenshotNNNN.bmp. Home triple-click lands in a handler at 0x08241750
 * that routes to Accessibility. We re-aim that handler's entry at the hook below:
 * when the RAM toggle is set, capture a screenshot (the handler's `self` is the
 * global home controller, so we invoke the capturer at 0x08240860 on it directly);
 * otherwise we fall back to the stock Accessibility path.
 *
 * We reimplement the original rather than forward through a trampoline because its
 * prologue (push {r4,lr}; bl …; cbz …) has PC-relative ops that can't be relocated
 * verbatim. The reimplementation follows the disassembled original: read the current
 * springboard view (0x083f4dfc); if there is none, or it is not in edit mode (its
 * vtable slot at +0x268 reports false), invoke the OS accessibility-shortcut
 * handler. The toggle is s_shared.screenshot_mode, which the Screenshot app
 * writes (screenshot mode again after every boot). */
#define A_HOME_TRIPLE         0x08241750u  /* Home triple-click handler entry             */
#define A_SCREENSHOT_KEY      0x08240860u  /* display-capture entry (self = controller)   */
#define A_GET_CUR_SBVIEW      0x083f4dfcu  /* read the current springboard view           */
#define SBVIEW_EDITING_OFF 0x268u       /* slot we read as the edit mode flag (the original gates on its false return) */
#define A_ACCESS_GETINST      0x082a80f4u  /* OS accessibility-shortcut handler getter    */
#define A_ACCESS_ON_TRIPLE    0x082a82a0u  /* accessibility triple-click handler(self)    */

typedef void *(*getvoid_t)(void);
typedef int   (*int_self_t)(void *self);
typedef void  (*void_self_t)(void *self);

/* Screen-recording capture hooks the singleton's message handler — a hot path
 * (every system message). Set HB_REC_INTERCEPT to 0 to compile out the intercept
 * entirely (the timer hook, its install, and the record branch below); screenshots
 * still work, recording just becomes unavailable. */
#ifndef HB_REC_INTERCEPT
#define HB_REC_INTERCEPT 0
#endif

#if HB_REC_INTERCEPT
static void hb_rec_timer_arm(void);   /* defined below (with the capture timer)     */
#endif

__attribute__((section(".text.hook"), used, noinline))
static void hb_home_triple_hook(void *self)
{
    uint8_t mode = s_shared.screenshot_mode;  /* 0 off,1 shot,2 rec */
    if (mode == 1u) {
        ((void_self_t)(A_SCREENSHOT_KEY | 1u))(self);   /* /screenshotNNNN.bmp */
        return;
    }
#if HB_REC_INTERCEPT
    if (mode == 2u) {                                   /* toggle a screen recording */
        if (hb_record_active())
            hb_record_stop();
        else if (hb_record_start())
            hb_rec_timer_arm();
        return;
    }
#endif
    {
        void *cur_view = ((getvoid_t)(A_GET_CUR_SBVIEW | 1u))();
        int editing = 0;
        if (cur_view) {
            uint32_t *vt = *(uint32_t **)cur_view;
            editing = ((int_self_t)(vt[SBVIEW_EDITING_OFF / 4u] | 1u))(cur_view);
        }
        if (!cur_view || editing == 0) {
            void *acc = ((getvoid_t)(A_ACCESS_GETINST | 1u))();
            if (acc)
                ((void_self_t)(A_ACCESS_ON_TRIPLE | 1u))(acc);
        }
    }
}

/* "Demo bar" 9:41 status-bar clock (a Screenshot-app toggle, for pretty shots).
 * The springboard status-bar clock is text drawn by an OS date/time-to-string
 * formatter (out, size, fmt, dt) for the short-time
 * formats. When the toggle is on we SWAP the date-time arg for a fixed 9:41 and let
 * the original format it (so encoding/locale stay correct); fmt is r3 (4th arg).
 * The status bar uses the 0x084a9adc overload, whose prologue has a PC-relative ldr
 * at +6. Its trampoline redirects that literal load to an adjacent copy, then
 * returns with an absolute jump. Runs per clock re-format (~per minute). */
#define A_DTTS              0x084a9adcu    /* OS date/time-to-string formatter: out buffer, size, format, date-time */
#define DTTS_PROLOGUE       0xe92du        /* stmdb sp!,{...} — unpatched marker               */
static const uint8_t DTTS_RELOCATED[8] = {
    0x2d, 0xe9, 0xff, 0x5f, 0x04, 0x46, 0x02, 0x48
}; /* push; mov r4,r0; ldr r0,[pc,#8] -> trampoline+16 */
#define DTTS_LITERAL 0x084a9c5cu
#define CLOCK_FMT_A         19   /* the two format ids that render the short HH:MM clock     */
#define CLOCK_FMT_B         20   /* string; pinned by watching which id reaches this call    */
typedef int (*dtts_t)(void *self, void *out, unsigned size, int fmt, const void *dt);

/* date-time struct { u8 sec,min,hour,day,mon; u16 year; u8 wday }; the year reads
 * at +6 (the u16 is 2-byte aligned, so +5 is an unused byte). 9:41 AM. */
static const struct { uint8_t s, mi, h, d, mo; uint16_t y; uint8_t w; } k_dt941 =
    { 0, 41, 9, 1, 1, 2026, 1 };

static void hb_pwr_refresh(void);
static void hb_tr_autostart(void);
static void hb_tr_idle_tick(void);
static void hb_tr_unload_step(void);

__attribute__((section(".text.hook"), used, noinline))
static int hb_dtts_hook(void *self, void *out, unsigned size, int fmt, const void *dt)
{
    if (fmt == CLOCK_FMT_A || fmt == CLOCK_FMT_B) {
        hb_pwr_refresh();               /* the bar's clock tick: let the tether icon follow */
        hb_tr_idle_tick();              /* free netd again once Tethering is off */
        hb_tr_autostart();              /* reconnect once per boot if left on */
    }
    if (s_shared.statusbar_demo && (fmt == CLOCK_FMT_A || fmt == CLOCK_FMT_B))
        dt = &k_dt941;
    return ((dtts_t)TRAMP(s_dtts_tramp))(self, out, size, fmt, dt);
}

/* Same "Demo bar" toggle: 100% battery, not charging. the power-status view's update
 * routine draws a level bitmap (chosen from a battery level index) plus a status
 * overlay (chosen from a power-status index — the charging bolt; the 'unknown'
 * status draws no overlay). Plugged into the host the iPod is charging, so it shows
 * full + a bolt. So we force the level to its maximum (full) and the status to
 * 'unknown' (no bolt). Both getters have eight position-independent entry bytes;
 * an eight-byte absolute jump leaves their following branches/literals in place.
 * Like the clock, the icon re-picks on the next power-status update (battery poll). */
#define A_BATT_LEVEL        0x08215684u   /* returns a level index into battery artwork */
#define A_BATT_STATUS       0x08215600u   /* returns a status index for overlay select       */
#define BATT_PROLOGUE       0xb570u       /* push {r4,r5,r6,lr} — unpatched marker     */
static const uint8_t BATT_LEVEL_STOCK[8] = {
    0x70, 0xb5, 0x1e, 0x24, 0xd0, 0xf8, 0x9c, 0x01
};
static const uint8_t BATT_STATUS_STOCK[8] = {
    0x70, 0xb5, 0x05, 0x46, 0x1e, 0x24, 0x95, 0x20
};
#define BATT_LEVEL_FULL     22   /* level index that renders as a full battery (observed)  */
#define BATT_STATUS_NONE    30   /* status index that draws no charge overlay (observed)   */
typedef int (*batt_t)(void *self);

__attribute__((section(".text.hook"), used, noinline))
static int hb_batt_level_hook(void *self)
{
    if (s_shared.statusbar_demo)
        return BATT_LEVEL_FULL;
    return ((batt_t)TRAMP(s_batt_level_tramp))(self);
}

__attribute__((section(".text.hook"), used, noinline))
static int hb_batt_status_hook(void *self)
{
    if (s_shared.statusbar_demo)
        return BATT_STATUS_NONE;
    return ((batt_t)TRAMP(s_batt_status_tramp))(self);
}

typedef int (*rawmsg_t)(void *self, void *msg);
typedef int (*dispatch_t)(void *self, const char *name, void *msg);

/* ---- custom-draw surface on our screen ----
 * Override our view's draw callback (vtable slot +0xbc) so we control its pixels:
 * draw a gradient with the OS gfx primitives (a gfx context, the view's inner
 * focus-rect, a filled rect). This is the foundation for blitting an
 * LVGL/GL buffer here. We can't swap a single slot on the shared view vtable
 * (it'd affect every view), so we copy the vtable, patch draw callback in the copy,
 * and point our view at the copy. */
#define DRAW_SLOT_OFF  0xbcu       /* draw-callback slot (found by overriding it and
                                     watching the view repaint); other slots unmapped */
#define VTABLE_COPY_SIZE   0x800u        /* generous (over-copy is safe; under is not) */
/* A view's vtable pointer points past two ABI header words: offset-to-top and
 * the class's RTTI pointer. The OS dynamic_casts views: with VoiceOver on, every
 * view of a newly shown screen is cast to IViewEditProperty, which reads the RTTI
 * slot. A copy without the header has a NULL RTTI there, so opening any app with
 * VoiceOver on took a data abort (read of 0x4) and rebooted the iPod. Each copy
 * keeps room for the header in front of the slots the view points at. */
#define VTABLE_HDR_WORDS   2u
static uint32_t s_vtable_copy[VTABLE_HDR_WORDS + VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
#define VTABLE_COPY_ADDR   ((uint32_t)(uintptr_t)&s_vtable_copy[VTABLE_HDR_WORDS])   /* our patched vtable copy */
/* The GL view's own vtable copy (see hb_install_gl_draw). */
static uint32_t s_gl_vtable_copy[VTABLE_HDR_WORDS + VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
#define GL_VTABLE_COPY_ADDR ((uint32_t)(uintptr_t)&s_gl_vtable_copy[VTABLE_HDR_WORDS])  /* separate from the custom-draw view's copy */

/* Copy a class vtable, ABI header included, so the copy stays a valid vtable for
 * dynamic_cast/typeid. `dst` and `src` point at the address point (slot 0). */
static void hb_copy_vtable(uint32_t *dst, const uint32_t *src)
{
    unsigned i;
    for (i = 1; i <= VTABLE_HDR_WORDS; i++)
        dst[-(int)i] = src[-(int)i];
    for (i = 0; i < VTABLE_COPY_SIZE / 4u; i++)
        dst[i] = src[i];
}

/* The custom-draw view and the GL view are different classes and BOTH stay
 * alive (cached) on the shared canvas. A single set of saved "real" handlers
 * (message, visibility, destructors, exit) would be overwritten by whichever
 * view was installed last: after a GL app, the custom-draw view forwarded its
 * messages to the GL class's handlers and the iPod rebooted shortly after the
 * next LVGL app opened (found in nano7kit by Shimku). Keep one set per view,
 * chosen by the vtable copy the view runs on. */
#define HB_VIEW_CUSTOM 0u
#define HB_VIEW_GL     1u
static uint32_t hb_view_kind(const void *self)
{
    return (self && *(const uint32_t *)self == GL_VTABLE_COPY_ADDR) ? HB_VIEW_GL
                                                                     : HB_VIEW_CUSTOM;
}
#define A_TGFX_CTOR        0x084243dcu   /* the gfx constructor */
#define A_TGFX_DTOR        0x0841abfcu   /* gfx object destructor */
#define A_FOCUS_EXBORDER   0x084035e4u   /* the view's inner focus-rect (takes a gfx context) */
#define A_LOCALBOUNDS      0x084035b6u   /* the view's inner-bounds (takes a rect) */
#define A_SETPENMODE       0x0841c0e0u   /* the gfx set pen mode */
#define A_VIEW_INVAL       0x08423b44u   /* the view's invalidate — re-schedule a draw */

/* Silver UI-task animation heartbeat (the marquee / animated-bitmap view
 * pattern): an OS timer object bound to our view posts a timer-message to the
 * view's message handler on the ui task (safe, unlike a raw OS init timer callback,
 * which runs off-task and crashed). The handler runs lv_timer_handler + Inval +
 * re-arm. An OS timer object is essentially a timer plus a user-data word. */
#include "hb_silver_timer_addrs.h"
static uint8_t  s_timer[128] __attribute__((aligned(8)));   /* OS timer object storage */
static uint32_t s_timer_magic;           /* TIMER_MAGIC while our timer is live    */
#define TIMER_ADDR         ((void *)s_timer)
#define TIMER_MAGIC        0x54494d52u   /* 'TIMR' */
#define TIMER_PERIOD_MS    8u           /* ~60 fps redraw heartbeat                */
#define CLTIMERMSG         16u           /* timer message type (the message type field, NOT timer message) */
#define MSG_FTYPE_OFF      4u            /* the message type field (after the vtable ptr)      */
#define MSG_SLOT_OFF 0x40u         /* view message-handler slot (we patch it to catch messages) */
#define DTOR0_SLOT_OFF     0x00u         /* two adjacent teardown-like slots at +0x00/+0x04; we save */
#define DTOR1_SLOT_OFF     0x04u         /* and chain both rather than guess which one the OS calls  */
#define VIS_SLOT_OFF  0xecu         /* show/hide slot (bool arg; we stop on hide) */
#define EXIT_SLOT_OFF 0x104u

/* The custom-draw surface: an ARGB-8888 framebuffer WE own, blitted into the view each
 * draw via the native image-view copy path (hb_silver_gfx). The launched app's
 * LVGL/GL/raw backend renders into this buffer; if no app blob is active we fall
 * back to a test pattern (the blit is clipped + animated by the OS regardless).
 *
 * CRITICAL: the buffer is allocated from the OS HEAP (the OS allocator), not a
 * hand-picked DRAM address. SDRAM 0x08000000..0x0A000000 is one heap that grows
 * upward; a fixed high address like 0x092xxxxx is live heap the OS hands to
 * transition layers, so writing a framebuffer there corrupts the compositor and
 * crashes on the next composite (e.g. the quit zoom). The allocator never hands
 * the same block out twice, so a heap buffer is safe while the OS UI is live.
 * The small source device/context live in our zeroed .bss (inside the loaded
 * resident region, which is safe). */
#define FB_W            240
#define FB_H            432       /* nano 7g screen is 240x432 */
#define ADDR_OP_NEW     0x0842d444u   /* the OS heap alloc entry               */

typedef void (*gfx0_t)(void *o);
typedef void (*gfx1p_t)(void *o, void *p);
typedef void (*gfx1i_t)(void *o, int v);
typedef void *(*opnew_t)(unsigned int size);

static uint8_t   s_gfx_dev[HB_GFX_DEVICE_BYTES];   /* source draw-device storage */
static uint8_t   s_gfx_ctx[HB_GFX_CONTEXT_BYTES];  /* source draw-context storage */
static uint32_t *s_fb;                             /* heap framebuffer (NULL until built) */
static uint8_t   s_gfx_ready;                      /* surface built this deploy */

/* Fill the custom-draw framebuffer with a recognisable 2D gradient (R across, G down,
 * B fixed) so the blit's geometry + channel order are obvious on screen. */
static void hb_fill_test_pattern(uint32_t *fb)
{
    int x, y;
    for (y = 0; y < FB_H; y++)
        for (x = 0; x < FB_W; x++) {
            uint32_t rr = (uint32_t)(x * 255 / (FB_W - 1));
            uint32_t gg = (uint32_t)(y * 255 / (FB_H - 1));
            fb[y * FB_W + x] = 0xff000000u | (rr << 16) | (gg << 8) | 0x40u;
        }
}

/* The current CUSTOM_SCREEN app (set on launch). 0 = built-in gradient. */
static uint32_t s_surface_code;
static uint32_t s_surface_code_len;
/* The entry returned by hb_reloc_load_file after the .hbapp is rebased into its
 * own retained heap arena. s_surface_arena points at the current app's arena;
 * the per-app owner remains in s_app_arena[] until reboot. */
static void    *s_surface_reloc_entry;
static void    *s_surface_arena;
/* Executable app arenas are retained for the boot. Only app-owned auxiliary
 * data is deferred until the next launch so the GPU can finish the exit frame. */
static void    *s_pending_free_aux;
#define ADDR_OP_DELETE  0x0842d86cu   /* the OS heap free entry */
typedef void (*opdelete_t)(void *);
static uint32_t s_cur_app_id;       /* app whose binary is currently in the slot */
static uint16_t s_cur_app_kind = HB_APP_KIND_CUSTOM_SCREEN;
static uint8_t  s_cur_exec_load_state; /* 1 = newly loaded, 2 = retained/reused */

/* Reclaim a deferred arena (hb_surface_teardown stashes it here at quit). Only
 * safe once the exit transition that was in flight at quit has finished — i.e. at
 * the next launch, by which point the GPU has flushed the quit app's last frame. */
/* Free the unloading app's HB_APP_AUX_BLOCK (see hb_heap.h) with its arena. */
static void hb_free_app_aux(void)
{
    if (HB_APP_AUX_BLOCK) {
        ((opdelete_t)(ADDR_OP_DELETE | 1u))(HB_APP_AUX_BLOCK);
        HB_APP_AUX_BLOCK = 0;
    }
}

static void hb_surface_drain_pending(void)
{
    if (s_pending_free_aux) {
        ((opdelete_t)(ADDR_OP_DELETE | 1u))(s_pending_free_aux);
        s_pending_free_aux = 0;
    }
}

/* Per-frame function the surface blob returns (e.g. lv_timer_handler) — the
 * resident calls it each draw to advance animations + input, then re-blits. */
typedef void (*surface_frame_t)(void);
static surface_frame_t s_surface_frame;

/* A GL_SURFACE app's per-frame draw fn, returned by its .hbapp entry and called by
 * gl_draw_hook inside the GL view's begin-scene/end-scene. 0 = no GL app loaded
 * (fall back to the built-in cube). The app's code lives in s_surface_arena (the
 * same arena slot LVGL surface apps use — freed on the next app switch). */
typedef void (*gl_frame_fn_t)(int w, int h, uint32_t frame);
static gl_frame_fn_t s_gl_frame_fn;
static void *s_surface_view;            /* the custom-draw view (for the timer to Inval)    */
static uint8_t s_timer_started;         /* per-deploy: heartbeat timer set up      */

typedef void (*timer1_t)(void *t);
typedef void (*timer_ctor_t)(void *t, void *a1, void *a2, void *a3);
typedef void (*timer_set_t)(void *t, long long ms);
typedef int  (*msg_fn_t)(void *self, void *msg);

/* The view's real message handler, captured from its vtable +0x40 before we patch the
 * slot (this view's class may override the message handler). */
static msg_fn_t s_orig_msg[2];

#ifdef HB_COVERFLOW
#include "music_watch.h"
#include "music_history.h"

/* Now Playing may cover a desktop app and go straight to Home without
 * another exit notification for the app underneath. Keep the view identity
 * only for matching visibility events. Never dereference a hidden view. */
static void *s_covered_view;
static int s_covered_hidden;
static CFMusicWatch s_music_watch;
/* Silver can cache children from more than one presentation. Keep
 * callbacks for retired views separate from both the current Music page
 * and desktop apps until the OS destroys them. Never evict a live child. */
typedef struct {
    void *canvas, *view;
    CFMusicHistory history;
    unsigned withdraw_checks;
} MusicChild;
static MusicChild s_music_children[8];
static void *s_music_view;
static MusicChild *s_withdraw_child, *s_resume_child;
enum { MUSIC_WITHDRAW_CHECKS = 24, MUSIC_WITHDRAW_FAST = 8 };
static hb_silver_timer_t s_withdraw_timer;
static unsigned s_withdraw_held;

static MusicChild *hb_music_child(void *view)
{
    if (!view) return NULL;
    for (unsigned i = 0; i < sizeof s_music_children / sizeof *s_music_children; ++i)
        if (s_music_children[i].view == view) return &s_music_children[i];
    return NULL;
}

static void hb_music_stop_withdraw(MusicChild *child)
{
    if (!child || child != s_withdraw_child) return;
    s_withdraw_child = NULL;
    s_withdraw_held = 0;
    s_music_watch.return_preview = NULL;
    hb_silver_timer_stop(&s_withdraw_timer);
    hb_silver_timer_close(&s_withdraw_timer);
}

/* A non-temporary exit can leave an empty controller under the covering
 * page. Wait for a show or paint of its original child. Never
 * pop from inside visibility dispatch or pop the covering controller. */
static void hb_music_schedule_withdraw(MusicChild *child)
{
    if (!cf_history_last(&child->history) || child == s_withdraw_child ||
        child->withdraw_checks >= MUSIC_WITHDRAW_CHECKS) return;
    hb_music_stop_withdraw(s_withdraw_child);
    s_withdraw_child = child;
    if (s_music_watch.receiver && !s_music_watch.suspended)
        s_music_watch.return_preview = cf_history_last(&child->history);
    hb_silver_timer_open(&s_withdraw_timer, child->view);
    hb_silver_timer_arm(&s_withdraw_timer, !child->withdraw_checks ? 16 :
        (child->withdraw_checks < MUSIC_WITHDRAW_FAST ? 160 : 1000));
}
static CFMusicView s_music_binding;
static void hb_nav_backswipe_set(int enabled);
static void hb_music_declined(void *navigation, void *page);
static void *s_music_spare_screen;
static CFMusicHost s_music = {
    .spare_screen = &s_music_spare_screen,
    .trace = hb_trace_log,
    .discard_unpushed = hb_music_declined,
    .set_back_swipe = hb_nav_backswipe_set
};

static void hb_music_declined(void *navigation, void *page)
{
    /* A native player may carry media state. Never park it for reuse.
     * Silver has no public release for an unsubmitted factory result.
     * Bound this exceptional loss to one object per boot. Never guess a
     * destructor or retry another factory after ownership was lost. */
    (void)navigation;
    (void)page;
    s_music.discard_unpushed = NULL;
    hb_trace_log("CFDECL  ", s_music.ticket, 0);
}

static void hb_music_finish(int resume_foreground)
{
    if (!s_music_binding.generation) return;
    MusicChild *child = hb_music_child(s_music_view);
    uint32_t ticket = s_music_binding.ticket;
    int returning = s_music.closing && !s_music.interrupted;
    if (child) {
        /* Completing this turn must not forget an older covered page. */
        if (!returning) cf_history_retire(&child->history, s_music_binding.page);
        child->withdraw_checks = 0;
    }
    s_music_binding = (CFMusicView){0};
    s_music_view = NULL;
    if (s_music.visibility == CF_VIEW_VISIBLE) hb_nav_backswipe_set(1);
    cf_music_removed(&s_music, ticket, returning ? CF_DISMISS_COMPLETED : CF_INTERRUPTED);
    /* An external Now Playing transition retires this page but keeps
     * the ordinary Music watcher. An interrupted turn stays consumed. */
    if (returning || resume_foreground) cf_music_watch_returned(&s_music_watch);
    else if (child && s_music_watch.receiver) {
        /* Keep an idle registration for this specific return. Home, USB,
         * destruction and a different launch all revoke this association. */
        s_resume_child = child;
        cf_music_watch_suspend(&s_music_watch);
    } else cf_music_watch_stop(&s_music_watch);
}

/* A cached view can stay visible when two consecutive retired pages
 * share a canvas. Only a successful pop permits a continuation. */
static void hb_music_followup(void *context, void *settled);

static void hb_music_withdraw_tick(MusicChild *child)
{
    void *page = cf_history_last(&child->history);
    if (!page || s_music.active) {
        hb_music_stop_withdraw(child);
        return;
    }
    void *visible;
    enum hb_silver_navigation_state state = hb_silver_navigation_snapshot(&visible);
    int ours = state == HB_NAV_SETTLED && visible == page &&
               cf_music_source_for_top(visible) == CF_MUSIC_OTHER;
    int preview = state == HB_NAV_BACK &&
                  (visible == page || cf_music_source_for_top(visible) == CF_MUSIC_NOW_PLAYING);
    if (ours || preview || (state == HB_NAV_TRANSITION && visible == page)) {
        /* A cached view can be exposed while the finger is still down.
         * Observe only the mailbox. Never consume a native touch event. */
        hb_touch_state_t touch;
        int down = hb_touch_mb_read(&touch) && touch.down;
        if (down && child != s_withdraw_child) {
            /* Follow-up from the foreground timer, with no new paint. */
            hb_music_schedule_withdraw(child);
            if (child == s_withdraw_child) s_withdraw_held = 1;
            return;
        }
        if (child == s_withdraw_child) {
            unsigned delay = cf_history_contact_delay(&s_withdraw_held, down);
            if (delay) {
                hb_silver_timer_arm(&s_withdraw_timer, delay);
                return;
            }
        }
    }
    ++child->withdraw_checks;
    if (ours && cf_history_take(&child->history, visible)) {
        /* Pop can synchronously destroy the child or cancel its watch.
         * Detach its resume right before calling out. A stopped or replaced
         * watch must never be restarted by a late return. */
        void *view = child->view;
        uint32_t ticket = s_music.ticket;
        int resume = child == s_resume_child && s_music_watch.suspended;
        if (resume) s_resume_child = NULL;
        unsigned depth = child->history.count;
        s_music_watch.followup = NULL;
        hb_music_stop_withdraw(child);
        /* The player already slid away. Remove only the settled retired
         * page without requesting another slide for each wake cycle. */
        int popped = hb_silver_pop_top(page, HB_SILVER_POP_SNAP);
        if (s_music.ticket != ticket || (resume && !s_music_watch.suspended)) return;
        if (popped) {
            if (resume) cf_music_watch_returned(&s_music_watch);
            if (depth && child->view == view && child->history.count == depth &&
                !s_music.active && s_music_watch.receiver && !s_music_watch.suspended) {
                /* No recursive pop. Recheck the next page on a later UI
                 * turn, even if the canvas gets no new show or paint. */
                child->withdraw_checks = 0;
                s_music_watch.leaving_page = page;
                s_music_watch.followup_context = child;
                s_music_watch.followup = hb_music_followup;
            }
            return;
        }
        if (child->view != view || child->history.count != depth || s_music.active) {
            if (resume && !s_resume_child)
                cf_music_watch_stop(&s_music_watch);
            return;
        }
        cf_history_retire(&child->history, page);
        if (resume) s_resume_child = child;
        hb_music_schedule_withdraw(child);
    } else if (child != s_withdraw_child) {
        return;
    } else if (child->withdraw_checks >= MUSIC_WITHDRAW_CHECKS) {
        hb_music_stop_withdraw(child);
    } else {
        hb_silver_timer_arm(&s_withdraw_timer,
            child->withdraw_checks < MUSIC_WITHDRAW_FAST ? 160 : 1000);
    }
}

static void hb_music_followup(void *context, void *settled)
{
    MusicChild *child = context;
    if (!child->view || s_music.active || (s_withdraw_child && s_withdraw_child != child) ||
        cf_history_last(&child->history) != settled) return;
    hb_music_withdraw_tick(child);
}

static void hb_music_destroy(MusicChild *child)
{
    if (s_music_watch.followup_context == child) s_music_watch.followup = NULL;
    hb_music_stop_withdraw(child);
    if (child->view == s_music_view) hb_music_finish(0);
    if (child == s_resume_child) {
        s_resume_child = NULL;
        if (s_music_watch.suspended) cf_music_watch_stop(&s_music_watch);
    }
    *child = (MusicChild){0};
}

static void hb_music_cancel(void)
{
    uint32_t ticket = s_music.ticket;
    s_resume_child = NULL;
    hb_music_stop_withdraw(s_withdraw_child);
    cf_music_watch_stop(&s_music_watch);
    hb_music_finish(0);
    /* A submitted page may never receive a view. Its catalog is still
     * owned by this ticket. Removal is idempotent and defers in callbacks. */
    cf_music_removed(&s_music, ticket, CF_INTERRUPTED);
}
#endif

/* Our view's message handler override (UI task). On our heartbeat timer's timer message:
 * advance LVGL (lv_timer_handler) + Inval the view (-> draw callback blits s_fb) +
 * re-arm the one shot timer. Forward everything else to the real message handler. */
static uint32_t s_ds_dbg;       /* bound the per-frame draw traces (anti-flood)  */

__attribute__((section(".text.hook"), used, noinline))
static int hb_msg_hook(void *self, void *msg)
{
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG) {
#ifdef HB_COVERFLOW
        MusicChild *child = hb_music_child(self);
        if (child) {
            const void *timer = *(void **)((char *)msg + 8u);
            if (timer == &s_withdraw_timer) {
                if (child == s_withdraw_child) hb_music_withdraw_tick(child);
            } else if (self == s_music_view) cf_music_view_tick(&s_music, s_music_binding, self, timer);
            return 1;
        }
#endif
        /* A posted tick can outlive stop/destroy while a cached view exits. */
        if (s_timer_magic != TIMER_MAGIC || self != s_surface_view) return 1;
        /* Timer context (possibly off the draw task): do ONLY cheap, safe work —
         * mark the view dirty + re-arm. The heavy lv_timer_handler + blit runs in
         * draw_hook on the OS's draw task (where it's proven safe at init).
         * (No per-tick trace here, it flooded the ring.) */
        ((gfx0_t)(A_VIEW_INVAL | 1u))(self);                /* schedule a redraw   */
        ((timer1_t)(A_TIMER_START | 1u))(TIMER_ADDR);           /* repeat          */
        return 1;
    }
    {
        msg_fn_t f = s_orig_msg[hb_view_kind(self)];
        return f ? f(self, msg) : 0;
    }
}

static void hb_surface_start_timer(void *view)
{
    void *t = TIMER_ADDR;
    uint32_t i;
    for (i = 0; i < sizeof s_timer; i++)                    /* zero the timer obj  */
        ((uint8_t *)t)[i] = 0;
    s_surface_view = view;
    ((timer_ctor_t)(A_TIMER_CTOR | 1u))(t, view, 0, 0);     /* bind to our view    */
    ((timer_set_t)(A_TIMER_SET | 1u))(t, (long long)TIMER_PERIOD_MS);
    ((timer1_t)(A_TIMER_START | 1u))(t);
    s_timer_magic = TIMER_MAGIC;
    hb_trace_log("TIMRSTRT", (uint32_t)(uintptr_t)view, TIMER_PERIOD_MS);
}

/* Stop the heartbeat so it can't fire into a freed view. Reset the per-view
 * arming flag so the NEXT launch starts a fresh timer. */
static void hb_surface_stop_timer(void)
{
    if (s_timer_magic == TIMER_MAGIC) {
        ((timer1_t)(A_TIMER_STOP | 1u))(TIMER_ADDR);             /* disarm        */
        ((timer1_t)(A_TIMER_DESTROY | 1u))(TIMER_ADDR);          /* unregister    */
        s_timer_magic = 0;
    }
    s_timer_started = 0;
    s_surface_view = 0;
}

/* The view's real destructors, captured before we patch slots 0/1 of the copy. */
typedef void (*dtor_t)(void *self);
static dtor_t s_orig_dtor0[2], s_orig_dtor1[2];

/* the view's visibility handler — the OS calls it with false when hiding the view
 * (quit transition), before destruction. We do it so the heartbeat can't fire into 
 * a hidden/freed view. */
static void hb_nav_backswipe_set(int enabled);
typedef void (*vis_fn_t)(void *self, int show);
static vis_fn_t s_orig_visibility[2];

__attribute__((section(".text.hook"), used, noinline))
static void hb_visibility_hook(void *self, int show)
{
    hb_trace_log("XSHOW   ", (uint32_t)(uintptr_t)self, (uint32_t)show);
#ifdef HB_COVERFLOW
    MusicChild *child = hb_music_child(self);
    if (child) {
        CFMusicView binding = s_music_binding;
        if (!show) {
            hb_music_stop_withdraw(child);
            child->withdraw_checks = 0;
        }
        if (!show && self == s_music_view) {
            if (s_music.closing || s_music.interrupted) hb_music_finish(0);
            else cf_music_view_hide(&s_music, binding);
        }
        vis_fn_t next = s_orig_visibility[hb_view_kind(self)];
        if (next) next(self, show);
        if (show && child->view == self) {
            if (self == s_music_view) cf_music_view_show(&s_music, binding);
            else if (!s_music.active) hb_music_schedule_withdraw(child);
        }
        return;
    }
    if (self == s_covered_view) s_covered_hidden = !show;
#endif
    if (!show)
        hb_surface_stop_timer();
    {
        vis_fn_t f = s_orig_visibility[hb_view_kind(self)];
        if (f) f(self, show);
    }
    /* Shown again after being covered (e.g. double-click Home -> Now Playing -> swipe
     * back): the hide above destroyed the heartbeat, and its only other restart is
     * inside the draw hook, which needs an Inval that only the heartbeat sends. Re-arm
     * here, or the app stops drawing and polling touch until relaunched. */
    if (show && (s_surface_frame || s_gl_frame_fn) && !s_timer_started) {
        s_timer_started = 1;
        hb_surface_start_timer(self);
        ((gfx0_t)(A_VIEW_INVAL | 1u))(self);
        hb_nav_backswipe_set(0);     /* surface apps run with the OS edge swipe-back off */
        hb_trace_log("XREARM  ", (uint32_t)(uintptr_t)self, 0);
    }
}

#if HB_REC_INTERCEPT
/* ---- system-wide capture timer (screen recording) ----
 * An OS timer object bound to the singleton fires every ~33 ms; its
 * timer message lands in the singleton's message handler, which we hook. We act
 * ONLY on OUR timer (msg type == timer-message type AND the timer-message's timer field == our timer
 * object) and forward everything else to the stock message handler, so the OS's own
 * timers/messages are untouched. The stock message handler is persisted at a fixed DRAM
 * slot so a resident redeploy reaims safely (a patched slot points into our
 * region; an OS address means the slot is still pristine). */
#define A_GLOBAL_CNTLR_GET   0x083fb524u  /* the singleton getter */
static uint8_t  s_rec_timer[128] __attribute__((aligned(8)));  /* OS timer object */
static uint32_t s_rec_orig_hm;            /* stock global-cntlr message handler */
#define REC_TIMER_ADDR       ((void *)s_rec_timer)
#define REC_PERIOD_MS        12u           /* +~25ms msg latency +capture -> ~25 fps */
#define TMSG_TIMER_TYPE      16u           /* the message type field for timer-message */
#define TMSG_FTIMER_OFF      8u            /* the timer-message's timer field (str r4,[r0,#8]) */

static msg_fn_t s_orig_gc_msg;

__attribute__((section(".text.hook"), used, noinline))
static int hb_rec_gc_msg_hook(void *self, void *msg)
{
    if (msg
        && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == TMSG_TIMER_TYPE
        && *(void **)((char *)msg + TMSG_FTIMER_OFF) == REC_TIMER_ADDR) {
        if (hb_record_active()) {
            hb_record_tick();                                       /* capture frame */
            ((timer1_t)(A_TIMER_START | 1u))(REC_TIMER_ADDR);          /* re-arm     */
        }
        return 1;                                       /* consume our timer message */
    }
    return s_orig_gc_msg ? s_orig_gc_msg(self, msg) : 0;
}

/* Install the singleton-controller message handler filter once per boot (no timer
 * yet). Re-install safe: only a slot that isn't already our hook is saved. */
static void hb_rec_install(void)
{
    void *g = ((getvoid_t)(A_GLOBAL_CNTLR_GET | 1u))();
    uint32_t *gvt, slot;
    if (!g) return;
    gvt = *(uint32_t **)g;
    slot = gvt[MSG_SLOT_OFF / 4u];
    if (slot != (((uint32_t)(uintptr_t)&hb_rec_gc_msg_hook) | 1u))
        s_rec_orig_hm = slot;
    s_orig_gc_msg = (msg_fn_t)(uintptr_t)s_rec_orig_hm;
    gvt[MSG_SLOT_OFF / 4u] =
        ((uint32_t)(uintptr_t)&hb_rec_gc_msg_hook) | 1u;
    hb_icache_invalidate((uint32_t)(uintptr_t)gvt, MSG_SLOT_OFF + 8u);
    hb_trace_log("RECINST ", (uint32_t)(uintptr_t)g, s_rec_orig_hm);
}

/* Arm the capture timer (bound to the singleton). Called on record START;
 * the hook re-arms each tick while recording and lets it lapse when it stops. */
static void hb_rec_timer_arm(void)
{
    void *g = ((getvoid_t)(A_GLOBAL_CNTLR_GET | 1u))();
    void *t = REC_TIMER_ADDR;
    uint32_t i;
    if (!g) return;
    for (i = 0; i < sizeof s_rec_timer; i++) ((uint8_t *)t)[i] = 0;
    ((timer_ctor_t)(A_TIMER_CTOR | 1u))(t, g, 0, 0);     /* (timer, singleton cntlr, 0, 0) */
    ((timer_set_t)(A_TIMER_SET | 1u))(t, (long long)REC_PERIOD_MS);
    ((timer1_t)(A_TIMER_START | 1u))(t);
}
#endif /* HB_REC_INTERCEPT */

/* Destructor hooks: stop the timer before the view is torn down, then chain to
 * the real dtor. Without this, the fixed-address timer outlives the view and
 * fires a timer message into freed memory -> crash on quit/home. */
__attribute__((section(".text.hook"), used, noinline))
static void hb_dtor_hook0(void *self)
{
    hb_trace_log("XDTOR0  ", (uint32_t)(uintptr_t)self, 0);
    dtor_t f = s_orig_dtor0[hb_view_kind(self)];
#ifdef HB_COVERFLOW
    MusicChild *child = hb_music_child(self);
    if (child) hb_music_destroy(child);
    else
#endif
    hb_surface_stop_timer();
    if (f) f(self);
}

__attribute__((section(".text.hook"), used, noinline))
static void hb_dtor_hook1(void *self)
{
    hb_trace_log("XDTOR1  ", (uint32_t)(uintptr_t)self, 0);
    dtor_t f = s_orig_dtor1[hb_view_kind(self)];
#ifdef HB_COVERFLOW
    MusicChild *child = hb_music_child(self);
    if (child) hb_music_destroy(child);
    else
#endif
    hb_surface_stop_timer();
    if (f) f(self);
}

/* The OS's global edge swipe-back singleton. Its pointer lives in this .data
 * slot, and the controller's swipe-back-enabled byte is at +0xD4 inside the
 * object. RE: the ctor at 0x0825ac84 stores this to [0x0881592c] and inits the
 * byte (strb #1,[r0,#0xd4]); the enable/disable setter writes the same byte
 * (strb r1,[r0,#0xd4]) then cancels any in-flight drag. When the byte is 0 the
 * gesture pre-handler's swipe-back-allowed check returns false immediately, so a
 * horizontal swipe no longer pops our screen. We do this for surface apps so an
 * LVGL/GL app owns all of its in-app gestures; the hardware Home button still
 * exits. */
#define A_SWIPEBACK_INSTANCE_PTR  0x0881592cu  /* edge swipe-back singleton slot */
#define SWIPEBACK_ENABLED_OFF     0xD4u        /* swipe-back enabled byte in the object */

static void hb_nav_backswipe_set(int enabled)
{
    void *cntlr = *(void **)A_SWIPEBACK_INSTANCE_PTR;
    if (!cntlr)
        return;                                /* not constructed yet, nothing to do */
    *((volatile uint8_t *)cntlr + SWIPEBACK_ENABLED_OFF) = enabled ? 1u : 0u;
    hb_trace_log("BSWIPE  ", (uint32_t)(uintptr_t)cntlr, (uint32_t)enabled);
}

/* Full surface teardown — proper quit/exit for BOTH surface kinds (LVGL + GL). Stop
 * the heartbeat, stop calling the app's per-frame fn, free the app's code arena, and
 * reset the current-app id so the next launch reloads fresh. Driven from exit-begin handler
 * (below): the app stops drawing the instant its screen leaves for home, and its
 * memory is reclaimed. */
static void hb_surface_teardown(void)
{
#ifdef HB_COVERFLOW
    s_covered_view = NULL;
    s_covered_hidden = 0;
#endif
    /* Restore the OS edge-swipe-to-go-back our surface suppressed (once, on quit).
     * Safe here now that the disable is asserted on EVERY launch (templ_hook, incl.
     * the cached-view reuse path): a edge-swipe-back can never START inside a surface app,
     * so exit-begin handler only ever fires on a committed Home exit — never mid-gesture. (The
     * earlier long-swipe bug was a reused cached view coming up with edge-swipe-back still
     * enabled; re-enabling at exit-begin handler then fed the in-progress drag.) */
    hb_nav_backswipe_set(1);
    hb_surface_stop_timer();
    s_gl_frame_fn   = 0;
    s_surface_frame = 0;
    /* Executable arenas stay allocated and are reused without rewriting for
     * the rest of this boot. Defer only the app's auxiliary data until the GPU
     * has finished the exit transition. */
    hb_surface_drain_pending();
    s_pending_free_aux = HB_APP_AUX_BLOCK;
    HB_APP_AUX_BLOCK = 0;
    s_surface_arena = 0;
    s_cur_app_id = 0;
    /* Sockets belong to the app that opened them; the tethering link itself
     * stays up for the next app. */
    if (s_net_api)
        s_net_api->close_all();
}

/* the view's exit-begin handler (its one arg identifies the incoming screen) — the
 * OS calls this on our view when its screen transitions away (to home or another
 * app). Tear the app down here, then forward. This is the callback the visibility
 * handler could not provide for a screen transition. */
typedef void (*exit_fn_t)(void *self, int dst);
static exit_fn_t s_orig_exit[2];

__attribute__((section(".text.hook"), used, noinline))
static void hb_exit_hook(void *self, int dst)
{
    hb_trace_log("XEXIT   ", (uint32_t)(uintptr_t)self, (uint32_t)dst);
    exit_fn_t f = s_orig_exit[hb_view_kind(self)];
#ifdef HB_COVERFLOW
    MusicChild *child = hb_music_child(self);
    if (child) {
        hb_music_stop_withdraw(child);
        if (self == s_music_view) {
            /* Destination 8 also occurs on ordinary dismissal to the
             * player. Only an unsolicited transition retires our page.
             * Never pop the incoming controller or retain the catalog. */
            int cover = dst == 8 && !s_music.closing && !s_music.interrupted;
            hb_music_finish(cover);
        }
        if (f) f(self, dst);
        return;
    }
    if (dst == 8 && s_cur_app_id && self == s_surface_view) {
        s_covered_view = self;
        s_covered_hidden = 0;
    }
#endif
    /* dst 8 = the OS covering us with another screen (Now Playing via double-click
     * Home), NOT leaving for Home (observed 0x13). Tearing down there left a live view
     * with no app behind it after swiping back. Keep the app; the visibility hook
     * re-arms the heartbeat when the view is shown again. */
    if (dst != 8)
        hb_surface_teardown();
    else
        hb_nav_backswipe_set(1);     /* the covering screen needs the OS swipe-back */
    if (f) f(self, dst);
}


/* Run the current surface app: hb_reloc_load_file already copied + rebased the
 * image into its own heap arena (and flushed its I-cache), so just call the
 * entry with our framebuffer and shared block; it returns the per-frame fn. */
static int hb_run_surface_blob(void)
{
    if (!s_fb || !s_surface_code || !s_surface_reloc_entry)
        return 0;
    hb_trace_log("SURFRELO", (uint32_t)(uintptr_t)s_surface_reloc_entry, s_surface_code_len);
    s_surface_frame = (surface_frame_t)(uintptr_t)
        ((hb_surface_entry_t)s_surface_reloc_entry)(0, s_fb, FB_W, FB_H, &s_shared);
    hb_trace_log("SURFRUN ", (uint32_t)(uintptr_t)s_surface_frame, 0);
    if (s_surface_frame) {
        hb_boot_report(BOOT_REPORT_LAUNCH_OFFSET, 1);
        hb_boot_report(BOOT_REPORT_APP_ID_OFFSET, s_cur_app_id);
        hb_boot_report(BOOT_REPORT_APP_KIND_OFFSET, s_cur_app_kind);
        hb_boot_report(BOOT_REPORT_ENTRY_OFFSET,
                       (uint32_t)(uintptr_t)s_surface_reloc_entry);
    }
    hb_report_launch_memory(s_cur_app_id,
        s_surface_frame
            ? (s_cur_exec_load_state == 1u ? HB_LAUNCH_NEW_STARTED
                                           : HB_LAUNCH_REUSED_STARTED)
            : (s_cur_exec_load_state == 1u ? HB_LAUNCH_NEW_ENTRY_FAILED
                                           : HB_LAUNCH_REUSED_ENTRY_FAILED));
    return s_surface_frame ? 1 : 0;
}

/* Allocate the heap framebuffer + build the reusable source context over it,
 * once per deploy. Safe to call on the UI task (screen-build / draw). */
static void hb_gfx_ensure(void)
{
    if (s_gfx_ready)
        return;
    if (!s_fb)
        s_fb = (uint32_t *)hb_os_alloc(FB_W * FB_H * 4u);   /* nothrow: NULL -> no surface */
    if (!s_fb)
        return;
    if (!hb_run_surface_blob())          /* LVGL/GL blob renders into s_fb, else: */
        hb_fill_test_pattern(s_fb);
    hb_silver_gfx_argb_surface(s_gfx_dev, s_gfx_ctx, s_fb, FB_W, FB_H);
    s_gfx_ready = 1;
    hb_trace_log("XPALLOC ", (uint32_t)(uintptr_t)s_fb, FB_W * FB_H * 4u);
}

__attribute__((section(".text.hook"), used, noinline))
static void draw_hook(void *view, void *model, const void *r)
{
    uint8_t  gc[348];
    int32_t  lb[4];                 /* rect {top,left,bottom,right} */
    (void)model; (void)r;

    hb_gfx_ensure();                /* heap framebuffer + source context (one-time) */
    if (!s_gfx_ready)
        return;

    /* Start the animation heartbeat once. The timer's message handler only Invals (re-
     * schedules a draw) + re-arms; the heavy LVGL work happens HERE, on the OS's
     * draw task, where lv_refr is proven safe (calling it in the timer context
     * crashed — different task/stack). */
    if (s_surface_frame && !s_timer_started) {
        s_timer_started = 1;
        hb_surface_start_timer(view);
    }
    if (s_ds_dbg < 8u) hb_trace_log("DSFRAME ", (uint32_t)(uintptr_t)s_surface_frame, s_ds_dbg);
    if (s_surface_frame)
        s_surface_frame();                  /* lv_timer_handler: advance + render */

    ((gfx0_t)(A_TGFX_CTOR | 1u))(gc);
    ((gfx1p_t)(A_FOCUS_EXBORDER | 1u))(view, gc);
    ((gfx1p_t)(A_LOCALBOUNDS | 1u))(view, lb);
    ((gfx1i_t)(A_SETPENMODE | 1u))(gc, 37);          /* mode 37: opaque copy */

    /* blit our whole framebuffer into the view's local bounds. During the
     * zoom-down quit the OS re-renders us at shrinking bounds, so the copy
     * SCALES — skip degenerate rects (a 0/1-px dest divides-by-zero in the
     * scaler) so quitting doesn't crash. */
    {
        int32_t dw = lb[3] - lb[1], dh = lb[2] - lb[0];
        if (s_ds_dbg < 8u) {
            s_ds_dbg++;
            hb_trace_log("XPDRAW  ", ((uint32_t)(dw & 0xffff) << 16) | (uint32_t)(dh & 0xffff),
                         (uint32_t)(uintptr_t)view);
        }
        if (dw >= 2 && dh >= 2)
            hb_silver_gfx_blit(gc, s_gfx_ctx, FB_W, FB_H, lb, 0xff);
    }

    ((gfx0_t)(A_TGFX_DTOR | 1u))(gc);
}

/* Point `view` at a copy of its OWN vtable whose draw callback slot runs
 * draw_hook, so the OS renders our custom pixels for this view. Copies the
 * view's actual class vtable (works for view / composite view / etc.). */
static void hb_install_custom_draw(void *view)
{
    uint32_t *src = *(uint32_t **)view;               /* the view's current vtable */
    uint32_t *dst = (uint32_t *)VTABLE_COPY_ADDR;
    hb_copy_vtable(dst, src);
    dst[DRAW_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&draw_hook) | 1u;
    /* override message handler (vtable slot +0x40) so our heartbeat timer's timer-message
     * drives LVGL on the UI task. Capture the class's real message handler to forward
     * non-timer messages (it may be a subclass override, not view message handler). */
    s_orig_msg[HB_VIEW_CUSTOM] = (msg_fn_t)(uintptr_t)src[MSG_SLOT_OFF / 4u];
    dst[MSG_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_msg_hook) | 1u;
    hb_trace_log("HMINSTL ", (uint32_t)(uintptr_t)s_orig_msg[HB_VIEW_CUSTOM],
                 (uint32_t)(uintptr_t)view);
    /* override both destructors so we stop the heartbeat before the view dies */
    s_orig_dtor0[HB_VIEW_CUSTOM] = (dtor_t)(uintptr_t)src[DTOR0_SLOT_OFF / 4u];
    s_orig_dtor1[HB_VIEW_CUSTOM] = (dtor_t)(uintptr_t)src[DTOR1_SLOT_OFF / 4u];
    dst[DTOR0_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook0) | 1u;
    dst[DTOR1_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook1) | 1u;
    /* visibility handler(false) on hide -> stop the heartbeat before the view is freed */
    s_orig_visibility[HB_VIEW_CUSTOM] = (vis_fn_t)(uintptr_t)src[VIS_SLOT_OFF / 4u];
    dst[VIS_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_visibility_hook) | 1u;
    /* exit-begin handler -> full teardown when the screen leaves for home (the real signal) */
    s_orig_exit[HB_VIEW_CUSTOM] = (exit_fn_t)(uintptr_t)src[EXIT_SLOT_OFF / 4u];
    dst[EXIT_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_exit_hook) | 1u;
    hb_icache_invalidate(VTABLE_COPY_ADDR, VTABLE_COPY_SIZE);
    *(uint32_t *)view = VTABLE_COPY_ADDR;             /* swap this view's vtable */
}

/* GL surface: a real GL view injected into the blank canvas for HB_APP_KIND_GL_SURFACE
 * apps. Its draw callback (run between the GL view draw's begin-scene/end-scene) renders GL into
 * the view's own GPU pixel buffer on the GPU; the OS composites it into the view tree
 * (sub-rect, clipped, z-ordered) — GL embedded in an app view, not a fullscreen overlay. */
#define GLVIEW_CTX_OFF      0x260u        /* the GL view's context field                */

static uint32_t s_gl_frame;

__attribute__((section(".text.hook"), used, noinline))
static void gl_draw_hook(void *view, void *model, const void *r)
{
    void *ctx = *(void **)((char *)view + GLVIEW_CTX_OFF);   /* GL-context field (set by the view's draw) */
    (void)model; (void)r;
    if (!ctx)
        return;
#ifdef HB_COVERFLOW
    MusicChild *child = hb_music_child(view);
    if (child) {
        if (view == s_music_view) cf_music_view_frame(&s_music, s_music_binding, ctx);
        else if (cf_history_last(&child->history)) {
            /* A swipe can expose a recycled GL buffer before navigation
             * settles. Do not reuse a dead session's textures or input. */
            cf_page_clear_idle();
            if (!s_music.active && hb_silver_history_settled_top() == cf_history_last(&child->history)) {
                /* A back gesture may last longer than the timer budget.
                 * A fresh settled paint is new evidence. Renew the deferred
                 * check without popping inside paint or polling while held. */
                if (child != s_withdraw_child && child->withdraw_checks >= MUSIC_WITHDRAW_CHECKS)
                    child->withdraw_checks = 0;
                hb_music_schedule_withdraw(child);
            }
        }
        return;
    }
#endif
    /* animation heartbeat: reuse the LVGL timer (timer-message -> Inval -> the GL view's draw
       -> here). hb_msg_hook only Invals (s_surface_frame is 0 for GL apps). */
    if (!s_timer_started) {
        s_timer_started = 1;
        hb_surface_start_timer(view);
    }
    s_gl_frame++;
    /* Run the loaded GL app's per-frame draw fn into the current view context
       (between its begin-scene/end-scene). The app owns the content; the resident
       only drives the view + heartbeat. No app loaded -> nothing to draw. */
    if (s_gl_frame_fn) {
        (void)ctx;
        s_gl_frame_fn(FB_W, FB_H, s_gl_frame);
        return;
    }
}

/* Copy the view's GL view vtable + patch draw callback (GL) + the heartbeat message handler and
 * the timer-lifecycle (dtor/visibility handler) slots — same hooks as the custom-draw view, so the timer
 * drives the GL view's animation and stops cleanly on hide. Draw stays the GL view's draw
 * (its begin-scene/end-scene wraps our draw callback). */
static void hb_install_gl_draw(void *view)
{
    uint32_t *src = *(uint32_t **)view;
    uint32_t *dst = (uint32_t *)GL_VTABLE_COPY_ADDR;
    hb_copy_vtable(dst, src);
    dst[DRAW_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&gl_draw_hook) | 1u;
    s_orig_msg[HB_VIEW_GL] = (msg_fn_t)(uintptr_t)src[MSG_SLOT_OFF / 4u];
    dst[MSG_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_msg_hook) | 1u;
    s_orig_dtor0[HB_VIEW_GL] = (dtor_t)(uintptr_t)src[DTOR0_SLOT_OFF / 4u];
    s_orig_dtor1[HB_VIEW_GL] = (dtor_t)(uintptr_t)src[DTOR1_SLOT_OFF / 4u];
    dst[DTOR0_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook0) | 1u;
    dst[DTOR1_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook1) | 1u;
    s_orig_visibility[HB_VIEW_GL] = (vis_fn_t)(uintptr_t)src[VIS_SLOT_OFF / 4u];
    dst[VIS_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_visibility_hook) | 1u;
    /* exit-begin handler -> full teardown when the screen leaves for home (the real signal) */
    s_orig_exit[HB_VIEW_GL] = (exit_fn_t)(uintptr_t)src[EXIT_SLOT_OFF / 4u];
    dst[EXIT_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_exit_hook) | 1u;
    hb_icache_invalidate(GL_VTABLE_COPY_ADDR, VTABLE_COPY_SIZE);
    *(uint32_t *)view = GL_VTABLE_COPY_ADDR;
}

/* The kind of the app currently presenting our screen — selects which view the
 * layer-creation hook injection adds (custom-draw LVGL surface vs a hardware-GL GL view). */

/* Inject our own view into a screen the OS PRESENTS, so the OS's layer
 * pass composites it natively (post-hoc injection onto an existing screen builds
 * the view fine but it never gets a composited layer, so it doesn't draw). When
 * the presenter presents a screen it calls the layer-creation hook on the screen's
 * Silver template view, which recurses + layers every child. We hook that slot:
 * if armed, add-child our view to the template's canvas BEFORE the original runs,
 * so our view rides the same layer pass. */
#define TEMPLATE_VTABLE    0x087ab73cu  /* Silver template view class vtable     */
#define TEMPLATE_LAYERS_SLOT  0x168u       /* layer-creation hook slot offset      */
#define TEMPLATE_LAYERS_ORIG  0x081e0a02u  /* composite view layer-creation hook   */
#define A_ADDCHILD         0x0802dee8u  /* composite view's child-attach — own it */
#define A_VIEW_PARENTSHOW  0x0847b274u  /* re-show the view under its parent on reuse */
#define A_ZORDER_RAISE  0x080372b8u  /* raise the view to the front of its z-order           */
#define VIEW_ZORDER_OFF   0x238u       /* the view's z-order field byte offset                 */

typedef void (*cml_t)(void *self, void *holder, int tt, int b);
typedef void (*addchild_t)(void *composite, void *child);
typedef void (*show1_t)(void *self, int on);

/* The custom-screen canvas is ONE persistent cached object shared by all custom-
 * screen apps. We cache one child view PER KIND — the custom-draw LVGL surface and the
 * hardware-GL GL view — and on each launch re-show the one matching the launching
 * app's kind while hiding the other. So switching between an LVGL app and a GL app
 * on the shared canvas shows the right view, with no per-launch accumulation. */
static uint8_t s_inject_armed;      /* one-shot: inject into the next present */
static void *s_inject_lvgl_child;   /* custom-draw color / LVGL surface view */
static void *s_inject_gl_child;     /* hardware-GL GL view           */
static void *s_inject_canvas;

#ifdef HB_COVERFLOW
/* Reuse the resident GL renderer and keep a separate cached child. A
 * second live canvas cannot take ownership of the previous view's events. */
static void hb_music_present(void *self)
{
    void *top = hb_silver_history_top();
    if (top != s_music.page && top != s_music.origin) return;
    void *canvas = hb_silver_template_canvas(self);
    enum { NO_CANVAS, DESKTOP_CANVAS, CACHE_FULL, CREATE_FAILED, ATTACHED, BIND_FAILED };
    uint32_t ticket = s_music.ticket;
    if (s_music_binding.generation) return;
    if (!canvas || canvas == s_inject_canvas) {
        hb_trace_log("CFTEMPL ", ticket, canvas ? DESKTOP_CANVAS : NO_CANVAS);
        return;
    }
    MusicChild *child = NULL;
    for (unsigned i = 0; i < sizeof s_music_children / sizeof *s_music_children; ++i) {
        MusicChild *candidate = &s_music_children[i];
        if (candidate->canvas == canvas) { child = candidate; break; }
        if (!candidate->view && !child) child = candidate;
    }
    /* Reuse the cached view only under a new binding. A different
     * controller below Now Playing keeps its own withdrawal identity. */
    if (!child || !cf_history_admit(&child->history, s_music.page)) {
        hb_trace_log("CFTEMPL ", ticket, CACHE_FULL);
        return;
    }
    hb_music_stop_withdraw(s_withdraw_child);
    s_resume_child = NULL;
    int fresh = !child->view;
    if (fresh) {
        void *v = hb_silver_make_gl_view(canvas, self, 0, 0, FB_W, FB_H);
        if (!v) {
            hb_trace_log("CFTEMPL ", ticket, CREATE_FAILED);
            return;
        }
        ((addchild_t)(A_ADDCHILD | 1u))(canvas, v);
        *child = (MusicChild){.canvas = canvas, .view = v};
        hb_install_gl_draw(v);
    }
    child->withdraw_checks = 0;
    s_music_view = child->view;
    s_music_binding = cf_music_view_attach(&s_music, s_music.ticket, s_music.page, s_music_view);
    if (!s_music_binding.generation) {
        s_music_view = NULL;
        hb_trace_log("CFTEMPL ", ticket, BIND_FAILED);
        return;
    }
    hb_trace_log("CFTEMPL ", ticket, ATTACHED);
    hb_nav_backswipe_set(0);
    if (fresh) hb_silver_realize_view(s_music_view, canvas);
    else {
        void *v = s_music_view;
        ((show1_t)(A_VIEW_PARENTSHOW | 1u))(v, 1);
        if (v == s_music_view) ((show1_t)(A_ZORDER_RAISE | 1u))((char *)v + VIEW_ZORDER_OFF, 1);
        if (v == s_music_view) hb_silver_invalidate_view(v);
    }
}
#endif

__attribute__((section(".text.hook"), used, noinline))
static void templ_hook(void *self, void *holder, int tt, int b)
{
    /* When armed (tt==enter key=0), inject our own view into the incoming screen's
     * canvas during the layer pass: the custom-draw surface (LVGL) or a real
     * GL view (GL), per the launching app's kind. */
#ifdef HB_COVERFLOW
    if (!s_inject_armed && tt == 0 && s_music.presenting && s_music.active &&
        s_music.page && !s_music.view_attached && !s_music.interrupted)
        hb_music_present(self);
#endif
    if (s_inject_armed && tt == 0) {
        s_inject_armed = 0;
        void *canvas = hb_silver_template_canvas(self);
        hb_trace_log("TMPLCML ", (uint32_t)(uintptr_t)self, (uint32_t)(uintptr_t)canvas);
        if (canvas) {
            /* Suppress the OS edge-swipe-to-go-back for THIS surface launch. Done
             * here (per launch, when armed) — NOT only at view install — because the
             * custom-screen canvas is a cached view reused via parent-show, so install
             * runs only once; without re-asserting here a relaunch would inherit the
             * enabled state teardown last restored, letting a edge-swipe-back start and tear
             * us down mid-gesture (the freeze). Set once per launch here; teardown
             * (exit-begin handler) restores it on quit. NEVER in the per-frame draw hooks —
             * that's a hot path (panics). */
            hb_nav_backswipe_set(0);
            int gl = (s_cur_app_kind == HB_APP_KIND_GL_SURFACE);
            void **slot, *other;
            /* a different canvas object -> our cached children belong to a dead
               canvas; forget them so we build fresh on this one. */
            if (canvas != s_inject_canvas) {
                s_inject_lvgl_child = 0;
                s_inject_gl_child = 0;
                s_inject_canvas = canvas;
            }
            slot  = gl ? &s_inject_gl_child   : &s_inject_lvgl_child;
            other = gl ?  s_inject_lvgl_child :  s_inject_gl_child;
            if (other)   /* hide the other-kind child (visibility handler(false) stops its work) */
                ((show1_t)(A_VIEW_PARENTSHOW | 1u))(other, 0);
            if (*slot) {
                /* reuse the matching child: re-show + bring to top + repaint */
                ((show1_t)(A_VIEW_PARENTSHOW | 1u))(*slot, 1);
                ((show1_t)(A_ZORDER_RAISE | 1u))((char *)*slot + VIEW_ZORDER_OFF, 1);
                ((gfx0_t)(A_VIEW_INVAL | 1u))(*slot);
                hb_trace_log("TMPLREU ", (uint32_t)(uintptr_t)*slot, (uint32_t)gl);
            } else if (gl) {
                /* a real GL view filling the whole 240x432 canvas — hardware GL
                 * composited fullscreen by the OS via the view's own pixmap (no
                 * window-surface rotation/clipping; the OS sizes the pixmap to the
                 * view bounds and composites it at the right place/orientation). */
                void *v = hb_silver_make_gl_view(canvas, self, 0, 0, FB_W, FB_H);
                if (v) {
                    ((addchild_t)(A_ADDCHILD | 1u))(canvas, v);
                    hb_install_gl_draw(v);
                    hb_silver_realize_view(v, canvas);
                    *slot = v;
                }
                hb_trace_log("GLINJ   ", (uint32_t)(uintptr_t)v, 0);
            } else {
                void *v = hb_silver_make_color_view(canvas, self, 0, 0, FB_W, FB_H,
                                                    0xff2030e0u);
                if (v) {
                    *(uint32_t *)((char *)v + 0x1b0u) |= 1u;  /* flags field |= hit-test flag */
                    ((addchild_t)(A_ADDCHILD | 1u))(canvas, v);
                    hb_install_custom_draw(v);
                    hb_silver_realize_view(v, canvas);
                    *slot = v;
                }
                hb_trace_log("TMPLINJ ", (uint32_t)(uintptr_t)v, 0);
            }
        }
    }
    ((cml_t)(TEMPLATE_LAYERS_ORIG | 1u))(self, holder, tt, b);   /* forward */
}

/* ---- bundle-driven app registry ----
 * Apps are no longer a hardcoded table: a staged .app PACK (HBPK) is parsed by
 * hb_app_register_pack, which registers every app's icon (one batched cache-table
 * extension), label, and home item, and fills g_launch[] with each app's launch
 * info. The tap router looks an app up by index and launches it by kind. The
 * pack is read from disk into an exact-size heap block that stays allocated (the
 * icon bitmaps it contains become cache entries). */
#ifndef APP_DISK_PATH                                /* optional legacy catalog input */
#define APP_DISK_PATH  "/Library/AllApps.pack"          /* installed app manifest on disk */
#endif
#define DEVCOLOR_PATH  "/Library/devcolor"      /* optional colour override index */
static hb_app_launch_t g_launch[HB_MAX_APPS];
static int             g_launch_count;
static uint32_t        s_resident_version;
static void           *s_live_pack, *s_retired_pack;
static hb_app_files_t   s_files[HB_MAX_APPS], s_next_files[HB_MAX_APPS];
static uint8_t         s_refreshing;
static uint8_t         s_apps_loaded;     /* block 3 runs once */
static void           *s_app_entry[HB_MAX_APPS];
static void           *s_app_arena[HB_MAX_APPS];
static uint32_t        s_app_code_len[HB_MAX_APPS];
static uint32_t        s_app_fail_mask;

static void hb_app_executable_path(char path[96], const hb_app_launch_t *L,
                                   const hb_app_files_t *files)
{
    int bundled = files->standalone;
    const char *pre = bundled ? "/Apps/" : "/Apps/Executables/";
    const char *suffix = bundled ? "/app.hbapp" : ".hbapp";
    const char *name = bundled ? files->folder : L->name;
    int i = 0, j;
    for (j = 0; pre[j]; j++) path[i++] = pre[j];
    for (j = 0; name[j]; j++) path[i++] = name[j];
    for (j = 0; suffix[j]; j++) path[i++] = suffix[j];
    path[i] = 0;
}

/* Load on first launch, retaining published bytes until unload/live refresh. */
static int hb_ensure_app_executable(int slot, const hb_app_launch_t *L)
{
    char path[96];
    uint32_t fsize;
    if (s_app_entry[slot])
        return 2;
    hb_app_executable_path(path, L, &s_files[slot]);
    fsize = hb_fs_size(path);
    if (fsize != s_files[slot].executable_size)
        return 0;
    /* No extra free-block check here: the SDK loader does it (image + 256 KB
     * against the largest block) and logs HEAVYNO; a second, stricter gate
     * here would refuse images that fit. */
    s_app_entry[slot] = s_files[slot].standalone ?
        hb_reloc_load_file_verified(path, &s_app_arena[slot], &s_app_code_len[slot],
                                    s_files[slot].executable_hash) :
        hb_reloc_load_file(path, &s_app_arena[slot], &s_app_code_len[slot], 0, 0);
    hb_trace_log("APPLAZY ", (uint32_t)slot,
                 (uint32_t)(uintptr_t)s_app_entry[slot]);
    if (!s_app_entry[slot])
        hb_trace_log("HEAVYREF", fsize, hb_os_heap_largest());
    return s_app_entry[slot] ? 1 : 0;
}

/* ---- App executable lifetime -------------------------------------
 * Launching an app first unloads every OTHER loaded app: its executable arena (code,
 * data, bss) goes back to the OS heap, so two big games never sit in memory together.
 * The catch: this task cannot invalidate the instruction cache (SVC #70 publishes the
 * data cache only), and the next app may be loaded where the old one's code ran, so
 * stale instruction lines could execute. Before entering code loaded after any unload,
 * run a 512 KB straight-line sled: every L1 I-cache set (32 KB) is refilled ~64 times
 * with sled lines, which evicts stale lines with overwhelming probability. The sled is
 * allocated once, at boot (memory no app code has used), and never changes or
 * moves, so its own cached lines are always correct. */
#define HB_SLED_BYTES (512u * 1024u)
static uint32_t *s_sled;
static uint8_t   s_sled_failed;
static uint8_t   s_any_unloaded;

static void hb_sled_init(void)
{
    uint32_t i, n = HB_SLED_BYTES / 4u;
    if (s_sled || s_sled_failed)
        return;
    /* Ask for exactly 512 KB (no +32 slack: a size-class heap would round
     * 512 KB + 32 up to the next class) and run the sled from the first 32-byte
     * line inside it. One line shorter; same eviction. */
    s_sled = (uint32_t *)hb_os_alloc(HB_SLED_BYTES);
    if (!s_sled) {
        s_sled_failed = 1;
        hb_trace_log("SLEDFAIL", HB_SLED_BYTES, 0);
        return;
    }
    if ((uintptr_t)s_sled & 31u) {
        s_sled = (uint32_t *)(((uintptr_t)s_sled + 31u) & ~(uintptr_t)31u);
        n -= 8u;
    }
    for (i = 0; i + 1u < n; i++)
        s_sled[i] = 0xE1A00000u;      /* ARM: mov r0, r0 */
    s_sled[n - 1u] = 0xE12FFF1Eu;     /* ARM: bx lr       */
    hb_icache_invalidate((uint32_t)(uintptr_t)s_sled, n * 4u);
    hb_trace_log("SLEDINIT", (uint32_t)(uintptr_t)s_sled, n * 4u);
}

static void hb_icache_sweep(void)
{
    if (!s_sled)
        return;
    ((void (*)(void))(uintptr_t)s_sled)();   /* even address: BLX enters ARM state */
    hb_trace_log("SWEEP   ", (uint32_t)(uintptr_t)s_sled, 0);
}

/* Free every loaded app except `keep` (the one being launched). */
static void hb_unload_other_apps(int keep)
{
    int i;
    if (!s_sled)
        return;                         /* no sweep available: keep the old retain-all rule */
    for (i = 0; i < g_launch_count; i++) {
        if (i == keep || !s_app_arena[i])
            continue;
        if (s_surface_arena == s_app_arena[i]) {
            s_surface_arena = 0;
            s_surface_reloc_entry = 0;
            s_surface_code = 0;
            s_surface_frame = 0;
            s_gl_frame_fn = 0;
        }
        hb_trace_log("UNLOAD  ", (uint32_t)i, (uint32_t)(uintptr_t)s_app_arena[i]);
        hb_os_free(s_app_arena[i]);
        s_app_arena[i] = 0;
        s_app_entry[i] = 0;
        s_app_code_len[i] = 0;
        s_any_unloaded = 1;
    }
}

/* Launch app record `L` from the home controller `self` (UI task). */
__attribute__((used, noinline))
static void hb_app_launch(void *self, const hb_app_launch_t *L)
{
    int slot = (int)(L - g_launch);
    int load_state = 0;
    if (slot < 0 || slot >= g_launch_count)
        return;
    if (s_refreshing) return;
    hb_trace_log("LAUNCH  ", L->app_id, L->app_kind);
    if (s_shared.prepare_unload && !s_shared.prepare_unload()) {
        hb_trace_log("APPBUSY ", L->app_id, 0);
        return; /* Never free audio-owned memory; a later tap retries the launch. */
    }
    s_shared.prepare_unload = 0;
#ifdef HB_COVERFLOW
    hb_music_cancel();
#endif
    s_cur_app_kind = L->app_kind;     /* selects the injected view (templ_hook) */
    hb_surface_drain_pending();
    hb_free_app_aux();

    if (L->app_kind == HB_APP_KIND_CUSTOM_SCREEN ||
        L->app_kind == HB_APP_KIND_GL_SURFACE) {
        hb_sled_init();                 /* first launch: before any app code exists */
        hb_unload_other_apps(slot);
        load_state = hb_ensure_app_executable(slot, L);
        if (load_state == 1 && s_any_unloaded)
            hb_icache_sweep();          /* new code may sit where freed code ran */
        if (!load_state) {
            if (slot < 32)
                s_app_fail_mask |= 1u << slot;
            hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, s_app_fail_mask);
            hb_report_launch_memory(L->app_id, HB_LAUNCH_LOAD_FAILED);
            return;
        }
        if (slot < 32)
            s_app_fail_mask &= ~(1u << slot);
        hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, s_app_fail_mask);
        s_cur_exec_load_state = (uint8_t)load_state;
    }

    if (L->app_kind == HB_APP_KIND_GL_SURFACE) {
        /* The GL executable was copied once during registration and is never
         * rewritten or freed during this boot. Its entry resets per-launch state. */
        s_surface_frame = 0;
        s_gl_frame_fn = 0;
        s_surface_arena = s_app_arena[slot];
        s_cur_app_id = L->app_id;
        hb_trace_log("GLAPPBIN", s_app_code_len[slot], (uint32_t)L->app_id);
        if (s_app_entry[slot]) {
            s_gl_frame_fn = (gl_frame_fn_t)(uintptr_t)
                ((hb_surface_entry_t)s_app_entry[slot])(0, 0, FB_W, FB_H, &s_shared);
        }
        hb_trace_log("GLAPPFN ", (uint32_t)(uintptr_t)s_gl_frame_fn, (uint32_t)L->app_id);
        if (s_gl_frame_fn) {
            hb_boot_report(BOOT_REPORT_LAUNCH_OFFSET, 1);
            hb_boot_report(BOOT_REPORT_APP_ID_OFFSET, L->app_id);
            hb_boot_report(BOOT_REPORT_APP_KIND_OFFSET, L->app_kind);
            hb_boot_report(BOOT_REPORT_ENTRY_OFFSET,
                           (uint32_t)(uintptr_t)s_app_entry[slot]);
        }
        hb_report_launch_memory(L->app_id,
            s_gl_frame_fn
                ? (load_state == 1 ? HB_LAUNCH_NEW_STARTED
                                   : HB_LAUNCH_REUSED_STARTED)
                : (load_state == 1 ? HB_LAUNCH_NEW_ENTRY_FAILED
                                   : HB_LAUNCH_REUSED_ENTRY_FAILED));
        s_inject_armed = 1;
        hb_trace_log("PUSHSCR ", (uint32_t)L->screen_id, (uint32_t)L->layout_id);
        hb_silver_push_screen_id(self, L->screen_id, L->layout_id);
        hb_trace_log("PUSHED  ", L->app_id, 0);
        return;
    }

    if (L->app_kind == HB_APP_KIND_CUSTOM_SCREEN) {
        /* Select the executable retained during registration; never reload it
         * into a freed arena. The app entry reinitializes its BSS each launch. */
        s_surface_frame = 0;
        s_surface_arena = s_app_arena[slot];
        s_surface_reloc_entry = s_app_entry[slot];
        s_surface_code_len = s_app_code_len[slot];
        s_surface_code = s_surface_reloc_entry ? 1u : 0u;
        s_cur_app_id = L->app_id;
        hb_trace_log("APPBIN  ", s_surface_code_len, (uint32_t)L->app_id);
        hb_trace_log("APPRELO ", (uint32_t)(uintptr_t)s_surface_reloc_entry,
                     (uint32_t)L->app_id);
        s_gfx_ready = 0;                /* hb_gfx_ensure re-runs the (new) app   */
        s_surface_frame = 0;
        s_inject_armed = 1;            /* arm the custom-draw surface inject */
        hb_trace_log("PUSHSCR ", (uint32_t)L->screen_id, (uint32_t)L->layout_id);
        hb_silver_push_screen_id(self, L->screen_id, L->layout_id);
        hb_trace_log("PUSHED  ", L->app_id, 0);
    } else {
        hb_trace_log("FIREHND ", L->app_id, (uint32_t)L->os_handler);
        hb_silver_fire_handler(self, L->os_handler, (void *)1);
    }
}

static uint32_t hb_pack_size(const void *pack)
{
    const hb_app_pack_t *h = pack;
    const uint32_t *off = (const uint32_t *)((const uint8_t *)pack + 12u);
    if (!h->count) return 12u;
    const hb_app_bundle_t *last = (const hb_app_bundle_t *)((const uint8_t *)pack + off[h->count - 1u]);
    return off[h->count - 1u] + last->bundle_len;
}

/* Home's model refresh notification runs after USB eject/disconnect. A tap
 * checks again before routing, so a missed notification never exposes stale code.
 * All disk reads finish before Home/resource mutation. Nested callbacks are
 * consumed while refreshing, including callbacks caused by yielding file I/O.
 * Defer while an app is active or audio teardown is busy. Hide removed or
 * incompatible apps through the stock Home model, update labels/icons and drop
 * cached executables. Label nodes and icon extension are reused; retain at most
 * the current and one retired catalog for queued UI teardown. App file changes
 * need no reboot; replacing the resident itself still requires a restart. */
static uint32_t s_live_sum;       /* FNV-1a of the live catalog as loaded (before registration) */

/* Catalogs are compared by a checksum taken before registration: once
 * registered, the OS may touch the live pack's bytes, and a byte compare would
 * then call every rescan "changed" and retain a fresh catalog each time. */
static uint32_t hb_catalog_sum(const void *pack, const hb_app_files_t *files, uint32_t count)
{
    const uint8_t *p = pack;
    uint32_t h = 0x811c9dc5u, n = hb_pack_size(pack), i;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193u;
    p = (const uint8_t *)files;
    for (i = 0; i < count * (uint32_t)sizeof(files[0]); i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

/* Unload every app (aux block first, then images). 0 if code is loaded but the
 * I-cache sled is unavailable, so a later launch could not run safely. */
static int hb_unload_for_refresh(void)
{
    uint32_t i;
    int loaded = 0;
    for (i = 0; i < (uint32_t)g_launch_count; i++) if (s_app_arena[i]) loaded = 1;
    if (loaded) {
        hb_sled_init();
        if (!s_sled) return 0;
        hb_surface_drain_pending();
        hb_free_app_aux();
    }
    s_shared.prepare_unload = 0;
    hb_unload_other_apps(-1);
    return 1;
}

static int hb_refresh_apps(int returning_home)
{
    void *next;
    uint32_t i, j, count, sum;
    int changed;
    if (s_refreshing || !s_apps_loaded || !hb_fs_is_dir("/iPod_Control")) return 0;
    if (s_cur_app_id || (s_shared.prepare_unload && !s_shared.prepare_unload())) return 0;
    s_refreshing = 1;
    /* Back on Home every app is unloaded anyway. Do it BEFORE the scan: the
     * scan's blocks (and a retained catalog, if it changed) would otherwise sit
     * beside the quitting app's arena and split the big free block once that
     * arena is freed. From nano7kit by Shimku (MIT). */
    if (returning_home && !hb_unload_for_refresh()) { s_refreshing = 0; return 0; }
    next = hb_app_catalog_load(APP_DISK_PATH, s_resident_version, s_next_files, hb_trace_log);
    if (!next) { s_refreshing = 0; return 0; }
    count = ((const hb_app_pack_t *)next)->count;
    sum = hb_catalog_sum(next, s_next_files, count);
    changed = !s_live_pack || sum != s_live_sum;
    if (changed && !returning_home && !hb_unload_for_refresh()) {
        hb_os_free(next); s_refreshing = 0; return 0;
    }
    if (!changed) {
        if (returning_home) {
            hb_silver_icon_refresh();
            hb_silver_home_reload();
        }
        hb_os_free(next); s_refreshing = 0; return 1;
    }
    const uint32_t *off = (const uint32_t *)((const uint8_t *)next + 12u);
    for (i = 0; i < (uint32_t)g_launch_count; i++) {
        for (j = 0; j < count; j++) {
            const hb_app_bundle_t *b = (const hb_app_bundle_t *)((const uint8_t *)next + off[j]);
            const char *a = g_launch[i].sbid, *p = (const char *)b + b->sbid_off;
            while (*a && *a == *p) { a++; p++; }
            if (!*a && !*p) break;
        }
        if (j == count) hb_silver_home_hide_item(g_launch[i].sbid);
    }
    for (i = 0; i < count; i++) s_files[i] = s_next_files[i];
    s_live_sum = sum;
    g_launch_count = hb_app_register_pack(next, hb_os_alloc, hb_trace_log,
        g_launch, HB_MAX_APPS, SILVERDB_OBJ, SILVERDB_NODE,
        hb_silver_icon_live() ? 2 : 1, s_files);
    /* Resource objects now reference next. Retain one previous catalog through
     * the following Home cycle as well, so queued cell teardown can finish. */
    if (s_retired_pack) hb_os_free(s_retired_pack);
    s_retired_pack = s_live_pack;
    s_live_pack = next;
    s_app_fail_mask = 0;
    hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, 0);
    hb_boot_report(BOOT_REPORT_APP_COUNT_OFFSET, (uint32_t)g_launch_count);
    hb_trace_log("APPREF  ", (uint32_t)g_launch_count, 0);
    s_refreshing = 0;
    return 1;
}

/* Let the USB/navigation message finish, including cached-view teardown,
 * before rebuilding Home. A one-shot timer posts back to the Home controller's
 * UI message queue; no UI mutation runs on the timer/USB task. */
static uint8_t s_refresh_timer[128] __attribute__((aligned(8)));
static uint8_t s_refresh_timer_initialized, s_refresh_pending;

static void hb_schedule_app_refresh(void *self)
{
    if (s_refresh_pending) return;
    s_refresh_pending = 1;
    if (!s_refresh_timer_initialized) {
        ((timer_ctor_t)(A_TIMER_CTOR | 1u))(s_refresh_timer, self, 0, 0);
        s_refresh_timer_initialized = 1;
    }
    ((timer_set_t)(A_TIMER_SET | 1u))(s_refresh_timer, (long long)500);
    ((timer1_t)(A_TIMER_START | 1u))(s_refresh_timer);
}

/* Cohesive Pre-Desktop Auto-Boot for iOS (/iOS/.autoboot):
 * Runs on initial boot BEFORE hb_app_register_pack() / Home desktop render so
 * RetailOS's exact device-color Apple boot logo stays frozen on screen with
 * zero Home Screen flash. Holding Home or Vol+ at startup skips Auto-Boot
 * cleanly into RetailOS. If the configured image is missing or fails to boot,
 * the iOS app returns cleanly, we free its arena, and RetailOS finishes booting. */
static void hb_try_preboot_ios(const void *pack, const hb_app_files_t *files, int dc_idx)
{
    if (!pack || !files || !s_fb || !hb_fs_exists("/iOS/.autoboot"))
        return;
    if (hb_button_pressed(HB_BTN_VOL_UP) || hb_button_pressed(HB_BTN_VOL_DOWN) ||
        hb_button_pressed(HB_BTN_HOME)) {
        /* Optional Boot Setting (b=1 in /iOS/settings.cfg): bypassing Auto-Boot once
         * disables Auto-Boot by removing /iOS/.autoboot. */
        if (hb_fs_exists("/iOS/settings.cfg")) {
            char cfg[64];
            uint32_t cn = hb_fs_read("/iOS/settings.cfg", cfg, sizeof(cfg) - 1u);
            cfg[cn] = '\0';
            for (uint32_t ci = 0; ci + 2u < cn; ci++) {
                if (cfg[ci] == 'b' && cfg[ci + 1u] == '=' && cfg[ci + 2u] != '0') {
                    (void)hb_fs_remove("/iOS/.autoboot");
                    break;
                }
            }
        }
        hb_trace_log("PREBSKP ", 1u, 0u);
        return;
    }
    const hb_app_pack_t *h = (const hb_app_pack_t *)pack;
    const uint32_t *off = (const uint32_t *)((const uint8_t *)pack + 12u);
    for (uint32_t i = 0; i < h->count; i++) {
        const hb_app_bundle_t *b = (const hb_app_bundle_t *)((const uint8_t *)pack + off[i]);
        const char *a = (const char *)b + b->sbid_off;
        const char *want = "hb.ios";
        while (*a && *a == *want) { a++; want++; }
        if (*a == 0 && *want == 0 && files[i].standalone && files[i].folder[0]) {
            char path[96];
            int p = 0, j;
            const char *pre = "/Apps/", *suf = "/app.hbapp";
            for (j = 0; pre[j]; j++) path[p++] = pre[j];
            for (j = 0; files[i].folder[j] && p < 80; j++) path[p++] = files[i].folder[j];
            for (j = 0; suf[j]; j++) path[p++] = suf[j];
            path[p] = 0;
            void *arena = 0;
            uint32_t code_len = 0;
            void *entry = hb_reloc_load_file_verified(
                path, &arena, &code_len, files[i].executable_hash);
            if (!entry || !arena) {
                hb_trace_log("PREBERR ", 1u, i);
                return;
            }
            int devcolor = (dc_idx >= 0 && dc_idx < hb_devcolor_count())
                         ? dc_idx : hb_devcolor_get();
            s_shared.preboot.devcolor  = devcolor;
            s_shared.preboot.keep_logo = 1u;
            s_shared.preboot.reserved  = 0u;
            s_shared.preboot.magic     = HB_PREBOOT_MAGIC;
            hb_trace_log("PREBOOT ", (uint32_t)(uintptr_t)entry, (uint32_t)devcolor);
            ((hb_surface_entry_t)entry)(0, s_fb, FB_W, FB_H, &s_shared);
            /* Returned (missing image or fallback) -> clean up and boot RetailOS */
            s_shared.preboot.magic = 0u;
            hb_os_free(arena);
            hb_icache_sweep();
            return;
        }
    }
}

/* Optional one-shot auto-launch (/Apps/.autolaunch containing an SBID such as
 * "hb.ios" or "hb.calculator"). Always deleted BEFORE launching so a
 * crash or reboot can never enter a launch loop. Runs on the Home UI thread
 * right after USB-return refresh completes. */
static void hb_try_autolaunch(void *self)
{
    if (s_cur_app_id != 0 || !hb_fs_exists("/Apps/.autolaunch"))
        return;
    char sbid[32];
    uint32_t n = hb_fs_read("/Apps/.autolaunch", sbid, sizeof(sbid) - 1u);
    (void)hb_fs_remove("/Apps/.autolaunch");
    while (n > 0u && (sbid[n - 1u] == '\n' || sbid[n - 1u] == '\r' || sbid[n - 1u] == ' '))
        n--;
    sbid[n] = '\0';
    if (n == 0u)
        return;
    for (int k = 0; k < g_launch_count; k++) {
        const char *a = g_launch[k].sbid, *p = sbid;
        while (*a && *a == *p) { a++; p++; }
        if (*a == 0 && *p == 0) {
            hb_trace_log("AUTOLN  ", (uint32_t)k, g_launch[k].app_id);
            hb_app_launch(self, &g_launch[k]);
            return;
        }
    }
}

__attribute__((section(".text.hook"), used, noinline))
static int hb_home_message_hook(void *self, void *msg)
{
#ifdef HB_COVERFLOW
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG &&
        cf_music_watch_fired(&s_music_watch, self, *(void **)((char *)msg + 8u)))
        return 1;
#endif
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG &&
        *(void **)((char *)msg + 8u) == (void *)s_refresh_timer) {
        if (s_refresh_pending) {
            s_refresh_pending = 0;
            if (hb_refresh_apps(1))
                hb_try_autolaunch(self);
        }
        return 1;
    }
    return ((msg_fn_t)HB_SILVER_HOME_MESSAGE_ORIG)(self, msg);
}

#ifdef HB_COVERFLOW
/* A completed Home icon tap proves that the player did not return to
 * the covered app. Neither hide, USB refresh nor a back preview proves
 * this. Honor the app's audio shutdown contract before retiring it. */
static void hb_finish_covered_app(void)
{
    uint32_t id = s_cur_app_id;
    void *view = s_covered_view;
    if (!id || !view || !s_covered_hidden || s_refreshing || s_surface_view || s_timer_started)
        return;
    s_refreshing = 1;
    if ((!s_shared.prepare_unload || s_shared.prepare_unload()) &&
        s_cur_app_id == id && s_covered_view == view && s_covered_hidden &&
        !s_surface_view && !s_timer_started) {
        s_shared.prepare_unload = NULL;
        hb_trace_log("COVHOME ", id, 0);
        hb_surface_teardown();
    }
    s_refreshing = 0;
}
#endif

/* RAW-MESSAGE slot (+0x188): taps arrive here. Translate the message EXACTLY
 * once; if it's one of our custom items ("sbitem.hb.<folder>.clicked"), route it
 * and consume; otherwise the helper dispatches it directly (no re-forward,
 * which would translate the same message twice). */
__attribute__((section(".text.hook"), used, noinline))
static int rawmsg_hook(void *self, void *msg)
{
    char ev[64];
    int refresh_home = 0;
    /* Snapshot before forwarding: stock handlers can release message payloads.
     * USB return rebuilds Home via model notifications, not a Main action. */
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == 30u) {
        const uint32_t *payload = *(const uint32_t **)((char *)msg + 8u);
        refresh_home = payload && payload[1] == HB_SILVER_HOME_REFRESH_NOTICE;
    }
    int r = hb_silver_rawmsg(self, msg, "sbitem.hb.", ".clicked", ev, sizeof ev);
#ifdef HB_COVERFLOW
    if (!refresh_home && s_covered_hidden &&
        (r == HB_SILVER_RAWMSG_CLAIMED || cf_music_stock_tap(ev)))
        hb_finish_covered_app();
#endif
    if (r == HB_SILVER_RAWMSG_CLAIMED) {
        if (!hb_refresh_apps(0)) return 1;
        /* ev = "sbitem.<sbid>.clicked"; sbid ("hb.<folder>") begins after "sbitem."
         * (7 chars) and runs to ".clicked". Match it against the registry by sbid
         * STRING (never a numeric index) — an app keeps its identity + home-screen
         * position as others are added/removed. The '.' guard after the sbid
         * prevents a prefix collision (hb.pong vs hb.pong2). */
        const char *sb = ev + 7;
        int k;
        for (k = 0; k < g_launch_count; k++) {
            const char *a = g_launch[k].sbid, *p = sb;
            while (*a && *a == *p) { a++; p++; }
            if (*a == 0 && *p == '.') {       /* full sbid matched, then ".clicked" */
                hb_trace_log("HBTAP   ", (uint32_t)k, g_launch[k].app_id);
                hb_app_launch(self, &g_launch[k]);
                break;
            }
        }
        return 1;                            /* our app handled the tap */
    }
    /* Queue after stock notification handling; cached native views may still
     * be completing the USB transition when this inner handler returns. */
#ifdef HB_COVERFLOW
    if (refresh_home) hb_music_cancel();
    else if (!s_refreshing && !s_cur_app_id && ev[0] == 's' && hb_host_screens_ready())
        cf_music_watch_start(&s_music_watch, &s_music, self, ev);
#endif
    if (refresh_home) hb_schedule_app_refresh(self);
    return r;
}

/* ACTION slot: setup runs here, in the proven-stable dispatch context. */
__attribute__((section(".text.hook"), used, noinline))
static int action_hook(void *self, const char *name, void *msg)
{
    /* Bluetooth serial link upkeep (hb_bt.h). This dispatch hook is the context n7airpods proved
     * safe for L2CAP work. Cheap when idle; opens nothing until an app asks. */
    bt_serial_poll();

    /* (2) Once per boot: build every forwarding trampoline (in our .bss) from
     * the verified 39A10023 stock prologue, then point the firmware entry at our
     * hook. Always from the stock bytes, so a firmware entry a previous boot
     * left patched in DRAM is simply overwritten. */
    if (!s_hooks_patched) {
        s_hooks_patched = 1;
        hb_sled_init();
        int bt_fix = hb_bluetooth_fix();
        int dock_fix = hb_dock_fix();
        hb_trace_log("BTFIX   ", (uint32_t)bt_fix, 0);
        hb_trace_log("DOCKFIX ", (uint32_t)dock_fix, 0);
        hb_boot_report(0x154u, (uint32_t)bt_fix);
        hb_boot_report(0x158u, (uint32_t)dock_fix);
        hb_silver_patch_function_stock(ADDR_GETRESOURCE, (void *)&getres_hook,
                                       s_getres_tramp,
                                       GETRES_STOCK, sizeof GETRES_STOCK);
        hb_trace_log("GRPATCH ", *(uint32_t *)(uintptr_t)ADDR_GETRESOURCE, 0);

        hb_silver_patch_function_stock(ADDR_POSTTOUCH, (void *)&hb_posttouch_hook,
                                       s_posttouch_tramp,
                                       POSTTOUCH_STOCK, sizeof POSTTOUCH_STOCK);
        hb_trace_log("PTPATCH ", *(uint32_t *)(uintptr_t)ADDR_POSTTOUCH, 0);

        /* Re-aim Home-triple-click at our screenshot hook. We never forward through
         * a trampoline (we reimplement the original), so a plain repoint is
         * correct whether the entry is pristine or already redirected. */
        hb_silver_repoint_function(A_HOME_TRIPLE, (void *)&hb_home_triple_hook);
        hb_trace_log("SHOTPCH ", *(uint32_t *)(uintptr_t)A_HOME_TRIPLE, 0);

        /* All demo-bar hooks use absolute jumps: resident allocations can be
         * more than 16 MiB from firmware. Relocate the clock's PC-relative
         * literal explicitly; its original value remains the firmware's. */
        for (unsigned i = 0; i < sizeof DTTS_RELOCATED; i++)
            s_dtts_tramp[i] = DTTS_RELOCATED[i];
        *(uint32_t *)(s_dtts_tramp + 16) = *(const uint32_t *)DTTS_LITERAL;
        hb_silver_repoint_function_abs((uint32_t)(uintptr_t)(s_dtts_tramp + 8),
                                       (void *)(uintptr_t)(A_DTTS + 8));
        hb_icache_invalidate((uint32_t)(uintptr_t)s_dtts_tramp, 20);
        hb_silver_repoint_function_abs(A_DTTS, (void *)&hb_dtts_hook);
        hb_trace_log("DTTSPCH ", *(uint32_t *)(uintptr_t)A_DTTS, 0);

        hb_silver_patch_function_abs_stock(A_BATT_LEVEL, (void *)&hb_batt_level_hook,
                                           s_batt_level_tramp,
                                           BATT_LEVEL_STOCK, sizeof BATT_LEVEL_STOCK);
        hb_silver_patch_function_abs_stock(A_BATT_STATUS, (void *)&hb_batt_status_hook,
                                           s_batt_status_tramp,
                                           BATT_STATUS_STOCK, sizeof BATT_STATUS_STOCK);
        hb_trace_log("BATTPCH ", *(uint32_t *)(uintptr_t)A_BATT_LEVEL,
                                 *(uint32_t *)(uintptr_t)A_BATT_STATUS);
        /* SVC #70 cleans D-cache only; evict any already-cached firmware lines
         * (e.g. BT A2DP send loop or dock ID writer) from L1 I-cache now. */
        hb_icache_sweep();

#if HB_REC_INTERCEPT
        hb_rec_install();       /* singleton-controller message handler filter for the capture timer */
#endif

        /* File I/O yields to other tasks, so it must not run until the firmware
         * entries above point at this image. */
        save_last_trace();
        int earpods_fix = hb_earpods_fix();
        hb_trace_log("EARPODS ", (uint32_t)earpods_fix, 0);
    }

    /* (3) Once per boot: register every app from the on-disk .app PACK. The pack
     * is read into an exact-size heap block that stays allocated (the icon bitmaps
     * it contains become bitmap-cache entries). The registrar does the batched
     * icon cache-table extension, adds the home items, and fills g_launch[]. */
    if (!s_apps_loaded) {
        hb_trace_log("APPLOAD ", 0, 0);
        s_apps_loaded = 1;
        s_refreshing = 1; /* registration may yield to a nested USB notice */

        /* Read the optional colour override before publishing Home items.
         * hb_silver_home_reload may render disk-backed icons immediately, and
         * those reads share hb_fs's deliberately single-operation cache. */
        char dc[4] = {0};
        int dc_idx = -1;
        if (hb_fs_read(DEVCOLOR_PATH, dc, sizeof dc - 1) > 0 &&
            dc[0] >= '0' && dc[0] <= '9') {
            dc_idx = dc[0] - '0';
            if (dc[1] >= '0' && dc[1] <= '9')
                dc_idx = dc_idx * 10 + (dc[1] - '0');
        }

        /* OS-mutating registration (icon table extension, labels, screen, home
         * items) is gated on whether our bitmap-cache entries are already LIVE
         * (hb_silver_icon_live): never extend the cache twice. The untethered
         * loader runs us once per boot, when the cache has just been reset. */
        int reg = !hb_silver_icon_live();
        /* The two blocks the resident keeps for the whole boot
         * (I-cache sled, LVGL framebuffer) are taken now, with the other boot
         * blocks, instead of at the first launch, where they landed beside
         * that app's arena and split the big free block once it was freed. */
        hb_sled_init();
        if (!s_fb)
            s_fb = (uint32_t *)hb_os_alloc(FB_W * FB_H * 4u);
        hb_trace_log("BOOTBLK ", (uint32_t)(uintptr_t)s_sled, (uint32_t)(uintptr_t)s_fb);
        /* Merge independent disk manifests before the single batched registrar
         * call. No shared catalog rewrite is needed to install a prebuilt app. */
        const void *pack = hb_app_catalog_load(APP_DISK_PATH, s_resident_version, s_files, hb_trace_log);
        s_live_pack = (void *)pack;
        if (pack) {
            s_live_sum = hb_catalog_sum(pack, s_files, ((const hb_app_pack_t *)pack)->count);
            /* Pre-desktop cohesive Auto-Boot: if /iOS/.autoboot is armed (and Home/Vol+
             * not held), pivot straight into iOS BEFORE registering Home items so
             * RetailOS's exact device-color Apple boot logo stays untouched on screen. */
            hb_try_preboot_ios(pack, s_files, dc_idx);
            g_launch_count = hb_app_register_pack(pack,
                                hb_os_alloc,    /* nothrow; every callee NULL-checks */
                                (void (*)(const char *, uint32_t, uint32_t))&hb_trace_log,
                                g_launch, HB_MAX_APPS,
                                SILVERDB_OBJ, SILVERDB_NODE, reg, s_files);
        }
        hb_trace_log("APPSREG ", (uint32_t)g_launch_count, (uint32_t)reg);
        hb_boot_report(BOOT_REPORT_REGISTER_OFFSET, 1);
        hb_boot_report(BOOT_REPORT_APP_COUNT_OFFSET,
                       (uint32_t)g_launch_count);
        hb_boot_report(BOOT_REPORT_PRELOAD_OFFSET, 0);
        hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, 0);
        hb_boot_report(BOOT_REPORT_HEAP_BOOT_FREE_OFFSET,
                       hb_os_heap_free());
        hb_boot_report(BOOT_REPORT_HEAP_BOOT_LARGEST_OFFSET,
                       hb_os_heap_largest());

        /* Optional device-colour override: /Library/devcolor holds an index
         * (0 = Space Gray .. 11). RAM only, re-applied each boot; delete the file
         * to go back to the factory colour. */
        if (dc_idx >= 0 && dc_idx < hb_devcolor_count())
            hb_devcolor_set(dc_idx);
        if (dc_idx >= 0)
            hb_trace_log("DEVCOLOR", (uint32_t)dc_idx,
                         (uint32_t)hb_devcolor_get());
        s_refreshing = 0;
        if (hb_fs_exists("/Apps/.autolaunch"))
            hb_schedule_app_refresh(self);
    } else if (name) {
        const char *p = name, *want = "HandleGotoMainScreen";
        while (*want && *want == *p) { want++; p++; }
        if (!*want && !*p) {
#ifdef HB_COVERFLOW
            hb_music_cancel();
#endif
            hb_schedule_app_refresh(self);
        }
    }
    if (name) {
        const char *p = name, *want = "NanoAppsInitialize";
        while (*want && *want == *p) { want++; p++; }
        if (!*want && !*p) return 1;
    }
    return ((dispatch_t)HB_SILVER_HOME_DISPATCH_ORIG)(self, name, msg);
}

/* ---- Settings: Tethering row and native screen --------------------------------
 * Two stock Settings classes are involved. Both talk to their table through a
 * second (data source) interface at this+0xd0 whose slots 3 and 9 are thunks into
 * the row-count and cell-style code, so those slots are patched.
 *
 *   root menu (two vtable copies, A and B): section 1 lists General..Photos; row 5
 *     is a stock row shown only with a sports kit (flag at [self+0xf1]). Without
 *     it we lend that style to a "Tethering" row.
 *   General (G): 3 sections of 1, 3 and 2 rows, no value texts. Tapping our row
 *     pushes General normally and takes its table over for that one instance. */
#define SET_SLOT_NAME     0x0a8u
#define SET_SLOT_RAW      0x188u
#define SET_SLOT_ROWS     0x00cu                /* data source slot 3: row count */
#define SET_SLOT_CELL     0x024u                /* data source slot 9: cell style */
#define SET_DS_ADJ        0xd0u
#define SET_RAW_ORIG      0x081c4505u
#define SET_FLAG_OFF      0xf1u
#define SET_ROWS_ORIG     0x084b56a1u           /* root: thunk -> 0x0824c828 */
#define SET_CELL_ORIG     0x084b569bu           /* root: thunk -> 0x0824c7ac */
#define SET_CELL_ID       0x0dad13b4u           /* root style +6 */
#define SET_ROW_SECTION   0                    /* Bluetooth's group: row 1 is ours */
#define SET_ROW_INDEX     1
#define SET_CHOSEN_PREFIX "table.229449733.csid.229446580"   /* decimal of table / style */

#define MUS_PRIMARY_A     0x087a3470u           /* Settings > Music class, vtable copy A */
#define MUS_DS_A          0x087a3630u
#define MUS_PRIMARY_B     0x087bd640u           /* copy B (derived, own dtor/msg) */
#define MUS_DS_B          0x087bd804u
#define MUS_NAME_ORIG     0x0820dd19u
#define MUS_ROWS_ORIG     0x084b5629u           /* direct: 6 rows in section 0 */
#define MUS_CELL_ORIG     0x084b561du           /* thunk -> 0x0820dd50 */
#define MUS_SCREEN_ID     0x0dad0a33L           /* "SettingsMenus_Playback_Screen" */
#define MUS_LAYOUT_ID     0x0dad093cL           /* "SettingsMenus_Playback_Default_Layout" */
/* Music's own cell styles: a switch (bound to Playback.Shake), a row with a value
 * and chevron, and a second value row. Their text comes from these Str ids. */
#define ST_SWITCH         0x0dad13b8u
#define ST_ROW            0x0dad13bau
#define ST_INFO           0x0dad13bbu
#define SHAKE_KEY         "Playback.Shake"
#define STORE_VT          0x087ecf48u           /* settings store class vtable */
#define STORE_SETB_ORIG   0x08453f9du           /* slot 0x3c: set bool (key, value) */
#define STORE_GETB_ORIG   0x08453ae1u           /* slot 0x4c: get bool (key, &value) */
#define STORE_SINGLETON   0x0841b3a0u

typedef int      (*set_rows_t)(void *self, int a, int section);
typedef uint32_t (*set_cell_t)(void *self, int a, const int *section_row);

/* `ds` is the data source interface pointer: the controller is SET_DS_ADJ below it. */
static int hb_set_row_active(void *ds)
{
    return !*((const uint8_t *)ds - SET_DS_ADJ + SET_FLAG_OFF);
}


static int hb_tr_is_ours(void *ds)
{
    void *inst = (char *)ds - SET_DS_ADJ;
    if (s_tr_cntlr == inst)
        return 1;
    if (s_tr_push && !s_tr_cntlr) {
        s_tr_cntlr = inst;            /* the first table built while we push is ours */
        return 1;
    }
    return 0;
}

static int hb_is_mus_ds(uint32_t v) { return v == MUS_DS_A || v == MUS_DS_B; }
static int hb_tr_cls(uint32_t vt) { return vt == MUS_PRIMARY_A ? 0 : vt == MUS_PRIMARY_B ? 1 : -1; }

/* The screen, one section like stock Music:
 *   0  [switch]  Tethering             real switch, bound to the store (below)
 *   1  [row]     Phone      <name>     tap: next paired phone
 *   2  [row]     Status     <state>
 *   3  [row]     IP Address <ip>       only while online */
static int s_tr_nphones;              /* paired phones (devices are phones-first) */
static volatile uint8_t s_tr_up;      /* IP row is shown */
static volatile uint8_t s_tr_want;    /* switch position shown */
static uint8_t s_tr_grace;            /* ticks to leave the switch alone after a tap */
static uint8_t s_tr_test_hold;        /* ticks to keep a finished test result on show */

static int hb_tr_nrows(void) { return 3; }

static char *hb_tr_put(char *d, const char *s, int max)
{
    int n = 0;
    while (*s && n < max - 1) { *d++ = *s++; n++; }
    *d = 0;
    return d;
}

static void hb_tr_status(hb_net_status_t *st)
{
    if (s_net_api) s_net_api->get_status(st);
    else for (uint32_t i = 0; i < sizeof *st; i++) ((char *)st)[i] = 0;
}

static void hb_tr_load(void)
{
    hb_net_status_t st;
    int n = 0;
    hb_tether_load_devices();
    while (n < TR_MAX_PHONES && hb_tether_device(n) && hb_tether_device(n)->is_phone)
        n++;
    s_tr_nphones = n;
    hb_tr_status(&st);
    s_tr_up = st.state == HB_NET_UP && st.ip;
    s_tr_want = st.state != HB_NET_OFF;
    s_tr_grace = 0;
}

static void hb_tr_fill(int row)
{
    hb_net_status_t st;
    char *l = s_tr_label[row], *v = s_tr_value[row];
    for (int i = 0; i < TR_TEXT; i++) l[i] = v[i] = 0;
    hb_tr_status(&st);
    if (row == 0) {
        hb_tr_put(l, "Tethering", TR_TEXT);
    } else if (row == 1) {
        const hb_tether_dev_t *d = s_tr_nphones ? hb_tether_device(hb_tether_selected()) : 0;
        hb_tr_put(l, "Phone", TR_TEXT);
        hb_tr_put(v, d ? d->name : "None paired", TR_TEXT);
    } else {
        if (st.state == HB_NET_UP && st.ip && hb_nettest_state() != HB_NETTEST_IDLE) {
            hb_tr_put(l, "Internet", TR_TEXT);              /* tap the row to test */
            hb_tr_put(v, hb_nettest_text(), TR_TEXT);
        } else if (st.state == HB_NET_UP && st.ip) {
            char ip[20];
            hb_tr_put(l, "IP Address", TR_TEXT);
            hb_tether_put_ip(ip, st.ip);
            hb_tr_put(v, ip, TR_TEXT);
        } else {
            hb_tr_put(l, "Status", TR_TEXT);
            hb_tr_put(v, st.state != HB_NET_OFF ? "Connecting"
                       : st.last_error ? hb_tether_fail_text(st.last_error) : "Off", TR_TEXT);
        }
    }
}

static void hb_tr_fill_all(void)
{
    for (int k = 0; k < 3; k++) hb_tr_fill(k);
}

__attribute__((section(".text.hook"), used, noinline))
static int set_rows_hook(void *self, int a, int section)
{
    if (hb_is_mus_ds(*(const uint32_t *)self)) {
        if (hb_tr_is_ours(self))
            return section == 0 ? hb_tr_nrows() : 0;
        return ((set_rows_t)MUS_ROWS_ORIG)(self, a, section);
    }
    int n = ((set_rows_t)SET_ROWS_ORIG)(self, a, section);
    if (section == SET_ROW_SECTION && hb_set_row_active(self))
        n++;                            /* after Bluetooth, in its group */
    return n;
}

__attribute__((section(".text.hook"), used, noinline))
static uint32_t set_cell_hook(void *self, int a, const int *sr)
{
    if (hb_is_mus_ds(*(const uint32_t *)self)) {
        if (sr && hb_tr_is_ours(self)) {
            if (sr[0] != 0 || sr[1] < 0 || sr[1] >= hb_tr_nrows())
                return 0;
            hb_tr_fill_all();
            return sr[1] == 0 ? ST_SWITCH : sr[1] == 1 ? ST_ROW : ST_INFO;
        }
        return ((set_cell_t)MUS_CELL_ORIG)(self, a, sr);
    }
    if (sr && sr[0] == SET_ROW_SECTION && sr[1] == SET_ROW_INDEX) {
        /* The label request follows this call: serve ours only for our row. */
        s_teth_row_on = (uint8_t)hb_set_row_active(self);
        if (s_teth_row_on)
            return SET_CELL_ID;
    }
    return ((set_cell_t)SET_CELL_ORIG)(self, a, sr);
}

static void hb_tr_timer_start(void *cntlr);
static void hb_tr_timer_stop(void);
static void hb_pwr_refresh(void);

/* Open the native Tethering screen from the Settings controller `self`. */
static void hb_open_tethering_screen(void *self)
{
    void *c;
    (void)hb_net_get();                 /* load netd now, not while a table builds */
    hb_tr_load();
    s_tr_cntlr = 0;
    s_tr_push = 1;
    c = hb_silver_push_screen_id(self, MUS_SCREEN_ID, MUS_LAYOUT_ID);
    s_tr_push = 0;
    if (c && !s_tr_cntlr)
        s_tr_cntlr = c;
    if (s_tr_cntlr && hb_tr_cls(*(uint32_t *)s_tr_cntlr) >= 0) {   /* only our hosted class */
        hb_tr_timer_stop();
        hb_tr_timer_start(s_tr_cntlr);
    }
    hb_trace_log("TRSCREEN", (uint32_t)(uintptr_t)c, (uint32_t)(uintptr_t)s_tr_cntlr);
}

/* Reload our table now (the stock call: find the table view by id, cast, reload).
 * The table id is the one the Music layout declares; try the shared one first. */
static void hb_tr_reload(void)
{
    typedef void *(*mgr_t)(void);
    typedef void *(*find_t)(void *mgr, uint32_t id, int a);
    typedef void *(*cast_t)(void *p, const void *src, const void *dst, long hint);
    void *mgr = ((mgr_t)(0x0841b40cu | 1u))();
    void *view;
    hb_tr_fill_all();
    if (!mgr)
        return;
    view = ((find_t)(uintptr_t)(*(uint32_t *)(*(uint32_t *)mgr + 0xd8u)))(mgr, s_tr_table_id, 0);
    if (view)
        view = ((cast_t)(0x0842b300u | 1u))(view, (const void *)0x0878b078u,
                                             (const void *)0x08787744u, -1);
    if (view)
        ((void (*)(void *))(0x08400596u | 1u))(view);
    else
        hb_trace_log("TRNOVIEW", s_tr_table_id, 0);
}

static void hb_tr_start_link(const hb_net_api_t *api)
{
    const hb_tether_dev_t *d = hb_tether_device(hb_tether_selected());
    if (d)
        api->start(d->addr);
}

/* ---- The switch. Music's switch cell reads and writes the settings store key
 * Playback.Shake. While our screen is up the store answers that key from our own
 * state and routes a write to netd; the real value is never changed (it is flipped
 * and restored only to make the switch view re-read). */
static uint32_t s_st_setb_orig = STORE_SETB_ORIG, s_st_getb_orig = STORE_GETB_ORIG;
typedef int (*st_setb_t)(void *s, const char *k, int v);
typedef int (*st_getb_t)(void *s, const char *k, uint8_t *o);

static int hb_is_shake(const char *k)
{
    const char *m = SHAKE_KEY;
    if ((uint32_t)(uintptr_t)k < 0x08000000u || (uint32_t)(uintptr_t)k >= 0x0a000000u)
        return 0;
    while (*m && *m == *k) { m++; k++; }
    return *m == 0 && *k == 0;
}

static void hb_tr_flip_notify(void)
{
    void *s = ((void *(*)(void))(STORE_SINGLETON | 1u))();
    uint8_t real = 0;
    if (!s) return;
    ((st_getb_t)(uintptr_t)s_st_getb_orig)(s, SHAKE_KEY, &real);
    ((st_setb_t)(uintptr_t)s_st_setb_orig)(s, SHAKE_KEY, !real);
    ((st_setb_t)(uintptr_t)s_st_setb_orig)(s, SHAKE_KEY, real);
}

static void hb_tr_switch(int on)
{
    const hb_net_api_t *api = hb_net_get();
    hb_net_status_t st;
    if (!api)
        return;
    api->get_status(&st);
    if (on) {
        if (s_tr_unload) {
            /* netd is part way through shutting down: it can't be cancelled, so the switch
             * bounces back; a moment later it will have been freed and loads afresh. */
            hb_tr_unload_step();
            if (s_tr_unload) {
                s_tr_want = 0;
                s_tr_grace = 0;
                hb_tr_flip_notify();
                return;
            }
            api = hb_net_get();
            if (!api)
                return;
            api->get_status(&st);
        }
        if (st.state == HB_NET_OFF) hb_tr_start_link(api);
    } else {
        if (st.state != HB_NET_OFF)
            api->stop();
        s_tr_unload = 1;                /* free netd's memory once the link is down */
    }
    s_tr_want = on ? 1 : 0;
    s_tr_grace = 3;
    hb_tether_set_want_on(on);
    s_tr_saved_on = on ? 1 : 0;
    hb_trace_log("TRSWITCH", (uint32_t)on, st.state);
}

/* netd is only loaded while it is wanted. Once Tethering is off it is shut down in the
 * background and its memory freed; switching on (or opening the Tethering screen)
 * loads it again. netd's unload() does a little each call, so it is stepped from the
 * Tethering screen's refresh while that is open and from the status bar's clock tick
 * after that. */

/* The saved Tethering switch, read from disk once and then kept in step with
 * hb_tr_switch, so the clock-tick paths never touch the file system. */
static int hb_tr_saved_on(void)
{
    if (s_tr_saved_on < 0)
        s_tr_saved_on = hb_tether_want_on() ? 1 : 0;
    return s_tr_saved_on;
}

static void hb_tr_unload_step(void)
{
    const hb_net_api_t *api = s_net_api;
    int r = 0;
    if (!s_tr_unload)
        return;
    if (!api || api->size < HB_NET_API_UNLOAD_SIZE || !api->unload) {
        s_tr_unload = 0;
        return;
    }
    for (int i = 0; i < 2 && r == 0; i++)
        r = api->unload();
    if (r == 0)
        return;
    s_tr_unload = 0;
    hb_trace_log("NETDUNL ", (uint32_t)r, 0);
    if (r == 1) {
        hb_os_free(s_net_arena);
        s_net_arena = 0;
        s_net_api = 0;
        s_net_load_failed = 0;       /* the next switch-on loads a fresh copy */
    } else if (r == -1) {
        s_net_api = 0;               /* stopped half way: leave the image where it is */
        s_net_load_failed = 1;
    }
}

/* Clock tick: step a running unload, and start one when netd sits loaded but idle with
 * nobody looking at the Tethering screen. */
static void hb_tr_idle_tick(void)
{
    hb_net_status_t st;
    int seen = s_tr_screen_seen;
    s_tr_screen_seen = 0;
    if (!s_net_api || s_tr_unload) {
        hb_tr_unload_step();
        return;
    }
    /* Never under a running app: it may still hold sockets or the API pointer. */
    if (seen || s_cur_app_id || hb_tr_saved_on())
        return;
    s_net_api->get_status(&st);
    if (st.state == HB_NET_OFF)
        s_tr_unload = 1;
}

/* If Tethering was left on, bring the link up without anyone opening Settings. netd is
 * not loaded (and its memory not taken) until both switches are on: the saved Tethering
 * switch and the Bluetooth switch. Whether the phone is actually in range is only known
 * by trying, so netd's own retries (slow, once it has failed a few times) settle that. */
#define TR_AUTOSTART_MS   15000u
#define TR_BT_STACK_RUNNING_ADDR 0x0891a998u   /* same flag netd reads as fw_stack_running() */
static uint8_t s_tr_auto_done;

static void hb_tr_autostart(void)
{
    const hb_net_api_t *api;
    hb_net_status_t st;
    if (s_tr_auto_done)
        return;
    /* Look at the saved switch first: when Tethering was left off (the usual case)
     * this is the only work the clock hook ever does for it, and the uptime timer
     * is not touched at all. */
    if (!hb_tr_saved_on()) {
        s_tr_auto_done = 1;
        return;
    }
    /* Bluetooth is off: leave netd unloaded and look again on a later tick, in case
     * it gets switched on. */
    if (*(const volatile uint32_t *)(uintptr_t)TR_BT_STACK_RUNNING_ADDR == 0)
        return;
    if (hb_time_uptime_ms() < TR_AUTOSTART_MS)
        return;
    s_tr_auto_done = 1;
    api = hb_net_get();
    if (!api)
        return;
    api->get_status(&st);
    if (st.state == HB_NET_OFF) {
        hb_tether_load_devices();
        hb_tr_start_link(api);
    }
    hb_trace_log("TRAUTO  ", st.state, 0);
}

__attribute__((section(".text.hook"), used, noinline))
static int st_getb_hook(void *s, const char *k, uint8_t *o)
{
    if (s_tr_cntlr && hb_is_shake(k)) {
        if (o) *o = s_tr_want;
        return 0;
    }
    return ((st_getb_t)(uintptr_t)s_st_getb_orig)(s, k, o);
}

__attribute__((section(".text.hook"), used, noinline))
static int st_setb_hook(void *s, const char *k, int v)
{
    if (s_tr_cntlr && hb_is_shake(k)) {
        hb_tr_switch(v != 0);
        hb_tr_flip_notify();
        return 0;
    }
    return ((st_setb_t)(uintptr_t)s_st_setb_orig)(s, k, v);
}

static void hb_store_install(void)
{
    volatile uint32_t *vt = (volatile uint32_t *)(uintptr_t)STORE_VT;
    uint32_t sets = vt[0x3c / 4u], gets = vt[0x4c / 4u];
    uint32_t hs = ((uint32_t)(uintptr_t)&st_setb_hook) | 1u, hg = ((uint32_t)(uintptr_t)&st_getb_hook) | 1u;
    if ((sets != STORE_SETB_ORIG && sets != hs) || (gets != STORE_GETB_ORIG && gets != hg)) {
        hb_trace_log("STOREBAD", sets, gets);
        return;
    }
    s_st_setb_orig = STORE_SETB_ORIG;
    s_st_getb_orig = STORE_GETB_ORIG;
    hb_silver_uitask_hook(STORE_VT, 0x3c, (void *)&st_setb_hook);
    hb_silver_uitask_hook(STORE_VT, 0x4c, (void *)&st_getb_hook);
    hb_trace_log("STOREOK ", sets, gets);
}

/* The IP / Status row was tapped while online: check that the internet is reachable.
 * The test never blocks (see hb_nettest.h); the tick below advances it. */
static void hb_tr_run_test(void)
{
    const hb_net_api_t *api = hb_net_get();
    if (!api || hb_nettest_state() == HB_NETTEST_RUNNING)
        return;
    hb_nettest_cancel();
    if (hb_nettest_start(api) == 0) {
        s_tr_test_hold = 0;
        hb_tr_reload();
    }
    hb_trace_log("TRTEST  ", (uint32_t)hb_nettest_state(), 0);
}

/* The phone row was tapped: next paired phone (reconnects if the link is on). */
static void hb_tr_next_phone(void)
{
    const hb_net_api_t *api = hb_net_get();
    hb_net_status_t st;
    int idx;
    if (!api || s_tr_nphones < 2)
        return;
    api->get_status(&st);
    idx = (hb_tether_selected() + 1) % s_tr_nphones;
    hb_tether_select(idx);
    if (st.state != HB_NET_OFF) {
        api->stop();
        hb_tr_start_link(api);
        s_tr_grace = 3;
    }
    hb_tr_reload();
}

/* ---- Live refresh: a repeating OS timer bound to our controller. Its message
 * arrives in the controller's own message handler (+0x40) on the UI task, where the
 * table reloads whenever the shown state changed and the switch follows netd. */
static uint8_t  s_tr_timer[128] __attribute__((aligned(8)));
static uint32_t s_tr_timer_live;
static uint32_t s_tr_sig;
#define TR_TIMER_MAGIC    0x54525452u
#define TR_TIMER_MS       1000u
static uint32_t s_tr_msg_orig[2];

static uint32_t hb_tr_signature(void)
{
    hb_net_status_t st;
    if (!s_net_api) return 0;
    s_net_api->get_status(&st);
    return st.state * 0x9e3779b1u ^ st.ip ^ (st.last_error << 24) ^
           ((uint32_t)hb_tether_selected() << 16) ^ (uint32_t)s_tr_nphones ^
           ((uint32_t)hb_nettest_state() << 28);
}

static void hb_tr_timer_start(void *cntlr)
{
    uint32_t i;
    for (i = 0; i < sizeof s_tr_timer; i++) s_tr_timer[i] = 0;
    ((timer_ctor_t)(A_TIMER_CTOR | 1u))(s_tr_timer, cntlr, 0, 0);
    ((timer_set_t)(A_TIMER_SET | 1u))(s_tr_timer, (long long)TR_TIMER_MS);
    ((timer1_t)(A_TIMER_START | 1u))(s_tr_timer);
    s_tr_timer_live = TR_TIMER_MAGIC;
    s_tr_sig = hb_tr_signature();
    hb_trace_log("TRTIMER ", (uint32_t)(uintptr_t)cntlr, TR_TIMER_MS);
}

static void hb_tr_timer_stop(void)
{
    if (s_tr_timer_live == TR_TIMER_MAGIC) {
        s_tr_timer_live = 0;
        ((timer1_t)(A_TIMER_STOP | 1u))(s_tr_timer);
        ((timer1_t)(A_TIMER_DESTROY | 1u))(s_tr_timer);
    }
}

static void hb_tr_tick(void)
{
    s_tr_screen_seen = 1;
    hb_tr_unload_step();
    hb_net_status_t st;
    uint32_t sig;
    hb_tr_status(&st);
    if (hb_nettest_state() != HB_NETTEST_IDLE) {
        if (st.state != HB_NET_UP) {
            hb_nettest_cancel();                    /* the link went away mid-test */
        } else if (hb_nettest_state() == HB_NETTEST_RUNNING) {
            if (hb_nettest_step() != HB_NETTEST_RUNNING) {
                s_tr_test_hold = 8;                  /* show the result for a while */
            }
        } else if (s_tr_test_hold && --s_tr_test_hold == 0) {
            hb_nettest_cancel();                    /* back to the IP address */
        }
    }
    sig = hb_tr_signature();
    if (s_tr_grace) {
        s_tr_grace--;
    } else if ((st.state != HB_NET_OFF) != (s_tr_want != 0)) {
        s_tr_want = st.state != HB_NET_OFF;       /* netd changed on its own */
        hb_tr_flip_notify();
    }
    if (sig != s_tr_sig) {
        s_tr_sig = sig;
        s_tr_up = st.state == HB_NET_UP && st.ip;
        hb_tr_reload();
    }
    hb_pwr_refresh();                    /* status-bar icon follows the link */
}

__attribute__((section(".text.hook"), used, noinline))
static int tr_msg_hook(void *self, void *msg)
{
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG &&
        self && self == s_tr_cntlr && s_tr_timer_live == TR_TIMER_MAGIC) {
        hb_tr_tick();
        /* A running test steps every 250 ms (a TLS handshake is several round trips). */
        ((timer_set_t)(A_TIMER_SET | 1u))(s_tr_timer,
            (long long)(hb_nettest_state() == HB_NETTEST_RUNNING ? 250u : TR_TIMER_MS));
        ((timer1_t)(A_TIMER_START | 1u))(s_tr_timer);       /* repeat */
        return 1;
    }
    {
        int c = self ? hb_tr_cls(*(uint32_t *)self) : -1;
        return c >= 0 && s_tr_msg_orig[c] ? ((msg_fn_t)(uintptr_t)s_tr_msg_orig[c])(self, msg) : 0;
    }
}

__attribute__((section(".text.hook"), used, noinline))
static int set_raw_hook(void *self, void *msg)
{
    char ev[96];
    int r;
    if (self && self == s_tr_cntlr) {
        /* Our screen: "table.<id>.csid.<style>.chosen" names the tapped style. The
         * switch row toggles through the store, not through this event. */
        r = hb_silver_rawmsg(self, msg, "table.", ".chosen", ev, sizeof ev);
        if (r == HB_SILVER_RAWMSG_CLAIMED) {
            uint32_t v = 0, t = 0;
            const char *q = ev;
            if (q[0] == 't' && q[5] == '.')
                for (const char *d = q + 6; *d >= '0' && *d <= '9'; d++)
                    t = t * 10u + (uint32_t)(*d - '0');
            if (t) s_tr_table_id = t;
            while (*q && !(q[0] == '.' && q[1] == 'c' && q[2] == 's' && q[3] == 'i' &&
                           q[4] == 'd' && q[5] == '.'))
                q++;
            if (*q)
                for (q += 6; *q >= '0' && *q <= '9'; q++)
                    v = v * 10u + (uint32_t)(*q - '0');
            hb_trace_log("TRCHOSE ", v, t);
            if (v == ST_ROW)
                hb_tr_next_phone();
            else if (v == ST_INFO)
                hb_tr_run_test();
            return 1;
        }
        return r;
    }
    r = hb_silver_rawmsg(self, msg, SET_CHOSEN_PREFIX, ".chosen", ev, sizeof ev);
    if (r == HB_SILVER_RAWMSG_CLAIMED) {
        hb_trace_log("SETTAP  ", 0, 0);
        hb_open_tethering_screen(self);
        return 1;
    }
    return r;
}

/* Our instance is going away: forget it before its memory is reused. */
static uint32_t s_tr_dtor_orig[2][2];     /* [class copy][complete, deleting] */

static void *hb_tr_dtor(void *self, int which)
{
    int c = hb_tr_cls(*(uint32_t *)self);
    if (self == s_tr_cntlr) {
        hb_tr_timer_stop();
        hb_nettest_cancel();                 /* the test's sockets are ours: close them */
        s_tr_cntlr = 0;
        hb_trace_log("TRGONE  ", (uint32_t)(uintptr_t)self, 0);
    }
    return c >= 0 && s_tr_dtor_orig[c][which]
               ? ((void *(*)(void *))(uintptr_t)s_tr_dtor_orig[c][which])(self) : self;
}

__attribute__((section(".text.hook"), used, noinline))
static void *set_dtor0_hook(void *self) { return hb_tr_dtor(self, 0); }
__attribute__((section(".text.hook"), used, noinline))
static void *set_dtor1_hook(void *self) { return hb_tr_dtor(self, 1); }

/* One class: verify every slot still holds the stock method (or our hook, on a
 * re-deploy) before touching it. `host` 1/2 = Music copy A/B, which also gets the
 * dtor and message hooks. Returns 1 when patched. */
static int hb_patch_settings_class(uint32_t primary, uint32_t dsv, uint32_t name_orig,
                                   uint32_t rows_orig, uint32_t cell_orig, int host)
{
    volatile uint32_t *vt = (volatile uint32_t *)(uintptr_t)primary;
    volatile uint32_t *ds = (volatile uint32_t *)(uintptr_t)dsv;
    uint32_t name = vt[SET_SLOT_NAME / 4u], raw = vt[SET_SLOT_RAW / 4u];
    uint32_t rows = ds[SET_SLOT_ROWS / 4u], cell = ds[SET_SLOT_CELL / 4u];
    int ours = rows == (((uint32_t)(uintptr_t)&set_rows_hook) | 1u);
    if (name != name_orig ||
        (!ours && (raw != SET_RAW_ORIG || rows != rows_orig || cell != cell_orig))) {
        hb_trace_log("SETROWNO", primary, rows);
        return 0;
    }
    hb_silver_uitask_hook(primary, SET_SLOT_RAW,  (void *)&set_raw_hook);
    hb_silver_uitask_hook(dsv,     SET_SLOT_ROWS, (void *)&set_rows_hook);
    hb_silver_uitask_hook(dsv,     SET_SLOT_CELL, (void *)&set_cell_hook);
    if (host) {
        int c = host - 1;
        uint32_t p0 = hb_silver_uitask_hook(primary, 0x00u, (void *)&set_dtor0_hook);
        uint32_t p1 = hb_silver_uitask_hook(primary, 0x04u, (void *)&set_dtor1_hook);
        uint32_t pm = hb_silver_uitask_hook(primary, MSG_SLOT_OFF, (void *)&tr_msg_hook);
        if (pm != (((uint32_t)(uintptr_t)&tr_msg_hook) | 1u)) s_tr_msg_orig[c] = pm;
        if (p0 != (((uint32_t)(uintptr_t)&set_dtor0_hook) | 1u)) s_tr_dtor_orig[c][0] = p0;
        if (p1 != (((uint32_t)(uintptr_t)&set_dtor1_hook) | 1u)) s_tr_dtor_orig[c][1] = p1;
    }
    return 1;
}

/* ---- Status-bar icons (hb_statusicon.h) -------------------------------------
 * Apps register small 8-bit masks; the resident paints them into the status bar next
 * to the stock icons (Bluetooth etc.), styled like the stock glyphs of that bar.
 *
 * The bar's battery is a TPowerStatusView, so its draw slot (+0xbc) is hooked as the
 * way in: it finds the bar's composite view (TCompositeView) and gives that bar's text
 * and full-width button children (instances only, via private vtable copies) a draw that
 * ends by blitting our icons with the OS's own rect-copy into a graphics context focused
 * on the bar. Only the last-drawn child that covers the icons paints, so nothing paints
 * over them. */
#define PWR_VT            0x087a4c0cu           /* TPowerStatusView vtable */
#define PWR_DRAW_ORIG     0x082157e5u
#define PWR_DTOR0_ORIG    0x08215879u
#define PWR_DTOR1_ORIG    0x0821586bu
#define ICO_GAP_FIRST     6                /* glyph to the stock icon next to it */
#define ICO_GAP_NEXT      3                /* between our own icons */
#define ICO_CENTRE_Y2     25               /* bar-local vertical centre of stock icons, x2 */
#define VIEW_FRAME_OFF    0x1f0u
#define STATUS_ICON_VT    0x08797774u      /* class of the bar's small status icons */
#define BATT_ART_WHITE    0x0dad0174u      /* first battery artwork id of the white set */

/* Icon table. Each icon keeps its 8-bit coverage mask and two renderings of it, one per
 * bar style, built the way that bar draws its own glyphs (measured from the stock
 * Bluetooth icon): dark/Home bar = flat #cdcdc7 over a 25% black shadow 2 px below;
 * light bar = flat #666666 over a faint white highlight offset (1,1). The surface is
 * one pixel wider and two taller than the mask to hold the shadow. */
typedef struct {
    uint8_t  used, visible, w, h;
    uint8_t  mask[HB_STATUSICON_MAX_W * HB_STATUSICON_MAX_H];
    uint32_t px[2][(HB_STATUSICON_MAX_W + 1) * (HB_STATUSICON_MAX_H + 2)];
    uint8_t  dev[2][HB_GFX_DEVICE_BYTES] __attribute__((aligned(8)));
    uint8_t  gfx[2][HB_GFX_CONTEXT_BYTES] __attribute__((aligned(8)));
    void    *ctx[2];
} sb_icon_t;
static sb_icon_t s_sb[HB_STATUSICON_MAX] __attribute__((aligned(8)));
static uint32_t s_pwr_draw_orig, s_pwr_dtor_orig[2];
static void *volatile s_pwr_view;

static uint32_t sb_cov(const sb_icon_t *ic, int x, int y)
{
    if (x < 0 || y < 0 || x >= ic->w || y >= ic->h) return 0;
    return ic->mask[y * HB_STATUSICON_MAX_W + x];
}

static void sb_build(sb_icon_t *ic)
{
    static const struct { uint32_t fill, shade; uint8_t sa; int8_t dx, dy; } st[2] = {
        { 0xc7cdcdu, 0x000000u, 64, 0, 2 },        /* 0xBBGGRR: #cdcdc7 on the dark bar */
        { 0x666666u, 0xffffffu, 51, 1, 1 },
    };
    int W = ic->w + 1, H = ic->h + 2;
    for (int k = 0; k < 2; k++) {
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                uint32_t ga = sb_cov(ic, x, y);
                uint32_t sa = sb_cov(ic, x - st[k].dx, y - st[k].dy) * st[k].sa / 255u;
                uint32_t oa = ga + sa * (255u - ga) / 255u, px = 0;
                if (oa) {
                    uint32_t wg = ga * 255u / oa;
                    for (int sh = 0; sh < 24; sh += 8) {
                        uint32_t c = (((st[k].fill >> sh) & 0xffu) * wg +
                                      ((st[k].shade >> sh) & 0xffu) * (255u - wg)) / 255u;
                        px |= c << sh;
                    }
                    px |= oa << 24;
                }
                ic->px[k][y * W + x] = px;
            }
        ic->ctx[k] = hb_silver_gfx_argb_surface(ic->dev[k], ic->gfx[k], ic->px[k], W, H);
    }
}

static void hb_sb_repaint(void);

/* ---- the API (hb_statusicon.h) ---- */
static int sb_add(const uint8_t *mask, int w, int h)
{
    if (!mask || w <= 0 || h <= 0 || w > HB_STATUSICON_MAX_W || h > HB_STATUSICON_MAX_H)
        return -22;
    for (int id = 0; id < HB_STATUSICON_MAX; id++) {
        sb_icon_t *ic = &s_sb[id];
        if (ic->used) continue;
        for (int i = 0; i < HB_STATUSICON_MAX_W * HB_STATUSICON_MAX_H; i++) ic->mask[i] = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                ic->mask[y * HB_STATUSICON_MAX_W + x] = mask[y * w + x];
        ic->w = (uint8_t)w; ic->h = (uint8_t)h; ic->visible = 0;
        sb_build(ic);
        ic->used = 1;                                 /* last: the draw task may be reading */
        return id;
    }
    return -12;
}

static int sb_set_visible(int id, int visible)
{
    if (id < 0 || id >= HB_STATUSICON_MAX || !s_sb[id].used) return -9;
    visible = visible ? 1 : 0;
    if (s_sb[id].visible != visible) {
        s_sb[id].visible = (uint8_t)visible;
        hb_sb_repaint();
    }
    return 0;
}

static int sb_remove(int id)
{
    if (id < 0 || id >= HB_STATUSICON_MAX || !s_sb[id].used) return -9;
    s_sb[id].visible = 0;
    s_sb[id].used = 0;
    hb_sb_repaint();
    return 0;
}

static const hb_statusicon_api_t s_sb_api = {
    HB_STATUSICON_API_MAGIC, HB_STATUSICON_API_VERSION, sizeof(hb_statusicon_api_t),
    sb_add, sb_set_visible, sb_remove,
};
static const hb_statusicon_api_t *hb_statusicon_get(void) { return &s_sb_api; }

#define TCV_VT            0x0879f9f0u           /* TCompositeView vtable */
#define PWR_PARENT_OFF    0x198u                /* the bar's composite view */
static uint32_t s_cv_vt[VTABLE_HDR_WORDS + VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
#define CV_MAX 4
static void *volatile s_cv_list[CV_MAX];   /* hooked bars, removed by their dtor */

static void *hb_cv_dtor(void *self, int which)
{
    for (int i = 0; i < CV_MAX; i++)
        if (s_cv_list[i] == self) s_cv_list[i] = 0;
    return ((void *(*)(void *))(uintptr_t)(*(uint32_t *)(TCV_VT + 4u * (uint32_t)which)))(self);
}
__attribute__((section(".text.hook"), used, noinline))
static void *cv_dtor0_hook(void *self) { return hb_cv_dtor(self, 0); }
__attribute__((section(".text.hook"), used, noinline))
static void *cv_dtor1_hook(void *self) { return hb_cv_dtor(self, 1); }

static void hb_pwr_hook_parent(void *view)
{
    void *par = *(void **)((char *)view + PWR_PARENT_OFF);
    if (!par || *(uint32_t *)par != TCV_VT)
        return;                          /* already ours, or not a composite */
    {
        uint32_t *src = (uint32_t *)TCV_VT, *dst = &s_cv_vt[VTABLE_HDR_WORDS];
        int i;
        for (i = 0; i < CV_MAX && s_cv_list[i]; i++) ;
        if (i == CV_MAX)
            return;                      /* no slot: leave this bar stock */
        if (dst[0x00u] != (((uint32_t)(uintptr_t)&cv_dtor0_hook) | 1u)) {
            hb_copy_vtable(dst, src);
            dst[0x00u] = ((uint32_t)(uintptr_t)&cv_dtor0_hook) | 1u;
            dst[0x01u] = ((uint32_t)(uintptr_t)&cv_dtor1_hook) | 1u;
        }
        s_cv_list[i] = par;
        *(uint32_t *)par = (uint32_t)(uintptr_t)dst;
        hb_trace_log("CVHOOK  ", (uint32_t)(uintptr_t)par, (uint32_t)(uintptr_t)view);
    }
}

/* Where the icons go, in bar coordinates. The Home bar keeps its status icons on the
 * left edge (the icon slots sit at x < 100); other bars keep them on the right, next
 * to the battery. Our icons follow the last visible stock icon of that run. */
static int hb_sb_anchor(void *view, void *bar, int32_t *x_out)
{
    const int32_t *bf = (const int32_t *)((char *)view + VIEW_FRAME_OFF);   /* battery frame */
    int32_t x0 = bf[1], left_x = 0, left_right = 0;
    int left_layout = 0;
    int n = *(int *)((char *)bar + 0x268u);
    void **kids = *(void ***)((char *)bar + 0x26cu);
    if (n > 0 && n <= 16 && kids && (uint32_t)(uintptr_t)kids >= 0x08000000u &&
        (uint32_t)(uintptr_t)kids < 0x0c000000u) {
        for (int i = 0; i < n; i++) {
            const int32_t *f;
            if (!kids[i] || *(uint32_t *)kids[i] != STATUS_ICON_VT) continue;
            f = (const int32_t *)((char *)kids[i] + VIEW_FRAME_OFF);
            if (f[1] < 100) {
                left_layout = 1;
                left_x = f[1];
                if (f[3] - f[1] > 0 && f[3] > left_right) left_right = f[3];
            }
        }
        if (!left_layout) {
            for (int pass = 0; pass < 8; pass++) {
                int moved = 0;
                for (int i = 0; i < n; i++) {
                    const int32_t *f;
                    if (!kids[i] || *(uint32_t *)kids[i] != STATUS_ICON_VT) continue;
                    f = (const int32_t *)((char *)kids[i] + VIEW_FRAME_OFF);
                    if (f[3] - f[1] > 0 && f[3] >= x0 - 1 && f[3] <= x0 + 1 && f[1] < x0) {
                        x0 = f[1];
                        moved = 1;
                    }
                }
                if (!moved) break;
            }
        }
    }
    *x_out = left_layout ? (left_right ? left_right : left_x) : x0;
    return left_layout;
}

static int hb_is_ico_host(const void *c);

/* Paint every visible icon into `bar`'s coordinates (clip = the bar). Called from the
 * draw of the bar child that is drawn last over the icons' area, so nothing paints over
 * them; only that child paints. */
static void hb_ico_paint(void *bar, void *self)
{
    int n = *(int *)((char *)bar + 0x268u);
    void **kids = *(void ***)((char *)bar + 0x26cu);
    void *pv = 0;
    int32_t r[HB_STATUSICON_MAX][4], u[4] = { 1000, 1000, -1000, -1000 }, x;
    int ids[HB_STATUSICON_MAX], cnt = 0, left, k;
    const uint32_t *art;
    if (n <= 0 || n > 16 || !kids || (uint32_t)(uintptr_t)kids < 0x08000000u ||
        (uint32_t)(uintptr_t)kids >= 0x0c000000u)
        return;
    for (int i = 0; i < HB_STATUSICON_MAX; i++)
        if (s_sb[i].used && s_sb[i].visible) cnt++;
    if (!cnt)
        return;
    for (int i = 0; i < n; i++)
        if (kids[i] && *(uint32_t *)kids[i] == PWR_VT) pv = kids[i];
    if (!pv)
        return;
    art = *(const uint32_t **)((char *)pv + 0x260u);
    k = (art && art[0] == BATT_ART_WHITE) ? 0 : 1;
    left = hb_sb_anchor(pv, bar, &x);
    cnt = 0;
    for (int id = 0; id < HB_STATUSICON_MAX; id++) {
        const sb_icon_t *ic = &s_sb[id];
        int W = ic->w + 1, H = ic->h + 2;
        int32_t *q = r[cnt];
        if (!ic->used || !ic->visible || !ic->ctx[k]) continue;
        q[0] = (ICO_CENTRE_Y2 - ic->h) / 2;
        q[2] = q[0] + H;
        if (left) {
            q[1] = x + (cnt ? ICO_GAP_NEXT : 0);
            q[3] = q[1] + W;
            x = q[3];
        } else {
            q[3] = x - (cnt ? ICO_GAP_NEXT : ICO_GAP_FIRST);
            q[1] = q[3] - W;
            x = q[1];
        }
        if (q[1] < 0 || q[3] > 240) return;
        if (q[0] < u[0]) u[0] = q[0];
        if (q[1] < u[1]) u[1] = q[1];
        if (q[2] > u[2]) u[2] = q[2];
        if (q[3] > u[3]) u[3] = q[3];
        ids[cnt++] = id;
    }
    if (!cnt)
        return;
    {   /* only the last-drawn hooked child that covers the icons paints them */
        void *host = 0;
        for (int i = 0; i < n; i++) {
            const int32_t *f;
            if (!kids[i] || !hb_is_ico_host(kids[i])) continue;
            f = (const int32_t *)((char *)kids[i] + VIEW_FRAME_OFF);
            if (f[1] <= u[1] && f[3] >= u[3] && f[0] <= u[0] && f[2] >= u[2])
                host = kids[i];
        }
        if (host != self)
            return;
    }
    {
        uint8_t gc[360] __attribute__((aligned(8)));
        ((gfx0_t)(A_TGFX_CTOR | 1u))(gc);
        ((gfx1p_t)(A_FOCUS_EXBORDER | 1u))(bar, gc);   /* default pen mode: alpha-blends like stock icons */
        for (int i = 0; i < cnt; i++) {
            const sb_icon_t *ic = &s_sb[ids[i]];
            hb_silver_gfx_blit(gc, ic->ctx[k], ic->w + 1, ic->h + 2, r[i], 0xff);
        }
        ((gfx0_t)(A_TGFX_DTOR | 1u))(gc);
    }
}

#define TTEXT_VT          0x087e9520u           /* TTextView vtable (the bar's title/clock) */
#define TBTN_VT           0x087a5d58u           /* TBitmapButtonView vtable (full-bar tap area) */
static uint32_t s_tl_vt[VTABLE_HDR_WORDS + VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
static uint32_t s_bn_vt[VTABLE_HDR_WORDS + VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));

static int hb_is_ico_host(const void *c)
{
    uint32_t v = *(const uint32_t *)c;
    return v == (uint32_t)(uintptr_t)&s_tl_vt[VTABLE_HDR_WORDS] ||
           v == (uint32_t)(uintptr_t)&s_bn_vt[VTABLE_HDR_WORDS];
}

__attribute__((section(".text.hook"), used, noinline))
static void tl_draw_hook(void *self, void *a1, const void *a2)
{
    ((void (*)(void *, void *, const void *))(uintptr_t)(*(uint32_t *)(TTEXT_VT + 0xbcu)))(self, a1, a2);
    {
        void *bar = *(void **)((char *)self + PWR_PARENT_OFF);
        if (bar) hb_ico_paint(bar, self);
    }
}

__attribute__((section(".text.hook"), used, noinline))
static void bn_draw_hook(void *self, void *a1, const void *a2)
{
    ((void (*)(void *, void *, const void *))(uintptr_t)(*(uint32_t *)(TBTN_VT + 0xbcu)))(self, a1, a2);
    {
        void *bar = *(void **)((char *)self + PWR_PARENT_OFF);
        if (bar) hb_ico_paint(bar, self);
    }
}

/* Give the bar's text and full-width button views (instances only) a draw that ends
 * with our glyph. */
static void hb_pwr_hook_title(void *bar)
{
    int n = *(int *)((char *)bar + 0x268u);
    void **kids = *(void ***)((char *)bar + 0x26cu);
    if (n <= 0 || n > 16 || !kids || (uint32_t)(uintptr_t)kids < 0x08000000u ||
        (uint32_t)(uintptr_t)kids >= 0x0c000000u)
        return;
    for (int i = 0; i < n; i++) {
        void *c = kids[i];
        uint32_t v;
        if (!c) continue;
        v = *(uint32_t *)c;
        if (v == TTEXT_VT) {
            uint32_t *dst = &s_tl_vt[VTABLE_HDR_WORDS];
            if (dst[0xbcu / 4u] != (((uint32_t)(uintptr_t)&tl_draw_hook) | 1u)) {
                hb_copy_vtable(dst, (const uint32_t *)TTEXT_VT);
                dst[0xbcu / 4u] = ((uint32_t)(uintptr_t)&tl_draw_hook) | 1u;
            }
            *(uint32_t *)c = (uint32_t)(uintptr_t)dst;
        } else if (v == TBTN_VT) {
            uint32_t *dst = &s_bn_vt[VTABLE_HDR_WORDS];
            if (dst[0xbcu / 4u] != (((uint32_t)(uintptr_t)&bn_draw_hook) | 1u)) {
                hb_copy_vtable(dst, (const uint32_t *)TBTN_VT);
                dst[0xbcu / 4u] = ((uint32_t)(uintptr_t)&bn_draw_hook) | 1u;
            }
            *(uint32_t *)c = (uint32_t)(uintptr_t)dst;
        }
    }
}

__attribute__((section(".text.hook"), used, noinline))
static void pwr_draw_hook(void *view)
{
    void *bar;
    ((void (*)(void *))(uintptr_t)s_pwr_draw_orig)(view);
    if (view != s_pwr_view)
        hb_trace_log("PWRVIEW ", (uint32_t)(uintptr_t)view, 0);
    s_pwr_view = view;
    hb_pwr_hook_parent(view);
    bar = *(void **)((char *)view + PWR_PARENT_OFF);
    if (bar)
        hb_pwr_hook_title(bar);
}

static int s_sb_tether = -1;

/* The tether glyph (16 x 12): a dot and three arcs opening upwards, ~1.4 px strokes,
 * anti-aliased with 4x4 supersampling in eighth-pixel units. */
static int hb_ico_cover(int x, int y)
{
    const int cx = 64, cy = 80;
    int n = 0;
    for (int sy = 0; sy < 4; sy++)
        for (int sx = 0; sx < 4; sx++) {
            int dx = x * 8 + sx * 2 + 1 - cx, dy = cy - (y * 8 + sy * 2 + 1);
            int ax = dx < 0 ? -dx : dx, d2 = dx * dx + dy * dy;
            if (d2 <= 12 * 12) { n++; continue; }                    /* dot, r 1.5 */
            if (dy <= 0 || ax > dy) continue;                        /* 45-degree cone */
            if ((d2 >= 23 * 23 && d2 <= 34 * 34) ||
                (d2 >= 47 * 47 && d2 <= 58 * 58) ||
                (d2 >= 70 * 70 && d2 <= 81 * 81))
                n++;
        }
    return n;
}

static void hb_sb_install(void)
{
    static uint8_t tm[16 * 12];
    for (int y = 0; y < 12; y++)
        for (int x = 0; x < 16; x++)
            tm[y * 16 + x] = (uint8_t)(hb_ico_cover(x, y) * 255 / 16);
    s_sb_tether = sb_add(tm, 16, 12);
}

static int hb_pwr_wanted(void)
{
    hb_net_status_t st;
    if (!s_net_api) return 0;
    s_net_api->get_status(&st);
    return st.state == HB_NET_UP;
}

/* Redraw every hooked bar (UI task): an icon appeared, disappeared or changed. */
static void hb_sb_repaint(void)
{
    for (int i = 0; i < CV_MAX; i++) {
        void *v = s_cv_list[i];
        if (v) ((gfx0_t)(A_VIEW_INVAL | 1u))(v);
    }
}

static void *hb_pwr_dtor(void *self, int which)
{
    if (self == s_pwr_view)
        s_pwr_view = 0;
    return s_pwr_dtor_orig[which]
               ? ((void *(*)(void *))(uintptr_t)s_pwr_dtor_orig[which])(self) : self;
}

__attribute__((section(".text.hook"), used, noinline))
static void *pwr_dtor0_hook(void *self) { return hb_pwr_dtor(self, 0); }
__attribute__((section(".text.hook"), used, noinline))
static void *pwr_dtor1_hook(void *self) { return hb_pwr_dtor(self, 1); }

static void hb_install_status_icons(void)
{
    volatile uint32_t *vt = (volatile uint32_t *)(uintptr_t)PWR_VT;
    uint32_t hd = ((uint32_t)(uintptr_t)&pwr_draw_hook) | 1u;
    uint32_t d = vt[0xbc / 4u], d0 = vt[0], d1 = vt[1];
    int ours = d == hd;
    if (!ours && (d != PWR_DRAW_ORIG || d0 != PWR_DTOR0_ORIG || d1 != PWR_DTOR1_ORIG)) {
        hb_trace_log("SBICONBD", d, d0);
        return;
    }
    s_pwr_draw_orig = PWR_DRAW_ORIG;
    s_pwr_dtor_orig[0] = PWR_DTOR0_ORIG;
    s_pwr_dtor_orig[1] = PWR_DTOR1_ORIG;
    hb_silver_uitask_hook(PWR_VT, 0x00, (void *)&pwr_dtor0_hook);
    hb_silver_uitask_hook(PWR_VT, 0x04, (void *)&pwr_dtor1_hook);
    hb_silver_uitask_hook(PWR_VT, 0xbc, (void *)&pwr_draw_hook);
    hb_sb_install();
    hb_trace_log("SBICONOK", d, d0);
}

/* The tether icon follows the link (UI task). */
static void hb_pwr_refresh(void)
{
    if (s_sb_tether >= 0)
        sb_set_visible(s_sb_tether, hb_pwr_wanted());
}

static void hb_install_settings_row(void)
{
    uint32_t ok = 0;
    s_teth_row_on = 0;
    /* The root menu exists as two classes with identical overrides (two vtable
     * copies); either may be instantiated. Same for Music. */
    ok |= (uint32_t)hb_patch_settings_class(0x087aa53cu, 0x087aa6f0u, 0x0824c775u,
                                            SET_ROWS_ORIG, SET_CELL_ORIG, 0);
    ok |= (uint32_t)hb_patch_settings_class(0x087bf0d0u, 0x087bf288u, 0x0824c775u,
                                            SET_ROWS_ORIG, SET_CELL_ORIG, 0) << 1;
    ok |= (uint32_t)hb_patch_settings_class(MUS_PRIMARY_A, MUS_DS_A, MUS_NAME_ORIG,
                                            MUS_ROWS_ORIG, MUS_CELL_ORIG, 1) << 2;
    ok |= (uint32_t)hb_patch_settings_class(MUS_PRIMARY_B, MUS_DS_B, MUS_NAME_ORIG,
                                            MUS_ROWS_ORIG, MUS_CELL_ORIG, 2) << 3;
    hb_trace_log("SETROW  ", ok, 0);
    hb_store_install();
}

/* Entry, called once per boot by the heap bootstrap after it has loaded,
 * rebased and zeroed this image. Installs the home-controller hooks; the
 * bootstrap checks they point into this allocation before handing over. */
__attribute__((section(".text.entry"), used, noinline))
void payload_entry(void *image_base, uint32_t image_span, uint32_t resident_version)
{
    const void *prev;
    uint32_t seq;
    int same_boot;

    s_resident_version = resident_version;

    hb_boot_report(BOOT_REPORT_RESIDENT_OFFSET, 1);
    hb_boot_report(0x15cu, resident_version);
    hb_boot_report(0x160u, HB_APP_MANIFEST_ABI);
    hb_boot_report(0x16cu, 0x4c495645u); /* LIVE: app-only installs need no restart */
    s_shared.magic   = HB_SHARED_MAGIC;
    s_shared.version = HB_SHARED_VERSION;
    s_shared.trace   = hb_trace_log;
    s_shared.screenshot_mode = 1;      /* default Screenshot; the app sets mode 0/1/2 */
    s_shared.net.get   = hb_net_get;
    s_shared.net.magic = HB_NET_SLOT_MAGIC;
    s_shared.statusicon.get   = hb_statusicon_get;
    s_shared.statusicon.magic = HB_STATUSICON_SLOT_MAGIC;
    bt_serial_init();
    s_shared.bt.get   = bt_serial_api;
    s_shared.bt.magic = HB_BT_SLOT_MAGIC;
    hb_shared = &s_shared;

    /* Find the previous boot's ring (DRAM survives a panic reboot) before our
     * own ring is stamped; action_hook writes the copy to disk. */
    /* The prior-ring scan covers ordinary heap, including the address where
     * this image may have just landed. Exclude this allocator-owned block so
     * code/data bytes can never be misidentified as a surviving old ring. */
    if ((uintptr_t)image_base > (uintptr_t)&payload_entry ||
        image_span > 0x100000u ||
        (uintptr_t)&payload_entry - (uintptr_t)image_base >= image_span) {
        image_base = 0;
        image_span = 0;
    }
    prev = hb_trace_find_previous(&seq, image_base, image_span);
    if (prev) {
        const uint32_t *src = (const uint32_t *)prev;
        for (uint32_t i = 0; i < HB_TRACE_BYTES / 4u; i++)
            s_prev_ring[i] = src[i];
        s_prev_found = 1;
    }
    hb_trace_attach(s_trace_ring, seq + 1u);
    hb_boot_report(0x150u, (uint32_t)(uintptr_t)s_trace_ring);
    hb_trace_log("RESENTRY", (uint32_t)(uintptr_t)&payload_entry, seq + 1u);
    hb_trace_log("PREVRING", (uint32_t)(uintptr_t)prev, seq);
    hb_silver_rawmsg_trace = hb_trace_log;

    /* Our bitmap-cache entries can only be live if this image ran before in
     * this boot (not expected: the loader runs us once). If the cache was reset
     * by a reboot, clear any stale resolver pointer; registration re-installs it. */
    same_boot = hb_silver_icon_live();
    hb_trace_log("BOOTLIVE", (uint32_t)same_boot, 0);
    if (same_boot)
        hb_silver_icon_rearm();
    else
        hb_silver_icon_reset_resolver();
    /* Zeroed, heap-owned timer state never refers to an OS timer from a previous boot. */

    hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE, HB_SILVER_HOME_MESSAGE_SLOT, (void *)&hb_home_message_hook);
    uint32_t p1 = hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE,
                                        HB_SILVER_HOME_RAWMSG_SLOT, (void *)&rawmsg_hook);
    uint32_t p2 = hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE,
                                        HB_SILVER_HOME_DISPATCH_SLOT, (void *)&action_hook);
    /* Hook the template view's layer-creation hook slot (forwards to the
     * hardcoded original). */
    uint32_t p3 = hb_silver_uitask_hook(TEMPLATE_VTABLE, TEMPLATE_LAYERS_SLOT,
                                        (void *)&templ_hook);
    hb_trace_log("ARMED   ", p1, p2);
    hb_trace_log("ARMEDCML", p3, 0);
    hb_install_status_icons();
    hb_install_settings_row();

#if HB_REC_INTERCEPT
    hb_rec_install();
#endif
}
