#ifndef CF_MUSIC_HISTORY_H
#define CF_MUSIC_HISTORY_H

#include <stddef.h>

/* Silver can reuse a canvas while an older Music page is below the
 * player. Track history separately from the current view binding. Never
 * dereference a saved identity or evict a pending page to make room. */
enum { CF_HISTORY_LIMIT = 8 };
typedef struct {
    void *pages[CF_HISTORY_LIMIT];
    unsigned count;
} CFMusicHistory;

static inline void *cf_history_last(const CFMusicHistory *h)
{
    return h->count ? h->pages[h->count - 1] : NULL;
}

/* A fresh controller can have the same address as a discarded one.
 * In that case the old identity can no longer authorize a withdrawal. */
static inline int cf_history_admit(CFMusicHistory *h, void *page)
{
    if (!page) return 0;
    for (unsigned i = 0; i < h->count; ++i) {
        if (h->pages[i] != page) continue;
        for (++i; i < h->count; ++i) h->pages[i - 1] = h->pages[i];
        h->pages[--h->count] = NULL;
        break;
    }
    return h->count < CF_HISTORY_LIMIT;
}

static inline void cf_history_retire(CFMusicHistory *h, void *page)
{
    if (page && h->count < CF_HISTORY_LIMIT) h->pages[h->count++] = page;
}

static inline int cf_history_take(CFMusicHistory *h, void *settled)
{
    if (!settled || settled != cf_history_last(h)) return 0;
    h->pages[--h->count] = NULL;
    return 1;
}
/* While the user owns a back gesture, waiting is not a failed pop.
 * Sample slowly on long holds. The first up sample earns one more UI
 * turn for a reversal to hide the preview before we check the top again.
 * The caller owns one counter for the lifetime of its one-shot timer. */
static inline unsigned cf_history_contact_delay(unsigned *held, int down)
{
    if (down) {
        /* Avoid a quarter-second tail on a slow, deliberate swipe.
         * The fast cadence only runs during contact on a preview. */
        enum { FAST_CHECKS = 80, FAST_MS = 32, HOLD_MS = 250 };
        if (*held < FAST_CHECKS) ++*held;
        return *held < FAST_CHECKS ? FAST_MS : HOLD_MS;
    }
    if (!*held) return 0;
    *held = 0;
    return 16u;
}
#endif
