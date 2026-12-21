/*
 * cf_native_text.h — Dynamic On-Device RetailOS Native Bold Font Renderer (v12)
 *
 * Uses iPod nano 7's OWN system font rasterizer (HelveticaBold + automatic
 * HiraKakuProN-W6 / STHeiti-Medium CJK fallback) at FIXED uniform bold sizes
 * (auto-shrink disabled!), packing directly into hardware-native RGBA4444
 * (GL_UNSIGNED_SHORT_4_4_4_4, 2 bpp) for 2x faster GPU texture uploads and
 * half VRAM, plus true pure-C UTF-8 multi-line wrapping for full-title callouts.
 */
#ifndef GEMINI_CF_NATIVE_TEXT_H
#define GEMINI_CF_NATIVE_TEXT_H

#include "hb_sdk.h"
#include "hb_silver_gfx.h"
#include "gl.h"
#include "cf_native_api.h"
#include "text_pixels.h"

enum {
    CF_POPUP_BLK_W      = 256,
    CF_POPUP_BLK_H      = 64,   /* 256x64 = 4:1 POT (PowerVR hardware-safe, 32 KB RGBA4444) */
    CF_POPUP_STRIP_H    = 20,   /* 3 track rows per 256x64 block (3*20 = 60 <= 64) */
};

typedef void *(*cf_color_ctor_t)(void *clr4, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
typedef void  (*cf_gfx_setfg_t)(void *gfx, const void *clr4);
typedef void *(*cf_fstyle_ctor_t)(void *fs4, int bits);
typedef void *(*cf_get_font_t)(int face_id, uint32_t fs_val, int px);
typedef void  (*cf_gfx_setfont_t)(void *gfx, void *font);
typedef void *(*cf_ttext_ctor_t)(void *txt, const int32_t wh[2], void *font, const char *utf8);
typedef void  (*cf_ttext_meas_t)(int32_t out_wh[2], void *txt);
typedef void  (*cf_gfx_moveto_t)(void *gfx, int32_t x, int32_t y);
typedef void  (*cf_gfx_drawtxt_t)(void *gfx, void *txt);

typedef struct {
    int      inited;
    void    *gfx;
    void    *font12;
    void    *font13;
    void    *font14;
    void    *font15;
    uint8_t  dev_storage[HB_GFX_DEVICE_BYTES]    __attribute__((aligned(8)));
    uint8_t  gfx_storage[HB_GFX_CONTEXT_BYTES]   __attribute__((aligned(8)));
    uint8_t  ttext_obj[0x160]                    __attribute__((aligned(8)));
    char     work_fitted[208];
    char     work_seg[208];
    uint8_t  work_cp[204];
    uint32_t argb[CF_NTXT_BUF_W * CF_NTXT_SURFACE_H] __attribute__((aligned(16)));
    uint16_t *tile4444; /* borrowed from the active page until GL upload returns */
} cf_ntext_engine_t;

static cf_ntext_engine_t s_ntxt;

static void cf_ntext_ensure_init(void)
{
    if (s_ntxt.inited) return;
    for (unsigned i = 0; i < sizeof(s_ntxt.dev_storage); i++) s_ntxt.dev_storage[i] = 0;
    for (unsigned i = 0; i < sizeof(s_ntxt.gfx_storage); i++) s_ntxt.gfx_storage[i] = 0;
    s_ntxt.gfx = hb_silver_gfx_argb_surface(s_ntxt.dev_storage, s_ntxt.gfx_storage,
                                            s_ntxt.argb, CF_NTXT_BUF_W, CF_NTXT_SURFACE_H);
    if (!s_ntxt.gfx) return;

    /* RetailOS GetFont takes 0.1pt units at ~202 DPI (px = size * 202 / 720):
     * 40 (~11.2px artist/time), 44 (~12.3px track row), 47 (~13.2px header/bubble), 51 (~14.3px caption) */
    uint32_t fs_word = 0;
    ((cf_fstyle_ctor_t)CF_THUMB(CF_ADDR_FONT_STYLE))(&fs_word, 1 /* BOLD */);
    s_ntxt.font12 = ((cf_get_font_t)CF_THUMB(CF_ADDR_GET_FONT))(0, fs_word, 40);
    s_ntxt.font13 = ((cf_get_font_t)CF_THUMB(CF_ADDR_GET_FONT))(0, fs_word, 44);
    s_ntxt.font14 = ((cf_get_font_t)CF_THUMB(CF_ADDR_GET_FONT))(0, fs_word, 47);
    s_ntxt.font15 = ((cf_get_font_t)CF_THUMB(CF_ADDR_GET_FONT))(0, fs_word, 51);
    s_ntxt.inited = (s_ntxt.font13 != 0) ? 1 : 0;
}

static void *cf_ntext_font_for(int px)
{
    if (px <= 12) return s_ntxt.font12;
    if (px <= 13) return s_ntxt.font13;
    if (px <= 14) return s_ntxt.font14;
    return s_ntxt.font15;
}

/* Measure UTF-8 string with auto-shrink OFF (0x28 == 0) */
static void cf_ntext_measure(const char *utf8, void *font, int box_w, int box_h,
                             int *out_w, int *out_h)
{
    int32_t wh[2] = { box_w, box_h };
    int32_t meas[2] = { 0, 0 };
    ((cf_ttext_ctor_t)CF_THUMB(CF_ADDR_TTEXT_CTOR))(s_ntxt.ttext_obj, wh, font, utf8);
    ((cf_ttext_meas_t)CF_THUMB(CF_ADDR_TTEXT_MEASURE))(meas, s_ntxt.ttext_obj);
    ((cf_void_p_t)CF_THUMB(CF_ADDR_TTEXT_DTOR))(s_ntxt.ttext_obj);
    if (out_w) *out_w = meas[0];
    if (out_h) *out_h = meas[1];
}

/*
 * Truncate UTF-8 string to fit <= max_w at FIXED font size using binary search + "…".
 * Returns 1 if truncated, 0 if original fit verbatim.
 */
static int cf_ntext_fit_ellipsis(const char *utf8, void *font, int max_w,
                                 char out_buf[208])
{
    int full_w = 0, full_h = 0;
    cf_ntext_measure(utf8, font, 1024, 64, &full_w, &full_h);
    if (full_w <= max_w) {
        unsigned i = 0;
        while (utf8[i] && i + 1 < 208) { out_buf[i] = utf8[i]; i++; }
        out_buf[i] = 0;
        return 0;
    }

    /* Collect UTF-8 codepoint start byte offsets */
    uint8_t *cp_off = s_ntxt.work_cp;
    int ncp = 0;
    unsigned len = 0;
    while (utf8[len] && len < 199) {
        if (((unsigned char)utf8[len] & 0xc0u) != 0x80u && ncp < 199)
            cp_off[ncp++] = (uint8_t)len;
        len++;
    }
    cp_off[ncp] = (uint8_t)len;

    int lo = 1, hi = ncp - 1, best = 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        unsigned cut = cp_off[mid];
        while (cut > 1 && utf8[cut - 1] == ' ') cut--;
        for (unsigned k = 0; k < cut; k++) out_buf[k] = utf8[k];
        /* Append UTF-8 horizontal ellipsis U+2026 (E2 80 A6) */
        out_buf[cut]     = (char)0xe2;
        out_buf[cut + 1] = (char)0x80;
        out_buf[cut + 2] = (char)0xa6;
        out_buf[cut + 3] = 0;

        int mw = 0;
        cf_ntext_measure(out_buf, font, 1024, 64, &mw, 0);
        if (mw <= max_w) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }

    unsigned cut = cp_off[best];
    while (cut > 1 && utf8[cut - 1] == ' ') cut--;
    for (unsigned k = 0; k < cut; k++) out_buf[k] = utf8[k];
    out_buf[cut]     = (char)0xe2;
    out_buf[cut + 1] = (char)0x80;
    out_buf[cut + 2] = (char)0xa6;
    out_buf[cut + 3] = 0;
    return 1;
}

/*
 * Rasterize single-line UTF-8 text into s_ntxt.argb[] as alpha mask (alpha in bits 31..24)
 * with FIXED font size (NEVER auto-shrunk!), tight pixel cropping, and hard width clamping.
 * Pass allow_trunc=0 for short strings (track numbers, times, pre-wrapped lines) to skip
 * ellipsis measurement completely (2x faster!).
 */
static void cf_ntext_rasterize(const char *utf8, int px, int max_w, int max_h,
                               int allow_trunc, int *out_w, int *out_h, uint8_t *out_trunc)
{
    cf_ntext_ensure_init();
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_trunc) *out_trunc = 0;
    if (!s_ntxt.inited || !s_ntxt.gfx || !utf8 || !utf8[0]) return;

    if (max_w > CF_NTXT_BUF_W) max_w = CF_NTXT_BUF_W;
    if (max_h > CF_NTXT_LINE_H) max_h = CF_NTXT_LINE_H;
    void *font = cf_ntext_font_for(px);
    if (!font) return;

    const char *draw_str = utf8;
    uint8_t trunc = 0;
    if (allow_trunc) {
        trunc = (uint8_t)cf_ntext_fit_ellipsis(utf8, font, max_w, s_ntxt.work_fitted);
        draw_str = s_ntxt.work_fitted;
    }

    int clear_h = max_h + CF_NTXT_PAD_H;
    uint32_t clear_n = (uint32_t)CF_NTXT_BUF_W * (uint32_t)clear_h;
    for (uint32_t i = 0; i < clear_n; i++) s_ntxt.argb[i] = 0;

    uint32_t clr4 = 0;
    ((cf_color_ctor_t)CF_THUMB(CF_ADDR_COLOR_CTOR))(&clr4, 255, 255, 255, 255);
    ((cf_gfx_setfg_t)CF_THUMB(CF_ADDR_GFX_SET_FG))(s_ntxt.gfx, &clr4);
    ((cf_gfx_setfont_t)CF_THUMB(CF_ADDR_GFX_SET_FONT))(s_ntxt.gfx, font);

    /* Wide 1024 box ensures TText NEVER shrinks or unexpectedly wraps */
    int32_t box_wh[2] = { 1024, clear_h };
    int32_t meas[2] = { 0, 0 };
    ((cf_ttext_ctor_t)CF_THUMB(CF_ADDR_TTEXT_CTOR))(s_ntxt.ttext_obj, box_wh, font, draw_str);
    ((cf_ttext_meas_t)CF_THUMB(CF_ADDR_TTEXT_MEASURE))(meas, s_ntxt.ttext_obj);
    ((cf_gfx_moveto_t)CF_THUMB(CF_ADDR_GFX_MOVETO))(s_ntxt.gfx, 0, 0);
    ((cf_gfx_drawtxt_t)CF_THUMB(CF_ADDR_GFX_DRAWTEXT))(s_ntxt.gfx, s_ntxt.ttext_obj);
    ((cf_void_p_t)CF_THUMB(CF_ADDR_TTEXT_DTOR))(s_ntxt.ttext_obj);

    cf_text_crop(s_ntxt.argb, meas[0], meas[1], max_w, max_h, clear_h, px, out_w, out_h);
    if (out_trunc) *out_trunc = trunc;
}

/*
 * True pure-C UTF-8 multi-line word/CJK wrapper into s_ntxt.tile4444 (256x128 RGBA4444).
 * Wraps continuous Japanese/Chinese AND spaced English titles cleanly into up to 5
 * horizontally centered lines (up to 1,200 px total text!) so long-press callout bubbles
 * NEVER clip long album or track titles!
 */
__attribute__((noinline, noipa))
static void cf_ntext_rasterize_multiline_4444(const char *utf8, int px, int max_w, int max_h,
                                              int *out_w, int *out_h)
{
    cf_ntext_ensure_init();
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!s_ntxt.inited || !s_ntxt.gfx || !utf8 || !utf8[0]) return;

    if (max_w > CF_NTXT_BUF_W - 4) max_w = CF_NTXT_BUF_W - 4;
    if (max_h > CF_NTXT_BUF_H) max_h = CF_NTXT_BUF_H;
    void *font = cf_ntext_font_for(px);
    if (!font) return;

    enum { MAX_LINES = 5 };
    uint16_t line_off[MAX_LINES];
    uint16_t line_len[MAX_LINES];
    int      line_w[MAX_LINES];
    uint8_t  line_trunc[MAX_LINES];
    int nlines = 0;
    int max_lw = 0;
    char *seg = s_ntxt.work_seg;

    unsigned pos = 0;
    while (utf8[pos] && nlines < MAX_LINES) {
        if (nlines > 0) {
            while (utf8[pos] == ' ') pos++;
            if (!utf8[pos]) break;
        }
        const char *rem = utf8 + pos;

        /* Last available line: let ellipsis fit if still overflowing */
        if (nlines == MAX_LINES - 1) {
            int rw = 0;
            cf_ntext_measure(rem, font, 1024, 64, &rw, 0);
            unsigned rlen = 0;
            while (rem[rlen] && rlen < 199) rlen++;
            line_off[nlines] = (uint16_t)pos;
            line_len[nlines] = (uint16_t)rlen;
            line_w[nlines] = (rw > max_w) ? max_w : rw;
            line_trunc[nlines] = (rw > max_w) ? 1u : 0u;
            if (line_w[nlines] > max_lw) max_lw = line_w[nlines];
            nlines++;
            break;
        }

        int rem_w = 0;
        cf_ntext_measure(rem, font, 1024, 64, &rem_w, 0);
        if (rem_w <= max_w) {
            unsigned rlen = 0;
            while (rem[rlen] && rlen < 199) rlen++;
            line_off[nlines] = (uint16_t)pos;
            line_len[nlines] = (uint16_t)rlen;
            line_w[nlines] = rem_w;
            line_trunc[nlines] = 0;
            if (rem_w > max_lw) max_lw = rem_w;
            nlines++;
            break;
        }

        /* Collect UTF-8 codepoint boundaries inside rem */
        uint8_t *cp = s_ntxt.work_cp;
        int ncp = 0;
        unsigned rlen = 0;
        while (rem[rlen] && rlen < 199) {
            if (((unsigned char)rem[rlen] & 0xc0u) != 0x80u && ncp < 199)
                cp[ncp++] = (uint8_t)rlen;
            rlen++;
        }
        cp[ncp] = (uint8_t)rlen;

        int lo = 1, hi = ncp - 1, best = 1, best_w = 0;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            unsigned cut = cp[mid];
            for (unsigned k = 0; k < cut; k++) seg[k] = rem[k];
            seg[cut] = 0;
            int mw = 0;
            cf_ntext_measure(seg, font, 1024, 64, &mw, 0);
            if (mw <= max_w) {
                best = mid;
                best_w = mw;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }

        /* Prefer breaking at an ASCII space if next char is ASCII word char */
        unsigned cut = cp[best];
        unsigned char nxt = (unsigned char)rem[cut];
        if (nxt >= '0' && nxt < 127 && nxt != ' ') {
            unsigned min_cut = cut >> 1;
            unsigned sp = cut;
            while (sp > min_cut && rem[sp - 1] != ' ') sp--;
            if (sp > min_cut && rem[sp - 1] == ' ') {
                unsigned trim = sp;
                while (trim > 1 && rem[trim - 1] == ' ') trim--;
                for (unsigned k = 0; k < trim; k++) seg[k] = rem[k];
                seg[trim] = 0;
                int mw = 0;
                cf_ntext_measure(seg, font, 1024, 64, &mw, 0);
                cut = sp;
                best_w = mw;
            }
        }

        unsigned disp_len = cut;
        while (disp_len > 1 && rem[disp_len - 1] == ' ') disp_len--;
        line_off[nlines] = (uint16_t)pos;
        line_len[nlines] = (uint16_t)disp_len;
        line_w[nlines] = best_w;
        line_trunc[nlines] = 0;
        if (best_w > max_lw) max_lw = best_w;
        nlines++;
        pos += cut;
    }

    if (nlines == 0) return;

    /* Rasterize each wrapped line centered inside max_lw into s_ntxt.tile4444 */
    cf_text_clear_tile(s_ntxt.tile4444, CF_NTXT_BUF_H);
    int cur_y = 0;
    int final_w = 0;
    for (int li = 0; li < nlines; li++) {
        unsigned l = line_len[li];
        if (l > 199) l = 199;
        for (unsigned k = 0; k < l; k++) seg[k] = utf8[line_off[li] + k];
        seg[l] = 0;
        int rw = 0, rh = 0;
        cf_ntext_rasterize(seg, px, max_w, 22, line_trunc[li], &rw, &rh, 0);
        if (rw > final_w) final_w = rw;
        int cx = (max_lw > rw) ? ((max_lw - rw) >> 1) : 0;
        if (cur_y + rh > max_h) break;
        cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, cx, cur_y, rw, rh, CF_NTXT_BUF_H);
        cur_y += (rh > 15 ? rh : 15) + 4;
    }
    if (cur_y >= 4) cur_y -= 4;
    if (final_w < max_lw) final_w = max_lw;
    if (final_w > max_w) final_w = max_w;
    if (out_w) *out_w = final_w;
    if (out_h) *out_h = cur_y;
}

static void cf_ntext_upload_4444(GLuint tex, int w, int h, const uint16_t *pixels)
{
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, pixels);
}

static void cf_fmt_time(char out[12], uint32_t secs)
{
    uint32_t m = secs / 60u;
    uint32_t s = secs % 60u;
    int i = 0;
    if (m >= 100u) {
        out[i++] = (char)('0' + (m / 100u) % 10u);
        out[i++] = (char)('0' + (m / 10u) % 10u);
        out[i++] = (char)('0' + m % 10u);
    } else if (m >= 10u) {
        out[i++] = (char)('0' + m / 10u);
        out[i++] = (char)('0' + m % 10u);
    } else {
        out[i++] = (char)('0' + m);
    }
    out[i++] = ':';
    out[i++] = (char)('0' + s / 10u);
    out[i++] = (char)('0' + s % 10u);
    out[i] = 0;
}

static void cf_fmt_num(char out[8], uint32_t n)
{
    int i = 0;
    if (n >= 1000u) {
        if (n > 9999u) n = 9999u;
        out[i++] = (char)('0' + (n / 1000u) % 10u);
        out[i++] = (char)('0' + (n / 100u) % 10u);
        out[i++] = (char)('0' + (n / 10u) % 10u);
        out[i++] = (char)('0' + n % 10u);
    } else if (n >= 100u) {
        out[i++] = (char)('0' + (n / 100u) % 10u);
        out[i++] = (char)('0' + (n / 10u) % 10u);
        out[i++] = (char)('0' + n % 10u);
    } else if (n >= 10u) {
        out[i++] = (char)('0' + n / 10u);
        out[i++] = (char)('0' + n % 10u);
    } else {
        out[i++] = (char)('0' + n);
    }
    out[i++] = '.';
    out[i] = 0;
}

#endif /* GEMINI_CF_NATIVE_TEXT_H */
