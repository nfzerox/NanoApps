/*
 * iOS (apps/ios/ios.c) — Untethered Dual-Boot Launcher for iOS on iPod nano 7G.
 *
 * ZERO-HEAP takeover architecture (uses 0 bytes of RetailOS OS heap during boot):
 *   1. Native table-view / drill-in UI discovers installed /iOS/iOS *.img images
 *      (including >4 GiB multi-part .img/.img.1/.img.2 splits on FAT32 and single
 *      files on HFS+) and previews live sFTL free superblocks.
 *   2. Supports cohesive pre-desktop Auto-Boot (launched by silver_resident before
 *      RetailOS paints the Home Screen, keeping the nano's exact device-color boot
 *      Apple logo seamlessly untouched until iOS SpringBoard takes over).
 *   3. Escalates to ARM SVC mode via svc #70 selector-7, flushes caches, disables
 *      MMU, masks VIC0/VIC1, and detaches USB.
 *   4. Resolves /iOS/<image> (+ any split continuations) and /iOS/xnu_ios.bin from
 *      PPN 1.5 NAND via live RetailOS L2V + VFL tables (supporting BOTH HFS+ and
 *      FAT32 formatted iPods), builds a CRC32-verified N31N + N31W manifest at
 *      0x0be80000, streams XBOT directly from PPN NAND into high DRAM, patches
 *      boot_args (RW/RO, Native/Scaled, Non-Verbose/Verbose, Apple/Keep logo),
 *      and jumps straight into XNU -> iOS!
 */

#include "hb_sdk.h"
#include "hb_heap.h"
#include "hb_prefs.h"
#include "hb_sysfx.h"
#include "lvgl/lvgl.h"
#include "n31_apple_logo.h"
#include "ios_logos.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- RetailOS 1.1.2 verified addresses ---- */
#define CL_JT_ADDR          0x08917714u
#define CL_SEL7_SLOT        (CL_JT_ADDR + 7u * 4u)
#define CL_CALL_MAGIC       0x31424352u /* "RCB1" */

#define RETAIL_L2V_ADDR     0x08d0d1c8u
#define RETAIL_VFL_CTX      0x08d0a1f0u
#define RETAIL_VFL_BM_PTR   0x08d0a578u
#define RETAIL_NUM_SUBLK    0x08d0a318u /* u16 */
#define RETAIL_REP_LBA      0x08d0a6bcu /* u32 */
#define RETAIL_WRITE_SEQ    0x08d0b3f0u /* u64 */
#define RETAIL_STREAM_BASE  0x08d0b3f8u /* 3 streams, stride 0x40, sb at +0x18 */
#define RETAIL_SB_TABLE_PTR 0x08d0bdccu /* ptr to superblock descriptor array (12B each) */

#define FTL_DISK_LBA0       0x0000c040u /* Partition 3 (Apple_partition_map) start */

/* ---- S5L8740 physical MMIO (MMU OFF inside takeover) ---- */
#define PHYS_FMC            0x38a00000u
#define PHYS_PSC            0x39700000u
#define PHYS_CLKCON         0x3c500000u
#define PHYS_TIMER          0x3c700000u
#define PHYS_WDT            0x3c800000u
#define PHYS_GPIO           0x3cf00000u
#define PHYS_VIC0           0x38e00000u
#define PHYS_VIC1           0x38e01000u
#define PHYS_DWC2           0x38400000u
#define PHYS_OTG_PHY        0x3c400000u
#define PHYS_LCD            0x38900000u
#define PHYS_DSI_BRIDGE     0x38300000u
#define PHYS_DSI_HOST       0x3d800000u
#define PHYS_FB             0x0be00000u

/* ---- Scratch physical DRAM inside takeover (MMU OFF) ---- */
#define TAKEOVER_NODE_BUF   0x0be68000u /* 16 KiB HFS+ B-tree node / FAT buffer */
#define TAKEOVER_SEC_BUF    0x0be6c000u /* 4 KiB sector scratch buffer */
#define TAKEOVER_STACK_TOP  0x0be6fff0u /* 12 KiB stack: 0x0be6d000..0x0be6ffff */
#define TAKEOVER_DMA_BUF    0x0be70000u /* 16 KiB PPN 1.5 DMA buffer (uncached) */
#define TAKEOVER_FEXT_BUF   0x0be74000u /* 16 KiB file extents (up to 1365 entries) */
#define TAKEOVER_KEXT_BUF   0x0be78000u /* 32 KiB kernel VPN extents (up to 2048 entries) */
#define MANIFEST_PHYS       0x0be80000u /* 512 KiB N31N + N31W output manifest */
#define MANIFEST_MAX_BYTES  0x00080000u

/* ---- FMC constants ---- */
#define FMC_WAIT_US         100000u
#define FMC_POLL_BIT        0x00800000u
#define FMC_RUN_TM          0x20010000u
#define FMC_DMA_TM          0x21010800u
#define FMC_SLOW_TM         0x000ff000u
#define FMC_CS_PROBE        0x20010001u
#define CLK_G4C_MASK        0x00545000u
#define CLK_G68_MASK        0x00002800u
#define PSC_FMC_DOM         0x00000040u

/* ---- Manifest & XBOT format ---- */
#define N31N_MAGIC          0x4e31334eu
#define N31N_VER            1u
#define N31N_VER_V2         2u
#define N31W_MAGIC          0x5731334eu
#define N31W_VER            1u
#define WPOOL_MAX_SB        128u
#define RETAIL_RESERVE_SB   8u
#define N31_MAX_DIE_BLOCKS  16384u
#define XBOT_MAGIC          0x544f4258u /* "XBOT" */

#define IOS_DIR             "/iOS"
#define AUTOBOOT_PATH       "/iOS/.autoboot"
#define SETTINGS_PATH       "/iOS/settings.cfg"

/* Boot logo display modes */
#define LOGO_MODE_APPLE     0u /* Default non-verbose: authentic iOS Apple logo */
#define LOGO_MODE_VERBOSE   1u /* Verbose: stage bar + XNU scrolling console */
#define LOGO_MODE_KEEP      2u /* Cohesive Auto-Boot: keep RetailOS nano boot logo */

struct xbot_region {
    uint32_t dst_pa;
    uint32_t src_off;
    uint32_t copy_len;
    uint32_t zero_len;
};

struct xbot_hdr {
    uint32_t magic;
    uint32_t entry_pa;
    uint32_t bootargs_pa;
    uint32_t top_pa;
    uint32_t num_regions;
};

struct n31_nand_extent {
    uint32_t img_lba4k;
    uint32_t count4k;
    uint32_t vpn_start;
    uint32_t ftl_lba0;
};

struct n31_nand_manifest_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t total_sectors512;
    uint32_t num_extents;
    uint32_t vblk_pages;
    uint32_t sects_per_page;
    uint32_t die_blocks;
    uint32_t unmapped_vpn;
    uint32_t crc32;
    uint32_t test_vpn;
    uint32_t test_ftl_lba;
    uint32_t flags;
    uint8_t  good_bank_bm[1088];
};

/* Extended manifest header (version 2) for variable PPN 1.0/1.5 NAND geometries.
 * Layout in DRAM: n31_nand_manifest_v2_hdr (80 B) | good_bank_bm[bitmap_bytes] |
 * extents[num_extents] | optional N31W write pool. */
struct n31_nand_manifest_v2_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t total_sectors512;
    uint32_t num_extents;
    uint32_t vblk_pages;
    uint32_t sects_per_page;
    uint32_t die_blocks;
    uint32_t unmapped_vpn;
    uint32_t crc32;
    uint32_t test_vpn;
    uint32_t test_ftl_lba;
    uint32_t flags;
    uint32_t bitmap_bytes;
    uint16_t pages_per_block;
    uint8_t  num_ces;
    uint8_t  dies_per_ce;
    uint8_t  num_banks;
    uint8_t  bm_stride;
    uint8_t  page_bits;
    uint8_t  block_bits;
    uint8_t  die_bits;
    uint8_t  row_addr_bytes;
    uint8_t  full_addr_bytes;
    uint8_t  reserved0;
    uint8_t  ce_map[4];
    uint32_t proto_ver;
    uint32_t reserved1[2];
};
_Static_assert(sizeof(struct n31_nand_manifest_v2_hdr) == 80u, "n31_nand_manifest_v2_hdr must be 80 bytes");

struct n31_nand_free_sb {
    uint16_t sb;
    uint8_t  needs_erase;
    uint8_t  good_bm;
};

struct n31_nand_wpool_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t start_seq_lo;
    uint32_t start_seq_hi;
    uint32_t reported_lba;
    uint32_t num_free_sbs;
    uint32_t crc32;
    uint32_t reserved;
};

struct hfs_fext {
    uint32_t img_lba4k;
    uint32_t count4k;
    uint32_t part_lba4k;
};

struct hfs_raw_ext {
    uint32_t start_blk;
    uint32_t blk_cnt;
};

/* ---- ARM svc #70 escalation stub ---- */
static const uint32_t k_cld_stub[11] = {
    0xe59f2018u, /* ldr r2, =MAGIC */
    0xe1510002u, /* cmp r1, r2 */
    0x159ff014u, /* ldrne pc, =ORIG */
    0xe92d4008u, /* stmdb sp!, {r3, lr} */
    0xe59f3010u, /* ldr r3, =TAKEOVER */
    0xe12fff33u, /* blx r3 */
    0xe8bd4008u, /* ldmia sp!, {r3, lr} */
    0xe12fff1eu, /* bx lr */
    CL_CALL_MAGIC,
    0x00000000u, /* ORIG */
    0x00000000u, /* TAKEOVER */
};

/* Live handoff parameters read by takeover() (copied to private stack before MMU off) */
static volatile uint32_t s_want_rw;
static volatile uint32_t s_want_cpu_mhz;
static volatile uint32_t s_want_native;
static volatile uint32_t s_logo_mode;   /* LOGO_MODE_APPLE / VERBOSE / KEEP */
static volatile uint32_t s_light_bezel; /* 1 for white-front nano (iOS 7-10 light boot logo) */
static volatile int32_t  s_devcolor;    /* Nano 7G device color index (0..11, or -1) */
static volatile uint32_t s_img_in_ios_dir; /* 1 if in /iOS/, 0 if legacy root / */
static volatile uint32_t s_kern_in_ios_dir;
static char s_img_name[48];
static char s_kernel_name[48];
static uint32_t s_svc_stub[16] __attribute__((aligned(32)));

/* ---- Minimal freestanding helpers (strictly byte-safe for MMU-OFF Strongly-Ordered RAM!) ---- */
static inline volatile uint32_t *mmio32(uint32_t addr)
{
    return (volatile uint32_t *)(uintptr_t)addr;
}

#define FMC(o)   (*mmio32(PHYS_FMC    + (o)))
#define PSC(o)   (*mmio32(PHYS_PSC    + (o)))
#define CLK(o)   (*mmio32(PHYS_CLKCON + (o)))
#define GPIO(o)  (*mmio32(PHYS_GPIO   + (o)))
#define USEC     (*mmio32(PHYS_TIMER  + 0x84u))

static inline uint16_t rd_be16(const uint8_t *p)
{
    const volatile uint8_t *v = p;
    return ((uint16_t)v[0] << 8) | (uint16_t)v[1];
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    const volatile uint8_t *v = p;
    return ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
           ((uint32_t)v[2] << 8)  | (uint32_t)v[3];
}

static inline uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline uint16_t rd_le16(const uint8_t *p)
{
    const volatile uint8_t *v = p;
    return (uint16_t)v[0] | ((uint16_t)v[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    const volatile uint8_t *v = p;
    return (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
           ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
}

static uint32_t crc32_update(uint32_t c, const uint8_t *p, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(c & 1u)));
    }
    return c;
}

static void zero_mem(void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = 0;
}

static void copy_mem(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void copy_words(void *dst, const void *src, uint32_t nbytes)
{
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    uint32_t nw = nbytes >> 2;
    while (nw--) *d++ = *s++;
    uint32_t rem = nbytes & 3u;
    if (rem) copy_mem(d, s, rem);
}

static void ndelay_us(uint32_t us)
{
    uint32_t t0 = USEC;
    for (uint32_t n = 0; (uint32_t)(USEC - t0) < us && n < us * 64u + 256u; n++)
        __asm__ volatile("nop");
}

static int wait_eq32(volatile uint32_t *r, uint32_t mask, uint32_t val, uint32_t timeout_us)
{
    uint32_t t0 = USEC;
    for (uint32_t n = 0; (*r & mask) != val; n++) {
        if ((uint32_t)(USEC - t0) >= timeout_us || n >= timeout_us * 64u)
            return -1;
    }
    return 0;
}

static int wait_any32(volatile uint32_t *r, uint32_t mask, uint32_t timeout_us)
{
    uint32_t t0 = USEC;
    for (uint32_t n = 0; (*r & mask) == 0u; n++) {
        if ((uint32_t)(USEC - t0) >= timeout_us || n >= timeout_us * 64u)
            return -1;
    }
    return 0;
}

static void append_str(char *dst, int *k, int maxk, const char *s)
{
    while (*s && *k < maxk - 1) dst[(*k)++] = *s++;
    dst[*k] = 0;
}

static void append_u32(char *dst, int *k, int maxk, uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0u) { append_str(dst, k, maxk, "0"); return; }
    while (v) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0 && *k < maxk - 1) dst[(*k)++] = tmp[--n];
    dst[*k] = 0;
}

static void copy_cstr(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int cstr_eq_ci(const char *a, const char *b)
{
    uint32_t i = 0;
    while (a[i] || b[i]) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
        i++;
    }
    return 1;
}

/* Parse "iOS 4.3.5.img" -> 435, "iOS 6.img" -> 6, "ios435.img" -> 435, "ios10.img" -> 10 */
static uint32_t parse_ios_ver(const char *img_name)
{
    if (!img_name) return 6u;
    const char *p = img_name;
    /* Skip optional leading directory */
    for (const char *q = p; *q; q++)
        if (*q == '/') p = q + 1;
    /* Skip "iOS " or "ios" prefix */
    if ((p[0] == 'i' || p[0] == 'I') && (p[1] == 'o' || p[1] == 'O') && (p[2] == 's' || p[2] == 'S')) {
        p += 3;
        while (*p == ' ' || *p == '_' || *p == '-') p++;
    }
    uint32_t maj = 0u, min = 0u, pat = 0u;
    int has_maj = 0;
    while (*p >= '0' && *p <= '9') {
        maj = maj * 10u + (uint32_t)(*p - '0');
        has_maj = 1;
        p++;
    }
    if (!has_maj) return 6u;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            min = min * 10u + (uint32_t)(*p - '0');
            p++;
        }
        if (*p == '.') {
            p++;
            while (*p >= '0' && *p <= '9') {
                pat = pat * 10u + (uint32_t)(*p - '0');
                p++;
            }
        }
        if (maj == 4u && min == 3u && pat == 5u) return 435u;
        return maj;
    }
    return maj;
}

/* Semantic sort key: 1->100, 2->200, 3->300, 4->400, 4.3.5->435, 5->500, ..., 10->1000 */
static uint32_t ver_sort_key(uint32_t v)
{
    if (v == 435u) return 435u;
    return v * 100u;
}

/* ---- Bare-metal MIPI-DSI LCD push & Apple boot logo renderer (MMU OFF) ---- */
static void lcd_push_fb_sync(uint32_t phys_fb)
{
    *mmio32(PHYS_DSI_BRIDGE + 0x80u) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    (void)wait_eq32(mmio32(PHYS_DSI_BRIDGE + 0x8cu), 3u, 0u, 30000u);
    *mmio32(PHYS_LCD + 0x20u) = 0x002107ffu;
    *mmio32(PHYS_LCD + 0x24u) = phys_fb;
    *mmio32(PHYS_LCD + 0x28u) = 240u;
    *mmio32(PHYS_LCD + 0x2cu) = 0u;
    *mmio32(PHYS_LCD + 0x30u) = (240u << 16) | 432u;
    *mmio32(PHYS_LCD + 0x34u) = 0u;
    *mmio32(PHYS_LCD + 0x04u) = (*mmio32(PHYS_LCD + 0x04u) & ~0x20u) | 0x10u;
    __asm__ volatile("dsb sy" ::: "memory");

    *mmio32(PHYS_DSI_BRIDGE + 0x80u) = 1u;
    *mmio32(PHYS_DSI_HOST + 0x10u) &= ~(1u << 28);
    *mmio32(PHYS_DSI_HOST + 0x38u) = 0x0000002au;
    *mmio32(PHYS_DSI_HOST + 0x38u) = 0x000000efu;
    *mmio32(PHYS_DSI_HOST + 0x34u) = 0x00000529u;
    (void)wait_eq32(mmio32(PHYS_DSI_HOST + 0x44u), 0x500000u, 0x500000u, 20000u);

    *mmio32(PHYS_DSI_HOST + 0x10u) &= ~(1u << 28);
    *mmio32(PHYS_DSI_HOST + 0x38u) = 0x0100002bu;
    *mmio32(PHYS_DSI_HOST + 0x38u) = 0x000000afu;
    *mmio32(PHYS_DSI_HOST + 0x34u) = 0x00000529u;
    (void)wait_eq32(mmio32(PHYS_DSI_HOST + 0x44u), 0x500000u, 0x500000u, 20000u);

    *mmio32(PHYS_DSI_HOST + 0x34u) = 0x00002c05u;
    (void)wait_eq32(mmio32(PHYS_DSI_HOST + 0x44u), 0x400000u, 0x400000u, 20000u);
    ndelay_us(20000u);
    *mmio32(PHYS_DSI_BRIDGE + 0x80u) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static int retain_retailos_fb(void)
{
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)PHYS_FB;

    /* Snapshot RetailOS's live scanout buffer BEFORE reprogramming PHYS_LCD+0x24
     * so Auto-Boot preserves the exact native background and Apple logo for every
     * Nano 7G chassis color with zero color lookup tables or flicker. */
    uint32_t lcd_cfg  = *mmio32(PHYS_LCD + 0x20u);
    uint32_t lcd_base = *mmio32(PHYS_LCD + 0x24u);
    uint32_t lcd_span = *mmio32(PHYS_LCD + 0x28u) & 0xfffu;
    uint32_t lcd_sxy  = *mmio32(PHYS_LCD + 0x2cu);
    uint32_t fmt      = (lcd_cfg >> 8) & 0xfu;
    uint32_t sx       = (lcd_sxy >> 16) & 0x7ffu;
    uint32_t sy       = lcd_sxy & 0x7ffu;

    if (lcd_base < 0x08000000u || lcd_base >= 0x0c000000u ||
        lcd_span < 240u || (fmt != 4u && fmt != 7u))
        return 0;

    if (lcd_base != PHYS_FB) {
        if (fmt == 7u) {
            const volatile uint32_t *src =
                (const volatile uint32_t *)(uintptr_t)(lcd_base + (sy * lcd_span + sx) * 4u);
            for (uint32_t y = 0; y < 432u; y++) {
                const volatile uint32_t *row = src + y * lcd_span;
                for (uint32_t x = 0; x < 240u; x++)
                    fb[y * 240u + x] = 0xff000000u | (row[x] & 0x00ffffffu);
            }
        } else {
            const volatile uint16_t *src =
                (const volatile uint16_t *)(uintptr_t)(lcd_base + (sy * lcd_span + sx) * 2u);
            for (uint32_t y = 0; y < 432u; y++) {
                const volatile uint16_t *row = src + y * lcd_span;
                for (uint32_t x = 0; x < 240u; x++) {
                    uint32_t p = row[x];
                    uint32_t r = ((p >> 11) & 0x1fu); r = (r << 3) | (r >> 2);
                    uint32_t g = ((p >> 5)  & 0x3fu); g = (g << 2) | (g >> 4);
                    uint32_t b = ( p        & 0x1fu); b = (b << 3) | (b >> 2);
                    fb[y * 240u + x] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
            }
        }
    }
    /* If RetailOS already cleared/faded out its native Apple logo before the
     * pre-desktop Auto-Boot hook ran (leaving a solid/gradient chassis-color
     * background), composite a crisp flat Apple logo seamlessly onto the live
     * background pixels so the user never stares at a blank colored screen. */
    {
        uint32_t x0 = (240u - N31_LOGO_W) / 2u;
        uint32_t y0 = (432u - N31_LOGO_H) / 2u - 8u;
        uint32_t diff_px = 0u;
        for (uint32_t y = 0; y < N31_LOGO_H; y++) {
            uint32_t ref = fb[(y0 + y) * 240u + (x0 - 8u)];
            int32_t rr = (int32_t)((ref >> 16) & 0xffu);
            int32_t rg = (int32_t)((ref >> 8)  & 0xffu);
            int32_t rb = (int32_t)( ref        & 0xffu);
            for (uint32_t x = 0; x < N31_LOGO_W; x++) {
                uint32_t p = fb[(y0 + y) * 240u + (x0 + x)];
                int32_t dr = (int32_t)((p >> 16) & 0xffu) - rr; if (dr < 0) dr = -dr;
                int32_t dg = (int32_t)((p >> 8)  & 0xffu) - rg; if (dg < 0) dg = -dg;
                int32_t db = (int32_t)( p        & 0xffu) - rb; if (db < 0) db = -db;
                if (dr >= 24 || dg >= 24 || db >= 24)
                    diff_px++;
            }
        }
        if (diff_px < 180u) {
            uint32_t ref = fb[(y0 + N31_LOGO_H / 2u) * 240u + (x0 - 8u)];
            uint32_t luma = (((ref >> 16) & 0xffu) * 77u +
                             ((ref >> 8)  & 0xffu) * 150u +
                             ( ref        & 0xffu) * 29u) >> 8;
            uint32_t fg_r = (luma > 200u) ? 0u : 255u;
            for (uint32_t y = 0; y < N31_LOGO_H; y++) {
                for (uint32_t x = 0; x < N31_LOGO_W; x++) {
                    uint32_t a = n31_apple_logo_flat[y * N31_LOGO_W + x];
                    if (!a) continue;
                    uint32_t ia = 255u - a;
                    uint32_t p  = fb[(y0 + y) * 240u + (x0 + x)];
                    uint32_t r  = (fg_r * a + ((p >> 16) & 0xffu) * ia + 127u) / 255u;
                    uint32_t g  = (fg_r * a + ((p >> 8)  & 0xffu) * ia + 127u) / 255u;
                    uint32_t b  = (fg_r * a + ( p        & 0xffu) * ia + 127u) / 255u;
                    fb[(y0 + y) * 240u + (x0 + x)] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    lcd_push_fb_sync(PHYS_FB);
    return 1;
}

static void draw_apple_boot_logo(uint32_t os_ver, uint32_t light_bezel)
{
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)PHYS_FB;
    int flat = (os_ver >= 7u && os_ver != 435u);
    uint32_t bg_r = (flat && light_bezel) ? 255u : 0u;
    uint32_t bg = 0xff000000u | (bg_r << 16) | (bg_r << 8) | bg_r;
    for (uint32_t i = 0; i < 240u * 432u; i++)
        fb[i] = bg;

    uint32_t x0 = (240u - N31_LOGO_W) / 2u;
    uint32_t y0 = (432u - N31_LOGO_H) / 2u - 8u;
    if (!flat) {
        /* Authentic glossy skeuomorphic iOS 1-6 Apple boot logo extracted from Apple IPSW */
        for (uint32_t y = 0; y < N31_LOGO_H; y++) {
            for (uint32_t x = 0; x < N31_LOGO_W; x++) {
                uint32_t v = n31_apple_logo_skeuo[y * N31_LOGO_W + x];
                if (!v) continue;
                fb[(y0 + y) * 240u + (x0 + x)] = 0xff000000u | (v << 16) | (v << 8) | v;
            }
        }
    } else {
        uint32_t fg_r = light_bezel ? 0u : 255u;
        for (uint32_t y = 0; y < N31_LOGO_H; y++) {
            for (uint32_t x = 0; x < N31_LOGO_W; x++) {
                uint32_t a = n31_apple_logo_flat[y * N31_LOGO_W + x];
                if (!a) continue;
                uint32_t ia = 255u - a;
                uint32_t c = (fg_r * a + bg_r * ia + 127u) / 255u;
                fb[(y0 + y) * 240u + (x0 + x)] = 0xff000000u | (c << 16) | (c << 8) | c;
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    lcd_push_fb_sync(PHYS_FB);
}

static void stage_mark(uint32_t logo_mode, uint32_t step, uint32_t rgb,
                       uint32_t os_ver, int32_t devcolor, uint32_t light_bezel)
{
    (void)devcolor;
    if (logo_mode == LOGO_MODE_KEEP) {
        if (step == 1u && !retain_retailos_fb())
            draw_apple_boot_logo(os_ver, light_bezel);
        return;
    }
    if (logo_mode == LOGO_MODE_APPLE) {
        if (step == 1u)
            draw_apple_boot_logo(os_ver, light_bezel);
        return;
    }
    /* Verbose mode: sleek bottom stage progress bar (1..7) */
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)PHYS_FB;
    if (step == 1u) {
        for (uint32_t i = 0; i < 240u * 432u; i++)
            fb[i] = 0xff0b1220u;
    }
    uint32_t fill = (step * 216u) / 7u;
    if (fill > 216u) fill = 216u;
    for (uint32_t y = 413u; y < 423u; y++) {
        for (uint32_t x = 11u; x < 229u; x++) {
            uint32_t c = 0xff334155u;
            if (y >= 414u && y < 422u && x >= 12u && x < 228u)
                c = ((x - 12u) < fill) ? (0xff000000u | rgb) : 0xff1e293bu;
            fb[y * 240u + x] = c;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    lcd_push_fb_sync(PHYS_FB);
}

static void n31_uboot_preinit(void)
{
    CLK(0x4cu) &= ~((1u << 9) | (1u << 29) | (1u << 30) | (1u << 31));
    CLK(0x6cu) &= ~((1u << 7) | (1u << 8) | (1u << 9) | (1u << 10));
    uint32_t gpio_b10_cfg = GPIO(0x140u);
    gpio_b10_cfg &= ~((0xfu << 12) | (0xfu << 16));
    gpio_b10_cfg |=  ((0x2u << 12) | (0x2u << 16));
    GPIO(0x140u) = gpio_b10_cfg;
    GPIO(0x154u) |= (1u << 3) | (1u << 4);
    *mmio32(PHYS_DWC2 + 0xe00u) |= 3u;
    *mmio32(PHYS_OTG_PHY + 0x00u) = 0x1fu;
    *mmio32(PHYS_OTG_PHY + 0x08u) = 7u;
    __asm__ volatile("dsb sy" ::: "memory");
    ndelay_us(1000u);
}

/* Tiny 4x5 bitmap font for bare-metal failure diagnostics */
static void fb_draw_hex32(volatile uint32_t *fb, uint32_t x0, uint32_t y0, uint32_t val, uint32_t fg)
{
    static const uint32_t s_hex_glyph[16] = {
        0x69996u, 0x26227u, 0x71747u, 0x71717u,
        0x55711u, 0x74717u, 0x74757u, 0x71222u,
        0x75757u, 0x75717u, 0x25755u, 0x88e9eu,
        0x74447u, 0x11797u, 0x74747u, 0x74744u
    };
    const uint32_t scale = 5u;
    for (uint32_t d = 0; d < 8u; d++) {
        uint32_t nib = (val >> ((7u - d) * 4u)) & 0xfu;
        uint32_t g = s_hex_glyph[nib];
        uint32_t dx = x0 + d * (5u * scale);
        for (uint32_t r = 0; r < 5u; r++) {
            uint32_t rowbits = (g >> ((4u - r) * 4u)) & 0xfu;
            for (uint32_t c = 0; c < 4u; c++) {
                if (rowbits & (1u << (3u - c))) {
                    for (uint32_t sy = 0; sy < scale; sy++) {
                        uint32_t py = y0 + r * scale + sy;
                        if (py >= 432u) continue;
                        for (uint32_t sx = 0; sx < scale; sx++) {
                            uint32_t px = dx + c * scale + sx;
                            if (px < 240u) fb[py * 240u + px] = fg;
                        }
                    }
                }
            }
        }
    }
}

static uint32_t s_diag_hfs_rc;
static uint32_t s_diag_dma_step;
static uint32_t s_diag_dma_st;

/* Persistent DRAM ASCII log at 0x095f0000 (disjoint from XNU & XBOT staging) */
#define NBLOG_CAP 3840u
static char     s_nblog_buf[NBLOG_CAP];
static uint32_t s_nblog_len;

static void nblog_init(void)
{
    s_nblog_len = 0u;
    static const char hdr[] = "NBLG1234\n";
    for (unsigned i = 0; hdr[i]; i++)
        s_nblog_buf[s_nblog_len++] = hdr[i];
    s_nblog_buf[s_nblog_len] = '\0';
}

static void nblog_puts(const char *s)
{
    while (*s && s_nblog_len + 1u < NBLOG_CAP)
        s_nblog_buf[s_nblog_len++] = *s++;
    s_nblog_buf[s_nblog_len] = '\0';
}

static void nblog_hex32(uint32_t v)
{
    static const char hx[] = "0123456789abcdef";
    char t[9];
    for (int i = 0; i < 8; i++)
        t[i] = hx[(v >> ((7 - i) * 4)) & 0xfu];
    t[8] = '\0';
    nblog_puts(t);
}

static void nblog_kv(const char *k, uint32_t v)
{
    nblog_puts(k);
    nblog_puts("=0x");
    nblog_hex32(v);
    nblog_puts(" ");
}

static void nblog_commit_dram(void)
{
    uint32_t pa = 0x095f0000u;
    uint32_t self_lo = (uint32_t)(uintptr_t)&nblog_init & ~0xfffffu;
    uint32_t self_hi = self_lo + 0x180000u;
    if (pa + 4096u > self_lo && pa < self_hi)
        return;
    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)pa;
    for (uint32_t j = 0; j < s_nblog_len + 1u; j++)
        dst[j] = (uint8_t)s_nblog_buf[j];
    for (uint32_t j = s_nblog_len + 1u; j < 4096u; j++)
        dst[j] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
}

__attribute__((noreturn))
static void takeover_fail_diag(uint32_t rgb_code, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
    nblog_puts("\nFAIL ");
    nblog_kv("rgb", rgb_code);
    nblog_kv("d0", d0);
    nblog_kv("d1", d1);
    nblog_kv("d2", d2);
    nblog_kv("d3", d3);
    nblog_puts("\n");
    nblog_commit_dram();

    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)PHYS_FB;
    for (uint32_t i = 0; i < 240u * 432u; i++)
        fb[i] = (i < 240u * 120u) ? (0xff000000u | rgb_code) : 0xff101010u;
    fb_draw_hex32(fb, 20u, 150u, d0, 0xffffffffu);
    fb_draw_hex32(fb, 20u, 200u, d1, 0xff93c5fdu);
    fb_draw_hex32(fb, 20u, 250u, d2, 0xff86efacu);
    fb_draw_hex32(fb, 20u, 300u, d3, 0xfffde047u);
    __asm__ volatile("dsb sy" ::: "memory");
    lcd_push_fb_sync(PHYS_FB);
    ndelay_us(1500000u);
    *mmio32(PHYS_WDT) = 0x00104a00u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfi");
}

__attribute__((noreturn))
static void takeover_fail(uint32_t rgb_code)
{
    takeover_fail_diag(rgb_code, s_diag_hfs_rc, s_diag_dma_step, s_diag_dma_st, FMC(0x48));
}

/* ---- Bare-metal S5L8740 PPN 1.5 read-only driver (MMU OFF, DMA -> 0x0be70000) ---- */
static int fmc_wt(uint32_t m)
{
    int r = wait_any32(&FMC(0x48), m, FMC_WAIT_US);
    if (r != 0 && m != FMC_POLL_BIT)
        return -1;
    if (m == FMC_POLL_BIT)
        FMC(0x04) = 0x20u;
    FMC(0x48) = m;
    __asm__ volatile("dsb sy" ::: "memory");
    return r;
}

static int fmc_cmd(uint32_t c)
{
    FMC(0x08) = c;
    __asm__ volatile("dsb sy" ::: "memory");
    return fmc_wt(2u);
}

static int fmc_addr_lo(unsigned n, uint32_t a0)
{
    FMC(0x0c) = a0;
    FMC(0x2c) = n - 1u;
    FMC(0x04) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    return fmc_wt(4u);
}

static int fmc_addr_full(unsigned n, uint32_t a0, uint32_t a1)
{
    FMC(0x10) = a1;
    return fmc_addr_lo(n, a0);
}

static int fmc_data_in(uint32_t *buf, unsigned len)
{
    FMC(0x30) = len - 1u;
    FMC(0x14) = 1u;
    FMC(0x24) = 0u;
    FMC(0x04) = 0x22u;
    __asm__ volatile("dsb sy" ::: "memory");
    int r = fmc_wt(8u);
    if (r != 0) return r;
    FMC(0x30) = 3u;
    FMC(0x14) = 0x100u;
    FMC(0x00) &= 0xfefffbffu;
    FMC(0x28) = 0u;
    FMC(0x04) = 0x1e0u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0, stall = 0; i < len / 4u; ) {
        uint32_t w = FMC(0x80);
        if ((FMC(0x28) & 0xffu) == ((i * 4u + 4u) & 0xffu)) {
            buf[i++] = w;
            stall = 0;
        } else if (++stall > 8192u) {
            r = -1;
            break;
        }
    }
    FMC(0x48) = 0x00100000u;
    FMC(0x04) = 0x20u;
    __asm__ volatile("dsb sy" ::: "memory");
    return r;
}

static inline void fmc_sel(unsigned ce, uint32_t tm)
{
    FMC(0x00) = tm | ((1u << ce) << 1) | 1u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void fmc_desel(void)
{
    FMC(0x00) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void fmc_quiesce(void)
{
    fmc_desel();
    FMC(0x04) = 0x20u;
    FMC(0x48) = 0xffffffffu;
    FMC(0x14) = 0u;
    FMC(0x24) = 0u;
    FMC(0x28) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    ndelay_us(1000u);
}

static uint32_t fmc_ctl_init(void)
{
    FMC(0x00) = 1u;
    FMC(0xc00) = 8u;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t t0 = USEC, v;
    for (uint32_t n = 0; (v = FMC(0xc08)) != 0u; n++) {
        if (v == 4u) FMC(0xc00) = 2u;
        if ((uint32_t)(USEC - t0) >= FMC_WAIT_US || n >= FMC_WAIT_US * 64u)
            return 1u;
    }
    if (FMC(0xc6c) != 0x10u) {
        FMC(0xc60) = 1u;
        int r = wait_eq32(&FMC(0xc64), ~0u, 1u, FMC_WAIT_US);
        FMC(0xc60) = 0u;
        if (r != 0) return 2u;
    }
    FMC(0xc00) = 0x00080000u;
    FMC(0x04)  = 0x00000800u;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_any32(&FMC(0x04), 0x40000000u, FMC_WAIT_US) != 0)
        return 3u;
    FMC(0x04)  = 0x80000000u;
    FMC(0x81c) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0u;
}

static uint32_t fmc_latch(void)
{
    FMC(0x00) = FMC_CS_PROBE;
    __asm__ volatile("dsb sy" ::: "memory");
    return FMC(0x00);
}

static uint32_t fmc_power_wake(void)
{
    if ((PSC(0x14) & PSC_FMC_DOM) == 0u)
        return 0u;
    uint32_t r = 1u;
    PSC(0x1c) = 0x00140065u;
    PSC(0x100) &= ~PSC_FMC_DOM;
    PSC(0x0c) = PSC_FMC_DOM;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_eq32(&PSC(0x14), PSC_FMC_DOM, 0u, FMC_WAIT_US) != 0)
        r = 2u;
    ndelay_us(1000u);
    PSC(0x100) |= PSC_FMC_DOM;
    __asm__ volatile("dsb sy" ::: "memory");
    return r;
}

static void fmc_nand_pins(void)
{
    GPIO(0xc0)  = (GPIO(0xc0)  & 0x0fu)       | 0x22222220u;
    GPIO(0xe0)  = 0x22222222u;
    GPIO(0xf4) |= 0xfeu;
    GPIO(0x100) = (GPIO(0x100) & 0xff0000f0u) | 0x00333302u;
    GPIO(0x114) |= 1u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void fmc_recover(void)
{
    (void)fmc_ctl_init();
    if (fmc_latch() == FMC_CS_PROBE) return;
    CLK(0x1c) = (CLK(0x1c) & 0xffffu) | 0x10050000u;
    __asm__ volatile("dsb sy" ::: "memory");
    ndelay_us(100u);
    if (fmc_latch() == FMC_CS_PROBE) return;
    if (fmc_power_wake() == 1u) ndelay_us(2000u);
    if (fmc_latch() == FMC_CS_PROBE) return;
    CLK(0x4c) &= ~CLK_G4C_MASK;
    CLK(0x68) &= ~CLK_G68_MASK;
    __asm__ volatile("dsb sy" ::: "memory");
    ndelay_us(100u);
    (void)fmc_latch();
}

static uint8_t s_last_feat_st;

static int fmc_ppn_set_feature_tm(unsigned ce, uint32_t tm, uint16_t feat_addr, uint32_t feat_val)
{
    s_last_feat_st = 0xffu;
    fmc_sel(ce, tm);
    int r = fmc_cmd(0xefu);
    if (!r) r = fmc_addr_lo(2u, feat_addr);
    if (!r) {
        FMC(0x00) |= (1u << 25);
        FMC(0x00) &= 0xfefffbffu;
        FMC(0x14) = 1u;
        FMC(0x24) = 0u;
        FMC(0x04) = 0x2e0u;
        FMC(0x80) = feat_val;
        FMC(0x48) = 0x00100000u;
        FMC(0x04) = 0x20u;
        FMC(0x00) &= ~(1u << 25);
        FMC(0x30) = 3u;
        FMC(0x14) = 0x100u;
        FMC(0x04) = 0x000100e4u;
        __asm__ volatile("dsb sy" ::: "memory");
        r = fmc_wt(8u);
    }
    if (!r) r = fmc_cmd(0xe7u);
    if (!r) r = fmc_cmd(0x77u);
    if (!r) r = fmc_cmd(0x7du);
    if (!r) {
        FMC(0x48) = FMC_POLL_BIT;
        FMC(0x04) = 0xeau;
        __asm__ volatile("dsb sy" ::: "memory");
        if (wait_any32(&FMC(0x48), FMC_POLL_BIT, 100000u) != 0) r = -1;
        FMC(0x04) = 0x20u;
        FMC(0x48) = FMC_POLL_BIT;
        s_last_feat_st = (uint8_t)(FMC(0x4c) & 0xffu);
        FMC(0x48) = 0x01000000u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (!r) r = fmc_cmd(0x77u);
    fmc_desel();
    return r;
}

static int fmc_set_power(unsigned ce)
{
    return fmc_ppn_set_feature_tm(ce, FMC_SLOW_TM, 0x0180u, 2u);
}

static uint32_t s_probe_info[8];
static uint32_t s_proto_ver;

static inline int ppn_ver_is_15_plus(uint32_t v)
{
    uint32_t maj = (v >> 16) & 0xffu;
    uint32_t min = (v >> 8) & 0xffu;
    return (maj > 1u) || (maj == 1u && min >= 5u);
}

static int fmc_probe_ce(unsigned ce)
{
    uint32_t p[2] = {0, 0};
    fmc_sel(ce, FMC_RUN_TM);
    if (!fmc_cmd(0x90u) && !fmc_addr_lo(1u, 0u))
        (void)fmc_data_in(p, 8u);
    fmc_desel();
    if ((p[0] & 0xffffffu) == 0x4e5050u) {
        uint32_t pv = ((p[0] >> 24) << 16) | ((p[1] & 0xffu) << 8) | ((p[1] >> 8) & 0xffu);
        if ((pv >> 16) == 1u)
            s_proto_ver = pv;
        s_probe_info[ce & 7u] = 0x01000000u | (pv & 0xffffffu);
        return 0;
    }
    unsigned used_t = 0;
    for (unsigned t = 0; t < 3u; t++) {
        used_t = t;
        uint32_t tm = (t == 1u) ? FMC_RUN_TM : FMC_SLOW_TM;
        if (t == 2u) fmc_quiesce();
        if (t != 1u) {
            fmc_sel(ce, tm);
            ndelay_us(10u);
            (void)fmc_cmd(0xffu);
            ndelay_us(t ? 100000u : 50000u);
        }
        p[0] = p[1] = 0;
        fmc_sel(ce, tm);
        if (!fmc_cmd(0x90u) && !fmc_addr_lo(1u, 0u))
            (void)fmc_data_in(p, 8u);
        fmc_desel();
        if ((p[0] & 0xffffffu) == 0x4e5050u)
            break;
    }
    if ((p[0] & 0xffffffu) != 0x4e5050u) {
        s_probe_info[ce & 7u] = 0xff000000u | (p[0] & 0xffffffu);
        return -1;
    }
    uint32_t pv = ((p[0] >> 24) << 16) | ((p[1] & 0xffu) << 8) | ((p[1] >> 8) & 0xffu);
    if ((pv >> 16) == 1u)
        s_proto_ver = pv;
    int prc = fmc_set_power(ce);
    s_probe_info[ce & 7u] = ((used_t + 2u) << 24) | ((uint32_t)s_last_feat_st << 16) | ((uint32_t)(prc & 0xff));
    return 0;
}

static int fmc_poll_ca(uint8_t *out_st)
{
    FMC(0x48) = FMC_POLL_BIT;
    FMC(0x04) = 0x00cau;
    __asm__ volatile("dsb sy" ::: "memory");
    int r = wait_any32(&FMC(0x48), FMC_POLL_BIT, FMC_WAIT_US);
    uint8_t st = (uint8_t)(FMC(0x4c) & 0xffu);
    FMC(0x04) = 0x00030020u;
    FMC(0x48) = 0x01800000u;
    __asm__ volatile("dsb sy" ::: "memory");
    if (out_st) *out_st = st;
    return r;
}

static int fmc_wait_all(uint32_t mask)
{
    int r = wait_eq32(&FMC(0x48), mask, mask, FMC_WAIT_US);
    FMC(0x48) = mask;
    __asm__ volatile("dsb sy" ::: "memory");
    return r;
}

static void fmc_ppn_epilogue(void)
{
    if (!fmc_cmd(0x77u) && !fmc_cmd(0x79u)) {
        for (unsigned tries = 0; tries < 256u; tries++) {
            uint8_t st = 0;
            if (fmc_poll_ca(&st) != 0) break;
            if ((st & 0x62u) == 0x62u) break;
            ndelay_us(2u);
        }
    }
    FMC(0x00) = 0x20010001u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t s_dma_cached_ce  = 0xffffffffu;
static uint32_t s_dma_cached_row = 0xffffffffu;

static int fmc_read_page_once(unsigned ce, uint32_t row, unsigned sects, unsigned full_addr_bytes)
{
    FMC(0x00) = FMC_DMA_TM | ((1u << ce) << 1) | 1u;
    FMC(0x48) = 0x0ff00ffeu;
    __asm__ volatile("dsb sy" ::: "memory");

    int r = fmc_cmd(0x0au);
    if (!r) r = fmc_addr_full(full_addr_bytes, sects * 0x1010u, row);
    if (!r) r = fmc_cmd(0x37u);
    FMC(0x00) = 0x20010001u;
    __asm__ volatile("dsb sy" ::: "memory");
    if (r != 0) {
        s_diag_dma_step = 0x100u | (ce & 7u);
        s_diag_dma_st   = row;
        fmc_ppn_epilogue();
        s_dma_cached_ce = 0xffffffffu;
        return -1;
    }

    FMC(0x00) = FMC_DMA_TM | ((1u << ce) << 1) | 1u;
    FMC(0x48) = 0x0ff00ffeu;
    __asm__ volatile("dsb sy" ::: "memory");

    r = fmc_cmd(0x77u);
    if (!r) r = fmc_cmd(0x7du);
    uint8_t st = 0;
    if (!r) r = fmc_poll_ca(&st);
    int st_fail = (!r && (st & 0x10u)) ? 1 : 0;
    if (r || st_fail) {
        s_diag_dma_step = 0x200u | (st_fail ? 0x10u : 0u);
        s_diag_dma_st   = ((uint32_t)st << 24) | (row & 0xffffffu);
    }
    if (!r && !st_fail) r = fmc_cmd(0x7au);

    if (!r && !st_fail) {
        FMC(0x48) = 0x00100008u;
        FMC(0x30) = 0x0fu;
        FMC(0x58) = 0x20u;
        FMC(0x04) = 0x32u;
        __asm__ volatile("dsb sy" ::: "memory");
        r = fmc_wt(8u);
        if (r) s_diag_dma_step = 0x301u;
        if (!r) {
            FMC(0x30) = 0x3ffu;
            FMC(0x58) = 0x01u;
            FMC(0x04) = 0x62u;
            FMC(0x40) = 0x1102u;
            __asm__ volatile("dsb sy" ::: "memory");
            r = wait_eq32(&FMC(0x40), 2u, 0u, FMC_WAIT_US);
            if (r) s_diag_dma_step = 0x302u;
        }
        if (!r) {
            (void)FMC(0x60); (void)FMC(0x64); (void)FMC(0x68); (void)FMC(0x6c);
            FMC(0xc54) = 0x0cu;
            FMC(0x34) = (TAKEOVER_DMA_BUF + 0u) | 0x80000000u;
            FMC(0x38) = 7u;
            __asm__ volatile("dsb sy" ::: "memory");
            r = fmc_wt(8u);
            if (r) s_diag_dma_step = 0x303u;
        }

        for (unsigned s = 0; !r && s < sects; s++) {
            FMC(0x14) = 0x102u; FMC(0x18) = 1u; FMC(0x04) = 0x1e2u;
            __asm__ volatile("dsb sy" ::: "memory");
            r = fmc_wait_all(0x00100008u);
            if (r) { s_diag_dma_step = 0x400u | (s << 4) | 1u; break; }

            FMC(0x14) = 0x201u; FMC(0x18) = 2u; FMC(0x04) = 0x1e2u;
            __asm__ volatile("dsb sy" ::: "memory");
            r = fmc_wait_all(0x00100008u);
            if (r) { s_diag_dma_step = 0x400u | (s << 4) | 2u; break; }

            FMC(0x14) = 0x102u; FMC(0x18) = 1u; FMC(0x04) = 0x1e2u;
            __asm__ volatile("dsb sy" ::: "memory");
            r = fmc_wait_all(0x00100008u);
            if (r) { s_diag_dma_step = 0x400u | (s << 4) | 3u; break; }

            if (s + 1u < sects) {
                FMC(0x30) = 0x0fu;
                FMC(0x58) = 0x20u;
                FMC(0x04) = 0x32u;
                __asm__ volatile("dsb sy" ::: "memory");
                r = fmc_wt(8u);
                if (r) { s_diag_dma_step = 0x400u | (s << 4) | 4u; break; }

                FMC(0x14) = 0x201u;
                FMC(0x18) = 2u;
                FMC(0x30) = 0x3ffu;
                FMC(0x04) = 0x1e2u;
                FMC(0x40) = 0x1102u;
                __asm__ volatile("dsb sy" ::: "memory");
                r = wait_eq32(&FMC(0x40), 2u, 0u, FMC_WAIT_US);
                if (r) { s_diag_dma_step = 0x400u | (s << 4) | 5u; break; }

                (void)FMC(0x60); (void)FMC(0x64); (void)FMC(0x68); (void)FMC(0x6c);
                r = wait_any32(&FMC(0x48), 0x00100000u, FMC_WAIT_US);
                if (r) { s_diag_dma_step = 0x400u | (s << 4) | 6u; break; }

                FMC(0xc54) = 0x0cu;
                FMC(0x34) = (TAKEOVER_DMA_BUF + (s + 1u) * 4096u) | 0x80000000u;
                FMC(0x38) = 7u;
                __asm__ volatile("dsb sy" ::: "memory");
                r = fmc_wait_all(0x00100008u);
                if (r) s_diag_dma_step = 0x400u | (s << 4) | 7u;
            } else {
                FMC(0x14) = 0x200u;
                FMC(0x18) = 2u;
                FMC(0x30) = 0x3ffu;
                FMC(0x04) = 0x1a0u;
                __asm__ volatile("dsb sy" ::: "memory");
                r = fmc_wait_all(0x00100000u);
                if (r) s_diag_dma_step = 0x400u | (s << 4) | 8u;
            }
        }
    }

    fmc_ppn_epilogue();
    __asm__ volatile("dsb sy" ::: "memory");
    if (r == 0 && !st_fail) {
        s_dma_cached_ce  = ce;
        s_dma_cached_row = row;
        return 0;
    }
    s_dma_cached_ce = 0xffffffffu;
    return st_fail ? -2 : -1;
}

static uint32_t s_fmc_read_mode = 4u;
static uint32_t s_diag_mode_sts = 0u;
static uint32_t s_diag_last_vpn = 0u;
static uint32_t s_diag_last_ce_row = 0u;

static int fmc_read_page_pio(unsigned mode, unsigned ce, uint32_t row, unsigned sects,
                             unsigned row_addr_bytes, unsigned full_addr_bytes, uint8_t *out_st)
{
    FMC(0x38) = 7u;
    fmc_sel(ce, FMC_DMA_TM);
    FMC(0x48) = 0x0ff00ffeu;
    FMC(0x81c) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    int r = fmc_cmd(0x0au);
    if (!r) {
        if (mode == 2u) r = fmc_addr_lo(row_addr_bytes, row);
        else            r = fmc_addr_full(full_addr_bytes, sects * 0x1010u, row);
    }
    if (!r) r = fmc_cmd(0x37u);
    if (!r) r = fmc_cmd(0x77u);
    if (!r) r = fmc_cmd(0x7du);
    uint8_t st = 0;
    if (!r) r = fmc_poll_ca(&st);
    if (out_st) *out_st = r ? 0xffu : st;
    int st_fail = (!r && (st & 0x10u)) ? 1 : 0;
    if (!r && !st_fail) r = fmc_cmd(0x7au);
    if (!r && !st_fail) {
        uint32_t meta[4];
        for (unsigned s = 0; !r && s < sects; s++) {
            r = fmc_data_in(meta, 16u);
            uint32_t *dst = (uint32_t *)(uintptr_t)(TAKEOVER_DMA_BUF + s * 4096u);
            for (unsigned k = 0; !r && k < 4u; k++)
                r = fmc_data_in(dst + 256u * k, 1024u);
        }
    }
    fmc_ppn_epilogue();
    __asm__ volatile("dsb sy" ::: "memory");
    if (r == 0 && !st_fail) {
        s_dma_cached_ce  = ce;
        s_dma_cached_row = row;
        return 0;
    }
    s_dma_cached_ce = 0xffffffffu;
    return st_fail ? -2 : -1;
}

static int fmc_read_page_cached(unsigned ce, uint32_t row, unsigned sects,
                                unsigned row_addr_bytes, unsigned full_addr_bytes)
{
    if (s_dma_cached_ce == ce && s_dma_cached_row == row)
        return 0;
    s_diag_last_ce_row = ((ce & 0xfu) << 28) | (row & 0xffffffu);
    if (s_fmc_read_mode == 4u) {
        if (fmc_read_page_once(ce, row, sects, full_addr_bytes) == 0)
            return 0;
        uint8_t st4 = (uint8_t)(s_diag_dma_st >> 24);
        s_diag_mode_sts = (s_diag_mode_sts & 0x00ffffffu) | ((uint32_t)st4 << 24);
        fmc_quiesce();
        uint8_t st1 = 0, st2 = 0;
        if (fmc_read_page_pio(1u, ce, row, sects, row_addr_bytes, full_addr_bytes, &st1) == 0) {
            s_fmc_read_mode = 1u;
            return 0;
        }
        s_diag_mode_sts = (s_diag_mode_sts & 0xff00ffffu) | ((uint32_t)st1 << 16);
        fmc_quiesce();
        if (fmc_read_page_pio(2u, ce, row, sects, row_addr_bytes, full_addr_bytes, &st2) == 0) {
            s_fmc_read_mode = 2u;
            return 0;
        }
        s_diag_mode_sts = (s_diag_mode_sts & 0xffff00ffu) | ((uint32_t)st2 << 8);
        return -1;
    }
    uint8_t stp = 0;
    return fmc_read_page_pio(s_fmc_read_mode, ce, row, sects, row_addr_bytes, full_addr_bytes, &stp);
}

/* ---- Live RetailOS L2V + VFL lookup (MMU OFF, direct physical DRAM) ---- */
struct l2v_ctx {
    uint32_t num_trees;
    uint32_t roots_ptr;
    uint32_t span_node_bits;
    uint32_t idx_node_bits;
    uint32_t span_leaf_bits;
    uint32_t vpn_leaf_bits;
    uint32_t unmap_lo;
    uint32_t unmap_hi;
    uint32_t pool_ptr;
    uint32_t vblk_pages;
    uint32_t sects_per_page;
    uint32_t die_blocks;
    uint32_t pages_per_block;
    uint32_t num_ces;
    uint32_t dies_per_ce;
    uint32_t num_banks;
    uint32_t bm_stride;
    uint32_t die_bits;
    uint32_t page_bits;
    uint32_t block_bits;
    uint32_t row_addr_bytes;
    uint32_t full_addr_bytes;
    uint32_t proto_ver;
    uint8_t  ce_map[4];
    const uint8_t *bitmap;
};

static int bm_is_all_good(const uint8_t *bm_base, uint32_t vblk, uint32_t bm_stride, uint32_t num_banks)
{
    const uint8_t *p = bm_base + vblk * bm_stride;
    for (uint32_t b = 0; b < num_banks; b++) {
        if ((p[b >> 3] & (1u << (b & 7u))) == 0u)
            return 0;
    }
    return 1;
}

static int l2v_init(struct l2v_ctx *c)
{
    zero_mem(c, sizeof(*c));
    const uint32_t *l2v = (const uint32_t *)(uintptr_t)RETAIL_L2V_ADDR;
    c->num_trees      = l2v[0];
    c->roots_ptr      = l2v[1];
    c->span_node_bits = l2v[6];
    c->idx_node_bits  = l2v[7];
    c->span_leaf_bits = l2v[8];
    c->vpn_leaf_bits  = l2v[9];
    c->unmap_lo       = l2v[10];
    c->unmap_hi       = l2v[11];
    c->pool_ptr       = l2v[12];

    const uint32_t *vfl = (const uint32_t *)(uintptr_t)RETAIL_VFL_CTX;
    uint32_t num_ch    = vfl[0xb0 / 4];
    c->num_ces         = vfl[0xb4 / 4];
    c->dies_per_ce     = vfl[0xb8 / 4];
    c->num_banks       = vfl[0xbc / 4];
    c->die_blocks      = vfl[0xc0 / 4];
    c->pages_per_block = vfl[0xc8 / 4];
    c->die_bits        = vfl[0xcc / 4];
    c->page_bits       = vfl[0xd0 / 4];
    c->block_bits      = vfl[0xd4 / 4];
    c->vblk_pages      = vfl[0xe0 / 4];
    c->sects_per_page  = vfl[0xe4 / 4];
    c->bm_stride       = (c->num_banks + 7u) / 8u;

    const uint16_t *ce_tbl = (const uint16_t *)(uintptr_t)(RETAIL_VFL_CTX + 0xf8u);
    for (unsigned i = 0; i < 4u; i++) {
        uint16_t phy = ce_tbl[i];
        c->ce_map[i] = (i < c->num_ces && phy < 8u) ? (uint8_t)phy : (uint8_t)i;
    }

    c->proto_ver = ((s_proto_ver >> 16) == 1u) ? s_proto_ver : ((1u << 16) | (5u << 8));
    if (ppn_ver_is_15_plus(c->proto_ver)) {
        c->row_addr_bytes  = 4u;
        c->full_addr_bytes = 8u;
    } else {
        /* PPN 1.0 full address is always 7 bytes; row address includes 2 mode bits */
        c->row_addr_bytes  = ((c->page_bits + c->block_bits + c->die_bits + 2u) > 24u) ? 4u : 3u;
        c->full_addr_bytes = 7u;
    }

    uint32_t bm_ptr   = *(const uint32_t *)(uintptr_t)RETAIL_VFL_BM_PTR;
    c->bitmap         = (const uint8_t *)(uintptr_t)bm_ptr;

    if (c->num_trees == 0u || c->num_trees > 4096u ||
        c->roots_ptr < 0x08000000u || c->roots_ptr >= 0x0c000000u ||
        c->pool_ptr  < 0x08000000u || c->pool_ptr  >= 0x0c000000u ||
        bm_ptr       < 0x08000000u || bm_ptr       >= 0x0c000000u ||
        num_ch != 1u ||
        c->num_ces == 0u || c->num_ces > 2u ||
        c->dies_per_ce == 0u || c->num_banks == 0u || c->num_banks > 128u ||
        c->num_banks != c->num_ces * c->dies_per_ce ||
        c->bm_stride == 0u || c->bm_stride > 16u ||
        c->die_blocks == 0u || c->die_blocks > N31_MAX_DIE_BLOCKS ||
        c->pages_per_block < 16u || c->pages_per_block > 1024u ||
        c->page_bits < 4u || c->page_bits > 10u ||
        (1u << c->page_bits) != c->pages_per_block ||
        c->block_bits < 8u || c->block_bits > 15u ||
        c->die_blocks > (1u << c->block_bits) ||
        c->die_bits > 7u || (1u << c->die_bits) < c->dies_per_ce ||
        (c->page_bits + c->block_bits + c->die_bits) > 30u ||
        (c->sects_per_page != 1u && c->sects_per_page != 2u && c->sects_per_page != 4u) ||
        c->vblk_pages != c->num_banks * c->pages_per_block)
        return -1;
    return 0;
}

static int l2v_lookup(const struct l2v_ctx *c, uint32_t lba, uint32_t *out_vpn, uint32_t *out_run)
{
    uint32_t tree = lba >> 15;
    uint32_t target = lba & 0x7fffu;
    if (tree >= c->num_trees)
        return -1;
    const uint8_t *rp = (const uint8_t *)(uintptr_t)(c->roots_ptr + tree * 6u);
    uint16_t root_idx = rd_le16(rp);
    if (root_idx == 0xffffu) {
        *out_vpn = c->unmap_hi;
        *out_run = 32768u - target;
        return 0;
    }

    uint32_t is_node = 1u, val = root_idx, pos = 0u, span = 32768u;
    uint32_t idx_mask = (1u << c->idx_node_bits) - 1u;
    uint32_t vpn_mask = (1u << c->vpn_leaf_bits) - 1u;
    uint32_t sn_mask  = (1u << c->span_node_bits) - 1u;
    uint32_t sl_mask  = (1u << c->span_leaf_bits) - 1u;

    for (unsigned depth = 0; is_node && depth < 32u; depth++) {
        const uint8_t *node = (const uint8_t *)(uintptr_t)(c->pool_ptr + (val << 6));
        uint32_t off = 0u, tail = 64u;
        int found = 0;
        while (off + 4u <= tail) {
            uint32_t w = *(const uint32_t *)(const void *)(node + off);
            if (w == 0xffffffffu)
                break;
            uint32_t c_node  = w & 1u;
            uint32_t has_ext = (w >> 1) & 1u;
            uint32_t c_val, sp, sbits;
            if (c_node) {
                c_val = (w >> 2) & idx_mask;
                sbits = c->span_node_bits;
                sp    = (w >> (c->idx_node_bits + 2u)) & sn_mask;
            } else {
                c_val = (w >> 2) & vpn_mask;
                sbits = c->span_leaf_bits;
                sp    = (w >> (c->vpn_leaf_bits + 2u)) & sl_mask;
            }
            if (has_ext) {
                tail -= 2u;
                uint16_t ext = rd_le16(node + tail);
                sp += ((uint32_t)ext) << sbits;
            }
            sp += 1u;
            if (target < pos + sp) {
                is_node = c_node;
                val     = c_val;
                span    = sp;
                found   = 1;
                break;
            }
            pos += sp;
            off += 4u;
        }
        if (!found)
            return -1;
    }
    if (is_node)
        return -1;
    uint32_t ofs = target - pos;
    *out_vpn = (val < c->unmap_lo) ? (val + ofs) : c->unmap_hi;
    *out_run = span - ofs;
    return 0;
}

static int ppn_read_vpn_4k(const struct l2v_ctx *c, uint32_t vpn,
                           const uint8_t *bitmap, uint8_t *dst4k, uint32_t nbytes)
{
    if (vpn >= c->unmap_lo) {
        zero_mem(dst4k, nbytes);
        return 0;
    }
    s_diag_last_vpn = vpn;
    uint32_t vpage = vpn / c->sects_per_page;
    uint32_t sect  = vpn % c->sects_per_page;
    uint32_t vblk  = vpage / c->vblk_pages;
    uint32_t rem   = vpage % c->vblk_pages;
    if (vblk >= c->die_blocks)
        return -1;
    const uint8_t *bm = bitmap + vblk * c->bm_stride;
    uint8_t banks[128];
    unsigned nb = 0;
    for (unsigned b = 0; b < c->num_banks; b++) {
        if (bm[b >> 3] & (1u << (b & 7u)))
            banks[nb++] = (uint8_t)b;
    }
    if (nb == 0u)
        return -1;
    uint32_t pg_in_blk = rem / nb;
    if (pg_in_blk >= c->pages_per_block)
        return -1;
    uint32_t bank   = banks[rem % nb];
    uint32_t die    = bank % c->dies_per_ce;
    uint32_t ce_idx = (bank / c->dies_per_ce) % c->num_ces;
    unsigned ce     = c->ce_map[ce_idx];
    uint32_t row    = (die << (c->page_bits + c->block_bits)) | (vblk << c->page_bits) | pg_in_blk;

    if (fmc_read_page_cached(ce, row, c->sects_per_page, c->row_addr_bytes, c->full_addr_bytes) != 0)
        return -1;
    copy_words(dst4k, (const uint8_t *)(uintptr_t)(TAKEOVER_DMA_BUF + sect * 4096u), nbytes);
    return 0;
}

static int ftl_read_4k(const struct l2v_ctx *c, uint32_t ftl_lba, uint8_t *dst4k)
{
    uint32_t vpn = 0, run = 0;
    if (l2v_lookup(c, ftl_lba, &vpn, &run) != 0)
        return -1;
    return ppn_read_vpn_4k(c, vpn, c->bitmap, dst4k, 4096u);
}

/* ---- HFS+ APM + Catalog B-tree reader (supports /iOS/ subfolder AND root /!) ---- */
static int hfs_read_fork_bytes(const struct l2v_ctx *c, uint32_t ftl_part_base,
                               uint32_t blk_sz, const struct hfs_raw_ext *exts, unsigned nexts,
                               uint32_t off, uint32_t len, uint8_t *dst)
{
    uint32_t blks_per_alloc = blk_sz / 4096u;
    uint32_t cur = off, rem = len, pos = 0u;
    for (unsigned i = 0; i < nexts && rem > 0u; i++) {
        uint32_t eb = exts[i].blk_cnt * blk_sz;
        if (eb == 0u) break;
        if (cur < pos + eb) {
            uint32_t in_ext = cur - pos;
            uint32_t take = eb - in_ext;
            if (take > rem) take = rem;
            while (take > 0u) {
                uint32_t lba4k = ftl_part_base + exts[i].start_blk * blks_per_alloc + (in_ext / 4096u);
                uint32_t s_off = in_ext & 4095u;
                uint32_t chunk = 4096u - s_off;
                if (chunk > take) chunk = take;
                uint8_t *sec = (uint8_t *)(uintptr_t)TAKEOVER_SEC_BUF;
                if (ftl_read_4k(c, lba4k, sec) != 0)
                    return -1;
                copy_mem(dst, sec + s_off, chunk);
                dst += chunk;
                in_ext += chunk;
                cur += chunk;
                rem -= chunk;
                take -= chunk;
            }
        }
        pos += eb;
    }
    return (rem == 0u) ? 0 : -1;
}

static int utf16be_eq_ascii_ci(const uint8_t *u16, uint16_t nchars, const char *ascii)
{
    uint16_t i = 0;
    while (ascii[i]) {
        if (i >= nchars) return 0;
        uint16_t ch = rd_be16(u16 + i * 2u);
        uint16_t a  = (uint8_t)ascii[i];
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (a  >= 'A' && a  <= 'Z') a  += 'a' - 'A';
        if (ch != a) return 0;
        i++;
    }
    return i == nchars;
}

/* Search HFS+ Catalog B-tree for (parent_cnid, name).
 * If want_folder: returns folder CNID in *out_cnid.
 * Else: fills *out_cnid, *out_logical_sz, *out_total_alloc, out_img_exts[8]. */
static int hfs_catalog_lookup(const struct l2v_ctx *c, uint32_t ftl_part_base, uint32_t blk_sz,
                              const struct hfs_raw_ext *cat_exts, uint32_t root_node, uint16_t node_sz,
                              uint32_t target_pid, const char *name, int want_folder,
                              uint32_t *out_cnid, uint64_t *out_logical_sz,
                              uint32_t *out_total_alloc, struct hfs_raw_ext out_img_exts[8])
{
    uint8_t *node_buf = (uint8_t *)(uintptr_t)TAKEOVER_NODE_BUF;
    uint32_t cur_node = root_node;

    /* 1. Descend Catalog B-tree to leftmost leaf that can contain parentID == target_pid */
    for (unsigned depth = 0; depth < 16u; depth++) {
        if (hfs_read_fork_bytes(c, ftl_part_base, blk_sz, cat_exts, 8u,
                                cur_node * (uint32_t)node_sz, node_sz, node_buf) != 0)
            return -6;
        int8_t kind = (int8_t)node_buf[8];
        uint16_t nrec = rd_be16(node_buf + 10u);
        if (kind == -1) break;
        if (kind != 0 || nrec == 0u) return -7;
        uint32_t chosen = 0xffffffffu;
        for (uint16_t i = 0; i < nrec; i++) {
            uint16_t roff = rd_be16(node_buf + node_sz - 2u * (i + 1u));
            uint16_t klen = rd_be16(node_buf + roff);
            uint32_t pid  = rd_be32(node_buf + roff + 2u);
            uint32_t child = rd_be32(node_buf + roff + 2u + klen);
            if (pid < target_pid) {
                chosen = child;
            } else if (chosen == 0xffffffffu) {
                chosen = child;
                break;
            } else {
                break;
            }
        }
        if (chosen == 0xffffffffu) return -8;
        cur_node = chosen;
    }

    /* 2. Scan leaf nodes for parentID == target_pid and case-insensitive name match */
    for (unsigned hops = 0; cur_node != 0u && hops < 128u; hops++) {
        if (hfs_read_fork_bytes(c, ftl_part_base, blk_sz, cat_exts, 8u,
                                cur_node * (uint32_t)node_sz, node_sz, node_buf) != 0)
            return -9;
        uint32_t flink = rd_be32(node_buf + 0u);
        uint16_t nrec  = rd_be16(node_buf + 10u);
        int past = 0;
        for (uint16_t i = 0; i < nrec; i++) {
            uint16_t roff = rd_be16(node_buf + node_sz - 2u * (i + 1u));
            uint16_t klen = rd_be16(node_buf + roff);
            uint32_t pid  = rd_be32(node_buf + roff + 2u);
            if (pid > target_pid) { past = 1; break; }
            if (pid != target_pid) continue;
            uint16_t nlen = rd_be16(node_buf + roff + 6u);
            if (!utf16be_eq_ascii_ci(node_buf + roff + 8u, nlen, name))
                continue;
            uint32_t doff = (uint32_t)roff + 2u + (uint32_t)klen;
            uint16_t rtype = rd_be16(node_buf + doff);
            if (want_folder) {
                if (rtype != 1u) continue;
                *out_cnid = rd_be32(node_buf + doff + 8u);
                return 0;
            } else {
                if (rtype != 2u) continue;
                *out_cnid        = rd_be32(node_buf + doff + 8u);
                *out_logical_sz  = rd_be64(node_buf + doff + 0x58u);
                *out_total_alloc = rd_be32(node_buf + doff + 0x64u);
                for (unsigned e = 0; e < 8u; e++) {
                    out_img_exts[e].start_blk = rd_be32(node_buf + doff + 0x68u + e * 8u);
                    out_img_exts[e].blk_cnt   = rd_be32(node_buf + doff + 0x6cu + e * 8u);
                }
                return 0;
            }
        }
        if (past) break;
        cur_node = flink;
    }
    return -10;
}

/* Resolve file in optional subdir (e.g. "iOS") or root (subdir == NULL) on HFS+ */
static int hfs_find_file(const struct l2v_ctx *c,
                         const char *subdir,
                         const char *filename,
                         uint32_t *out_ftl_part_base,
                         uint64_t *out_file_size,
                         struct hfs_fext *out_fexts,
                         uint32_t max_fexts,
                         uint32_t *out_nfexts)
{
    uint8_t *sec = (uint8_t *)(uintptr_t)TAKEOVER_SEC_BUF;
    uint32_t part_lba_off = 0x40u;

    /* 1. Parse Apple Partition Map at FTL_DISK_LBA0 (0x0c040) */
    if (ftl_read_4k(c, FTL_DISK_LBA0, sec) == 0 && rd_be16(sec) == 0x4552u) {
        uint16_t ddr_blk = rd_be16(sec + 2);
        if (ddr_blk == 4096u) {
            for (uint32_t idx = 1u; idx <= 16u; idx++) {
                if (ftl_read_4k(c, FTL_DISK_LBA0 + idx, sec) != 0) break;
                if (rd_be16(sec) != 0x504du) break;
                const char *pt = (const char *)(sec + 48);
                if (pt[0]=='A' && pt[1]=='p' && pt[2]=='p' && pt[3]=='l' &&
                    pt[4]=='e' && pt[5]=='_' && pt[6]=='H' && pt[7]=='F' && pt[8]=='S') {
                    part_lba_off = rd_be32(sec + 8);
                    break;
                }
            }
        } else if (ddr_blk == 512u) {
            for (uint32_t idx = 1u; idx <= 16u; idx++) {
                if ((idx & 7u) == 0u || idx == 1u) {
                    if (ftl_read_4k(c, FTL_DISK_LBA0 + (idx >> 3), sec) != 0) break;
                }
                const uint8_t *e = sec + (idx & 7u) * 512u;
                if (rd_be16(e) != 0x504du) break;
                const char *pt = (const char *)(e + 48);
                if (pt[0]=='A' && pt[1]=='p' && pt[2]=='p' && pt[3]=='l' &&
                    pt[4]=='e' && pt[5]=='_' && pt[6]=='H' && pt[7]=='F' && pt[8]=='S') {
                    part_lba_off = rd_be32(e + 8) >> 3;
                    break;
                }
            }
        }
    }

    uint32_t ftl_part_base = FTL_DISK_LBA0 + part_lba_off;
    *out_ftl_part_base = ftl_part_base;

    /* 2. Read HFS+ Volume Header */
    if (ftl_read_4k(c, ftl_part_base, sec) != 0)
        return -1;
    const uint8_t *vh = sec + 1024u;
    uint16_t sig = rd_be16(vh);
    if (sig != 0x482bu && sig != 0x4858u)
        return -2;
    uint32_t blk_sz = rd_be32(vh + 0x28u);
    if (blk_sz < 4096u || (blk_sz & 4095u) != 0u)
        return -3;
    uint32_t blks_per_alloc = blk_sz / 4096u;

    struct hfs_raw_ext ext_exts[8], cat_exts[8];
    for (unsigned i = 0; i < 8u; i++) {
        ext_exts[i].start_blk = rd_be32(vh + 0xd0u  + i * 8u);
        ext_exts[i].blk_cnt   = rd_be32(vh + 0xd4u  + i * 8u);
        cat_exts[i].start_blk = rd_be32(vh + 0x120u + i * 8u);
        cat_exts[i].blk_cnt   = rd_be32(vh + 0x124u + i * 8u);
    }

    /* 3. Read Catalog B-tree Header Node (node 0) */
    uint8_t *node_buf = (uint8_t *)(uintptr_t)TAKEOVER_NODE_BUF;
    if (hfs_read_fork_bytes(c, ftl_part_base, blk_sz, cat_exts, 8u, 0u, 4096u, node_buf) != 0)
        return -4;
    uint32_t root_node = rd_be32(node_buf + 14u + 2u);
    uint16_t node_sz   = rd_be16(node_buf + 14u + 18u);
    if (node_sz < 512u || node_sz > 16384u)
        return -5;

    /* 4. Resolve optional subdirectory CNID (e.g. "iOS" under root CNID 2) */
    uint32_t parent_cnid = 2u;
    if (subdir && subdir[0]) {
        uint32_t dir_cnid = 0u;
        int drc = hfs_catalog_lookup(c, ftl_part_base, blk_sz, cat_exts, root_node, node_sz,
                                     2u, subdir, 1, &dir_cnid, NULL, NULL, NULL);
        if (drc != 0 || dir_cnid == 0u)
            return drc ? drc : -10;
        parent_cnid = dir_cnid;
    }

    /* 5. Look up file record inside parent_cnid */
    uint32_t file_id = 0u, total_alloc_blks = 0u;
    uint64_t logical_sz = 0u;
    struct hfs_raw_ext img_exts[8];
    int frc = hfs_catalog_lookup(c, ftl_part_base, blk_sz, cat_exts, root_node, node_sz,
                                 parent_cnid, filename, 0,
                                 &file_id, &logical_sz, &total_alloc_blks, img_exts);
    if (frc != 0 || logical_sz == 0u)
        return frc ? frc : -10;

    /* 6. Convert HFS+ allocation-block extents to 4 KiB file extents */
    uint32_t need_4k = (uint32_t)((logical_sz + 4095ull) / 4096ull);
    uint32_t cur_img_4k = 0u;
    uint32_t nf = 0u;
    uint32_t alloc_done = 0u;

    for (unsigned e = 0; e < 8u && cur_img_4k < need_4k; e++) {
        if (img_exts[e].blk_cnt == 0u) break;
        uint32_t cnt4k = img_exts[e].blk_cnt * blks_per_alloc;
        if (cnt4k > need_4k - cur_img_4k) cnt4k = need_4k - cur_img_4k;
        uint32_t p_lba = img_exts[e].start_blk * blks_per_alloc;
        if (nf > 0u &&
            out_fexts[nf - 1u].img_lba4k + out_fexts[nf - 1u].count4k == cur_img_4k &&
            out_fexts[nf - 1u].part_lba4k + out_fexts[nf - 1u].count4k == p_lba) {
            out_fexts[nf - 1u].count4k += cnt4k;
        } else if (nf < max_fexts) {
            out_fexts[nf].img_lba4k  = cur_img_4k;
            out_fexts[nf].count4k    = cnt4k;
            out_fexts[nf].part_lba4k = p_lba;
            nf++;
        } else {
            return -11;
        }
        cur_img_4k += cnt4k;
        alloc_done += img_exts[e].blk_cnt;
    }

    /* 7. Handle >8 overflow extents via Extents Overflow B-tree */
    if (cur_img_4k < need_4k && alloc_done < total_alloc_blks) {
        if (hfs_read_fork_bytes(c, ftl_part_base, blk_sz, ext_exts, 8u, 0u, 4096u, node_buf) != 0)
            return -12;
        uint32_t eroot = rd_be32(node_buf + 14u + 2u);
        uint16_t enode_sz = rd_be16(node_buf + 14u + 18u);
        if (eroot == 0u || enode_sz < 512u || enode_sz > 16384u)
            return -13;
        while (cur_img_4k < need_4k) {
            uint32_t en = eroot;
            for (unsigned d = 0; d < 16u; d++) {
                if (hfs_read_fork_bytes(c, ftl_part_base, blk_sz, ext_exts, 8u,
                                        en * (uint32_t)enode_sz, enode_sz, node_buf) != 0)
                    return -14;
                int8_t ekind = (int8_t)node_buf[8];
                uint16_t enrec = rd_be16(node_buf + 10u);
                if (ekind == -1) break;
                if (ekind != 0 || enrec == 0u) return -15;
                uint32_t chosen = 0xffffffffu;
                for (uint16_t i = 0; i < enrec; i++) {
                    uint16_t roff = rd_be16(node_buf + enode_sz - 2u * (i + 1u));
                    uint16_t klen = rd_be16(node_buf + roff);
                    uint8_t  ft   = node_buf[roff + 2u];
                    uint32_t fid  = rd_be32(node_buf + roff + 4u);
                    uint32_t sblk = rd_be32(node_buf + roff + 8u);
                    uint32_t ch   = rd_be32(node_buf + roff + 2u + klen);
                    int cmp = (ft != 0u) ? 1 : (fid < file_id ? -1 : (fid > file_id ? 1 :
                              (sblk < alloc_done ? -1 : (sblk > alloc_done ? 1 : 0))));
                    if (cmp <= 0 || chosen == 0xffffffffu) chosen = ch;
                    if (cmp > 0) break;
                }
                en = chosen;
            }
            uint16_t enrec = rd_be16(node_buf + 10u);
            int matched = 0;
            for (uint16_t i = 0; i < enrec; i++) {
                uint16_t roff = rd_be16(node_buf + enode_sz - 2u * (i + 1u));
                uint16_t klen = rd_be16(node_buf + roff);
                uint8_t  ft   = node_buf[roff + 2u];
                uint32_t fid  = rd_be32(node_buf + roff + 4u);
                uint32_t sblk = rd_be32(node_buf + roff + 8u);
                if (ft == 0u && fid == file_id && sblk == alloc_done) {
                    const uint8_t *ed = node_buf + roff + 2u + klen;
                    for (unsigned e = 0; e < 8u && cur_img_4k < need_4k; e++) {
                        uint32_t sb = rd_be32(ed + e * 8u);
                        uint32_t bc = rd_be32(ed + e * 8u + 4u);
                        if (bc == 0u) break;
                        uint32_t cnt4k = bc * blks_per_alloc;
                        if (cnt4k > need_4k - cur_img_4k) cnt4k = need_4k - cur_img_4k;
                        uint32_t p_lba = sb * blks_per_alloc;
                        if (nf > 0u &&
                            out_fexts[nf - 1u].img_lba4k + out_fexts[nf - 1u].count4k == cur_img_4k &&
                            out_fexts[nf - 1u].part_lba4k + out_fexts[nf - 1u].count4k == p_lba) {
                            out_fexts[nf - 1u].count4k += cnt4k;
                        } else if (nf < max_fexts) {
                            out_fexts[nf].img_lba4k  = cur_img_4k;
                            out_fexts[nf].count4k    = cnt4k;
                            out_fexts[nf].part_lba4k = p_lba;
                            nf++;
                        } else {
                            return -16;
                        }
                        cur_img_4k += cnt4k;
                        alloc_done += bc;
                    }
                    matched = 1;
                    break;
                }
            }
            if (!matched) return -17;
        }
    }

    *out_file_size = logical_sz;
    *out_nfexts    = nf;
    return 0;
}

/* ---- FAT32 MBR + Subdirectory + Cluster Chain reader (MMU OFF, read-only) ---- */
static int fat32_match_83(const uint8_t *ent11, const char *filename)
{
    char norm[11];
    for (int i = 0; i < 11; i++) norm[i] = ' ';
    int p = 0, out = 0;
    while (filename[p] && filename[p] != '.' && out < 8) {
        char c = filename[p++];
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        norm[out++] = c;
    }
    if (filename[p] == '.') {
        p++;
        out = 8;
        while (filename[p] && out < 11) {
            char c = filename[p++];
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            norm[out++] = c;
        }
    }
    if (filename[p] != '\0') return 0;
    for (int i = 0; i < 11; i++)
        if ((char)ent11[i] != norm[i]) return 0;
    return 1;
}

static int fat32_dir_lookup(const struct l2v_ctx *c, uint32_t ftl_part_base,
                            uint32_t fat_lba4k, uint32_t data_lba4k, uint32_t lba4k_per_cl,
                            uint32_t dir_cl, const char *name, int want_dir,
                            uint32_t *cached_fat_sec, uint32_t *out_first_cl, uint32_t *out_file_sz)
{
    uint8_t *sec = (uint8_t *)(uintptr_t)TAKEOVER_SEC_BUF;
    uint8_t *fat_buf = (uint8_t *)(uintptr_t)TAKEOVER_NODE_BUF;
    uint32_t cur_cl = dir_cl;
    char lfn_buf[128];
    int lfn_valid = 0;

    for (uint32_t step = 0u; step < 128u && cur_cl >= 2u && cur_cl < 0x0ffffff8u; step++) {
        uint32_t cl_lba = data_lba4k + (cur_cl - 2u) * lba4k_per_cl;
        for (uint32_t b = 0u; b < lba4k_per_cl; b++) {
            if (ftl_read_4k(c, ftl_part_base + cl_lba + b, sec) != 0)
                return -6;
            for (uint32_t off = 0u; off < 4096u; off += 32u) {
                const uint8_t *de = sec + off;
                if (de[0] == 0x00u) return -8;
                if (de[0] == 0xE5u) { lfn_valid = 0; continue; }
                if (de[11] == 0x0Fu) {
                    uint8_t seq = de[0] & 0x1Fu;
                    if (de[0] & 0x40u) {
                        for (int z = 0; z < 128; z++) lfn_buf[z] = 0;
                        lfn_valid = 1;
                    }
                    if (lfn_valid && seq >= 1u && seq <= 9u) {
                        int base_i = (int)(seq - 1u) * 13;
                        static const uint8_t lfn_offs[13] = { 1,3,5,7,9,14,16,18,20,22,24,28,30 };
                        for (int k = 0; k < 13; k++) {
                            uint16_t ch = rd_le16(de + lfn_offs[k]);
                            if (base_i + k < 127)
                                lfn_buf[base_i + k] = (ch == 0u || ch == 0xffffu) ? '\0' : (char)(ch & 0x7fu);
                        }
                    }
                    continue;
                }
                if (de[11] & 0x08u) { lfn_valid = 0; continue; } /* volume label */
                int is_dir = (de[11] & 0x10u) ? 1 : 0;
                if (is_dir != want_dir) { lfn_valid = 0; continue; }
                int match = fat32_match_83(de, name);
                if (!match && lfn_valid)
                    match = cstr_eq_ci(lfn_buf, name);
                lfn_valid = 0;
                if (match) {
                    *out_first_cl = ((uint32_t)rd_le16(de + 20) << 16) | (uint32_t)rd_le16(de + 26);
                    if (out_file_sz) *out_file_sz = rd_le32(de + 28);
                    return 0;
                }
            }
        }
        uint32_t fsec = cur_cl >> 10;
        if (fsec != *cached_fat_sec) {
            if (ftl_read_4k(c, ftl_part_base + fat_lba4k + fsec, fat_buf) != 0) return -7;
            *cached_fat_sec = fsec;
        }
        cur_cl = rd_le32(fat_buf + (cur_cl & 1023u) * 4u) & 0x0fffffffu;
    }
    return -8;
}

static int fat32_find_file(const struct l2v_ctx *c,
                           const char *subdir,
                           const char *filename,
                           uint32_t *out_ftl_part_base,
                           uint64_t *out_file_size,
                           struct hfs_fext *out_fexts,
                           uint32_t max_fexts,
                           uint32_t *out_nfexts)
{
    uint8_t *sec = (uint8_t *)(uintptr_t)TAKEOVER_SEC_BUF;
    uint8_t *fat_buf = (uint8_t *)(uintptr_t)TAKEOVER_NODE_BUF;
    uint32_t part_lba_off = 0u;

    if (ftl_read_4k(c, FTL_DISK_LBA0, sec) != 0)
        return -1;
    /* Prefer a valid MBR FAT32 partition entry first: Windows-formatted iPods
     * often keep a template "MSDOS5.0"/"FAT32" header (with fsz=0, root_cl=0)
     * in LBA 0 alongside a real MBR partition table at offset 446! */
    int found_part = 0;
    if (sec[510] == 0x55u && sec[511] == 0xAAu) {
        for (int i = 0; i < 4; i++) {
            const uint8_t *pe = sec + 446 + i * 16;
            uint8_t ptype = pe[4];
            uint32_t pstart = rd_le32(pe + 8);
            uint32_t pcnt   = rd_le32(pe + 12);
            if ((ptype == 0x0Bu || ptype == 0x0Cu || ptype == 0x0Eu) &&
                pstart > 0u && pcnt > 0u) {
                part_lba_off = pstart;
                found_part = 1;
                break;
            }
        }
    }
    if (!found_part) {
        uint32_t fsz0  = rd_le32(sec + 36);
        uint32_t root0 = rd_le32(sec + 44);
        int valid_bpb0 = (sec[510] == 0x55u && sec[511] == 0xAAu &&
                          sec[82] == 'F' && sec[83] == 'A' && sec[84] == 'T' &&
                          sec[85] == '3' && sec[86] == '2' &&
                          fsz0 != 0u && root0 >= 2u);
        if (!valid_bpb0)
            return -2;
    }

    uint32_t ftl_part_base = FTL_DISK_LBA0 + part_lba_off;
    *out_ftl_part_base = ftl_part_base;

    if (ftl_read_4k(c, ftl_part_base, sec) != 0)
        return -2;
    uint16_t bps = rd_le16(sec + 11);
    uint8_t  spc = sec[13];
    uint16_t rsvd = rd_le16(sec + 14);
    uint8_t  nfats = sec[16];
    uint32_t fsz = rd_le32(sec + 36);
    uint32_t root_cl = rd_le32(sec + 44);
    if (bps == 0u || spc == 0u || fsz == 0u || root_cl < 2u)
        return -3;
    uint32_t cl_bytes = (uint32_t)bps * (uint32_t)spc;
    if (cl_bytes < 4096u || (cl_bytes & 4095u) != 0u)
        return -4;
    uint32_t lba4k_per_cl = cl_bytes / 4096u;
    uint32_t fat_start_bytes = (uint32_t)rsvd * (uint32_t)bps;
    uint32_t data_start_bytes = fat_start_bytes + (uint32_t)nfats * fsz * (uint32_t)bps;
    if ((fat_start_bytes & 4095u) != 0u || (data_start_bytes & 4095u) != 0u)
        return -5;
    uint32_t fat_lba4k = fat_start_bytes / 4096u;
    uint32_t data_lba4k = data_start_bytes / 4096u;

    uint32_t cached_fat_sec = 0xffffffffu;
    uint32_t dir_cl = root_cl;
    if (subdir && subdir[0]) {
        uint32_t sub_cl = 0u;
        int drc = fat32_dir_lookup(c, ftl_part_base, fat_lba4k, data_lba4k, lba4k_per_cl,
                                   root_cl, subdir, 1, &cached_fat_sec, &sub_cl, NULL);
        if (drc != 0 || sub_cl < 2u)
            return drc ? drc : -8;
        dir_cl = sub_cl;
    }

    uint32_t first_cl = 0u, file_sz = 0u;
    int frc = fat32_dir_lookup(c, ftl_part_base, fat_lba4k, data_lba4k, lba4k_per_cl,
                               dir_cl, filename, 0, &cached_fat_sec, &first_cl, &file_sz);
    if (frc != 0 || first_cl < 2u || file_sz == 0u)
        return frc ? frc : -8;

    uint32_t nf = 0u, cur_img_4k = 0u;
    uint32_t total_4k = (file_sz >> 12) + ((file_sz & 4095u) ? 1u : 0u);
    uint32_t cur_cl = first_cl;
    while (cur_img_4k < total_4k && cur_cl >= 2u && cur_cl < 0x0ffffff8u) {
        uint32_t p_lba = data_lba4k + (cur_cl - 2u) * lba4k_per_cl;
        uint32_t cnt4k = lba4k_per_cl;
        if (cur_img_4k + cnt4k > total_4k) cnt4k = total_4k - cur_img_4k;
        if (nf > 0u &&
            out_fexts[nf - 1u].img_lba4k + out_fexts[nf - 1u].count4k == cur_img_4k &&
            out_fexts[nf - 1u].part_lba4k + out_fexts[nf - 1u].count4k == p_lba) {
            out_fexts[nf - 1u].count4k += cnt4k;
        } else if (nf < max_fexts) {
            out_fexts[nf].img_lba4k = cur_img_4k;
            out_fexts[nf].count4k   = cnt4k;
            out_fexts[nf].part_lba4k = p_lba;
            nf++;
        } else {
            return -9;
        }
        cur_img_4k += cnt4k;
        uint32_t fsec = cur_cl >> 10;
        if (fsec != cached_fat_sec) {
            if (ftl_read_4k(c, ftl_part_base + fat_lba4k + fsec, fat_buf) != 0) return -10;
            cached_fat_sec = fsec;
        }
        cur_cl = rd_le32(fat_buf + (cur_cl & 1023u) * 4u) & 0x0fffffffu;
    }

    *out_file_size = (uint64_t)file_sz;
    *out_nfexts    = nf;
    return 0;
}

/* Unified file resolver: supports BOTH HFS+ and FAT32, in /iOS/ or root / */
static int fs_find_file(const struct l2v_ctx *c,
                        const char *subdir,
                        const char *filename,
                        uint32_t *out_ftl_part_base,
                        uint64_t *out_file_size,
                        struct hfs_fext *out_fexts,
                        uint32_t max_fexts,
                        uint32_t *out_nfexts)
{
    int hrc = hfs_find_file(c, subdir, filename, out_ftl_part_base, out_file_size,
                            out_fexts, max_fexts, out_nfexts);
    if (hrc == 0)
        return 0;
    int frc = fat32_find_file(c, subdir, filename, out_ftl_part_base, out_file_size,
                              out_fexts, max_fexts, out_nfexts);
    s_diag_hfs_rc = (((uint32_t)(-hrc) & 0xffffu) << 16) | ((uint32_t)(-frc) & 0xffffu);
    return frc;
}

/* Append translated VPN extents with an img_lba4k base offset (for multi-part >4 GiB images!) */
static int translate_fexts_append(const struct l2v_ctx *c, uint32_t ftl_part_base,
                                  uint32_t img_lba_base,
                                  const struct hfs_fext *fexts, uint32_t nfexts,
                                  struct n31_nand_extent *exts, uint32_t max_exts,
                                  uint32_t *io_nexts)
{
    uint32_t nexts = *io_nexts;
    for (uint32_t fi = 0; fi < nfexts; fi++) {
        uint32_t cur_img = img_lba_base + fexts[fi].img_lba4k;
        uint32_t cur_ftl = ftl_part_base + fexts[fi].part_lba4k;
        uint32_t rem     = fexts[fi].count4k;
        while (rem > 0u) {
            uint32_t vpn = 0, run = 0;
            if (l2v_lookup(c, cur_ftl, &vpn, &run) != 0)
                return -1;
            uint32_t take = (rem < run) ? rem : run;
            if (nexts > 0u) {
                struct n31_nand_extent *p = &exts[nexts - 1u];
                int contig_mapped = (p->vpn_start < c->unmap_lo && vpn < c->unmap_lo &&
                                     p->vpn_start + p->count4k == vpn);
                int contig_unmap  = (p->vpn_start >= c->unmap_lo && vpn >= c->unmap_lo);
                if (p->img_lba4k + p->count4k == cur_img &&
                    p->ftl_lba0  + p->count4k == cur_ftl &&
                    (contig_mapped || contig_unmap)) {
                    p->count4k += take;
                    cur_img += take;
                    cur_ftl += take;
                    rem -= take;
                    continue;
                }
            }
            if (nexts >= max_exts)
                return -2;
            exts[nexts].img_lba4k = cur_img;
            exts[nexts].count4k   = take;
            exts[nexts].vpn_start = vpn;
            exts[nexts].ftl_lba0  = cur_ftl;
            nexts++;
            cur_img += take;
            cur_ftl += take;
            rem -= take;
        }
    }
    *io_nexts = nexts;
    return 0;
}

/* ---- Build live manifest directly at 0x0be80000 (supports single file & >4 GiB split parts!) ---- */
static int build_live_manifest(const struct l2v_ctx *c, const char *subdir,
                               const char *img_name, uint32_t want_rw,
                               const uint8_t **out_manifest_bm)
{
    struct hfs_fext *fexts = (struct hfs_fext *)(uintptr_t)TAKEOVER_FEXT_BUF;
    uint32_t ftl_part_base = 0, nfexts = 0;
    uint64_t part0_size = 0;

    if (fs_find_file(c, subdir, img_name, &ftl_part_base, &part0_size, fexts, 1360u, &nfexts) != 0)
        return -1;
    if (nfexts == 0u || part0_size < 100u * 1024u * 1024u || (part0_size & 4095u) != 0u)
        return -2;

    uint32_t test_ftl_lba = ftl_part_base + fexts[0].part_lba4k;
    uint32_t test_vpn = 0, test_run = 0;
    if (l2v_lookup(c, test_ftl_lba, &test_vpn, &test_run) != 0 || test_vpn >= c->unmap_lo)
        return -3;

    /* Emit legacy v1 manifest when geometry matches the original 1088-block 4-bank 16 KiB PPN 1.5
     * layout (preserving compatibility with existing kernels); emit v2 for all other geometries. */
    int use_v1 = (c->die_blocks <= 1088u &&
                  c->num_ces == 2u &&
                  c->dies_per_ce == 2u &&
                  c->num_banks == 4u &&
                  c->bm_stride == 1u &&
                  c->sects_per_page == 4u &&
                  c->page_bits == 8u &&
                  c->block_bits == 11u &&
                  c->row_addr_bytes == 4u &&
                  c->full_addr_bytes == 8u &&
                  c->ce_map[0] == 0u &&
                  c->ce_map[1] == 1u);

    uint32_t bm_raw_bytes = c->die_blocks * c->bm_stride;
    uint32_t bm_len = use_v1 ? 1088u : ((bm_raw_bytes + 3u) & ~3u);
    uint32_t hdr_and_bm = use_v1 ? (uint32_t)sizeof(struct n31_nand_manifest_hdr)
                                 : ((uint32_t)sizeof(struct n31_nand_manifest_v2_hdr) + bm_len);
    if (hdr_and_bm + 4096u >= MANIFEST_MAX_BYTES)
        return -4;

    uint8_t *bm_dst = use_v1
        ? ((struct n31_nand_manifest_hdr *)(uintptr_t)MANIFEST_PHYS)->good_bank_bm
        : (uint8_t *)(uintptr_t)(MANIFEST_PHYS + sizeof(struct n31_nand_manifest_v2_hdr));
    struct n31_nand_extent *exts = (struct n31_nand_extent *)(uintptr_t)(MANIFEST_PHYS + hdr_and_bm);
    uint32_t max_exts = (MANIFEST_MAX_BYTES - hdr_and_bm - 4096u) / sizeof(*exts);
    uint32_t nexts = 0u;

    if (translate_fexts_append(c, ftl_part_base, 0u, fexts, nfexts, exts, max_exts, &nexts) != 0)
        return -4;

    /* Check for >4 GiB split continuation parts: "<img_name>.1", ".2", ... (FAT32 support!) */
    uint64_t total_size = part0_size;
    for (uint32_t part = 1u; part <= 7u; part++) {
        char pname[64];
        int pk = 0;
        append_str(pname, &pk, sizeof(pname), img_name);
        append_str(pname, &pk, sizeof(pname), ".");
        append_u32(pname, &pk, sizeof(pname), part);
        uint32_t p_base = 0, p_nf = 0;
        uint64_t p_sz = 0;
        if (fs_find_file(c, subdir, pname, &p_base, &p_sz, fexts, 1360u, &p_nf) != 0)
            break;
        if (p_nf == 0u || p_sz == 0u || (p_sz & 4095u) != 0u)
            return -5;
        uint32_t lba_base = (uint32_t)(total_size / 4096ull);
        if (translate_fexts_append(c, p_base, lba_base, fexts, p_nf, exts, max_exts, &nexts) != 0)
            return -6;
        total_size += p_sz;
    }

    zero_mem(bm_dst, bm_len);
    copy_mem(bm_dst, c->bitmap, bm_raw_bytes);

    /* Optional trailing N31W write pool from live RetailOS sFTL */
    uint32_t flags = 1u;
    if (want_rw) {
        uint16_t num_sublk = *(const uint16_t *)(uintptr_t)RETAIL_NUM_SUBLK;
        uint32_t rep_lba   = *(const uint32_t *)(uintptr_t)RETAIL_REP_LBA;
        uint64_t write_seq = *(const uint64_t *)(uintptr_t)RETAIL_WRITE_SEQ;
        uint32_t sb_ptr    = *(const uint32_t *)(uintptr_t)RETAIL_SB_TABLE_PTR;

        if (num_sublk >= 0x40u && num_sublk <= c->die_blocks &&
            rep_lba >= 0x00040000u && rep_lba <= 0x04000000u &&
            write_seq > 0u &&
            sb_ptr >= 0x08000000u && sb_ptr < 0x0c000000u) {
            uint32_t stream_sbs[6];
            for (unsigned si = 0; si < 3u; si++) {
                stream_sbs[si * 2u]      = *(const uint32_t *)(uintptr_t)(RETAIL_STREAM_BASE + si * 0x40u + 0x14u);
                stream_sbs[si * 2u + 1u] = *(const uint32_t *)(uintptr_t)(RETAIL_STREAM_BASE + si * 0x40u + 0x18u);
            }

            struct { uint16_t sb; uint16_t erases; uint8_t needs_erase; } cands[256];
            uint32_t ncands = 0u;
            const uint8_t *sb_raw = (const uint8_t *)(uintptr_t)sb_ptr;
            for (uint16_t sb = 4u; sb < num_sublk && ncands < 256u; sb++) {
                const uint8_t *e = sb_raw + (uint32_t)sb * 12u;
                uint8_t stype = e[0];
                uint16_t live_cnt = rd_le16(e + 2u);
                uint16_t erases   = rd_le16(e + 4u);
                int in_stream = 0;
                for (unsigned si = 0; si < 6u; si++) {
                    if (sb == stream_sbs[si]) { in_stream = 1; break; }
                }
                if ((stype == 1u || stype == 2u || stype == 9u) &&
                    live_cnt == 0u && !in_stream &&
                    bm_is_all_good(c->bitmap, sb, c->bm_stride, c->num_banks)) {
                    cands[ncands].sb = sb;
                    cands[ncands].erases = erases;
                    cands[ncands].needs_erase = 1u; /* Always erase before first write */
                    ncands++;
                }
            }
            for (uint32_t i = 1u; i < ncands; i++) {
                typeof(cands[0]) tmp = cands[i];
                uint32_t j = i;
                while (j > 0u) {
                    int gt = (cands[j - 1u].needs_erase > tmp.needs_erase) ||
                             (cands[j - 1u].needs_erase == tmp.needs_erase &&
                              (cands[j - 1u].erases > tmp.erases ||
                               (cands[j - 1u].erases == tmp.erases && cands[j - 1u].sb > tmp.sb)));
                    if (!gt) break;
                    cands[j] = cands[j - 1u];
                    j--;
                }
                cands[j] = tmp;
            }

            uint32_t ngrant = (ncands > RETAIL_RESERVE_SB) ? (ncands - RETAIL_RESERVE_SB) : 0u;
            if (ngrant > WPOOL_MAX_SB) ngrant = WPOOL_MAX_SB;

            uint8_t full_bm_tag = (c->num_banks < 8u) ? (uint8_t)((1u << c->num_banks) - 1u) : 0xffu;
            uint64_t start_seq = (write_seq + 0x10000ull) & 0xffffffffffffull;
            struct n31_nand_wpool_hdr *wh = (struct n31_nand_wpool_hdr *)(void *)(exts + nexts);
            struct n31_nand_free_sb *wsb = (struct n31_nand_free_sb *)(void *)(wh + 1);
            for (uint32_t i = 0; i < ngrant; i++) {
                wsb[i].sb          = cands[i].sb;
                wsb[i].needs_erase = cands[i].needs_erase;
                wsb[i].good_bm     = full_bm_tag;
            }
            wh->magic        = N31W_MAGIC;
            wh->version      = N31W_VER;
            wh->start_seq_lo = (uint32_t)(start_seq & 0xffffffffu);
            wh->start_seq_hi = (uint32_t)((start_seq >> 32) & 0xffffffffu);
            wh->reported_lba = rep_lba;
            wh->num_free_sbs = ngrant;
            wh->reserved     = 0u;
            uint32_t wc = 0xffffffffu;
            wc = crc32_update(wc, (const uint8_t *)&wh->start_seq_lo, 16u);
            wc = crc32_update(wc, (const uint8_t *)wsb, ngrant * sizeof(*wsb));
            wh->crc32 = ~wc;
            flags |= 2u;
        }
    }

    uint32_t mc = 0xffffffffu;
    mc = crc32_update(mc, bm_dst, bm_len);
    mc = crc32_update(mc, (const uint8_t *)exts, nexts * sizeof(*exts));

    if (use_v1) {
        struct n31_nand_manifest_hdr *hdr = (struct n31_nand_manifest_hdr *)(uintptr_t)MANIFEST_PHYS;
        hdr->magic            = N31N_MAGIC;
        hdr->version          = N31N_VER;
        hdr->total_sectors512 = (uint32_t)(total_size / 512ull);
        hdr->num_extents      = nexts;
        hdr->vblk_pages       = c->vblk_pages;
        hdr->sects_per_page   = c->sects_per_page;
        hdr->die_blocks       = c->die_blocks;
        hdr->unmapped_vpn     = c->unmap_lo;
        hdr->crc32            = ~mc;
        hdr->test_vpn         = test_vpn;
        hdr->test_ftl_lba     = test_ftl_lba;
        hdr->flags            = flags;
    } else {
        struct n31_nand_manifest_v2_hdr *hdr = (struct n31_nand_manifest_v2_hdr *)(uintptr_t)MANIFEST_PHYS;
        hdr->magic            = N31N_MAGIC;
        hdr->version          = N31N_VER_V2;
        hdr->total_sectors512 = (uint32_t)(total_size / 512ull);
        hdr->num_extents      = nexts;
        hdr->vblk_pages       = c->vblk_pages;
        hdr->sects_per_page   = c->sects_per_page;
        hdr->die_blocks       = c->die_blocks;
        hdr->unmapped_vpn     = c->unmap_lo;
        hdr->crc32            = ~mc;
        hdr->test_vpn         = test_vpn;
        hdr->test_ftl_lba     = test_ftl_lba;
        hdr->flags            = flags;
        hdr->bitmap_bytes     = bm_len;
        hdr->pages_per_block  = (uint16_t)c->pages_per_block;
        hdr->num_ces          = (uint8_t)c->num_ces;
        hdr->dies_per_ce      = (uint8_t)c->dies_per_ce;
        hdr->num_banks        = (uint8_t)c->num_banks;
        hdr->bm_stride        = (uint8_t)c->bm_stride;
        hdr->page_bits        = (uint8_t)c->page_bits;
        hdr->block_bits       = (uint8_t)c->block_bits;
        hdr->die_bits         = (uint8_t)c->die_bits;
        hdr->row_addr_bytes   = (uint8_t)c->row_addr_bytes;
        hdr->full_addr_bytes  = (uint8_t)c->full_addr_bytes;
        hdr->reserved0        = 0u;
        for (unsigned i = 0; i < 4u; i++)
            hdr->ce_map[i]    = c->ce_map[i];
        hdr->proto_ver        = c->proto_ver;
        hdr->reserved1[0]     = 0u;
        hdr->reserved1[1]     = 0u;
    }
    if (out_manifest_bm)
        *out_manifest_bm = bm_dst;
    return 0;
}

static void patch_xbot_bundle(uint8_t *buf, uint32_t bsize, uint32_t os_ver,
                              uint32_t want_rw, uint32_t want_native,
                              uint32_t logo_mode, uint32_t light_bezel,
                              uint32_t cpu_mhz)
{
    struct xbot_hdr *xh = (struct xbot_hdr *)(void *)(buf + 0x400u);
    struct xbot_region *regs = (struct xbot_region *)(void *)(buf + 0x400u + sizeof(*xh));
    uint32_t n = xh->num_regions;
    if (n > 32u) return;

    uint32_t ios4_flag = (os_ver == 1u || os_ver == 2u || os_ver == 3u ||
                          os_ver == 4u || os_ver == 435u) ? 1u : 0u;
    uint32_t need_fips = (os_ver == 6u || os_ver == 7u || os_ver == 8u ||
                          os_ver == 9u || os_ver == 10u) ? 1u : 0u;
    uint32_t need_565  = (os_ver == 2u || os_ver == 3u || os_ver == 4u ||
                          os_ver == 435u || os_ver == 5u || os_ver == 6u ||
                          os_ver == 7u) ? 1u : 0u;

    for (uint32_t i = 0; i < n; i++) {
        if (regs[i].dst_pa == xh->bootargs_pa &&
            regs[i].src_off + 312u <= bsize && regs[i].copy_len >= 312u) {
            char *cmd = (char *)(buf + regs[i].src_off + 56u);
            zero_mem(cmd, 256u);
            int k = 0;
            append_str(cmd, &k, 255, "rd=disk0 serial=3 debug=0x144 ios4=");
            append_u32(cmd, &k, 255, ios4_flag);
            append_str(cmd, &k, 255, " ios_ver=");
            append_u32(cmd, &k, 255, os_ver);
            if (need_fips)
                append_str(cmd, &k, 255, " fips_mode=0");
            if (want_native)
                append_str(cmd, &k, 255, " n31_native=1");
            if (need_565)
                append_str(cmd, &k, 255, " n31_primary_565=1");
            append_str(cmd, &k, 255, want_rw ? " n31_nand_rw=1" : " n31_nand_rw=0");
            if (cpu_mhz == 532u)
                append_str(cmd, &k, 255, " n31_cpu_mhz=532");
            else if (cpu_mhz == 684u)
                append_str(cmd, &k, 255, " n31_cpu_mhz=684");
            if (logo_mode == LOGO_MODE_VERBOSE) {
                append_str(cmd, &k, 255, " n31_verbose=1");
            } else if (logo_mode == LOGO_MODE_KEEP) {
                append_str(cmd, &k, 255, " n31_bootlogo=keep");
            } else if (light_bezel) {
                append_str(cmd, &k, 255, " n31_bootlogo_light=1");
            }
        }
        if (regs[i].dst_pa == MANIFEST_PHYS) {
            regs[i].copy_len = 0u;
            regs[i].zero_len = 0u;
        }
    }
}

/* ---- Cache/MMU teardown helpers ---- */
__attribute__((noinline))
static void cl_flush_range(uint32_t addr, uint32_t size)
{
    register uint32_t sel __asm__("r12") = 7;
    register uint32_t a   __asm__("r0")  = addr;
    register uint32_t s   __asm__("r1")  = size;
    __asm__ volatile("svc #70" : "+r"(sel), "+r"(a), "+r"(s) :: "r2", "r3", "cc", "memory");
}

static void cl_dcache_flush_all(void)
{
    uint32_t clidr;
    __asm__ volatile("mrc p15, 1, %0, c0, c0, 1" : "=r"(clidr));
    uint32_t loc = (clidr >> 21) & 7u;
    for (uint32_t lvl = 0; lvl < loc; lvl++) {
        uint32_t type = (clidr >> (lvl * 3u)) & 7u;
        if (type != 2u && type != 3u && type != 4u) continue;
        uint32_t sel = lvl << 1;
        __asm__ volatile("mcr p15, 2, %0, c0, c0, 0" :: "r"(sel));
        uint32_t ccsidr;
        __asm__ volatile("mrc p15, 1, %0, c0, c0, 0" : "=r"(ccsidr));
        uint32_t lsz   = (ccsidr & 7u) + 4u;
        uint32_t nsets = ((ccsidr >> 13) & 0x7fffu) + 1u;
        uint32_t nways = ((ccsidr >> 3) & 0x3ffu) + 1u;
        uint32_t wsh = 0, v = nways - 1u;
        while (v) { wsh++; v >>= 1; }
        wsh = 32u - wsh;
        for (uint32_t s = 0; s < nsets; s++)
            for (uint32_t w = 0; w < nways; w++) {
                uint32_t sw = ((lvl & 7u) << 1) | (s << lsz) | (w << wsh);
                __asm__ volatile("mcr p15, 0, %0, c7, c14, 2" :: "r"(sw));
            }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void cl_cpacr_clear_d32(void)
{
    uint32_t cp;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cp));
    cp &= ~(3u << 30);
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 2" :: "r"(cp) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

__attribute__((always_inline))
static inline void cl_mmu_icache_off(void)
{
    uint32_t sctlr;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    sctlr &= ~(1u | (1u << 2) | (1u << 12));
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0" :: "r"(sctlr) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("mcr p15, 0, %0, c7, c5, 0" :: "r"(0) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c7, c5, 6" :: "r"(0) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

__attribute__((noinline))
static uint32_t cl_svc7_call(uint32_t magic)
{
    register uint32_t sel __asm__("r12") = 7;
    register uint32_t a   __asm__("r0")  = 0;
    register uint32_t m   __asm__("r1")  = magic;
    __asm__ volatile("svc #70" : "+r"(sel), "+r"(a), "+r"(m) :: "r2", "r3", "cc", "memory");
    return a;
}

struct takeover_args {
    uint32_t want_rw;
    uint32_t want_native;
    uint32_t want_cpu_mhz;
    uint32_t logo_mode;
    uint32_t light_bezel;
    int32_t  devcolor;
    uint32_t img_in_ios_dir;
    uint32_t kern_in_ios_dir;
    char     img_name[48];
    char     kern_name[48];
};

__attribute__((noinline, noreturn))
static void takeover_stage2(const struct takeover_args *ta)
{
    /* Mask all VIC IRQs, abort any active DMA1/DMA2 channels, and detach USB cleanly */
    *mmio32(PHYS_VIC0 + 0x14u) = 0xffffffffu;
    *mmio32(PHYS_VIC1 + 0x14u) = 0xffffffffu;
    for (uint32_t ch = 0; ch < 8u; ch++) {
        *mmio32(0x38200110u + ch * 0x20u) = 0u; /* DMA1 channel disable */
        *mmio32(0x38700110u + ch * 0x20u) = 0u; /* DMA2 channel disable */
    }
    *mmio32(0x38200008u) = 0xffu; /* DMA1 IRQ ack */
    *mmio32(0x38700008u) = 0xffu; /* DMA2 IRQ ack */
    *mmio32(PHYS_DWC2 + 0x804u) |= 2u; /* soft-disconnect USB device */
    __asm__ volatile("dsb sy" ::: "memory");

    uint32_t os_ver = parse_ios_ver(ta->img_name);
    stage_mark(ta->logo_mode, 1u, 0x38bdf8u, os_ver, ta->devcolor, ta->light_bezel);

    nblog_init();
    nblog_puts("S1 ");
    nblog_kv("self", (uint32_t)(uintptr_t)&takeover_stage2);
    nblog_kv("os", os_ver);
    nblog_kv("logo", ta->logo_mode);
    nblog_kv("fmc00", FMC(0x00u));
    nblog_puts("\n");
    nblog_commit_dram();

    s_dma_cached_ce  = 0xffffffffu;
    s_dma_cached_row = 0xffffffffu;
    s_fmc_read_mode  = 4u;
    s_diag_mode_sts  = 0u;
    s_diag_last_vpn  = 0u;
    s_diag_last_ce_row = 0u;

    /* Wake / probe PPN 1.5 FMC */
    CLK(0x4c) &= ~CLK_G4C_MASK;
    CLK(0x68) &= ~CLK_G68_MASK;
    CLK(0x1c) = (CLK(0x1c) & 0xffffu) | 0x10050000u;
    __asm__ volatile("dsb sy" ::: "memory");
    ndelay_us(100u);

    int did_recover = 0;
    if (fmc_latch() != FMC_CS_PROBE) {
        fmc_recover();
        fmc_nand_pins();
        did_recover = 1;
    }
    uint32_t init_rc = fmc_ctl_init();
    s_diag_mode_sts = (init_rc & 0xffu);
    FMC(0x38) = 7u;
    __asm__ volatile("dsb sy" ::: "memory");

    /* Determine active CE count & physical CE IDs from live VFL context before probing */
    const uint32_t *vfl_pre = (const uint32_t *)(uintptr_t)RETAIL_VFL_CTX;
    const uint16_t *ce_pre  = (const uint16_t *)(uintptr_t)(RETAIL_VFL_CTX + 0xf8u);
    uint32_t exp_ces = vfl_pre[0xb4 / 4];
    if (exp_ces == 0u || exp_ces > 2u)
        exp_ces = 2u;
    unsigned phy_ce[2] = { 0u, 1u };
    for (unsigned i = 0; i < exp_ces; i++)
        phy_ce[i] = (ce_pre[i] < 8u) ? (unsigned)ce_pre[i] : i;

    s_proto_ver = 0u;
    int p0 = fmc_probe_ce(phy_ce[0]);
    int p1 = (exp_ces >= 2u) ? fmc_probe_ce(phy_ce[1]) : 0;
    if ((p0 != 0 || p1 != 0) && !did_recover) {
        fmc_recover();
        fmc_nand_pins();
        init_rc = fmc_ctl_init();
        s_diag_mode_sts = (init_rc & 0xffu) | 0x80u;
        FMC(0x38) = 7u;
        __asm__ volatile("dsb sy" ::: "memory");
        p0 = fmc_probe_ce(phy_ce[0]);
        p1 = (exp_ces >= 2u) ? fmc_probe_ce(phy_ce[1]) : 0;
    }
    nblog_puts("S2 ");
    nblog_kv("rec", (uint32_t)did_recover);
    nblog_kv("init", init_rc);
    nblog_kv("ces", exp_ces);
    nblog_kv("ver", s_proto_ver);
    nblog_kv("p0", (uint32_t)p0);
    nblog_kv("p1", (uint32_t)p1);
    nblog_puts("\n");
    nblog_commit_dram();
    if (p0 != 0 || p1 != 0)
        takeover_fail_diag(0xff2020u,
                           (exp_ces << 16) | ((uint32_t)(p0 & 0xff) << 8) | (uint32_t)(p1 & 0xff),
                           s_probe_info[phy_ce[0] & 7u],
                           s_probe_info[phy_ce[1] & 7u],
                           FMC(0x48)); /* Red: PPN probe fail */
    stage_mark(ta->logo_mode, 2u, 0x06b6d4u, os_ver, ta->devcolor, ta->light_bezel);

    struct l2v_ctx l2v;
    if (l2v_init(&l2v) != 0) {
        nblog_puts("S3FAIL ");
        nblog_kv("blks", l2v.die_blocks);
        nblog_kv("bnks", l2v.num_banks);
        nblog_kv("spp", l2v.sects_per_page);
        nblog_kv("vpg", l2v.vblk_pages);
        nblog_puts("\n");
        takeover_fail_diag(0xff8800u,
                           (l2v.die_blocks << 16) | ((l2v.num_banks & 0xffu) << 8) | (l2v.sects_per_page & 0xffu),
                           ((l2v.num_ces & 0xffu) << 24) | ((l2v.dies_per_ce & 0xffu) << 16) |
                           ((l2v.page_bits & 0xffu) << 8) | (l2v.block_bits & 0xffu),
                           l2v.vblk_pages,
                           l2v.num_trees); /* Orange: L2V/VFL geometry invalid */
    }
    nblog_puts("S3 L2V OK ");
    nblog_kv("blks", l2v.die_blocks);
    nblog_kv("bnks", l2v.num_banks);
    nblog_kv("spp", l2v.sects_per_page);
    nblog_kv("bits", (l2v.page_bits << 16) | (l2v.block_bits << 8) | l2v.die_bits);
    nblog_puts("\n");
    nblog_commit_dram();
    stage_mark(ta->logo_mode, 3u, 0x14b8a6u, os_ver, ta->devcolor, ta->light_bezel);

    /* 1. Build live manifest for rootfs image at 0x0be80000 */
    s_diag_hfs_rc = 0u;
    s_diag_dma_step = 0u;
    s_diag_dma_st = 0u;
    const uint8_t *manifest_bm = NULL;
    const char *img_sub = ta->img_in_ios_dir ? "iOS" : NULL;
    int mrc = build_live_manifest(&l2v, img_sub, ta->img_name, ta->want_rw, &manifest_bm);
    if (mrc != 0) {
        /* Fallback to the other location (/ vs /iOS) */
        mrc = build_live_manifest(&l2v, img_sub ? NULL : "iOS", ta->img_name, ta->want_rw, &manifest_bm);
    }
    if (mrc != 0) {
        nblog_puts("S4FAIL ");
        nblog_kv("mrc", (uint32_t)mrc);
        nblog_kv("hrc", s_diag_hfs_rc);
        nblog_kv("msts", s_diag_mode_sts);
        nblog_kv("vpn", s_diag_last_vpn);
        nblog_kv("cerow", s_diag_last_ce_row);
        nblog_puts("\n");
        takeover_fail_diag(0xffdd00u,
                           ((uint32_t)(-mrc) << 24) | (s_diag_hfs_rc & 0xffffffu),
                           s_diag_mode_sts,
                           s_diag_last_vpn,
                           s_diag_last_ce_row);
    }
    nblog_puts("S4 MANIFEST OK\n");
    nblog_commit_dram();
    stage_mark(ta->logo_mode, 4u, 0x22c55eu, os_ver, ta->devcolor, ta->light_bezel);

    /* 2. Resolve kernel bundle VPN extents while L2V is still live */
    struct hfs_fext *kfexts = (struct hfs_fext *)(uintptr_t)TAKEOVER_FEXT_BUF;
    struct n31_nand_extent *kexts = (struct n31_nand_extent *)(uintptr_t)TAKEOVER_KEXT_BUF;
    uint32_t ftl_part_base = 0, nkf = 0, nke = 0;
    uint64_t ksize64 = 0;
    const char *ksub = ta->kern_in_ios_dir ? "iOS" : NULL;
    int krc = fs_find_file(&l2v, ksub, ta->kern_name, &ftl_part_base, &ksize64, kfexts, 1360u, &nkf);
    if (krc != 0)
        krc = fs_find_file(&l2v, ksub ? NULL : "iOS", ta->kern_name, &ftl_part_base, &ksize64, kfexts, 1360u, &nkf);
    if (krc != 0 || ksize64 < 0x10000u || ksize64 > 14u * 1024u * 1024u)
        takeover_fail(0xff00ffu); /* Magenta: kernel file lookup fail */
    if (translate_fexts_append(&l2v, ftl_part_base, 0u, kfexts, nkf, kexts, 2048u, &nke) != 0 || nke == 0u)
        takeover_fail(0xaa00ffu); /* Purple: kernel L2V translate fail */
    nblog_puts("S5 KEXTS ");
    nblog_kv("ksize", (uint32_t)ksize64);
    nblog_kv("nke", nke);
    nblog_puts("\n");
    nblog_commit_dram();
    stage_mark(ta->logo_mode, 5u, 0x84cc16u, os_ver, ta->devcolor, ta->light_bezel);

    /* 3. Pick a guaranteed-disjoint physical staging address for the XBOT bundle */
    uint32_t self_addr = (uint32_t)(uintptr_t)&takeover_stage2;
    uint32_t stage_pa  = (self_addr >= 0x09d00000u && self_addr < 0x0a900000u)
                         ? 0x0ae00000u : 0x09e00000u;
    uint32_t ksize = (uint32_t)ksize64;

    /* 4. Stream the XBOT bundle directly from PPN NAND into stage_pa */
    const uint8_t *bm = manifest_bm ? manifest_bm : l2v.bitmap;
    uint32_t unmap_lo = l2v.unmap_lo;

    uint32_t written = 0u;
    for (uint32_t ei = 0; ei < nke && written < ksize; ei++) {
        uint32_t base_vpn = kexts[ei].vpn_start;
        for (uint32_t j = 0; j < kexts[ei].count4k && written < ksize; j++) {
            uint32_t chunk = ksize - written;
            if (chunk > 4096u) chunk = 4096u;
            uint32_t vpn = (base_vpn < unmap_lo) ? (base_vpn + j) : unmap_lo;
            if (ppn_read_vpn_4k(&l2v, vpn, bm,
                                (uint8_t *)(uintptr_t)(stage_pa + written), chunk) != 0)
                takeover_fail(0x00ffffu); /* Cyan: PPN kernel stream read fail */
            written += chunk;
        }
    }
    fmc_quiesce();

    struct xbot_hdr *xh = (struct xbot_hdr *)(uintptr_t)(stage_pa + 0x400u);
    if (xh->magic != XBOT_MAGIC)
        takeover_fail(0x0088ffu); /* Blue: invalid XBOT magic */
    nblog_puts("S6 XBOT OK\n");
    nblog_commit_dram();
    stage_mark(ta->logo_mode, 6u, 0xfacc15u, os_ver, ta->devcolor, ta->light_bezel);

    patch_xbot_bundle((uint8_t *)(uintptr_t)stage_pa, ksize, os_ver,
                      ta->want_rw, ta->want_native, ta->logo_mode, ta->light_bezel,
                      ta->want_cpu_mhz);

    n31_uboot_preinit();
    nblog_puts("S7 JUMP ");
    nblog_kv("stage", stage_pa);
    nblog_kv("ksize", ksize);
    nblog_kv("os", os_ver);
    nblog_puts("\n");
    nblog_commit_dram();
    stage_mark(ta->logo_mode, 7u, 0xf8fafcu, os_ver, ta->devcolor, ta->light_bezel);

    ndelay_us(5000u);
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb sy" ::: "memory");
    ((void (*)(void))(uintptr_t)(stage_pa & ~1u))();
    __builtin_unreachable();
}

__attribute__((used, noinline, noreturn))
static void takeover_on_priv_stack(void)
{
    struct takeover_args ta;
    ta.want_rw         = s_want_rw;
    ta.want_native     = s_want_native;
    ta.want_cpu_mhz    = s_want_cpu_mhz;
    ta.logo_mode       = s_logo_mode;
    ta.light_bezel     = s_light_bezel;
    ta.devcolor        = s_devcolor;
    ta.img_in_ios_dir  = s_img_in_ios_dir;
    ta.kern_in_ios_dir = s_kern_in_ios_dir;
    for (unsigned i = 0; i < sizeof(ta.img_name); i++) {
        ta.img_name[i]  = s_img_name[i];
        ta.kern_name[i] = s_kernel_name[i];
    }

    cl_cpacr_clear_d32();
    cl_dcache_flush_all();
    cl_mmu_icache_off();

    takeover_stage2(&ta);
}

__attribute__((naked, noreturn))
static void takeover(void)
{
    __asm__ volatile(
        "cpsid if\n\t"
        "ldr r0, =0x0be6fff0\n\t"
        "mov sp, r0\n\t"
        "b takeover_on_priv_stack\n\t"
        ".ltorg\n\t"
    );
}

static uint8_t s_wake_buf[4096] __attribute__((aligned(32)));

__attribute__((used, noinline))
static void execute_boot_svc(void)
{
    uint32_t orig = *(volatile uint32_t *)(uintptr_t)CL_SEL7_SLOT;
    for (unsigned i = 0; i < 11u; i++)
        s_svc_stub[i] = k_cld_stub[i];
    s_svc_stub[9]  = orig;
    s_svc_stub[10] = ((uint32_t)(uintptr_t)takeover) | 1u;

    cl_flush_range((uint32_t)(uintptr_t)s_svc_stub, sizeof(s_svc_stub));

    *(volatile uint32_t *)(uintptr_t)CL_SEL7_SLOT = (uint32_t)(uintptr_t)s_svc_stub;
    (void)cl_svc7_call(CL_CALL_MAGIC);
}

/* ---- User-mode UI, Settings, & Discovery (Table View / Drill-In) ---- */
#define MAX_OS_IMGS 16

typedef struct {
    char     filename[48]; /* e.g. "iOS 6.img" or legacy "ios6.img" */
    char     label[32];    /* e.g. "iOS 6" or "iOS 4.3.5" */
    uint32_t ver;          /* 1..10, 435 */
    uint32_t size_mb;      /* total MiB across part 0 + .1/.2 splits */
    uint8_t  in_ios_dir;   /* 1 = /iOS/, 0 = legacy / */
} ios_entry_t;

static ios_entry_t s_imgs[MAX_OS_IMGS];
static int         s_num_imgs;
static int         s_sel_idx;
static char        s_kern_path[64];
static uint32_t    s_kern_size;
static uint32_t    s_free_sbs;
static char        s_autoboot_img[48]; /* filename from /iOS/.autoboot, or "" */

/* Persistent settings (/iOS/settings.cfg) */
static uint8_t     s_pref_rw             = 1u; /* Default ON: persistent NAND writes */
static uint8_t     s_pref_native         = 1u;
static uint8_t     s_pref_verbose        = 0u; /* Default OFF: authentic Apple boot logo */
static uint8_t     s_pref_bypass_disable = 0u; /* Default OFF: bypass skips Auto-Boot once */
static uint16_t    s_pref_cpu_mhz        = 342u; /* Default stock 342 MHz; opt-in 532 / 684 */

static int         s_boot_stage;
static uint32_t    s_boot_logo_override;
static uint32_t    s_accent_rgb;
static uint32_t    s_accent_text_rgb;
static uint32_t    s_accent_btn_text_rgb;

static uint32_t accent_luma(uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 0xffu;
    uint32_t g = (rgb >> 8)  & 0xffu;
    uint32_t b =  rgb        & 0xffu;
    return (299u * r + 587u * g + 114u * b) / 1000u;
}

static uint32_t blend_rgb(uint32_t a, uint32_t b, uint32_t pct_b)
{
    uint32_t pct_a = 100u - pct_b;
    uint32_t r  = (((a >> 16) & 0xffu) * pct_a + ((b >> 16) & 0xffu) * pct_b) / 100u;
    uint32_t g  = (((a >> 8)  & 0xffu) * pct_a + ((b >> 8)  & 0xffu) * pct_b) / 100u;
    uint32_t bl = (( a        & 0xffu) * pct_a + ( b        & 0xffu) * pct_b) / 100u;
    return (r << 16) | (g << 8) | bl;
}

/* LVGL views */
static lv_obj_t *s_view_list;
static lv_obj_t *s_view_detail;
static lv_obj_t *s_view_settings;
static lv_obj_t *s_view_autoboot;
static lv_obj_t *s_view_oc;

static lv_obj_t *s_det_title;
static lv_obj_t *s_det_logo;
static lv_obj_t *s_det_name;
static lv_obj_t *s_det_meta;
static lv_obj_t *s_det_btn_lbl;
static lv_obj_t *s_det_auto_lbl;
static lv_obj_t *s_det_sw_auto;
static lv_obj_t *s_det_status;

static lv_obj_t *s_set_auto_val;
static lv_obj_t *s_set_oc_val;
static lv_obj_t *s_set_sw_verbose;
static lv_obj_t *s_set_sw_bypass;
static lv_obj_t *s_set_sw_rw;
static lv_obj_t *s_autoboot_scroll;
static lv_obj_t *s_oc_scroll;

static uint32_t count_live_free_sbs(void)
{
    uint16_t num_sublk = *(const volatile uint16_t *)(uintptr_t)RETAIL_NUM_SUBLK;
    uint32_t sb_ptr    = *(const volatile uint32_t *)(uintptr_t)RETAIL_SB_TABLE_PTR;
    uint32_t bm_ptr    = *(const volatile uint32_t *)(uintptr_t)RETAIL_VFL_BM_PTR;
    const volatile uint32_t *vfl = (const volatile uint32_t *)(uintptr_t)RETAIL_VFL_CTX;
    uint32_t num_banks  = vfl[0xbc / 4];
    uint32_t die_blocks = vfl[0xc0 / 4];
    uint32_t bm_stride  = (num_banks + 7u) / 8u;
    if (num_banks == 0u || num_banks > 128u ||
        die_blocks == 0u || die_blocks > N31_MAX_DIE_BLOCKS ||
        num_sublk < 0x40u || num_sublk > die_blocks ||
        sb_ptr < 0x08000000u || sb_ptr >= 0x0c000000u ||
        bm_ptr < 0x08000000u || bm_ptr >= 0x0c000000u)
        return 0u;
    const uint8_t *sb_raw = (const uint8_t *)(uintptr_t)sb_ptr;
    const uint8_t *bm     = (const uint8_t *)(uintptr_t)bm_ptr;
    uint32_t n = 0u;
    for (uint16_t sb = 4u; sb < num_sublk; sb++) {
        const uint8_t *e = sb_raw + (uint32_t)sb * 12u;
        uint8_t stype = e[0];
        uint16_t live_cnt = rd_le16(e + 2u);
        if ((stype == 1u || stype == 2u || stype == 9u) && live_cnt == 0u &&
            bm_is_all_good(bm, sb, bm_stride, num_banks))
            n++;
    }
    return n;
}

static uint32_t detect_light_bezel(int devcolor)
{
    /* Space Gray (0) and Space Gray 2015 (8) have black front bezels; all others white */
    if (devcolor < 0) return 0u;
    return (devcolor == 0 || devcolor == 8) ? 0u : 1u;
}

static void load_settings(void)
{
    s_pref_rw = 1u;
    s_pref_native = 1u;
    s_pref_verbose = 0u;
    s_pref_bypass_disable = 0u;
    s_pref_cpu_mhz = 342u;
    s_autoboot_img[0] = '\0';

    if (hb_fs_exists(SETTINGS_PATH)) {
        char buf[64];
        uint32_t n = hb_fs_read(SETTINGS_PATH, buf, sizeof(buf) - 1u);
        buf[n] = '\0';
        for (uint32_t i = 0; i + 2u < n; i++) {
            if (buf[i] == 'r' && buf[i + 1u] == '=')
                s_pref_rw = (buf[i + 2u] != '0') ? 1u : 0u;
            if (buf[i] == 'v' && buf[i + 1u] == '=')
                s_pref_verbose = (buf[i + 2u] != '0') ? 1u : 0u;
            if (buf[i] == 'b' && buf[i + 1u] == '=')
                s_pref_bypass_disable = (buf[i + 2u] != '0') ? 1u : 0u;
            if (buf[i] == 'c' && buf[i + 1u] == '=') {
                uint32_t v = 0u;
                for (uint32_t j = i + 2u; j < n && buf[j] >= '0' && buf[j] <= '9'; j++)
                    v = v * 10u + (uint32_t)(buf[j] - '0');
                if (v == 342u || v == 532u || v == 684u)
                    s_pref_cpu_mhz = (uint16_t)v;
            }
        }
    }
    if (hb_fs_exists(AUTOBOOT_PATH)) {
        uint32_t n = hb_fs_read(AUTOBOOT_PATH, s_autoboot_img, sizeof(s_autoboot_img) - 1u);
        while (n > 0u && (s_autoboot_img[n - 1u] == '\n' || s_autoboot_img[n - 1u] == '\r' || s_autoboot_img[n - 1u] == ' '))
            n--;
        s_autoboot_img[n] = '\0';
    }
}

static void save_settings(void)
{
    if (!hb_fs_exists(IOS_DIR))
        (void)hb_fs_mkdir(IOS_DIR);
    char buf[64];
    int k = 0;
    append_str(buf, &k, sizeof(buf), "r=");
    append_u32(buf, &k, sizeof(buf), s_pref_rw);
    append_str(buf, &k, sizeof(buf), "\nv=");
    append_u32(buf, &k, sizeof(buf), s_pref_verbose);
    append_str(buf, &k, sizeof(buf), "\nb=");
    append_u32(buf, &k, sizeof(buf), s_pref_bypass_disable);
    append_str(buf, &k, sizeof(buf), "\nc=");
    append_u32(buf, &k, sizeof(buf), s_pref_cpu_mhz);
    append_str(buf, &k, sizeof(buf), "\n");
    (void)hb_fs_write(SETTINGS_PATH, buf, (uint32_t)k);
}

static void set_autoboot_target(const char *img_filename)
{
    if (!img_filename || !img_filename[0]) {
        s_autoboot_img[0] = '\0';
        (void)hb_fs_remove(AUTOBOOT_PATH);
        return;
    }
    if (!hb_fs_exists(IOS_DIR))
        (void)hb_fs_mkdir(IOS_DIR);
    copy_cstr(s_autoboot_img, sizeof(s_autoboot_img), img_filename);
    char buf[64];
    int k = 0;
    append_str(buf, &k, sizeof(buf), img_filename);
    append_str(buf, &k, sizeof(buf), "\n");
    (void)hb_fs_write(AUTOBOOT_PATH, buf, (uint32_t)k);
}

static void make_os_label(uint32_t ver, char *out, int cap)
{
    int k = 0;
    append_str(out, &k, cap, (ver >= 1u && ver <= 3u) ? "iPhone OS " : "iOS ");
    if (ver == 435u) append_str(out, &k, cap, "4.3.5");
    else append_u32(out, &k, cap, ver);
}

static void build_full_path(char *dst, int cap, int in_ios_dir, const char *name)
{
    int k = 0;
    append_str(dst, &k, cap, in_ios_dir ? "/iOS/" : "/");
    append_str(dst, &k, cap, name);
}

static int ends_with_img(const char *fn)
{
    int n = 0;
    while (fn[n]) n++;
    if (n < 5) return 0;
    return fn[n - 4] == '.' &&
           (fn[n - 3] == 'i' || fn[n - 3] == 'I') &&
           (fn[n - 2] == 'm' || fn[n - 2] == 'M') &&
           (fn[n - 1] == 'g' || fn[n - 1] == 'G');
}

static void scan_dir_for_images(const char *dir, int in_ios_dir)
{
    hb_dir_t d;
    if (!hb_fs_dir_open(&d, dir, false))
        return;
    char fn[64];
    bool is_dir = false;
    while (hb_fs_dir_next(&d, fn, sizeof(fn), &is_dir) && s_num_imgs < MAX_OS_IMGS) {
        if (is_dir || fn[0] == '.') continue;
        if (!ends_with_img(fn)) continue;
        /* Must start with "iOS" / "ios" */
        if (!((fn[0] == 'i' || fn[0] == 'I') && (fn[1] == 'o' || fn[1] == 'O') && (fn[2] == 's' || fn[2] == 'S')))
            continue;
        uint32_t ver = parse_ios_ver(fn);
        /* Avoid duplicates if legacy root copy exists alongside /iOS/ copy */
        int dup = 0;
        for (int i = 0; i < s_num_imgs; i++) {
            if (cstr_eq_ci(s_imgs[i].filename, fn) || s_imgs[i].ver == ver) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;

        ios_entry_t *e = &s_imgs[s_num_imgs++];
        copy_cstr(e->filename, sizeof(e->filename), fn);
        e->ver = ver;
        e->in_ios_dir = (uint8_t)in_ios_dir;
        make_os_label(ver, e->label, sizeof(e->label));

        /* Compute total MiB across part 0 + any FAT32 .img.1 / .img.2 continuations */
        char fp[80];
        build_full_path(fp, sizeof(fp), in_ios_dir, fn);
        uint64_t total_b = hb_fs_size(fp);
        for (uint32_t part = 1u; part <= 7u; part++) {
            char pfp[88];
            int pk = 0;
            append_str(pfp, &pk, sizeof(pfp), fp);
            append_str(pfp, &pk, sizeof(pfp), ".");
            append_u32(pfp, &pk, sizeof(pfp), part);
            if (!hb_fs_exists(pfp)) break;
            total_b += hb_fs_size(pfp);
        }
        e->size_mb = (uint32_t)(total_b / (1024ull * 1024ull));
    }
    hb_fs_dir_close(&d);
}

static void scan_installed_os(void)
{
    s_num_imgs = 0;
    scan_dir_for_images(IOS_DIR, 1);
    scan_dir_for_images("/", 0); /* Backward compatibility for legacy root images */

    /* Sort ascending by semantic iOS version (1, 2, 3, 4, 4.3.5, 5, 6, 7, 8, 9, 10) */
    for (int i = 1; i < s_num_imgs; i++) {
        ios_entry_t tmp = s_imgs[i];
        int j = i;
        while (j > 0 && ver_sort_key(s_imgs[j - 1].ver) > ver_sort_key(tmp.ver)) {
            s_imgs[j] = s_imgs[j - 1];
            j--;
        }
        s_imgs[j] = tmp;
    }

    s_kern_path[0] = '\0';
    s_kern_size = 0u;
    s_kernel_name[0] = '\0';
    s_kern_in_ios_dir = 0u;
    if (hb_fs_exists("/iOS/xnu_ios.bin")) {
        copy_cstr(s_kern_path, sizeof(s_kern_path), "/iOS/xnu_ios.bin");
        copy_cstr(s_kernel_name, sizeof(s_kernel_name), "xnu_ios.bin");
        s_kern_size = hb_fs_size(s_kern_path);
        s_kern_in_ios_dir = 1u;
    } else if (hb_fs_exists("/xnu_ios.bin")) {
        copy_cstr(s_kern_path, sizeof(s_kern_path), "/xnu_ios.bin");
        copy_cstr(s_kernel_name, sizeof(s_kernel_name), "xnu_ios.bin");
        s_kern_size = hb_fs_size(s_kern_path);
        s_kern_in_ios_dir = 0u;
    }
    s_free_sbs = count_live_free_sbs();
}

static void format_size_str(uint32_t mb, char *out, int cap)
{
    int k = 0;
    if (mb >= 1024u) {
        uint32_t gb10 = (mb * 10u + 512u) / 1024u;
        append_u32(out, &k, cap, gb10 / 10u);
        append_str(out, &k, cap, ".");
        append_u32(out, &k, cap, gb10 % 10u);
        append_str(out, &k, cap, " GB");
    } else {
        append_u32(out, &k, cap, mb);
        append_str(out, &k, cap, " MB");
    }
}

static void launch_selected_os(int idx, uint32_t logo_mode, int devcolor)
{
    if (idx < 0 || idx >= s_num_imgs || !s_kern_path[0] || s_kern_size < 0x10000u)
        return;
    const ios_entry_t *e = &s_imgs[idx];
    uint32_t grant_sbs = (s_free_sbs > RETAIL_RESERVE_SB) ? (s_free_sbs - RETAIL_RESERVE_SB) : 0u;

    s_want_rw        = (s_pref_rw && grant_sbs > 0u) ? 1u : 0u;
    s_want_native    = s_pref_native ? 1u : 0u;
    s_want_cpu_mhz   = (s_pref_cpu_mhz == 532u || s_pref_cpu_mhz == 684u) ? (uint32_t)s_pref_cpu_mhz : 342u;
    s_logo_mode      = logo_mode;
    s_light_bezel    = detect_light_bezel(devcolor);
    s_devcolor       = (int32_t)devcolor;
    s_img_in_ios_dir = e->in_ios_dir;
    copy_cstr(s_img_name, sizeof(s_img_name), e->filename);

    /* Force RetailOS to wake NAND power rail, FMC controller, and both PPN 1.5 dies right before SVC */
    char img_full[80];
    build_full_path(img_full, sizeof(img_full), e->in_ios_dir, e->filename);
    (void)hb_fs_read(img_full, s_wake_buf, sizeof(s_wake_buf));
    (void)hb_fs_read(s_kern_path, s_wake_buf, sizeof(s_wake_buf));

    execute_boot_svc();
}

/* ---- LVGL UI Helpers ---- */
static void show_view(lv_obj_t *v)
{
    if (s_view_list)     lv_obj_add_flag(s_view_list, LV_OBJ_FLAG_HIDDEN);
    if (s_view_detail)   lv_obj_add_flag(s_view_detail, LV_OBJ_FLAG_HIDDEN);
    if (s_view_settings) lv_obj_add_flag(s_view_settings, LV_OBJ_FLAG_HIDDEN);
    if (s_view_autoboot) lv_obj_add_flag(s_view_autoboot, LV_OBJ_FLAG_HIDDEN);
    if (s_view_oc)       lv_obj_add_flag(s_view_oc, LV_OBJ_FLAG_HIDDEN);
    if (v) lv_obj_clear_flag(v, LV_OBJ_FLAG_HIDDEN);
}

static void refresh_list_view(void);
static void refresh_detail_view(void);
static void refresh_settings_view(void);
static void refresh_autoboot_view(void);
static void refresh_oc_view(void);

static void on_back_to_list(lv_event_t *e)
{
    (void)e;
    if (s_boot_stage != 0) return;
    refresh_list_view();
    show_view(s_view_list);
}

static void on_open_settings(lv_event_t *e)
{
    (void)e;
    if (s_boot_stage != 0) return;
    refresh_settings_view();
    show_view(s_view_settings);
}

static void on_open_autoboot(lv_event_t *e)
{
    (void)e;
    if (s_boot_stage != 0) return;
    refresh_autoboot_view();
    show_view(s_view_autoboot);
}

static void on_open_oc(lv_event_t *e)
{
    (void)e;
    if (s_boot_stage != 0) return;
    refresh_oc_view();
    show_view(s_view_oc);
}

static void on_os_row_click(lv_event_t *e)
{
    if (s_boot_stage != 0) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_num_imgs) return;
    s_sel_idx = idx;
    refresh_detail_view();
    show_view(s_view_detail);
}

static void on_detail_boot_click(lv_event_t *e)
{
    (void)e;
    if (s_boot_stage != 0) return;
    if (!s_kern_path[0] || s_kern_size < 0x10000u) {
        if (s_det_status) {
            lv_label_set_text(s_det_status, "Missing /iOS/xnu_ios.bin");
            lv_obj_set_style_text_color(s_det_status, lv_color_hex(0xf87171), 0);
            lv_obj_clear_flag(s_det_status, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (s_det_status) {
        lv_label_set_text(s_det_status, "Starting...");
        lv_obj_set_style_text_color(s_det_status, lv_color_hex(0x4ade80), 0);
        lv_obj_clear_flag(s_det_status, LV_OBJ_FLAG_HIDDEN);
    }
    s_boot_logo_override = s_pref_verbose ? LOGO_MODE_VERBOSE : LOGO_MODE_APPLE;
    s_boot_stage = 1;
}

static void on_switch_row_click(lv_event_t *e)
{
    lv_obj_t *sw = (lv_obj_t *)lv_event_get_user_data(e);
    if (!sw) return;
    if (lv_obj_has_state(sw, LV_STATE_CHECKED))
        lv_obj_clear_state(sw, LV_STATE_CHECKED);
    else
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, NULL);
}

static void on_detail_autoboot_toggle(lv_event_t *e)
{
    (void)e;
    if (s_sel_idx < 0 || s_sel_idx >= s_num_imgs) return;
    bool on = lv_obj_has_state(s_det_sw_auto, LV_STATE_CHECKED);
    set_autoboot_target(on ? s_imgs[s_sel_idx].filename : NULL);
}

static void on_autoboot_select(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0)
        set_autoboot_target(NULL);
    else if (idx < s_num_imgs)
        set_autoboot_target(s_imgs[idx].filename);
    refresh_autoboot_view();
}

static void on_oc_select(lv_event_t *e)
{
    uint32_t mhz = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (mhz != 342u && mhz != 532u && mhz != 684u) mhz = 342u;
    s_pref_cpu_mhz = (uint16_t)mhz;
    save_settings();
    refresh_oc_view();
}

static void on_settings_toggle(lv_event_t *e)
{
    (void)e;
    if (s_set_sw_rw)
        s_pref_rw = lv_obj_has_state(s_set_sw_rw, LV_STATE_CHECKED) ? 1u : 0u;
    s_pref_native = 1u;
    if (s_set_sw_verbose)
        s_pref_verbose = lv_obj_has_state(s_set_sw_verbose, LV_STATE_CHECKED) ? 1u : 0u;
    if (s_set_sw_bypass)
        s_pref_bypass_disable = lv_obj_has_state(s_set_sw_bypass, LV_STATE_CHECKED) ? 1u : 0u;
    save_settings();
}

static void on_settings_reset(lv_event_t *e)
{
    (void)e;
    s_autoboot_img[0] = '\0';
    s_pref_cpu_mhz = 342u;
    s_pref_verbose = 0u;
    s_pref_rw = 1u;
    s_pref_bypass_disable = 1u;
    save_settings();
    refresh_settings_view();
    refresh_list_view();
    refresh_detail_view();
}

static lv_obj_t *make_header(lv_obj_t *parent, const char *title_txt, const char *back_txt,
                             lv_event_cb_t back_cb, lv_obj_t **out_title)
{
    lv_obj_t *hdr = lv_obj_create(parent);
    lv_obj_set_size(hdr, 240, 44);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(hdr, lv_color_hex(0x262c36), 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    if (back_txt && back_cb) {
        lv_obj_t *back = lv_button_create(hdr);
        lv_obj_set_size(back, 68, 34);
        lv_obj_align(back, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
        lv_obj_set_style_shadow_width(back, 0, 0);
        lv_obj_set_style_pad_all(back, 0, 0);
        lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);

        lv_obj_t *bl = lv_label_create(back);
        lv_label_set_text(bl, back_txt);
        lv_obj_set_style_text_color(bl, lv_color_hex(s_accent_text_rgb), 0);
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_14, 0);
        lv_obj_align(bl, LV_ALIGN_LEFT_MID, 4, 0);
    }

    lv_obj_t *ttl = lv_label_create(hdr);
    lv_label_set_text(ttl, title_txt);
    lv_obj_set_style_text_color(ttl, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(ttl, &lv_font_montserrat_16, 0);
    lv_obj_align(ttl, LV_ALIGN_CENTER, 0, 0);
    if (out_title) *out_title = ttl;
    return hdr;
}

static lv_obj_t *make_table_row(lv_obj_t *list, const lv_image_dsc_t *icon, const char *title,
                                const char *badge, bool show_chevron,
                                lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_set_size(row, 240, icon ? 50 : 46);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x0d1117), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    }

    int text_x = 14;
    if (icon) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, icon);
        lv_obj_set_style_radius(img, 7, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
        lv_obj_align(img, LV_ALIGN_LEFT_MID, 12, 0);
        text_x = 54;
    }

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, text_x, 0);

    if (badge && badge[0]) {
        lv_obj_t *bg = lv_label_create(row);
        lv_label_set_text(bg, badge);
        lv_obj_set_style_text_color(bg, lv_color_hex(s_accent_text_rgb), 0);
        lv_obj_set_style_text_font(bg, &lv_font_montserrat_14, 0);
        lv_obj_align(bg, LV_ALIGN_RIGHT_MID, -30, 0);
    }

    if (show_chevron) {
        lv_obj_t *ch = lv_label_create(row);
        lv_label_set_text(ch, LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_color(ch, lv_color_hex(0x6e7681), 0);
        lv_obj_set_style_text_font(ch, &lv_font_montserrat_14, 0);
        lv_obj_align(ch, LV_ALIGN_RIGHT_MID, -14, 0);
    }
    return row;
}

static lv_obj_t *s_list_scroll;

static void refresh_list_view(void)
{
    if (!s_list_scroll) return;
    lv_obj_clean(s_list_scroll);

    if (s_num_imgs == 0) {
        lv_obj_t *box = lv_obj_create(s_list_scroll);
        lv_obj_set_size(box, 220, 260);
        lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(box, 0, 0);
        lv_obj_set_style_pad_all(box, 8, 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *h1 = lv_label_create(box);
        lv_label_set_text(h1, "No iOS Images");
        lv_obj_set_style_text_color(h1, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(h1, &lv_font_montserrat_20, 0);
        lv_obj_align(h1, LV_ALIGN_CENTER, 0, -32);

        lv_obj_t *msg = lv_label_create(box);
        lv_label_set_text(msg, "To get started, visit\ngithub.com/nfzerox/\niOSOniPodNano");
        lv_obj_set_style_text_color(msg, lv_color_hex(0x8b949e), 0);
        lv_obj_set_style_text_font(msg, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(msg, LV_ALIGN_CENTER, 0, 24);
        return;
    }

    for (int i = 0; i < s_num_imgs; i++) {
        const char *badge = (s_autoboot_img[0] && cstr_eq_ci(s_autoboot_img, s_imgs[i].filename))
                          ? "Auto" : NULL;
        make_table_row(s_list_scroll, ios_logo_for_ver(s_imgs[i].ver, 0),
                       s_imgs[i].label, badge, true, on_os_row_click, (void *)(intptr_t)i);
    }

    /* Section divider + Settings row */
    lv_obj_t *sep = lv_obj_create(s_list_scroll);
    lv_obj_set_size(sep, 240, 14);
    lv_obj_set_style_bg_color(sep, lv_color_hex(0x090d12), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    make_table_row(s_list_scroll, NULL, "Boot Settings", NULL, true, on_open_settings, NULL);
}

static void refresh_detail_view(void)
{
    if (s_sel_idx < 0 || s_sel_idx >= s_num_imgs) return;
    const ios_entry_t *e = &s_imgs[s_sel_idx];

    if (s_det_title)
        lv_label_set_text(s_det_title, e->label);
    if (s_det_logo)
        lv_image_set_src(s_det_logo, ios_logo_for_ver(e->ver, 1));
    if (s_det_name)
        lv_label_set_text(s_det_name, e->label);

    char meta[48];
    format_size_str(e->size_mb, meta, sizeof(meta));
    if (s_det_meta)
        lv_label_set_text(s_det_meta, meta);

    if (s_det_auto_lbl)
        lv_label_set_text(s_det_auto_lbl, "Auto Boot");

    if (s_det_btn_lbl)
        lv_label_set_text(s_det_btn_lbl, "Boot");

    if (s_det_sw_auto) {
        if (s_autoboot_img[0] && cstr_eq_ci(s_autoboot_img, e->filename))
            lv_obj_add_state(s_det_sw_auto, LV_STATE_CHECKED);
        else
            lv_obj_clear_state(s_det_sw_auto, LV_STATE_CHECKED);
    }

    if (s_det_status) {
        if (!s_kern_path[0]) {
            lv_label_set_text(s_det_status, "Missing /iOS/xnu_ios.bin");
            lv_obj_set_style_text_color(s_det_status, lv_color_hex(0xf87171), 0);
            lv_obj_clear_flag(s_det_status, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_det_status, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static lv_obj_t *make_check_row(lv_obj_t *list, const char *title, bool checked,
                                lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_set_size(row, 240, 46);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    }

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 14, 0);

    if (checked) {
        lv_obj_t *ck = lv_label_create(row);
        lv_label_set_text(ck, LV_SYMBOL_OK);
        lv_obj_set_style_text_color(ck, lv_color_hex(s_accent_text_rgb), 0);
        lv_obj_set_style_text_font(ck, &lv_font_montserrat_14, 0);
        lv_obj_align(ck, LV_ALIGN_RIGHT_MID, -14, 0);
    }
    return row;
}

static void refresh_settings_view(void)
{
    if (s_set_auto_val) {
        if (s_autoboot_img[0]) {
            char lbl[40];
            make_os_label(parse_ios_ver(s_autoboot_img), lbl, sizeof(lbl));
            lv_label_set_text(s_set_auto_val, lbl);
        } else {
            lv_label_set_text(s_set_auto_val, "Off");
        }
    }
    if (s_set_sw_rw) {
        if (s_pref_rw) lv_obj_add_state(s_set_sw_rw, LV_STATE_CHECKED);
        else lv_obj_clear_state(s_set_sw_rw, LV_STATE_CHECKED);
    }
    if (s_set_sw_verbose) {
        if (s_pref_verbose) lv_obj_add_state(s_set_sw_verbose, LV_STATE_CHECKED);
        else lv_obj_clear_state(s_set_sw_verbose, LV_STATE_CHECKED);
    }
    if (s_set_oc_val) {
        if (s_pref_cpu_mhz == 684u)
            lv_label_set_text(s_set_oc_val, "684 MHz");
        else if (s_pref_cpu_mhz == 532u)
            lv_label_set_text(s_set_oc_val, "532 MHz");
        else
            lv_label_set_text(s_set_oc_val, "Stock (342 MHz)");
    }
}

static void refresh_autoboot_view(void)
{
    if (!s_autoboot_scroll) return;
    lv_obj_clean(s_autoboot_scroll);
    s_set_sw_bypass = NULL;

    make_check_row(s_autoboot_scroll, "Off", s_autoboot_img[0] == '\0',
                   on_autoboot_select, (void *)(intptr_t)-1);
    for (int i = 0; i < s_num_imgs; i++) {
        bool sel = (s_autoboot_img[0] && cstr_eq_ci(s_autoboot_img, s_imgs[i].filename));
        make_check_row(s_autoboot_scroll, s_imgs[i].label, sel,
                       on_autoboot_select, (void *)(intptr_t)i);
    }

    lv_obj_t *sep = lv_obj_create(s_autoboot_scroll);
    lv_obj_set_size(sep, 240, 14);
    lv_obj_set_style_bg_color(sep, lv_color_hex(0x090d12), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_set_style_radius(sep, 0, 0);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *row = lv_obj_create(s_autoboot_scroll);
    lv_obj_set_size(row, 240, 48);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, "Bypass Disables Auto");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 14, 0);

    s_set_sw_bypass = lv_switch_create(row);
    lv_obj_set_size(s_set_sw_bypass, 50, 28);
    lv_obj_align(s_set_sw_bypass, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_clear_flag(s_set_sw_bypass, LV_OBJ_FLAG_CLICKABLE);
    if (s_pref_bypass_disable) lv_obj_add_state(s_set_sw_bypass, LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_set_sw_bypass, on_settings_toggle, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(row, on_switch_row_click, LV_EVENT_CLICKED, s_set_sw_bypass);

    lv_obj_t *hint_box = lv_obj_create(s_autoboot_scroll);
    lv_obj_set_size(hint_box, 240, 46);
    lv_obj_set_style_bg_opa(hint_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hint_box, 0, 0);
    lv_obj_set_style_pad_all(hint_box, 6, 0);
    lv_obj_clear_flag(hint_box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *sh = lv_label_create(hint_box);
    lv_label_set_text(sh, "Hold Vol+ at startup to bypass\nAuto Boot and enter iPod");
    lv_obj_set_style_text_color(sh, lv_color_hex(0x8b949e), 0);
    lv_obj_set_style_text_font(sh, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(sh, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sh, LV_ALIGN_CENTER, 0, 0);
}

static void refresh_oc_view(void)
{
    if (!s_oc_scroll) return;
    lv_obj_clean(s_oc_scroll);

    make_check_row(s_oc_scroll, "Stock (342 MHz)", s_pref_cpu_mhz != 532u && s_pref_cpu_mhz != 684u,
                   on_oc_select, (void *)(uintptr_t)342u);
    make_check_row(s_oc_scroll, "532 MHz", s_pref_cpu_mhz == 532u,
                   on_oc_select, (void *)(uintptr_t)532u);
    make_check_row(s_oc_scroll, "684 MHz", s_pref_cpu_mhz == 684u,
                   on_oc_select, (void *)(uintptr_t)684u);

    lv_obj_t *hint_box = lv_obj_create(s_oc_scroll);
    lv_obj_set_size(hint_box, 240, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(hint_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hint_box, 0, 0);
    lv_obj_set_style_pad_all(hint_box, 12, 0);
    lv_obj_clear_flag(hint_box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *sh = lv_label_create(hint_box);
    lv_obj_set_width(sh, 216);
    lv_label_set_long_mode(sh, LV_LABEL_LONG_WRAP);
    lv_label_set_text(sh, "Stock 342 MHz is safest across all units. Higher clocks may cause instability on some devices.");
    lv_obj_set_style_text_color(sh, lv_color_hex(0x8b949e), 0);
    lv_obj_set_style_text_font(sh, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(sh, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sh, LV_ALIGN_TOP_MID, 0, 4);
}

static lv_obj_t *make_view_container(lv_obj_t *scr)
{
    lv_obj_t *v = lv_obj_create(scr);
    lv_obj_set_size(v, 240, 432);
    lv_obj_align(v, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(v, lv_color_hex(0x0d1117), 0);
    lv_obj_set_style_bg_opa(v, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(v, 0, 0);
    lv_obj_set_style_radius(v, 0, 0);
    lv_obj_set_style_pad_all(v, 0, 0);
    lv_obj_clear_flag(v, LV_OBJ_FLAG_SCROLLABLE);
    return v;
}

static lv_obj_t *make_switch_row(lv_obj_t *parent, int y, const char *label,
                                 lv_event_cb_t cb, lv_obj_t **out_lbl)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 240, 48);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, label);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 14, 0);
    if (out_lbl) *out_lbl = lbl;

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 50, 28);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(row, on_switch_row_click, LV_EVENT_CLICKED, sw);
    return sw;
}

static void on_frame(void)
{
    if (s_boot_stage == 1) {
        s_boot_stage = 2;
    } else if (s_boot_stage == 2) {
        s_boot_stage = 3;
        launch_selected_os(s_sel_idx, s_boot_logo_override, hb_devcolor_get());
    }
}

HB_APP_ENTRY(payload_entry)
{
    hb_trace_init();
    load_settings();
    scan_installed_os();

    /* 1. Cohesive Pre-Desktop Auto-Boot (triggered by silver_resident BEFORE RetailOS
     *    paints the Home Screen!). Keeps the nano's exact device-color boot background
     *    with crisp Apple logo until iOS SpringBoard takes over. */
    if (hb_shared && hb_shared->preboot.magic == HB_PREBOOT_MAGIC) {
        int devcolor = (int)hb_shared->preboot.devcolor;
        uint32_t keep = hb_shared->preboot.keep_logo;
        hb_shared->preboot.magic = 0u;
        if (s_autoboot_img[0] && s_kern_path[0] && s_kern_size >= 0x10000u) {
            for (int i = 0; i < s_num_imgs; i++) {
                if (cstr_eq_ci(s_imgs[i].filename, s_autoboot_img)) {
                    uint32_t lm = s_pref_verbose ? LOGO_MODE_VERBOSE
                                : (keep ? LOGO_MODE_KEEP : LOGO_MODE_APPLE);
                    launch_selected_os(i, lm, devcolor);
                }
            }
        }
        return; /* Missing image -> fall back gracefully to normal RetailOS Home Screen */
    }

    s_accent_rgb = hb_devcolor_tint();
    if (s_accent_rgb == 0u) s_accent_rgb = 0x38bdf8u;
    s_accent_btn_text_rgb = (accent_luma(s_accent_rgb) >= 145u) ? 0x0d1117u : 0xffffffu;
    s_accent_text_rgb = (accent_luma(s_accent_rgb) < 115u)
        ? blend_rgb(s_accent_rgb, 0xffffffu, 38u)
        : s_accent_rgb;
    s_boot_stage = 0;
    s_sel_idx = 0;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0d1117), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* ---- View 1: Main Table View ---- */
    s_view_list = make_view_container(scr);
    make_header(s_view_list, "iOS", NULL, NULL, NULL);

    s_list_scroll = lv_obj_create(s_view_list);
    lv_obj_set_size(s_list_scroll, 240, 432 - 44);
    lv_obj_align(s_list_scroll, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_list_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list_scroll, 0, 0);
    lv_obj_set_style_pad_all(s_list_scroll, 0, 0);
    lv_obj_set_style_pad_row(s_list_scroll, 0, 0);
    lv_obj_set_flex_flow(s_list_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_list_scroll, LV_DIR_VER);

    /* ---- View 2: OS Detail Drill-In View ---- */
    s_view_detail = make_view_container(scr);
    make_header(s_view_detail, "iOS", LV_SYMBOL_LEFT " iOS", on_back_to_list, &s_det_title);

    /* Hero section with official iOS release logo */
    s_det_logo = lv_image_create(s_view_detail);
    lv_image_set_src(s_det_logo, ios_logo_for_ver(6u, 1));
    lv_obj_set_style_radius(s_det_logo, 16, 0);
    lv_obj_set_style_clip_corner(s_det_logo, true, 0);
    lv_obj_align(s_det_logo, LV_ALIGN_TOP_MID, 0, 62);

    s_det_name = lv_label_create(s_view_detail);
    lv_label_set_text(s_det_name, "iOS");
    lv_obj_set_style_text_color(s_det_name, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(s_det_name, &lv_font_montserrat_20, 0);
    lv_obj_align(s_det_name, LV_ALIGN_TOP_MID, 0, 146);

    s_det_meta = lv_label_create(s_view_detail);
    lv_label_set_text(s_det_meta, "");
    lv_obj_set_style_text_color(s_det_meta, lv_color_hex(0x8b949e), 0);
    lv_obj_set_style_text_font(s_det_meta, &lv_font_montserrat_14, 0);
    lv_obj_align(s_det_meta, LV_ALIGN_TOP_MID, 0, 172);

    s_det_sw_auto = make_switch_row(s_view_detail, 206, "Auto Boot",
                                    on_detail_autoboot_toggle, &s_det_auto_lbl);

    lv_obj_t *hint = lv_label_create(s_view_detail);
    lv_label_set_text(hint, "Hold Vol+ at startup\nto enter iPod");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8b949e), 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 266);

    s_det_status = lv_label_create(s_view_detail);
    lv_label_set_text(s_det_status, "");
    lv_obj_set_style_text_color(s_det_status, lv_color_hex(0xf87171), 0);
    lv_obj_set_style_text_font(s_det_status, &lv_font_montserrat_14, 0);
    lv_obj_align(s_det_status, LV_ALIGN_BOTTOM_MID, 0, -82);
    lv_obj_add_flag(s_det_status, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn = lv_button_create(s_view_detail);
    lv_obj_set_size(btn, 212, 54);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_bg_color(btn, lv_color_hex(s_accent_rgb), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(blend_rgb(s_accent_rgb, 0x000000u, 18u)), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_add_event_cb(btn, on_detail_boot_click, LV_EVENT_CLICKED, NULL);

    s_det_btn_lbl = lv_label_create(btn);
    lv_label_set_text(s_det_btn_lbl, "Boot");
    lv_obj_set_style_text_color(s_det_btn_lbl, lv_color_hex(s_accent_btn_text_rgb), 0);
    lv_obj_set_style_text_font(s_det_btn_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(s_det_btn_lbl);

    /* ---- View 3: Boot Settings Drill-In View ---- */
    s_view_settings = make_view_container(scr);
    make_header(s_view_settings, "Boot Settings", LV_SYMBOL_LEFT " iOS", on_back_to_list, NULL);

    lv_obj_t *auto_row = lv_obj_create(s_view_settings);
    lv_obj_set_size(auto_row, 240, 56);
    lv_obj_align(auto_row, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_color(auto_row, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_bg_color(auto_row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(auto_row, 1, 0);
    lv_obj_set_style_border_side(auto_row, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(auto_row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(auto_row, 0, 0);
    lv_obj_set_style_pad_all(auto_row, 0, 0);
    lv_obj_clear_flag(auto_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(auto_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(auto_row, on_open_autoboot, LV_EVENT_CLICKED, NULL);

    lv_obj_t *al1 = lv_label_create(auto_row);
    lv_label_set_text(al1, "Auto Boot");
    lv_obj_set_style_text_color(al1, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(al1, &lv_font_montserrat_14, 0);
    lv_obj_align(al1, LV_ALIGN_LEFT_MID, 14, -10);

    s_set_auto_val = lv_label_create(auto_row);
    lv_label_set_text(s_set_auto_val, "Off");
    lv_obj_set_style_text_color(s_set_auto_val, lv_color_hex(s_accent_text_rgb), 0);
    lv_obj_set_style_text_font(s_set_auto_val, &lv_font_montserrat_14, 0);
    lv_obj_align(s_set_auto_val, LV_ALIGN_LEFT_MID, 14, 10);

    lv_obj_t *ach = lv_label_create(auto_row);
    lv_label_set_text(ach, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(ach, lv_color_hex(0x6e7681), 0);
    lv_obj_set_style_text_font(ach, &lv_font_montserrat_14, 0);
    lv_obj_align(ach, LV_ALIGN_RIGHT_MID, -14, 0);

    lv_obj_t *oc_row = lv_obj_create(s_view_settings);
    lv_obj_set_size(oc_row, 240, 56);
    lv_obj_align(oc_row, LV_ALIGN_TOP_MID, 0, 122);
    lv_obj_set_style_bg_color(oc_row, lv_color_hex(0x161b22), 0);
    lv_obj_set_style_bg_color(oc_row, lv_color_hex(0x1f2937), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(oc_row, 1, 0);
    lv_obj_set_style_border_side(oc_row, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(oc_row, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_radius(oc_row, 0, 0);
    lv_obj_set_style_pad_all(oc_row, 0, 0);
    lv_obj_clear_flag(oc_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(oc_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(oc_row, on_open_oc, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ocl1 = lv_label_create(oc_row);
    lv_label_set_text(ocl1, "CPU Overclock");
    lv_obj_set_style_text_color(ocl1, lv_color_hex(0xf0f6fc), 0);
    lv_obj_set_style_text_font(ocl1, &lv_font_montserrat_14, 0);
    lv_obj_align(ocl1, LV_ALIGN_LEFT_MID, 14, -10);

    s_set_oc_val = lv_label_create(oc_row);
    lv_label_set_text(s_set_oc_val, "Stock (342 MHz)");
    lv_obj_set_style_text_color(s_set_oc_val, lv_color_hex(s_accent_text_rgb), 0);
    lv_obj_set_style_text_font(s_set_oc_val, &lv_font_montserrat_14, 0);
    lv_obj_align(s_set_oc_val, LV_ALIGN_LEFT_MID, 14, 10);

    lv_obj_t *och = lv_label_create(oc_row);
    lv_label_set_text(och, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(och, lv_color_hex(0x6e7681), 0);
    lv_obj_set_style_text_font(och, &lv_font_montserrat_14, 0);
    lv_obj_align(och, LV_ALIGN_RIGHT_MID, -14, 0);

    s_set_sw_verbose = make_switch_row(s_view_settings, 188, "Verbose Boot", on_settings_toggle, NULL);
    s_set_sw_rw      = make_switch_row(s_view_settings, 246, "Persistent Storage", on_settings_toggle, NULL);

    lv_obj_t *reset_btn = lv_button_create(s_view_settings);
    lv_obj_set_size(reset_btn, 212, 44);
    lv_obj_align(reset_btn, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0x21262d), 0);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0x30363d), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(reset_btn, 1, 0);
    lv_obj_set_style_border_color(reset_btn, lv_color_hex(0x30363d), 0);
    lv_obj_set_style_radius(reset_btn, 12, 0);
    lv_obj_set_style_shadow_width(reset_btn, 0, 0);
    lv_obj_add_event_cb(reset_btn, on_settings_reset, LV_EVENT_CLICKED, NULL);

    lv_obj_t *rlbl = lv_label_create(reset_btn);
    lv_label_set_text(rlbl, "Reset");
    lv_obj_set_style_text_color(rlbl, lv_color_hex(0xf87171), 0);
    lv_obj_set_style_text_font(rlbl, &lv_font_montserrat_16, 0);
    lv_obj_center(rlbl);

    /* ---- View 4: Auto Boot Drill-In View ---- */
    s_view_autoboot = make_view_container(scr);
    make_header(s_view_autoboot, "Auto Boot", LV_SYMBOL_LEFT " Back", on_open_settings, NULL);

    s_autoboot_scroll = lv_obj_create(s_view_autoboot);
    lv_obj_set_size(s_autoboot_scroll, 240, 432 - 44);
    lv_obj_align(s_autoboot_scroll, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_autoboot_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_autoboot_scroll, 0, 0);
    lv_obj_set_style_pad_all(s_autoboot_scroll, 0, 0);
    lv_obj_set_style_pad_row(s_autoboot_scroll, 0, 0);
    lv_obj_set_flex_flow(s_autoboot_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_autoboot_scroll, LV_DIR_VER);

    /* ---- View 5: CPU Overclock Drill-In View ---- */
    s_view_oc = make_view_container(scr);
    make_header(s_view_oc, "CPU Overclock", LV_SYMBOL_LEFT " Back", on_open_settings, NULL);

    s_oc_scroll = lv_obj_create(s_view_oc);
    lv_obj_set_size(s_oc_scroll, 240, 432 - 44);
    lv_obj_align(s_oc_scroll, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_oc_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_oc_scroll, 0, 0);
    lv_obj_set_style_pad_all(s_oc_scroll, 0, 0);
    lv_obj_set_style_pad_row(s_oc_scroll, 0, 0);
    lv_obj_set_flex_flow(s_oc_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_oc_scroll, LV_DIR_VER);

    refresh_list_view();
    show_view(s_view_list);

    /* Optional one-shot auto-boot trigger (/Apps/.nanoboot_autostart) for automated
     * host test cycles: deleted immediately before boot so a reboot can never loop. */
    if (s_num_imgs > 0 && s_kern_path[0] && s_kern_size >= 0x10000u &&
        hb_fs_exists("/Apps/.nanoboot_autostart")) {
        char req[48];
        uint32_t n = hb_fs_read("/Apps/.nanoboot_autostart", req, sizeof(req) - 1u);
        (void)hb_fs_remove("/Apps/.nanoboot_autostart");
        while (n > 0u && (req[n - 1u] == '\n' || req[n - 1u] == '\r' || req[n - 1u] == ' '))
            n--;
        req[n] = '\0';
        s_sel_idx = 0;
        if (n > 0u) {
            uint32_t req_ver = parse_ios_ver(req);
            for (int i = 0; i < s_num_imgs; i++) {
                if (cstr_eq_ci(s_imgs[i].filename, req) || s_imgs[i].ver == req_ver) {
                    s_sel_idx = i;
                    break;
                }
            }
        }
        refresh_detail_view();
        show_view(s_view_detail);
        s_boot_logo_override = s_pref_verbose ? LOGO_MODE_VERBOSE : LOGO_MODE_APPLE;
        s_boot_stage = 1;
    }

    hb_lv_set_frame_cb(on_frame);
}
