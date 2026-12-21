#ifndef CF_TEXT_PIXELS_H
#define CF_TEXT_PIXELS_H

#include <stdint.h>

enum {
    CF_NTXT_BUF_W       = 256,
    CF_NTXT_BUF_H       = 128,  /* packed multiline texture */
    CF_NTXT_LINE_H      = 26,   /* tallest single-line caption */
    CF_NTXT_PAD_H       = 12,
    CF_NTXT_SURFACE_H   = CF_NTXT_LINE_H + CF_NTXT_PAD_H,
};

/* Crop a single rasterized line. The caller cleared clear_h rows, including
 * the descender margin, before handing the surface to the system font API. */
static inline void cf_text_crop(uint32_t *argb, int measured_w, int measured_h,
                                int max_w, int max_h, int clear_h, int px,
                                int *out_w, int *out_h)
{
    int scan_w = measured_w + 4;
    int scan_h = measured_h + 4;
    if (scan_w > max_w) scan_w = max_w;
    if (scan_h > clear_h) scan_h = clear_h;
    if (scan_w < 1) scan_w = 1;
    if (scan_h < 1) scan_h = 1;

    /* Extract coverage alpha and find tight ink bbox */
    int min_y = scan_h, max_y = -1, max_x = -1;
    for (int y = 0; y < scan_h; y++) {
        uint32_t *row = argb + y * CF_NTXT_BUF_W;
        for (int x = 0; x < scan_w; x++) {
            uint32_t v = row[x] & 0x00ffffffu;
            if (!v) { row[x] = 0; continue; }
            uint32_t c0 = v & 0xffu;
            uint32_t c1 = (v >> 8) & 0xffu;
            uint32_t c2 = (v >> 16) & 0xffu;
            uint32_t a = c0;
            if (c1 > a) a = c1;
            if (c2 > a) a = c2;
            row[x] = 0x00ffffffu | (a << 24);
            if (y < min_y) min_y = y;
            if (y > max_y) max_y = y;
            if (x > max_x) max_x = x;
        }
    }

    int rw, rh;
    if (max_y >= min_y && max_x >= 0) {
        int crop_top = (min_y > 1) ? (min_y - 1) : 0;
        rh = (max_y - crop_top) + 2;
        if (rh > max_h) rh = max_h;
        if (rh > clear_h - crop_top) rh = clear_h - crop_top;
        rw = max_x + 2;
        if (rw > max_w) rw = max_w;
        if (crop_top > 0) {
            for (int y = 0; y < rh; y++) {
                uint32_t *dst = argb + y * CF_NTXT_BUF_W;
                const uint32_t *src = argb + (y + crop_top) * CF_NTXT_BUF_W;
                for (int x = 0; x < rw; x++) dst[x] = src[x];
            }
        }
    } else {
        rw = measured_w > max_w ? max_w : (measured_w > 0 ? measured_w : 1);
        rh = measured_h > max_h ? max_h : (measured_h > 0 ? measured_h : px);
    }

    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
}

static inline void cf_text_clear_tile(uint16_t *tile, int h)
{
    if (h > CF_NTXT_BUF_H) h = CF_NTXT_BUF_H;
    /* The upload workspace is 16-byte aligned. Clear two pixels per store. */
    typedef uint32_t pixel_pair __attribute__((may_alias));
    pixel_pair *pairs = (pixel_pair *)tile;
    for (int i = 0; i < CF_NTXT_BUF_W / 2 * h; i++) pairs[i] = 0;
}

/* Convert cropped white argb[] -> hardware-native RGBA4444 (0xFFF0 | a4) into tile4444 */
static inline void cf_text_blit(const uint32_t *argb, uint16_t *tile, int dst_x, int dst_y, int w, int h, int tile_h)
{
    if (w <= 0 || h <= 0 || h > CF_NTXT_SURFACE_H || tile_h > CF_NTXT_BUF_H) return;
    if (dst_x < 0 || dst_y < 0 || dst_x + w > CF_NTXT_BUF_W || dst_y + h > tile_h)
        return;
    for (int row = 0; row < h; row++) {
        uint16_t *d = tile + (dst_y + row) * CF_NTXT_BUF_W + dst_x;
        const uint32_t *s = argb + row * CF_NTXT_BUF_W;
        for (int col = 0; col < w; col++) {
            uint32_t a = s[col] >> 24;
            if (a >= 8u) {
                uint32_t a4 = (a + 8u) >> 4;
                if (a4 > 15u) a4 = 15u;
                d[col] = (uint16_t)(0xfff0u | a4);
            }
        }
    }
}

#endif
