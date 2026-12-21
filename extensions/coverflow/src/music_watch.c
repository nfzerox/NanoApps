#include "music_watch.h"
#include "hb_silver_app.h"
#include "pose.h"

enum { SEARCH_TICKS = 12, SAMPLE_MS = 100, IDLE_MS = 300, PARK_MS = 1000, PARK_TICKS = 60 };

int cf_music_stock_tap(const char *event)
{
    if (!event) return 0;
    for (const char *p = "sbitem."; *p; ++p)
        if (*event++ != *p) return 0;
    if (!*event || *event == '.' ||
        (event[0] == 'h' && event[1] == 'b' && event[2] == '.')) return 0;
    const char *last = event;
    while (*event) {
        if (*event == '.') last = event;
        ++event;
    }
    for (const char *s = ".clicked"; *s; ++s)
        if (*last++ != *s) return 0;
    return !*last;
}

void cf_music_watch_stop(CFMusicWatch *w)
{
    if (!w->receiver) return;
    w->followup = NULL;
    w->receiver = NULL;
    w->return_preview = NULL;
    w->delay_ms = 0;
    w->sample_top = NULL;
    if (!w->suspended) {
        hb_silver_timer_stop(&w->timer);
        hb_silver_timer_close(&w->timer);
    }
    w->suspended = 0;
    cf_music_navigation_changed(w->host, NULL);
    w->host->set_retry = NULL;
    w->host->retry_context = NULL;
    w->retry_token = 0;
}

static void arm(CFMusicWatch *w, unsigned ms)
{
    w->start_us = hb_time_uptime_us();
    w->delay_ms = ms;
    hb_silver_timer_arm(&w->timer, ms);
}

/* The foreground sampler and the navigation retry are mutually exclusive.
 * Share the Home one-shot so there is only one possible pending admission. */
static void retry(void *context, uint32_t token, unsigned delay_ms)
{
    CFMusicWatch *w = context;
    w->retry_token = token;
    if (token && w->receiver && !w->suspended) {
        w->sample_top = NULL;
        if (w->delay_ms) hb_silver_timer_stop(&w->timer);
        arm(w, delay_ms);
    }
}

void cf_music_watch_start(CFMusicWatch *w, CFMusicHost *host, void *receiver, const char *event)
{
    if (!receiver || !host || host->active || !host->discard_unpushed || !cf_music_stock_tap(event)) return;
    cf_music_watch_stop(w);
    if (host->set_retry || host->pending_landscape) return;
    host->set_retry = retry;
    host->retry_context = w;
    w->seen_music = 0;
    w->first_wake = 1;
    w->parked_checks = 0;
    w->host = host;
    w->receiver = receiver;
    w->remaining = SEARCH_TICKS;
    if (host->trace) host->trace("CFWATCH ", 0, 0);
    hb_silver_timer_open(&w->timer, receiver);
    arm(w, SAMPLE_MS);
}

/* A list still sits below a failed presentation. A player was replaced,
 * so popping its blank replacement could expose an older retired canvas.
 * Try to restore that slot once. The factory may synchronously leave Music. */
static int withdraw_unbound(CFMusicHost *host, void *page, uint32_t ticket)
{
    int restore = !host->interrupted && host->source == CF_MUSIC_NOW_PLAYING &&
                  host->discard_unpushed;
    host->closing = 1;
    host->interrupted = 1;
    if (restore) {
        void (*discard)(void *, void *) = host->discard_unpushed;
        void *navigation = host->navigation;
        void *player = hb_silver_create_now_playing();
        if (player && player != page) {
            if (host->active && host->ticket == ticket && host->page == page &&
                hb_silver_replace_top(page, player)) return 1;
            discard(navigation, player);
            return 0;
        }
    }
    return host->active && host->ticket == ticket && host->page == page &&
           hb_silver_pop_top(page, HB_SILVER_POP_SLIDE);
}

int cf_music_watch_fired(CFMusicWatch *w, void *receiver, const void *timer)
{
    if (!receiver || receiver != w->receiver || timer != &w->timer) return 0;
    if (w->suspended || !w->delay_ms) return 1;
    uint32_t elapsed = hb_time_uptime_us() - w->start_us;
    if (elapsed < w->delay_ms * 1000u) {
        hb_silver_timer_stop(&w->timer);
        /* Preserve the original deadline across repeated early notices. */
        hb_silver_timer_arm(&w->timer, (w->delay_ms * 1000u - elapsed + 999u) / 1000u);
        return 1;
    }
    w->delay_ms = 0;
    CFMusicHost *host = w->host;
    if (w->retry_token) {
        uint32_t token = w->retry_token;
        w->retry_token = 0;
        cf_music_navigation_retry(host, token);
        if (receiver == w->receiver && !w->suspended && !w->delay_ms && !(host->active && host->view_attached))
            arm(w, SAMPLE_MS);
        return 1;
    }
    unsigned next_ms = SAMPLE_MS;
    void *visible;
    enum hb_silver_navigation_state state = hb_silver_navigation_snapshot(&visible);
    void *top = state == HB_NAV_SETTLED ? visible : NULL;
    if (w->first_wake && host->trace) host->trace("CFWAKE  ", state, cf_music_source_for_top(top));
    w->first_wake = 0;
    /* A long drag can leave the exposed page on top well beyond the
     * search window. Its view timer owns withdrawal. Don't consume the
     * search budget or read gravity while that same preview is visible. */
    if (!host->active && w->return_preview && visible == w->return_preview &&
        state != HB_NAV_UNAVAILABLE) {
        w->remaining = SEARCH_TICKS;
        w->sample_top = NULL;
        arm(w, IDLE_MS);
        return 1;
    }
    /* Submission can return before Silver removes the outgoing top.
     * Preserve the one-shot across that stale snapshot and busy frames. */
    if (w->followup && top && top != w->leaving_page) {
        void (*followup)(void *, void *) = w->followup;
        w->followup = NULL;
        if (!host->active && cf_music_source_for_top(top) == CF_MUSIC_OTHER) {
            followup(w->followup_context, top);
            if (w->receiver == receiver && w->host == host && !w->suspended &&
                !w->delay_ms && !host->active) arm(w, SAMPLE_MS);
            return 1;
        }
    }
    if (host->active && !host->presenting && !host->closing && !host->view_attached &&
        top && top == host->page) {
        /* No canvas was delivered during presentation. Only withdraw the
         * exact settled page we own. Do not allow a blank page to spin. */
        uint32_t ticket = host->ticket;
        if (!host->interrupted && host->trace) host->trace("CFNOVIEW", ticket, 0);
        if (withdraw_unbound(host, top, ticket)) {
            /* No binding exists to restart the watch from a view exit.
             * Keep this turn consumed until a fresh portrait sample. Do
             * not resurrect a watch cancelled during synchronous navigation. */
            cf_music_removed(host, ticket, CF_INTERRUPTED);
            if (w->receiver == receiver && w->host == host && host->ticket == ticket &&
                !host->active && !w->suspended) {
                host->consumed_landscape = 1;
                cf_music_watch_returned(w);
            }
            return 1;
        }
        /* A transient refusal must not exhaust the search budget and
         * abandon a visible blank page. Recheck ownership on every wake. */
        if (host->active && host->ticket == ticket && receiver == w->receiver) {
            host->closing = 0;
            if (!w->delay_ms) arm(w, IDLE_MS);
        }
        return 1;
    }
    if (!host->active && state == HB_NAV_BACK && cf_music_source_for_top(visible) != CF_MUSIC_OTHER) {
        /* A user can hold a half swipe longer than the launch search.
         * Demand two new samples from whichever page eventually wins. */
        w->remaining = SEARCH_TICKS;
        w->sample_top = NULL;
    } else if (!host->active && cf_music_source_for_top(top) != CF_MUSIC_OTHER) {
        w->remaining = SEARCH_TICKS;
        if (!w->seen_music && host->trace) host->trace("CFMUSIC ", cf_music_source_for_top(top), 0);
        w->seen_music = 1;
        w->parked_checks = PARK_TICKS;
        int32_t xyz[3];
        hb_accel_read_raw(xyz);
        int side = cf_landscape_direction(xyz[0], xyz[1], xyz[2]);
        if (!side || host->consumed_landscape) next_ms = IDLE_MS;
        if (side && w->sample_top == top && side == w->previous) {
            cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        } else if (!side && cf_gravity_in_range(xyz[0], xyz[1], xyz[2])) {
            int x = xyz[0] < 0 ? -xyz[0] : xyz[0];
            int y = xyz[1] < 0 ? -xyz[1] : xyz[1];
            if (y > 28000 && y > x + 10000)
                cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        }
        w->sample_top = host->active || w->retry_token ? NULL : top;
        w->previous = side;
    } else {
        w->sample_top = NULL;
        if (!w->remaining || !--w->remaining) {
            /* A detour through Artists or another unsupported page can
             * outlast the initial search. Never sample gravity there. */
            if (!host->active && w->seen_music && w->parked_checks) {
                --w->parked_checks;
                arm(w, PARK_MS);
                return 1;
            }
            if (host->active && !host->view_attached)
                cf_music_removed(host, host->ticket, CF_INTERRUPTED);
            cf_music_watch_stop(w);
            return 1;
        }
    }
    /* A synchronous push can close or replace this watch. */
    if (receiver == w->receiver && !w->suspended && !w->delay_ms) {
        if (host->active && host->view_attached) {
            w->sample_top = NULL;
            w->remaining = SEARCH_TICKS;
        } else {
            arm(w, next_ms);
        }
    }
    return 1;
}

void cf_music_watch_suspend(CFMusicWatch *w)
{
    if (!w->receiver || w->suspended) return;
    w->followup = NULL;
    w->suspended = 1;
    w->return_preview = NULL;
    w->delay_ms = 0;
    w->sample_top = NULL;
    hb_silver_timer_stop(&w->timer);
    hb_silver_timer_close(&w->timer);
}

void cf_music_watch_returned(CFMusicWatch *w)
{
    if (!w->receiver || w->host->active) return;
    if (w->suspended) hb_silver_timer_open(&w->timer, w->receiver);
    w->suspended = 0;
    w->sample_top = NULL;
    if (!w->delay_ms) arm(w, SAMPLE_MS);
}
