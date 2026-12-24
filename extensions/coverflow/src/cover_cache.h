#ifndef CF_COVER_CACHE_H
#define CF_COVER_CACHE_H

#include "gl.h"
#include "flow_core.h"
#include "cf_window_popup.h"
#include "catalog.h"
#include "texture_bank.h"

typedef struct {
    unsigned char cursor, rest, done;
} CFStartupCache;

static int cf_cover_find_slot(const cf_gl_bank_t *bank, int album)
{
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        if (bank->covers[i].album == album) return i;
    }
    return -1;
}

/* The host test substitutes only this final texture upload. */
static void upload_tex(GLuint, int, int, GLenum, GLenum, const void *);

/* Fetch at most one visible miss. During a fast flick, defer the read and
 * texture upload. The selected album still needs its art during a flip. */
static void cf_cover_cache_step(cf_gl_bank_t *bank, const int *visible_ids, int count,
                                const CFState *flow, const CFWindowPopup *popup)
{
    float vabs = flow->velocity < 0.f ? -flow->velocity : flow->velocity;
    if (vabs > 5.0f && popup->phase == CFP_CLOSED)
        return;

    uint32_t acnt = cf_dyn_album_count();
    int best_album = -1;
    int best_dist = 999999;
    for (int i = 0; i < count; i++) {
        int id = visible_ids[i];
        if (id < 0 || (uint32_t)id >= acnt) continue;
        if (cf_cover_find_slot(bank, id) >= 0) continue;
        int d = id - flow->selected;
        if (d < 0) d = -d;
        if (d < best_dist) {
            best_dist = d;
            best_album = id;
        }
    }
    if (best_album < 0) return;

    /* Pick empty or LRU slot */
    int victim = 0;
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        if (bank->covers[i].album < 0) { victim = i; break; }
        if (bank->covers[i].last_use < bank->covers[victim].last_use) victim = i;
    }

    int w = 0, h = 0;
    cf_cover_slot_t *s = &bank->covers[victim];
    s->album = best_album;
    s->last_use = ++bank->cover_clock;
    const uint16_t *pixels = cf_dyn_load_cover_256(best_album, &w, &h);
    if (pixels) {
        upload_tex(s->tex, 256, 256, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
        s->has_art = 1;
        s->u_max = (float)w / 256.f;
        s->v_max = (float)h / 256.f;
    } else {
        s->has_art = 0;
        s->u_max = 1.f;
        s->v_max = 1.f;
    }
}

/* Prepare at most one new texture in an otherwise idle paint. Each
 * distance pairs a title with the outer cover that will become visible
 * when that title moves to the center. Never evict a live entry. */
static int cf_startup_step(CFStartupCache *state, cf_gl_bank_t *bank,
                           const CFState *flow, const CFWindowPopup *popup)
{
    if (state->done) return -1;
    if (state->rest) {
        state->rest = 0;
        return -1;
    }
    int center = flow->selected;
    int edge = center == 0 || center == flow->count - 1;
    while (state->cursor < (edge ? 12 : 8)) {
        int step = state->cursor++;
        int distance = 1 + step / 4;
        int direction = (step & 2) ? -1 : 1;
        int cover = step & 1;
        int album = center + direction * (distance + (cover ? 2 : 0));
        if (album < 0 || album >= flow->count) continue;

        if (!cover) {
            int empty = 0, hit = 0;
            for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
                empty |= bank->captions[i].album < 0;
                hit |= bank->captions[i].album == album;
            }
            if (hit || !empty) continue;
            state->rest = 1;
            return album;
        }
        if (cf_cover_find_slot(bank, album) >= 0 ||
            cf_cover_find_slot(bank, -1) < 0) continue;
        cf_cover_cache_step(bank, &album, 1, flow, popup);
        int slot = cf_cover_find_slot(bank, album);
        /* Do not turn a speculative short read into a persistent placeholder. */
        if (slot >= 0 && !bank->covers[slot].has_art)
            bank->covers[slot].album = -1;
        state->rest = 1;
        return -1;
    }
    state->done = 1;
    return -1;
}

#endif
