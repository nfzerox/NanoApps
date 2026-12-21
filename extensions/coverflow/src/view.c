#include "coverflow.h"
#include "hb_sdk.h"
#include "return_path.h"
#include "gl.h"
#include "flow_core.h"
#include "cf_window_popup.h"
#include "pose.h"
#include "ui_assets.h"
#include "catalog.h"
#include "cf_native_text.h"
#include "texture_bank.h"
#include "cover_cache.h"

_Static_assert(CF_NTXT_BUF_W * CF_NTXT_BUF_H * sizeof(uint16_t) <= CF_ART_SCRATCH_BYTES,
               "page workspace must hold a packed multiline title");

#ifndef CF_TURN_INSET
#define CF_TURN_INSET .345f
#endif

/* ---- Interactive 3D Cover Flow session state (lives in .bss!) ---- */
enum { LANDSCAPE_TURN_US = 270000, TOUCH_FRAME_GAP_US = 500000 };

typedef struct {
    CFState flow;
    CFWindowPopup wpop;
    CFTrackWindow track_win;
    LabPose pose;
    uint32_t last_us;
    uint32_t elapsed_ms;
    uint32_t clock_remainder_us;
    uint32_t turn_started_us;
    int direction;
    int was_down;
    CFPlayingTrack playing;
    int wait_release;
    int turning;
    int full_title_active;
    int full_title_dirty;
    int full_title_row;
    uint64_t full_title_pid;
    char full_title_text[CF_STR_BYTES];
    float full_title_anchor;
    uint32_t title_press_ms;
    int transport_state;
    int transport_reported_state;
    int transport_touch;
    uint32_t transport_probe_us;
    int info_touch;
} cf_ui_state_t;

static cf_ui_state_t s_ui;
static const unsigned short s_triangles[] __attribute__((aligned(16))) = {0, 1, 2, 0, 2, 3};
static const unsigned short s_tri3[] __attribute__((aligned(16))) = {0, 1, 2};
static int    s_gl_tex_en;
static GLuint s_gl_tex_bound;


static cf_gl_bank_t bank;
static struct {
    CFReturnPath return_path;
    int active, pending_pop, pending_toggle_pause, pending_play;
    int pending_play_album, pending_play_row;
    uint64_t pending_play_pid;
    CFEntryClock entry_clock;
    CFStartupCache startup;
    CFExitPose exit_pose;
} session;

/* =========================================================================
 * GL Texture Management, Dynamic LRU Cover Cache & Dynamic Native Text
 * ========================================================================= */
static void upload_tex(GLuint texture, int size_w, int size_h, GLenum format,
                       GLenum type, const void *pixels)
{
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, format, size_w, size_h, 0, format, type, pixels);
}

static void bank_invalidate_caches(cf_gl_bank_t *bank)
{
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        bank->covers[i].album = -1;
        bank->covers[i].has_art = 0;
        bank->covers[i].last_use = 0;
        bank->captions[i].album = -1;
        bank->captions[i].last_use = 0;
    }
    bank->cover_clock = 0;
    bank->caption_clock = 0;
    bank->popup_album = -1;
    bank->popup_header_ready = 0;
    bank->popup_clock = 0;
    bank->pop_artist_w = bank->pop_artist_h = 0;
    bank->pop_title_w  = bank->pop_title_h  = 0;
    bank->pop_title_trunc = 0;
    for (int i = 0; i < CF_POPUP_BLK_SLOTS; i++) {
        bank->pop_blocks[i].block_idx = -1;
        bank->pop_blocks[i].last_use = 0;
    }
    bank->full_w = 0;
    bank->full_h = 0;
    bank->dyn_gen = s_dyn.generation;
}

static void bank_ensure_ready(cf_gl_bank_t *bank, void *ctx)
{
    if (bank->ready && bank->ctx == ctx) {
        if (bank->dyn_gen != s_dyn.generation)
            bank_invalidate_caches(bank);
        return;
    }

    glGenTextures(1, &bank->placeholder_tex);
    glGenTextures(1, &bank->panel_texture);
    glGenTextures(1, &bank->transport_texture);
    glGenTextures(1, &bank->info_texture);
    glGenTextures(1, &bank->popup_hdr_tex);
    glGenTextures(1, &bank->full_tex);
    for (int i = 0; i < CF_POPUP_BLK_SLOTS; i++) {
        glGenTextures(1, &bank->pop_blocks[i].tex);
        bank->pop_blocks[i].block_idx = -1;
        bank->pop_blocks[i].last_use = 0;
    }
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        glGenTextures(1, &bank->covers[i].tex);
        bank->covers[i].u_max = 1.f;
        bank->covers[i].v_max = 1.f;
        glGenTextures(1, &bank->captions[i].tex);
        bank->captions[i].w = bank->captions[i].h = 0;
        bank->captions[i].art_w = bank->captions[i].art_h = 0;
        bank->captions[i].trunc = 0;
    }

    upload_tex(bank->placeholder_tex, CF_PLACEHOLDER_SIZE, CF_PLACEHOLDER_SIZE,
               GL_RGB, GL_UNSIGNED_SHORT_5_6_5, placeholder_cover_pixels);
    upload_tex(bank->panel_texture, 64, 64, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, panel_pixels);
    upload_tex(bank->transport_texture, 32, 64, GL_RGBA, GL_UNSIGNED_BYTE, transport_pixels);
    upload_tex(bank->info_texture, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, info_icon_pixels);

    bank_invalidate_caches(bank);
    bank->ctx = ctx;
    bank->ready = 1;
}

/* The resident may reuse the canvas and its GL context after a pop.
 * Release this session's texture names while the final scene is current. */
static void bank_release(cf_gl_bank_t *bank, void *ctx)
{
    if (!bank->ready || bank->ctx != ctx) return;
    glBindTexture(GL_TEXTURE_2D, 0);
    glDeleteTextures(1, &bank->placeholder_tex);
    glDeleteTextures(1, &bank->panel_texture);
    glDeleteTextures(1, &bank->transport_texture);
    glDeleteTextures(1, &bank->info_texture);
    glDeleteTextures(1, &bank->popup_hdr_tex);
    glDeleteTextures(1, &bank->full_tex);
    for (int i = 0; i < CF_POPUP_BLK_SLOTS; i++)
        glDeleteTextures(1, &bank->pop_blocks[i].tex);
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        glDeleteTextures(1, &bank->covers[i].tex);
        glDeleteTextures(1, &bank->captions[i].tex);
    }
    bank->ready = 0;
    bank->ctx = NULL;
}

static GLuint cf_cover_get_tex(cf_gl_bank_t *bank, int album, float *u_max, float *v_max)
{
    int idx = cf_cover_find_slot(bank, album);
    if (idx >= 0) {
        bank->covers[idx].last_use = ++bank->cover_clock;
        if (bank->covers[idx].has_art) {
            *u_max = bank->covers[idx].u_max;
            *v_max = bank->covers[idx].v_max;
            return bank->covers[idx].tex;
        }
    }
    *u_max = 1.f;
    *v_max = 1.f;
    return bank->placeholder_tex;
}

static const cf_caption_slot_t *cf_find_caption_slot(const cf_gl_bank_t *bank, int album)
{
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        if (bank->captions[i].album == album) return &bank->captions[i];
    }
    return 0;
}

static const cf_caption_slot_t *cf_ensure_caption_slot(cf_gl_bank_t *bank, int album)
{
    if (album < 0 || (uint32_t)album >= cf_dyn_album_count()) return 0;
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        if (bank->captions[i].album == album) {
            bank->captions[i].last_use = ++bank->caption_clock;
            return &bank->captions[i];
        }
    }
    int victim = 0;
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        if (bank->captions[i].album < 0) { victim = i; break; }
        if (bank->captions[i].last_use < bank->captions[victim].last_use) victim = i;
    }
    cf_caption_slot_t *s = &bank->captions[victim];
    int w = 0, h = 0, aw = 0, ah = 0;
    uint8_t trunc = 0;
    cf_text_clear_tile(s_ntxt.tile4444, 64);

    /* Top band (y=0..31): Bold Album Title */
    cf_ntext_rasterize(cf_dyn_album_title(album), 15, 250, 26, 1, &w, &h, &trunc);
    cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, 0, 0, w, (h < 30 ? h : 30), 64);

    /* Bottom band (y=32..63): Subtle Artist Subtitle (iOS 6 dual-line style!) */
    cf_ntext_rasterize(cf_dyn_album_artist(album), 12, 240, 22, 1, &aw, &ah, 0);
    cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, 0, 32, aw, (ah < 30 ? ah : 30), 64);

    cf_ntext_upload_4444(s->tex, CF_NTXT_BUF_W, 64, s_ntxt.tile4444);
    s->album = album;
    s->last_use = ++bank->caption_clock;
    s->w = w;
    s->h = h;
    s->art_w = aw;
    s->art_h = ah;
    s->trunc = trunc;
    return s;
}

static int cf_popup_find_blk(const cf_gl_bank_t *bank, int block_idx)
{
    for (int i = 0; i < CF_POPUP_BLK_SLOTS; i++) {
        if (bank->pop_blocks[i].block_idx == block_idx) return i;
    }
    return -1;
}

/*
 * Per-block virtualized 4x3-row LRU popup builder (called strictly BEFORE glClear!).
 * Every texture is 256x64 RGBA4444 (32 KB, 4:1 PowerVR hardware-safe):
 *  - popup_hdr_tex (32 KB): album artist + title (uploaded ONCE on open!)
 *  - pop_blocks[4] (4 x 32 KB = 128 KB): 12 cached rows in 3-row blocks
 * Scrolling 1 new block uploads only 32 KB (8x smaller than v11's 256 KB full atlas!),
 * displays authentic per-disc native track numbers, and supports unlimited tracks!
 */
/* A back-swipe preview may redraw cached rows but cannot change the
 * native album filter while the covering player still owns the UI. */
static void cf_popup_prepare(cf_gl_bank_t *bank, int album, CFReadRows read_rows)
{
    if (album < 0 || (uint32_t)album >= cf_dyn_album_count()) return;
    uint32_t total = s_ui.wpop.snap.total;
    if (total == 0) return;

    if (bank->popup_album != album) {
        bank->popup_album = album;
        bank->popup_header_ready = 0;
        bank->popup_clock = 0;
        bank->pop_artist_w = bank->pop_artist_h = 0;
        bank->pop_title_w  = bank->pop_title_h  = 0;
        bank->pop_title_trunc = 0;
        for (int i = 0; i < CF_POPUP_BLK_SLOTS; i++) {
            bank->pop_blocks[i].block_idx = -1;
            bank->pop_blocks[i].last_use = 0;
        }
    }

    if (!bank->popup_header_ready) {
        int w = 0, h = 0;
        uint8_t ttrunc = 0;
        cf_text_clear_tile(s_ntxt.tile4444, CF_POPUP_BLK_H);
        cf_ntext_rasterize(cf_dyn_album_artist(album), 12, 216, 16, 1, &w, &h, 0);
        cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, 0, 0, w, h, CF_POPUP_BLK_H);
        bank->pop_artist_w = (uint16_t)w;
        bank->pop_artist_h = (uint16_t)h;

        w = 0; h = 0;
        cf_ntext_rasterize(cf_dyn_album_title(album), 14, 216, 18, 1, &w, &h, &ttrunc);
        cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, 0, CF_POPUP_STRIP_H, w, h, CF_POPUP_BLK_H);
        bank->pop_title_w = (uint16_t)w;
        bank->pop_title_h = (uint16_t)h;
        bank->pop_title_trunc = ttrunc;

        cf_ntext_upload_4444(bank->popup_hdr_tex, CF_POPUP_BLK_W, CF_POPUP_BLK_H, s_ntxt.tile4444);
        bank->popup_header_ready = 1;
        return; /* spread header vs row-block work across frames -> zero flip hitch! */
    }

    /* Pull ONLY the visible window (<=12 rows) through the shared CFTrackWindow! */
    uint32_t first = 0, last = 0;
    if (!cf_wpop_ensure_visible(&s_ui.wpop, &s_ui.track_win,
                                read_rows, 0, &first, &last))
        return;

    int first_blk = (int)(first / CF_POPUP_BLK_ROWS);
    int last_blk  = (int)(last  / CF_POPUP_BLK_ROWS);

    /* Touch already-cached visible blocks so LRU never evicts an on-screen block */
    for (int b = first_blk; b <= last_blk; b++) {
        int si = cf_popup_find_blk(bank, b);
        if (si >= 0) bank->pop_blocks[si].last_use = ++bank->popup_clock;
    }

    /* Rasterize & upload at most 1 missing 3-row block (32 KB RGBA4444) per frame! */
    char nbuf[8], tbuf[12];
    for (int b = first_blk; b <= last_blk; b++) {
        if (cf_popup_find_blk(bank, b) >= 0) continue;

        /* Ensure all rows in block `b` exist in the shared CFTrackWindow before rasterizing */
        uint32_t blk_first = (uint32_t)b * CF_POPUP_BLK_ROWS;
        uint32_t blk_cnt = (blk_first < total) ? (total - blk_first) : 0u;
        if (blk_cnt > CF_POPUP_BLK_ROWS) blk_cnt = CF_POPUP_BLK_ROWS;
        if (blk_cnt > 0 && !cf_window_load(&s_ui.track_win, s_ui.wpop.snap,
                                           blk_first, blk_cnt, read_rows, 0))
            break;

        int victim = 0;
        for (int s = 0; s < CF_POPUP_BLK_SLOTS; s++) {
            if (bank->pop_blocks[s].block_idx < 0) { victim = s; break; }
            if (bank->pop_blocks[s].last_use < bank->pop_blocks[victim].last_use) victim = s;
        }

        cf_popup_blk_slot_t *blk = &bank->pop_blocks[victim];
        blk->block_idx = (int16_t)b;
        blk->last_use = ++bank->popup_clock;
        cf_text_clear_tile(s_ntxt.tile4444, CF_POPUP_BLK_H);

        for (int sub = 0; sub < CF_POPUP_BLK_ROWS; sub++) {
            uint32_t r = blk_first + (uint32_t)sub;
            cf_popup_row_meta_t *rm = &blk->rows[sub];
            rm->pid = 0;
            rm->num_w = rm->num_h = rm->title_w = rm->title_h = rm->time_w = rm->time_h = rm->title_trunc = 0;
            if (r >= total) continue;

            const CFWindowRow *trk = cf_window_row(&s_ui.track_win, s_ui.wpop.snap, r);
            if (!trk) continue;
            rm->pid = trk->pid;
            int strip_y = sub * CF_POPUP_STRIP_H;
            int w = 0, h = 0;
            uint8_t trunc = 0;

            /* Authentic iOS 6 per-disc native track number (allow_trunc=0 -> fast path!) */
            cf_fmt_num(nbuf, trk->disc_track ? (uint32_t)trk->disc_track : (r + 1u));
            cf_ntext_rasterize(nbuf, 13, 34, 18, 0, &w, &h, 0);
            cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, CF_STRIP_NUM_X, strip_y, w, h, CF_POPUP_BLK_H);
            rm->num_w = (uint8_t)w;
            rm->num_h = (uint8_t)h;

            w = 0; h = 0; trunc = 0;
            cf_ntext_rasterize(trk->title, 13, 156, 18, 1, &w, &h, &trunc);
            cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, CF_STRIP_TITLE_X, strip_y, w, h, CF_POPUP_BLK_H);
            rm->title_w = (uint8_t)w;
            rm->title_h = (uint8_t)h;
            rm->title_trunc = trunc;

            w = 0; h = 0;
            cf_fmt_time(tbuf, trk->seconds);
            cf_ntext_rasterize(tbuf, 12, 40, 18, 0, &w, &h, 0);
            cf_text_blit(s_ntxt.argb, s_ntxt.tile4444, CF_STRIP_TIME_X, strip_y, w, h, CF_POPUP_BLK_H);
            rm->time_w = (uint8_t)w;
            rm->time_h = (uint8_t)h;
        }

        cf_ntext_upload_4444(blk->tex, CF_POPUP_BLK_W, CF_POPUP_BLK_H, s_ntxt.tile4444);
        break; /* 1 block (32 KB) per frame keeps scrolling & flipping buttery smooth */
    }
}

static void cf_ensure_full_title_tex(cf_gl_bank_t *bank)
{
    if (!s_ui.full_title_active || !s_ui.full_title_dirty) return;
    int w = 0, h = 0;
    cf_ntext_rasterize_multiline_4444(s_ui.full_title_text, 14, 244, 120, &w, &h);
    if (w && h) cf_ntext_upload_4444(bank->full_tex, CF_NTXT_BUF_W, CF_NTXT_BUF_H, s_ntxt.tile4444);
    bank->full_w = w;
    bank->full_h = h;
    s_ui.full_title_dirty = 0;
}

/* =========================================================================
 * GL Primitives & 3D Cover Flow Renderer
 * ========================================================================= */
static void paint(GLuint texture, const float *xyz, const float *uv, const uint8_t *rgba)
{
    if (texture) {
        if (!s_gl_tex_en) {
            glEnable(GL_TEXTURE_2D);
            s_gl_tex_en = 1;
        }
        if (s_gl_tex_bound != texture) {
            glBindTexture(GL_TEXTURE_2D, texture);
            s_gl_tex_bound = texture;
        }
    } else if (s_gl_tex_en) {
        glDisable(GL_TEXTURE_2D);
        s_gl_tex_en = 0;
    }
    glVertexPointer(3, GL_FLOAT, 0, xyz);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, rgba);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, s_triangles);
}

static void box(GLuint texture, float x, float y, float w, float h,
                float u0, float v0, float u1, float v1, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    float xyz[12] = {x, y, 0, x + w, y, 0, x + w, y + h, 0, x, y + h, 0};
    float uv[8]   = {u0, v0, u1, v0, u1, v1, u0, v1};
    uint8_t rgba[16] __attribute__((aligned(4)));
    for (int k = 0; k < 4; ++k) {
        rgba[4 * k]     = (uint8_t)(color >> 24);
        rgba[4 * k + 1] = (uint8_t)(color >> 16);
        rgba[4 * k + 2] = (uint8_t)(color >> 8);
        rgba[4 * k + 3] = (uint8_t)(color);
    }
    paint(texture, xyz, uv, rgba);
}

static void solid(float x, float y, float w, float h, uint32_t color)
{
    box(0, x, y, w, h, 0, 0, 0, 0, color);
}

static void draw_play_tri(float x, float cy, float clip_top, float clip_bottom, uint32_t color)
{
    if (cy + 5.f <= clip_top || cy - 5.f >= clip_bottom) return;
    if (cy - 5.f >= clip_top && cy + 5.f <= clip_bottom) {
        float xyz[9] = { x, cy - 5.f, 0, x + 10.f, cy, 0, x, cy + 5.f, 0 };
        static const float uv[6] = { 0, 0, 0, 0, 0, 0 };
        uint8_t rgba[12] __attribute__((aligned(4)));
        for (int k = 0; k < 3; ++k) {
            rgba[4 * k]     = (uint8_t)(color >> 24);
            rgba[4 * k + 1] = (uint8_t)(color >> 16);
            rgba[4 * k + 2] = (uint8_t)(color >> 8);
            rgba[4 * k + 3] = (uint8_t)(color);
        }
        if (s_gl_tex_en) {
            glDisable(GL_TEXTURE_2D);
            s_gl_tex_en = 0;
        }
        glVertexPointer(3, GL_FLOAT, 0, xyz);
        glTexCoordPointer(2, GL_FLOAT, 0, uv);
        glColorPointer(4, GL_UNSIGNED_BYTE, 0, rgba);
        glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, s_tri3);
        return;
    }
    for (int k = 0; k < 11; ++k) {
        float py = cy - 5.f + k;
        if (py >= clip_top && py + 1.f <= clip_bottom)
            solid(x, py, 10.f - (k < 5 ? 5 - k : k - 5) * 2.f, 1.f, color);
    }
}

static void draw_popup_band(GLuint tex, int ax, int ay, int rw, int rh,
                            float x, float y, int align, float clip_top, float clip_bottom)
{
    if (!tex || rw <= 0 || rh <= 0) return;
    float w = (float)rw, h = (float)rh;
    float top = y < clip_top ? clip_top : y;
    float end = y + h > clip_bottom ? clip_bottom : y + h;
    if (end <= top) return;
    box(tex, x - w * align * .5f, top, w, end - top,
        (float)ax / CF_POPUP_BLK_W, ((float)ay + top - y) / CF_POPUP_BLK_H,
        (float)(ax + rw) / CF_POPUP_BLK_W, ((float)ay + end - y) / CF_POPUP_BLK_H, 0xffffffffu);
}

static void refresh_transport_and_playing(uint32_t now)
{
    int old_album = s_ui.playing.album;
    s_ui.transport_state = s_ui.transport_reported_state = cf_dyn_get_transport_state();
    s_ui.playing = cf_dyn_observe_playing();
    int pa = s_ui.playing.album;
    if (pa >= 0) {
        /* If track auto-advanced or changed via headphone remote while user was viewing
         * the previously playing album, smoothly glide Cover Flow to the new album! */
        if (old_album >= 0 && pa != old_album && old_album == s_ui.flow.selected &&
            !s_ui.flow.pressed && !s_ui.was_down && s_ui.wpop.phase == CFP_CLOSED) {
            s_ui.flow.selected = pa;
            s_ui.flow.target = (float)pa;
        }
    }
    s_ui.transport_probe_us = now;
}

static int handle_transport(float x, float y, int down)
{
    int inside = x >= 0 && x < 49 && y >= CF_HEIGHT - 48 && y < CF_HEIGHT;
    if (down && !s_ui.was_down && inside) s_ui.transport_touch = 1;
    if (!s_ui.transport_touch) return 0;
    if (!inside) s_ui.transport_touch = 2;
    if (!down) {
        if (s_ui.transport_touch == 1) {
            session.pending_toggle_pause = 1;
        }
        s_ui.transport_touch = 0;
    }
    return 1;
}

static void open_album(int id);

static int handle_info_button(float x, float y, int down)
{
    int inside = x >= CF_WIDTH - 49 && x < CF_WIDTH && y >= CF_HEIGHT - 48 && y < CF_HEIGHT;
    if (down && !s_ui.was_down && inside) s_ui.info_touch = 1;
    if (!s_ui.info_touch) return 0;
    if (!inside) s_ui.info_touch = 2;
    if (!down) {
        if (s_ui.info_touch == 1) {
            if (s_ui.wpop.phase == CFP_CLOSED) open_album(s_ui.flow.selected);
            else if (s_ui.wpop.phase == CFP_LIST) cf_wpop_close(&s_ui.wpop);
        }
        s_ui.info_touch = 0;
    }
    return 1;
}

static void draw_transport(const cf_gl_bank_t *bank)
{
    float top = s_ui.transport_state == 0 ? .5f : 0;
    uint32_t tint = s_ui.transport_state == 0 || s_ui.transport_state == 1 ? 0xffffffffu : 0xc0c0c0d0u;
    box(bank->transport_texture, 9, CF_HEIGHT - 39, 32, 32, 0, top, 1, top + .5f, tint);
    uint32_t info_tint = (s_ui.info_touch == 1) ? 0xb0d8ffffu : 0xffffffffu;
    box(bank->info_texture, CF_WIDTH - 41, CF_HEIGHT - 39, 32, 32, 0, 0, 1, 1, info_tint);
}

static int handle_title_hold(const cf_gl_bank_t *bank, float x, float y, int down, float dt)
{
    if (s_ui.full_title_active) {
        if (!down) {
            s_ui.full_title_active = 0;
            s_ui.full_title_row = -1;
            s_ui.full_title_pid = 0;
            return 1;
        }
        /* True iOS 6 long-press edge auto-scroll & live callout update via shared CFTrackWindow! */
        if (s_ui.full_title_row >= 0 && s_ui.wpop.phase == CFP_LIST) {
            float limit = cf_wpop_limit(&s_ui.wpop);
            if (limit > 0.f) {
                if (y < CFP_BODY_TOP + 22.f) {
                    s_ui.wpop.scroll -= 160.f * dt;
                    if (s_ui.wpop.scroll < 0.f) s_ui.wpop.scroll = 0.f;
                } else if (y > CFP_BODY_BOTTOM - 22.f) {
                    s_ui.wpop.scroll += 160.f * dt;
                    if (s_ui.wpop.scroll > limit) s_ui.wpop.scroll = limit;
                }
            }
            int nr = cf_wpop_row_at(&s_ui.wpop, x, y);
            if (nr >= 0 && (uint32_t)nr < s_ui.wpop.snap.total) {
                s_ui.full_title_anchor = CFP_BODY_TOP - s_ui.wpop.scroll + (nr + .5f) * CFP_ROW_HEIGHT;
                const CFWindowRow *trk = cf_wpop_fetch_row(&s_ui.wpop, &s_ui.track_win,
                                                           (uint32_t)nr, cf_dyn_read_window_rows, 0);
                if (trk && (nr != s_ui.full_title_row || trk->pid != s_ui.full_title_pid)) {
                    cf_str_copy_clean(s_ui.full_title_text, trk->title, sizeof(s_ui.full_title_text));
                    s_ui.full_title_row = nr;
                    s_ui.full_title_pid = trk->pid;
                    s_ui.full_title_dirty = 1;
                }
            }
        }
        return 1;
    }
    if (!down) return 0;
    if (!s_ui.was_down) s_ui.title_press_ms = s_ui.elapsed_ms;
    if ((uint32_t)(s_ui.elapsed_ms - s_ui.title_press_ms) < 500u) return 0;

    if (s_ui.wpop.phase == CFP_LIST && s_ui.wpop.pressed && !s_ui.wpop.drag && !s_ui.wpop.braking &&
        x >= s_ui.wpop.down_x - 5 && x <= s_ui.wpop.down_x + 5 &&
        y >= s_ui.wpop.down_y - 5 && y <= s_ui.wpop.down_y + 5) {
        int album = (int)s_ui.wpop.snap.album - 1;
        if (s_ui.wpop.press_row >= 0 && cf_wpop_row_at(&s_ui.wpop, x, y) == s_ui.wpop.press_row) {
            int ridx = s_ui.wpop.press_row;
            int bi = (bank->popup_album == album) ? cf_popup_find_blk(bank, ridx / CF_POPUP_BLK_ROWS) : -1;
            int sub = ridx % CF_POPUP_BLK_ROWS;
            if (album >= 0 && (uint32_t)album < cf_dyn_album_count() &&
                ridx >= 0 && (uint32_t)ridx < s_ui.wpop.snap.total &&
                bi >= 0 && bank->pop_blocks[bi].rows[sub].title_trunc) {
                const CFWindowRow *trk = cf_wpop_fetch_row(&s_ui.wpop, &s_ui.track_win,
                                                           (uint32_t)ridx, cf_dyn_read_window_rows, 0);
                if (trk) {
                    cf_str_copy_clean(s_ui.full_title_text, trk->title, sizeof(s_ui.full_title_text));
                    s_ui.full_title_anchor = CFP_BODY_TOP - s_ui.wpop.scroll + (ridx + .5f) * CFP_ROW_HEIGHT;
                    s_ui.full_title_active = 1;
                    s_ui.full_title_dirty = 1;
                    s_ui.full_title_row = ridx;
                    s_ui.full_title_pid = trk->pid;
                    s_ui.wpop.pressed = 0;
                    s_ui.wpop.press_row = -1;
                    s_ui.wpop.press_pid = 0;
                }
            }
        } else if (album >= 0 && (uint32_t)album < cf_dyn_album_count() &&
                   bank->popup_album == album && bank->popup_header_ready && bank->pop_title_trunc &&
                   s_ui.wpop.down_x >= CFP_LEFT && s_ui.wpop.down_x < CFP_HEADER_ACTION_LEFT &&
                   s_ui.wpop.down_y >= CFP_TOP && s_ui.wpop.down_y < CFP_BODY_TOP) {
            /* Long-press on truncated blue header album title -> multi-line full album title callout! */
            cf_str_copy_clean(s_ui.full_title_text, cf_dyn_album_title(album), sizeof(s_ui.full_title_text));
            s_ui.full_title_anchor = CFP_BODY_TOP;
            s_ui.full_title_active = 1;
            s_ui.full_title_dirty = 1;
            s_ui.full_title_row = -1;
            s_ui.full_title_pid = 0;
            s_ui.wpop.pressed = 0;
            s_ui.wpop.press_row = -1;
            s_ui.wpop.press_pid = 0;
        }
    } else if (s_ui.wpop.phase == CFP_CLOSED && s_ui.flow.pressed && !s_ui.flow.axis && !s_ui.flow.braking &&
               x >= s_ui.flow.down_x - 5 && x <= s_ui.flow.down_x + 5 &&
               y >= s_ui.flow.down_y - 5 && y <= s_ui.flow.down_y + 5) {
        int album = s_ui.flow.selected;
        const cf_caption_slot_t *cs = cf_find_caption_slot(bank, album);
        float half = cs ? (cs->w * .5f + 8) : 60.f;
        if (album >= 0 && (uint32_t)album < cf_dyn_album_count() &&
            cs && cs->trunc &&
            s_ui.flow.down_y >= 195 && s_ui.flow.down_y < 238 &&
            s_ui.flow.down_x >= CF_WIDTH * .5f - half && s_ui.flow.down_x <= CF_WIDTH * .5f + half) {
            cf_str_copy_clean(s_ui.full_title_text, cf_dyn_album_title(album), sizeof(s_ui.full_title_text));
            s_ui.full_title_anchor = 200;
            s_ui.full_title_active = 1;
            s_ui.full_title_dirty = 1;
            s_ui.full_title_row = -1;
            s_ui.full_title_pid = 0;
            cf_cancel(&s_ui.flow);
        }
    }
    return s_ui.full_title_active;
}

static void draw_full_title(const cf_gl_bank_t *bank)
{
    if (bank->full_w <= 0 || bank->full_h <= 0) return;
    float width = bank->full_w + 22;
    float height = bank->full_h + 16;
    float x = (CF_WIDTH - width) * .5f;
    float y = s_ui.full_title_anchor - height - 12;
    if (y < 6) y = s_ui.full_title_anchor + 12;
    if (y + height > CF_HEIGHT - 6) y = CF_HEIGHT - 6 - height;
    if (y < 6) y = 6;
    solid(x, y, width, height, 0xb4b6bcffu);
    solid(x + 1, y + 1, width - 2, height - 2, 0x24262bf5u);
    box(bank->full_tex, x + 11, y + 8, (float)bank->full_w, (float)bank->full_h,
        0, 0, (float)bank->full_w / CF_NTXT_BUF_W, (float)bank->full_h / CF_NTXT_BUF_H, 0xffffffffu);
}

static void draw_cover(cf_gl_bank_t *bank, int id, int reflection)
{
    CFVertex quad[4];
    float xyz[12], uv[8];
    uint8_t colors[16] __attribute__((aligned(4)));
    float u_max = 1.f, v_max = 1.f;
    GLuint tex = cf_cover_get_tex(bank, id, &u_max, &v_max);
    cf_quad(&s_ui.flow, id, reflection, quad);
    for (int k = 0; k < 4; ++k) {
        xyz[3 * k] = quad[k].x; xyz[3 * k + 1] = quad[k].y; xyz[3 * k + 2] = quad[k].z;
        uv[2 * k] = quad[k].u * u_max; uv[2 * k + 1] = quad[k].v * v_max;
        uint8_t shade = reflection ? 255 : (uint8_t)(quad[k].alpha * 255);
        colors[4 * k] = colors[4 * k + 1] = colors[4 * k + 2] = shade;
        colors[4 * k + 3] = reflection ? (uint8_t)(quad[k].alpha * 255) : 255;
    }
    paint(tex, xyz, uv, colors);
}

static void project(int w, int h, float turn, int perspective, float z_cam)
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    if (w < h && turn < 1.f) {
        const float aspect = (float)h / w;
        const float eased = turn * turn * (3.f - 2.f * turn);
        const float arc = 4.f * eased * (1.f - eased);
        const float scale = 1.f - CF_TURN_INSET * arc * (2.f - arc);
        glScalef(scale * aspect, scale, 1);
        glRotatef(s_ui.direction * 180.f * eased, 0, 0, 1);
        glScalef(1.f / aspect, 1, 1);
        glRotatef(-s_ui.direction * 90.f, 0, 0, 1);
    } else if (w < h) {
        glRotatef(s_ui.direction * 90.f, 0, 0, 1);
    }
    if (perspective) glFrustumf(-36, 36, -20, 20, 100, 2000);
    else glOrthof(0, CF_WIDTH, CF_HEIGHT, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    if (perspective) glTranslatef(0, 0, z_cam);
}

static void draw_rows(const cf_gl_bank_t *bank, int album)
{
    const float left = CFP_LEFT + 1, right = CFP_RIGHT - 1, body = CFP_BODY_TOP;
    const float title_left = CFP_LEFT + 54, time_left = CFP_RIGHT - 54;
    const int n = (int)s_ui.wpop.snap.total;
    if (n <= 0) return;

    /* Pass 1: ALL untextured geometry batched together (O(visible) even for 1,200+ tracks!) */
    float vis_top = body - s_ui.wpop.scroll;
    float vis_end = vis_top + (float)n * CFP_ROW_HEIGHT;
    if (vis_top < body) vis_top = body;
    if (vis_end > CFP_BODY_BOTTOM) vis_end = CFP_BODY_BOTTOM;
    if (vis_end > vis_top) {
        solid(left, vis_top, right - left, vis_end - vis_top, 0xffffff14u);
        solid(title_left, vis_top, 1, vis_end - vis_top, 0xffffff27u);
        solid(time_left, vis_top, 1, vis_end - vis_top, 0xffffff27u);
    }

    int i0 = (int)(s_ui.wpop.scroll / CFP_ROW_HEIGHT) - 1;
    if (i0 < 0) i0 = 0;
    float y = body - s_ui.wpop.scroll + (float)i0 * CFP_ROW_HEIGHT;
    for (int i = i0; i < n && y < CFP_BODY_BOTTOM; ++i, y += CFP_ROW_HEIGHT) {
        const float bottom = y + CFP_ROW_HEIGHT;
        if (bottom <= body) continue;
        if (bottom <= CFP_BODY_BOTTOM)
            solid(left, bottom - 1, right - left, 1, 0xffffff2du);
    }

    const float limit = cf_wpop_limit(&s_ui.wpop);
    if (limit > 0.f) {
        const float fraction = s_ui.wpop.scroll < 0.f ? 0.f : s_ui.wpop.scroll > limit ? 1.f : s_ui.wpop.scroll / limit;
        solid(right - 3, body + 3 + fraction * (CFP_BODY_BOTTOM - body - 40), 2, 34, 0xffffff58u);
    }

    /* Pass 2: ALL textured text strips (3 consecutive rows share 1 block texture -> ~2 binds total!) */
    if (bank->popup_album != album) return;
    y = body - s_ui.wpop.scroll + (float)i0 * CFP_ROW_HEIGHT;
    for (int i = i0; i < n && y < CFP_BODY_BOTTOM; ++i, y += CFP_ROW_HEIGHT) {
        const float bottom = y + CFP_ROW_HEIGHT;
        if (bottom <= body) continue;
        int bi = cf_popup_find_blk(bank, i / CF_POPUP_BLK_ROWS);
        if (bi < 0) continue;
        int sub = i % CF_POPUP_BLK_ROWS;
        int strip_y = sub * CF_POPUP_STRIP_H;
        const cf_popup_blk_slot_t *blk = &bank->pop_blocks[bi];
        const cf_popup_row_meta_t *rm  = &blk->rows[sub];

        if (cf_playing_matches_row(s_ui.playing, album, rm->pid)) {
            draw_play_tri(left + 12, y + CFP_ROW_HEIGHT * .5f, body, CFP_BODY_BOTTOM, 0x66affbffu);
        } else {
            draw_popup_band(blk->tex, CF_STRIP_NUM_X, strip_y, rm->num_w, rm->num_h,
                            left + 11, y + (CFP_ROW_HEIGHT - rm->num_h) * .5f, 0, body, CFP_BODY_BOTTOM);
        }
        draw_popup_band(blk->tex, CF_STRIP_TITLE_X, strip_y, rm->title_w, rm->title_h,
                        title_left + 8, y + (CFP_ROW_HEIGHT - rm->title_h) * .5f, 0, body, CFP_BODY_BOTTOM);
        draw_popup_band(blk->tex, CF_STRIP_TIME_X, strip_y, rm->time_w, rm->time_h,
                        right - 7, y + (CFP_ROW_HEIGHT - rm->time_h) * .5f, 2, body, CFP_BODY_BOTTOM);
    }
}

static void draw_flip(cf_gl_bank_t *bank, int album)
{
    const float progress = s_ui.wpop.progress;
    const float p = progress * progress * (3 - 2 * progress);
    const float scale_x = 1.f + (146.f / (CFP_RIGHT - CFP_LEFT) - 1.f) * (1 - p);
    const float scale_y = 1.f + (146.f / (CFP_BOTTOM - CFP_TOP) - 1.f) * (1 - p);
    const float center = (CFP_LEFT + CFP_RIGHT) * .5f;
    const float middle = (CFP_TOP + CFP_BOTTOM) * .5f;
    glTranslatef(center - CF_WIDTH * .5f, CF_HEIGHT * .5f - (100 + (middle - 100) * p), 0);
    glRotatef(180.f * (p < .5f ? p : p - 1), 0, 1, 0);
    glScalef(scale_x, -scale_y, 1);
    glTranslatef(-center, -middle, 0);

    float u_max = 1.f, v_max = 1.f;
    GLuint cov = cf_cover_get_tex(bank, album, &u_max, &v_max);
    if (p < .5f) {
        box(cov, CFP_LEFT, CFP_TOP, CFP_RIGHT - CFP_LEFT, CFP_BOTTOM - CFP_TOP,
            0, 0, u_max, v_max, 0xffffffffu);
        return;
    }

    const float left = CFP_LEFT + 1, header = CFP_BODY_TOP - CFP_TOP - 1;
    solid(CFP_LEFT, CFP_TOP, CFP_RIGHT - CFP_LEFT, CFP_BOTTOM - CFP_TOP, 0xe8e8e8ffu);
    box(bank->panel_texture, left, CFP_TOP + 1, CFP_RIGHT - CFP_LEFT - 2, header,
        0, 0, 1, 12.5f / 64, 0xffffffffu);
    box(bank->panel_texture, left, CFP_BODY_TOP, CFP_RIGHT - CFP_LEFT - 2, CFP_BODY_BOTTOM - CFP_BODY_TOP - 1,
        0, 13.5f / 64, 1, 1, 0xffffffffu);
    box(cov, CFP_RIGHT - 1 - header, CFP_TOP + 1, header, header, 0, 0, u_max, v_max, 0xffffffffu);
    if (bank->popup_album == album && bank->popup_header_ready) {
        draw_popup_band(bank->popup_hdr_tex, 0, 0, bank->pop_artist_w, bank->pop_artist_h,
                        left + 7, CFP_TOP + 6, 0, CFP_TOP, CFP_BODY_TOP);
        draw_popup_band(bank->popup_hdr_tex, 0, CF_POPUP_STRIP_H, bank->pop_title_w, bank->pop_title_h,
                        left + 7, CFP_TOP + 23, 0, CFP_TOP, CFP_BODY_TOP);
    }
    draw_rows(bank, album);
}

static void open_album(int id)
{
    CFAlbumSnapshot snap = cf_dyn_album_snapshot(id);
    if (!snap.generation || !snap.album || !snap.total) return;
    int init_row = (id == s_ui.playing.album && s_ui.playing.row >= 0 &&
                    (uint32_t)s_ui.playing.row < snap.total) ? s_ui.playing.row : -1;
    cf_wpop_open(&s_ui.wpop, &s_ui.track_win, snap, init_row, cf_dyn_read_window_rows, 0);
}

static void cancel_interrupted_touch(void)
{
    /* The host can cancel input while the first native slide is settling. */
    if (session.startup.cursor) session.startup.done = 1;
    cf_exit_interrupt(&session.exit_pose);
    if (s_ui.flow.pressed) cf_cancel(&s_ui.flow);
    if (s_ui.wpop.pressed) {
        s_ui.wpop.pressed = 0;
        s_ui.wpop.press_row = -1;
        s_ui.wpop.press_pid = 0;
        s_ui.wpop.velocity = 0.f;
    }
    s_ui.wpop.blocked_touch = 0;
    s_ui.full_title_active = 0;
    s_ui.full_title_row = -1;
    s_ui.full_title_pid = 0;
    s_ui.transport_touch = 0;
    s_ui.info_touch = 0;
    s_ui.wait_release = 1;
}

static void cf_session_reset(int sync_playing_album)
{
    uint32_t acnt = cf_dyn_album_count();
    int count = (int)acnt;
    if (count < 1) count = 1;
    s_ui.direction = 0;
    cf_reset(&s_ui.flow, count);
    cf_wpop_reset(&s_ui.wpop);
    cf_zero_bytes(&s_ui.track_win, (uint32_t)sizeof(s_ui.track_win));
    s_ui.was_down = 0;
    s_ui.turning = 0;
    s_ui.wait_release = 1;
    s_ui.elapsed_ms = 0;
    s_ui.clock_remainder_us = 0;
    s_ui.playing = (CFPlayingTrack){ .album = -1, .row = -1 };
    s_ui.full_title_active = 0;
    s_ui.full_title_dirty = 0;
    s_ui.full_title_row = -1;
    s_ui.full_title_pid = 0;
    s_ui.last_us = hb_time_uptime_us();
    s_ui.transport_state = s_ui.transport_reported_state = -1;
    s_ui.transport_probe_us = s_ui.last_us - 250000u;
    s_ui.transport_touch = 0;
    s_ui.info_touch = 0;

    if (sync_playing_album && acnt > 0) {
        s_ui.playing = cf_dyn_observe_playing();
        int pa = s_ui.playing.album;
        if (pa >= 0 && (uint32_t)pa < acnt) {
            s_ui.flow.selected = pa;
            s_ui.flow.position = (float)pa;
            s_ui.flow.target = (float)pa;
        }
    }
}

static void cf_render_frame(int w, int h, cf_gl_bank_t *bank, void *ctx, const hb_spoint_t *input)
{
    hb_spoint_t touch = input ? *input : (hb_spoint_t){0};
    if (w <= 0 || h <= 0 || cf_dyn_album_count() == 0) return;
    cf_dyn_frame_io_begin();
    uint32_t now = hb_time_uptime_us();
    uint32_t entry_age = 0;
    if (session.entry_clock.started)
        entry_age = cf_entry_frame_age(&session.entry_clock, now);
    else
        s_ui.last_us = now;
    uint32_t delta = now - s_ui.last_us;
    s_ui.last_us = now;
    if (delta >= TOUCH_FRAME_GAP_US) cancel_interrupted_touch();
    if (delta > 100000u) delta = 100000u;
    uint32_t tick = s_ui.clock_remainder_us + delta;
    s_ui.elapsed_ms += tick / 1000u;
    s_ui.clock_remainder_us = tick % 1000u;
    float dt = delta * .000001f;

    int32_t xyz[3] = {0, 0, 0};
    hb_accel_read_raw(xyz);
    if (!session.entry_clock.started)
        s_ui.direction = cf_entry_pose(&s_ui.pose, xyz, s_ui.direction);

    /* A preview has no input owner. Its elapsed time cannot qualify a return. */
    int interactive = input && entry_age >= CF_ENTRY_GUARD_US &&
                      !touch.down && !s_ui.was_down && !s_ui.turning;
    if (cf_exit_update(&session.exit_pose, now, xyz, interactive))
        session.pending_pop = 1;

    int wanted = lab_pose_update(&s_ui.pose, now, xyz[0], xyz[1], xyz[2], 1, touch.down || s_ui.was_down);
    int portrait = w < h;
    if (wanted != s_ui.direction) {
        s_ui.turn_started_us = now;
        s_ui.turning = portrait;
        s_ui.direction = wanted;
    }
    uint32_t turn_age = now - s_ui.turn_started_us;
    if (!portrait || turn_age >= LANDSCAPE_TURN_US) s_ui.turning = 0;
    float turn = s_ui.turning ? (float)turn_age / LANDSCAPE_TURN_US : 1.f;
    int ignore_touch = !input || s_ui.turning || s_ui.wait_release || (session.exit_pose.phase == CF_EXIT_FADE);
    s_ui.wait_release = !input || (ignore_touch && touch.down);

    float u = (touch.x + .5f) / w, v = (touch.y + .5f) / h;
    float x = CF_WIDTH * (portrait ? (s_ui.direction == 1 ? 1 - v : v) : u);
    float y = CF_HEIGHT * (portrait ? (s_ui.direction == 1 ? u : 1 - u) : v);

    if (!ignore_touch && handle_transport(x, y, touch.down)) ignore_touch = 1;
    if (!ignore_touch && handle_info_button(x, y, touch.down)) ignore_touch = 1;
    if (!ignore_touch && handle_title_hold(bank, x, y, touch.down, dt)) ignore_touch = 1;

    if (s_ui.wpop.phase != CFP_CLOSED) {
        int cur_alb = (int)s_ui.wpop.snap.album - 1;
        CFAlbumSnapshot live_snap = cf_dyn_album_snapshot(cur_alb);
        if (!ignore_touch) {
            cf_wpop_touch_track_header(&s_ui.wpop, &s_ui.track_win, live_snap, 0,
                                       x, y, touch.down, s_ui.elapsed_ms,
                                       cf_dyn_read_window_rows, 0);
        }
        CFWIntent intent;
        if (input && cf_wpop_take_intent(&s_ui.wpop, &intent) &&
            cf_wpop_finish_in_list(&s_ui.wpop, live_snap, 0, intent) == CFP_OK) {
            int chosen_album = (int)intent.album - 1;
            int chosen_row = (int)intent.ordinal;
            session.pending_play_album = chosen_album;
            session.pending_play_row = chosen_row;
            session.pending_play_pid = intent.track_pid;
            session.pending_play = 1;
        }
        cf_wpop_tick(&s_ui.wpop, live_snap, 0, dt);
        if (s_ui.wpop.phase == CFP_CLOSED && touch.down) s_ui.wait_release = 1;
    } else {
        if (!ignore_touch) cf_touch(&s_ui.flow, x, y, touch.down, s_ui.elapsed_ms * .001f);
        cf_tick(&s_ui.flow, dt);
        int requested = cf_take_open_request(&s_ui.flow);
        if (input && requested >= 0) open_album(requested);
    }
    s_ui.was_down = touch.down;

    bank_ensure_ready(bank, ctx);

    /* ALL texture uploads happen strictly BEFORE glClear() (zero mid-scene glTexImage2D!) */
    int ids[CF_CACHE_SLOTS], count = cf_visible(&s_ui.flow, ids);
    uint32_t cover_before = bank->cover_clock;
    int title_ready = !session.startup.done && cf_find_caption_slot(bank, s_ui.flow.selected);
    cf_cover_cache_step(bank, ids, count, &s_ui.flow, &s_ui.wpop);
    const cf_caption_slot_t *caption_slot = 0;
    if (s_ui.wpop.phase == CFP_CLOSED) {
        float vabs = s_ui.flow.velocity < 0.f ? -s_ui.flow.velocity : s_ui.flow.velocity;
        if (vabs > 6.5f)
            caption_slot = cf_find_caption_slot(bank, s_ui.flow.selected);
        else
            caption_slot = cf_ensure_caption_slot(bank, s_ui.flow.selected);
    } else {
        cf_popup_prepare(bank, (int)s_ui.wpop.snap.album - 1,
                         input ? cf_dyn_read_window_rows : NULL);
    }
    if (s_ui.full_title_active)
        cf_ensure_full_title_tex(bank);

    /* Only use idle paints before the first touch. Keep the entry animation,
     * visible misses, player takeovers and all gestures on the normal path. */
    if (!session.startup.done) {
        if (touch.down || s_ui.turning || s_ui.elapsed_ms > 2500u ||
            session.exit_pose.phase != CF_EXIT_IDLE)
            session.startup.done = 1;
        else if (interactive && !ignore_touch && s_ui.wpop.phase == CFP_CLOSED &&
                 title_ready && cover_before == bank->cover_clock &&
                 s_ui.pose.candidate == s_ui.direction) {
            int title = cf_startup_step(&session.startup, bank, &s_ui.flow, &s_ui.wpop);
            if (title >= 0) cf_ensure_caption_slot(bank, title);
        }
    }

    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D);
    s_gl_tex_en = 1;
    s_gl_tex_bound = 0;
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);

    /* Cold texture uploads can take longer than the entire entry animation. */
    if (!session.entry_clock.started) {
        s_ui.last_us = hb_time_uptime_us();
        entry_age = cf_entry_frame_age(&session.entry_clock, s_ui.last_us);
    }

    /* GPU 3D zoom + fade transition for native entry (200ms) & exit (150ms) */
    float z_cam = -600.f;
    uint32_t fade_alpha = 0;
    if (session.exit_pose.phase == CF_EXIT_FADE) {
        uint32_t eage = now - session.exit_pose.since_us;
        float et = (eage >= CF_EXIT_ANIM_US) ? 1.f : ((float)eage / (float)CF_EXIT_ANIM_US);
        float ee = et * et * (3.f - 2.f * et);
        z_cam = -600.f - 70.f * ee;
        fade_alpha = (uint32_t)(ee * 255.f);
    } else {
        if (entry_age < CF_ENTRY_FADE_US) {
            float it = (float)entry_age / CF_ENTRY_FADE_US;
            float ie = it * it * (3.f - 2.f * it);
            z_cam = -600.f - 90.f * (1.f - ie);
            fade_alpha = (uint32_t)((1.f - ie) * 255.f);
        }
    }
    if (fade_alpha > 255u) fade_alpha = 255u;
    project(w, h, turn, 1, z_cam);
    for (int i = 0; i < count; ++i)
        if (!(ids[i] == s_ui.flow.selected && s_ui.wpop.phase == CFP_LIST)) draw_cover(bank, ids[i], 1);
    for (int i = 0; i < count; ++i)
        if (ids[i] != s_ui.flow.selected || s_ui.wpop.phase == CFP_CLOSED) draw_cover(bank, ids[i], 0);
    if (s_ui.wpop.phase != CFP_CLOSED)
        draw_flip(bank, (int)s_ui.wpop.snap.album - 1);

    project(w, h, turn, 0, z_cam);
    if (s_ui.wpop.phase == CFP_CLOSED && caption_slot) {
        if (caption_slot->w > 0 && caption_slot->h > 0) {
            box(caption_slot->tex, CF_WIDTH * .5f - caption_slot->w * .5f, 199,
                (float)caption_slot->w, (float)caption_slot->h,
                0, 0, (float)caption_slot->w / CF_NTXT_BUF_W, (float)caption_slot->h / 64.f, 0xffffffffu);
        }
        if (caption_slot->art_w > 0 && caption_slot->art_h > 0) {
            box(caption_slot->tex, CF_WIDTH * .5f - caption_slot->art_w * .5f, 218,
                (float)caption_slot->art_w, (float)caption_slot->art_h,
                0, 32.f / 64.f, (float)caption_slot->art_w / CF_NTXT_BUF_W, (32.f + caption_slot->art_h) / 64.f, 0xc8ccd6ffu);
        }
    }
    draw_transport(bank);
    if (s_ui.full_title_active)
        draw_full_title(bank);
    if (fade_alpha > 0u)
        solid(0, 0, CF_WIDTH, CF_HEIGHT, fade_alpha);
    glLoadIdentity();
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
    if (session.pending_pop) bank_release(bank, ctx);
    cf_dyn_frame_io_end();
}

int cf_page_begin(void)
{
    if (session.active) return 1;
    if (!cf_dyn_check_refresh(1) || !cf_dyn_album_count()) {
        cf_dyn_free_catalog();
        return 0;
    }
    /* Each tile is composed and uploaded on this UI task before the next
     * thumbnail read. Only the separate ARGB surface is retained by Silver. */
    s_ntxt.tile4444 = (uint16_t *)s_art_scratch;
    cf_session_reset(1);
    session.active = 1;
    return 1;
}

void cf_page_set_entry_direction(int direction)
{
    if (!session.active || session.entry_clock.started || (direction != -1 && direction != 1)) return;
    s_ui.direction = direction;
}

enum cf_page_request cf_page_update(void)
{
    if (!session.active) return CF_KEEP_PAGE;
    uint32_t now = hb_time_uptime_us();
    int refresh = (uint32_t)(now - s_ui.transport_probe_us) >= 250000u;
    if (session.pending_play) {
        session.pending_play = 0;
        uint64_t pid = session.pending_play_pid;
        if (cf_dyn_play_pid(session.pending_play_album, session.pending_play_row, pid)) {
            session.return_path.requested_pid = pid;
            refresh = 1;
        }
    } else if (session.pending_toggle_pause) {
        session.pending_toggle_pause = 0;
        int state = cf_dyn_get_transport_state();
        if (state == 0 || state == 1) {
            cf_dyn_toggle_pause();
        } else if (cf_dyn_play_album_first(s_ui.flow.selected)) {
            session.return_path.requested_pid = s_dyn.cat->albums[s_ui.flow.selected].sample_pid;
        }
        refresh = 1;
    }
    if (refresh || session.pending_pop)
        refresh_transport_and_playing(now);
    return cf_return_path(&session.return_path, s_ui.playing.pid, session.pending_pop);
}

void cf_page_draw(void *context, const hb_spoint_t *touch)
{
    if (session.active && context && !session.pending_pop)
        cf_render_frame(HB_SCREEN_W, HB_SCREEN_H, &bank, context, touch);
}

void cf_page_cancel_input(void)
{
    if (!session.active) return;
    session.pending_play = 0;
    session.pending_toggle_pause = 0;
    cancel_interrupted_touch();
}

void cf_page_context_lost(void)
{
    bank.ready = 0;
    bank.ctx = 0;
    cf_page_cancel_input();
}

void cf_page_clear_idle(void)
{
    /* The native player is still moving over this retired GL layer.
     * Initialize every pixel without masking the interactive swipe. */
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(0, 0, 0, 1);
}

void cf_page_end(void)
{
    cf_page_context_lost();
    s_ntxt.tile4444 = NULL;
    cf_dyn_free_catalog();
    cf_zero_bytes(&session, sizeof(session));
}
