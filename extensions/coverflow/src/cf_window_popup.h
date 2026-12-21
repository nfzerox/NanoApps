/*
 * cf_window_popup.h — Windowed Tracklist Popup Controller built directly over
 * apps/coverflow_popup/track_window.h (CFTrackWindow).
 *
 * Milestone 2 design:
 *  - ZERO backing CFPRow[512] array (saves ~71 KB .bss & removes 128/512 caps).
 *  - Display (visible rows), long-press full title (including edge auto-scroll),
 *    and tap-to-play ALL read from the exact same CFTrackWindow (<=12 rows).
 *  - Tap selection latches the displayed track_pid at finger-down and re-verifies
 *    the exact (generation, album, ordinal, track_pid) at finger-up so a refresh
 *    or reorder underneath the user's finger can NEVER launch the wrong track.
 *  - Works both freestanding on ARMv7 Nano 7G and in Mac ASan/UBSan host tests.
 */
#ifndef GEMINI_CF_WINDOW_POPUP_H
#define GEMINI_CF_WINDOW_POPUP_H

#include <stdint.h>
#include "popup.h"        /* shared CFP_* geometry & CFPPhase / CFPResult enums */
#include "track_window.h" /* Codex's CFTrackWindow / CFAlbumSnapshot / CFWindowRow */

typedef struct {
    uint64_t generation;
    uint64_t album;        /* 1-based album_id matching CFAlbumSnapshot.album */
    uint64_t track_pid;    /* immutable 64-bit iPod persistent track ID       */
    uint32_t ordinal;      /* 0-based source row index at tap time            */
    uint16_t disc_track;   /* per-disc track number (diagnostic / display)    */
    uint32_t serial;
} CFWIntent;

typedef struct {
    CFPPhase        phase;
    CFAlbumSnapshot snap;
    uint32_t        serial;
    CFWIntent       pending;
    int             intent_sent;
    int             pressed;
    int             drag;
    int             press_row;
    uint64_t        press_pid;
    uint16_t        press_disc_track;
    int             selected;
    int             close_reason;
    int             blocked_touch;
    int             braking;
    float           progress;
    float           scroll;
    float           velocity;
    float           anchor;
    float           down_x;
    float           down_y;
    float           last_y;
    uint32_t        last_ms;
    uint32_t        last_move_ms;
} CFWindowPopup;

static inline float cf_wpop_abs(float x) { return x < 0.f ? -x : x; }
static inline float cf_wpop_clamp(float x, float a, float b)
{
    return x < a ? a : (x > b ? b : x);
}

static inline void cf_wpop_reset(CFWindowPopup *p)
{
    uint8_t *b = (uint8_t *)p;
    for (unsigned i = 0; i < sizeof(*p); i++) b[i] = 0;
    p->selected = -1;
    p->press_row = -1;
}

static inline float cf_wpop_limit(const CFWindowPopup *p)
{
    float n = (float)p->snap.total * CFP_ROW_HEIGHT - (CFP_BODY_BOTTOM - CFP_BODY_TOP);
    return n > 0.f ? n : 0.f;
}

static inline int cf_wpop_row_at(const CFWindowPopup *p, float x, float y)
{
    if (!(x >= CFP_LEFT && x < CFP_RIGHT && y >= CFP_BODY_TOP && y < CFP_BODY_BOTTOM))
        return -1;
    float at = y - CFP_BODY_TOP + p->scroll;
    if (at < 0.f) return -1;
    uint32_t row = (uint32_t)(at / CFP_ROW_HEIGHT);
    return row < p->snap.total ? (int)row : -1;
}

static inline int cf_wpop_same_snap(CFAlbumSnapshot a, CFAlbumSnapshot b)
{
    return a.generation != 0 && a.generation == b.generation &&
           a.album != 0 && a.album == b.album && a.total == b.total;
}

static inline void cf_wpop_close(CFWindowPopup *p)
{
    if (p->phase == CFP_CLOSED) return;
    p->phase = CFP_CLOSING;
    p->pressed = 0;
    p->press_row = -1;
    p->press_pid = 0;
    p->velocity = 0.f;
    p->pending = (CFWIntent){0};
}

static inline CFPResult cf_wpop_gate(CFWindowPopup *p, CFAlbumSnapshot live_snap, int blocked)
{
    if (!cf_wpop_same_snap(p->snap, live_snap)) {
        p->phase = CFP_CLOSED;
        p->pressed = 0;
        p->press_row = -1;
        p->press_pid = 0;
        p->pending = (CFWIntent){0};
        p->close_reason = CFP_STALE;
        return CFP_STALE;
    }
    if (blocked) {
        p->pressed = 0;
        p->press_row = -1;
        p->press_pid = 0;
        p->velocity = 0.f;
        p->blocked_touch = 1;
        return CFP_BLOCKED;
    }
    return CFP_OK;
}

/*
 * Open the tracklist popup for `snap` (generation, album, total).
 * Primes the initial visible window (around `initial_row`, or 0) via
 * `cf_window_load` before committing so unreadable snapshots fail cleanly
 * without flashing an empty sheet.
 */
static inline CFPResult cf_wpop_open(CFWindowPopup *p, CFTrackWindow *win,
                                     CFAlbumSnapshot snap, int initial_row,
                                     CFReadRows read_rows, void *reader)
{
    if (!p || !win || !read_rows) return CFP_INVALID;
    if (p->phase != CFP_CLOSED) return CFP_BUSY;
    if (!snap.generation || !snap.album || snap.album == UINT64_MAX || !snap.total)
        return CFP_INVALID;

    float init_scroll = 0.f;
    float limit = (float)snap.total * CFP_ROW_HEIGHT - (CFP_BODY_BOTTOM - CFP_BODY_TOP);
    if (limit < 0.f) limit = 0.f;
    if (initial_row >= 0 && (uint32_t)initial_row < snap.total && limit > 0.f) {
        init_scroll = ((float)initial_row + 0.5f) * CFP_ROW_HEIGHT -
                      (CFP_BODY_BOTTOM - CFP_BODY_TOP) * 0.5f;
        init_scroll = cf_wpop_clamp(init_scroll, 0.f, limit);
    }

    uint32_t first = (uint32_t)(init_scroll / CFP_ROW_HEIGHT);
    if (first >= snap.total) first = snap.total - 1u;
    uint32_t vis = snap.total - first;
    if (vis > 6u) vis = 6u;
    if (!cf_window_load(win, snap, first, vis, read_rows, reader))
        return CFP_INVALID;

    uint32_t serial = p->serial;
    cf_wpop_reset(p);
    p->serial = serial;
    p->snap = snap;
    p->scroll = init_scroll;
    p->phase = CFP_OPENING;
    p->blocked_touch = 1;
    return CFP_OK;
}

/*
 * Ensure the currently visible scroll range [first .. last] (at most 6 rows on
 * a 170px / 34px viewport) is loaded in `win`. Because CFTrackWindow fetches
 * 12 rows per refill aligned to 3-row blocks, requesting the true visible span
 * gives 6-9 rows of natural lookahead with ~2.5x fewer refills during scroll!
 */
static inline int cf_wpop_ensure_visible(const CFWindowPopup *p, CFTrackWindow *win,
                                         CFReadRows read_rows, void *reader,
                                         uint32_t *out_first, uint32_t *out_last)
{
    if (!p || !win || p->phase == CFP_CLOSED || p->snap.total == 0)
        return 0;
    float s = p->scroll;
    if (s < 0.f) s = 0.f;
    float bottom = s + (CFP_BODY_BOTTOM - CFP_BODY_TOP) - 0.01f;
    if (bottom < 0.f) bottom = 0.f;

    int first = (int)(s / CFP_ROW_HEIGHT);
    int last  = (int)(bottom / CFP_ROW_HEIGHT);
    if (first < 0) first = 0;
    if ((uint32_t)last >= p->snap.total) last = (int)(p->snap.total - 1u);
    if (first > last) first = last;

    uint32_t vis = (uint32_t)(last - first + 1);
    if (vis > CF_WINDOW_ROWS) {
        vis = CF_WINDOW_ROWS;
        last = first + (int)vis - 1;
    }
    if (out_first) *out_first = (uint32_t)first;
    if (out_last)  *out_last  = (uint32_t)last;
    return cf_window_load(win, p->snap, (uint32_t)first, vis, read_rows, reader);
}

/* Fetch a single row from the shared window, refilling on demand if needed. */
static inline const CFWindowRow *cf_wpop_fetch_row(const CFWindowPopup *p,
                                                   CFTrackWindow *win,
                                                   uint32_t ordinal,
                                                   CFReadRows read_rows,
                                                   void *reader)
{
    if (!p || !win || p->phase == CFP_CLOSED || ordinal >= p->snap.total)
        return (const CFWindowRow *)0;
    const CFWindowRow *r = cf_window_row(win, p->snap, ordinal);
    if (r) return r;
    if (!read_rows) return (const CFWindowRow *)0;
    uint32_t vis = p->snap.total - ordinal;
    if (vis > 5u) vis = 5u;
    if (!cf_window_load(win, p->snap, ordinal, vis, read_rows, reader))
        return (const CFWindowRow *)0;
    return cf_window_row(win, p->snap, ordinal);
}

static inline void cf_wpop_tick(CFWindowPopup *p, CFAlbumSnapshot live_snap,
                                int blocked, float dt)
{
    if (p->phase == CFP_CLOSED || cf_wpop_gate(p, live_snap, blocked) != CFP_OK)
        return;
    if (!(dt > 0.f && dt < 100.f)) return;
    dt = cf_wpop_clamp(dt, 0.f, 0.1f);
    if (p->phase == CFP_OPENING) {
        p->progress += dt / 0.24f;
        if (p->progress >= 1.f) { p->progress = 1.f; p->phase = CFP_LIST; }
    } else if (p->phase == CFP_CLOSING) {
        p->progress -= dt / 0.18f;
        if (p->progress <= 0.f) { p->progress = 0.f; p->phase = CFP_CLOSED; }
    }
    if (!p->pressed && p->phase == CFP_LIST) {
        while (dt > 0.f) {
            float h = dt > 0.008333334f ? 0.008333334f : dt;
            dt -= h;
            float limit = cf_wpop_limit(p);
            float target = cf_wpop_clamp(p->scroll, 0.f, limit);
            if (p->scroll != target)
                p->velocity += (180.f * (target - p->scroll) - 25.f * p->velocity) * h;
            else
                p->velocity *= 1.f - 7.f * h;
            p->scroll += p->velocity * h;
            p->scroll = cf_wpop_clamp(p->scroll, -28.f, limit + 28.f);
            if (cf_wpop_abs(p->velocity) < 0.05f && cf_wpop_abs(p->scroll - target) < 0.05f) {
                p->scroll = target;
                p->velocity = 0.f;
            }
        }
    }
}

static inline int cf_wpop_in_header_action(float x, float y, float left, float right)
{
    return x >= left && x < right && y >= CFP_TOP && y < CFP_BODY_TOP;
}

static inline int cf_wpop_touch_ex(CFWindowPopup *p, CFTrackWindow *win,
                                   CFAlbumSnapshot live_snap, int blocked,
                                   float x, float y, int down, uint32_t ms,
                                   float action_left, float action_right,
                                   CFReadRows read_rows, void *reader)
{
    if (p->phase == CFP_CLOSED) return 0;
    if (cf_wpop_gate(p, live_snap, blocked) != CFP_OK) return 1;
    if (!(x >= -1000.f && x <= 1500.f && y >= -1000.f && y <= 1500.f)) {
        p->pressed = 0;
        p->press_row = -1;
        p->press_pid = 0;
        return 1;
    }
    if (p->phase != CFP_LIST) { p->blocked_touch = !!down; return 1; }
    if (p->blocked_touch) { if (!down) p->blocked_touch = 0; return 1; }

    if (down && !p->pressed) {
        p->pressed = 1;
        p->drag = 0;
        p->down_x = x;
        p->down_y = p->last_y = y;
        p->anchor = p->scroll;
        p->last_ms = p->last_move_ms = ms;
        p->press_row = cf_wpop_row_at(p, x, y);
        p->press_pid = 0;
        p->press_disc_track = 0;
        if (p->press_row >= 0) {
            /* Latch exact displayed track_pid at finger-down from the shared window! */
            const CFWindowRow *r = cf_wpop_fetch_row(p, win, (uint32_t)p->press_row,
                                                     read_rows, reader);
            if (r && cf_track_pid_valid(r->pid)) {
                p->press_pid = r->pid;
                p->press_disc_track = r->disc_track;
            }
        }
        p->braking = cf_wpop_abs(p->velocity) > 10.f ||
                     p->scroll < 0.f || p->scroll > cf_wpop_limit(p);
        p->velocity = 0.f;
    } else if (down) {
        float dx = x - p->down_x, dy = y - p->down_y;
        if (!p->drag && (cf_wpop_abs(dx) > 5.f || cf_wpop_abs(dy) > 5.f))
            p->drag = cf_wpop_abs(dy) >= cf_wpop_abs(dx) ? 1 : 2;
        if (p->drag == 1 && p->press_row >= 0) {
            float s = p->anchor - dy, limit = cf_wpop_limit(p);
            p->scroll = s < 0.f ? s * 0.22f : (s > limit ? limit + (s - limit) * 0.22f : s);
            p->scroll = cf_wpop_clamp(p->scroll, -28.f, limit + 28.f);
            uint32_t elapsed = ms - p->last_ms;
            if (elapsed && elapsed < 250u && y != p->last_y) {
                float vel = cf_wpop_clamp((p->last_y - y) * 1000.f / (float)elapsed, -1800.f, 1800.f);
                p->velocity = 0.45f * p->velocity + 0.55f * vel;
                p->last_move_ms = ms;
            }
        }
        p->last_y = y;
        p->last_ms = ms;
    } else if (p->pressed) {
        int press_row = p->press_row;
        uint64_t press_pid = p->press_pid;
        p->pressed = 0;
        p->press_row = -1;
        p->press_pid = 0;
        if (p->drag || cf_wpop_abs(x - p->down_x) > 5.f || cf_wpop_abs(y - p->down_y) > 5.f) {
            if (ms - p->last_move_ms > 80u) p->velocity = 0.f;
            return 1;
        }
        int outside = !(x >= CFP_LEFT && x < CFP_RIGHT && y >= CFP_TOP && y < CFP_BOTTOM);
        int was_outside = !(p->down_x >= CFP_LEFT && p->down_x < CFP_RIGHT &&
                            p->down_y >= CFP_TOP && p->down_y < CFP_BOTTOM);
        int close = cf_wpop_in_header_action(x, y, action_left, action_right);
        int was_close = cf_wpop_in_header_action(p->down_x, p->down_y, action_left, action_right);
        if ((outside && was_outside) || (close && was_close)) {
            cf_wpop_close(p);
            return 1;
        }
        int row = cf_wpop_row_at(p, x, y);
        if (!p->braking && row >= 0 && row == press_row && press_pid != 0) {
            /* Re-verify exact track identity in the shared window before emitting intent! */
            const CFWindowRow *r = cf_wpop_fetch_row(p, win, (uint32_t)row,
                                                     read_rows, reader);
            if (r && r->pid == press_pid && r->ordinal == (uint32_t)row) {
                if (!++p->serial) ++p->serial;
                p->selected = row;
                p->intent_sent = 0;
                p->pending = (CFWIntent){
                    .generation = p->snap.generation,
                    .album      = p->snap.album,
                    .track_pid  = r->pid,
                    .ordinal    = r->ordinal,
                    .disc_track = r->disc_track,
                    .serial     = p->serial,
                };
                p->phase = CFP_PENDING;
            }
        }
    }
    return 1;
}

static inline int cf_wpop_touch_track_header(CFWindowPopup *p, CFTrackWindow *win,
                                             CFAlbumSnapshot live_snap, int blocked,
                                             float x, float y, int down, uint32_t ms,
                                             CFReadRows read_rows, void *reader)
{
    return cf_wpop_touch_ex(p, win, live_snap, blocked, x, y, down, ms,
                            CFP_LEFT, CFP_RIGHT, read_rows, reader);
}

static inline int cf_wpop_take_intent(CFWindowPopup *p, CFWIntent *out)
{
    if (!out) return 0;
    *out = (CFWIntent){0};
    if (p->phase != CFP_PENDING || p->intent_sent) return 0;
    *out = p->pending;
    p->intent_sent = 1;
    return 1;
}

static inline int cf_wpop_same_intent(CFWIntent a, CFWIntent b)
{
    return a.generation == b.generation && a.album == b.album &&
           a.track_pid == b.track_pid && a.ordinal == b.ordinal &&
           a.serial == b.serial;
}

static inline CFPResult cf_wpop_finish_in_list(CFWindowPopup *p,
                                               CFAlbumSnapshot live_snap,
                                               int blocked, CFWIntent intent)
{
    if (p->phase != CFP_PENDING || !intent.serial || !cf_wpop_same_intent(intent, p->pending))
        return CFP_STALE;
    CFPResult r = cf_wpop_gate(p, live_snap, blocked);
    if (r != CFP_OK) return r;
    p->pending = (CFWIntent){0};
    p->phase = CFP_LIST;
    p->selected = -1;
    return CFP_OK;
}

#endif /* GEMINI_CF_WINDOW_POPUP_H */
