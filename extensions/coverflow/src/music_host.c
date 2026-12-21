#include "music_host.h"
#include "pose.h"
#include "hb_silver_app.h"
#include "hb_touch_mb.h"
#include <stddef.h>

static int owns_page(const CFMusicHost *host, uint32_t ticket)
{
    return host->active && host->ticket == ticket;
}

/* Silver may dispatch removal during a draw or media query. Revoke the
 * ticket immediately but retain the catalog until that callback unwinds.
 * Keep admission blocked during teardown, including synchronous callbacks. */
static void finish_callback(CFMusicHost *host)
{
    if (!host->active) cf_page_end();
    else if (host->reset_view) cf_page_context_lost();
    host->reset_view = 0;
    host->in_callback = 0;
}

enum { CF_FRAME_PERIOD_MS = 16, CF_SLOW_RESUME_MS = 160,
       CF_PAINT_LIMIT = 32, CF_RESUME_TICKS = 2000 / CF_FRAME_PERIOD_MS };

static void close_frame_timer(CFMusicHost *host)
{
    if (!host->frame_receiver) return;
    host->frame_receiver = NULL;
    host->frame_armed = 0;
    hb_silver_timer_stop(&host->frame_timer);
    hb_silver_timer_close(&host->frame_timer);
}

void cf_music_removed(CFMusicHost *host, uint32_t ticket, enum cf_removal reason)
{
    if (!owns_page(host, ticket)) return;
    if (reason == CF_DISMISS_COMPLETED && host->closing)
        host->consumed_landscape = 0;
    host->presenting = 0;
    host->visibility = CF_VIEW_VISIBLE;
    host->view_attached = 0;
    close_frame_timer(host);
    host->page = NULL;
    host->origin = NULL;
    host->source = CF_MUSIC_OTHER;
    host->active = 0;
    host->interrupted = 0;
    host->closing = 0;
    if (!host->in_callback) {
        host->in_callback = 1;
        finish_callback(host);
    }
}

static void finish_wait(CFMusicHost *host)
{
    host->pending_landscape = 0;
    host->waiting_for_pose = 0;
    if (host->armed_retry) {
        host->armed_retry = 0;
        host->set_retry(host->retry_context, 0, 0);
    }
}

static void schedule_retry(CFMusicHost *host)
{
    if (!host->set_retry || host->armed_retry) return;
    if (++host->retry_sequence == 0) ++host->retry_sequence;
    host->armed_retry = host->retry_sequence;
    host->set_retry(host->retry_context, host->armed_retry, 50);
}

static int sample_direction(int *in_range)
{
    int32_t sample[3];
    hb_accel_read_raw(sample);
    int direction = cf_landscape_direction(sample[0], sample[1], sample[2]);
    *in_range = direction || cf_gravity_in_range(sample[0], sample[1], sample[2]);
    return direction;
}

/* The native list owns its touch queue. Only inspect the resident latch
 * or, before the first latch, the SDK's read-only first-finger sample. */
static int music_touch_down(void)
{
    hb_touch_state_t latched;
    if (hb_touch_mb_read(&latched)) return latched.down;
    hb_touch_t sample;
    return hb_touch_get_coords(&sample) && sample.status != 1;
}

/* The resource factory takes fixed IDs and no parent, catalog or input.
 * Retain only an unsubmitted Cover Flow screen. The next attempt must pass
 * every ordinary entry check and acquire a fresh catalog and ticket. */
static void return_screen(CFMusicHost *host, void *page)
{
    if (host->spare_screen && !*host->spare_screen) {
        *host->spare_screen = page;
        if (host->trace) host->trace("CFPARK  ", host->ticket, 0);
    } else {
        host->discard_unpushed(host->navigation, page);
    }
}

static void try_pending(CFMusicHost *host, void *origin,
                        enum hb_silver_navigation_state state, int first_notice)
{
    if (!host->pending_landscape || host->preparing) return;
    if (state == HB_NAV_UNAVAILABLE || (origin && cf_music_source_for_top(origin) == CF_MUSIC_OTHER)) {
        finish_wait(host);
        return;
    }
    uint32_t now = hb_time_uptime_us();
    if (host->waiting_for_pose && now - host->pose_wait_start_us >= 500000u) {
        finish_wait(host);
        return;
    }
    if (state == HB_NAV_SETTLED && music_touch_down()) {
        finish_wait(host);
        return;
    }
    int in_range;
    int direction = sample_direction(&in_range);
    if (!direction) {
        /* A fresh posture notice can lead the sensor by a sample. After
         * that, only out-of-range readings warrant further pose retries. */
        if (!host->set_retry || (in_range && !first_notice)) {
            finish_wait(host);
            return;
        }
        if (!host->waiting_for_pose) {
            host->waiting_for_pose = 1;
            host->pose_wait_start_us = now;
        }
        schedule_retry(host);
        return;
    }
    host->waiting_for_pose = 0;
    /* A committed swipe may briefly have no top during its transition. */
    if (state != HB_NAV_SETTLED) {
        schedule_retry(host);
        return;
    }
    enum cf_music_source source = cf_music_source_for_top(origin);
    host->preparing = 1;
    int ready = cf_page_begin();
    host->preparing = 0;
    if (!ready) {
        host->consumed_landscape = host->pending_landscape;
        finish_wait(host);
        return;
    }
    void *visible;
    state = hb_silver_navigation_snapshot(&visible);
    if (host->pending_landscape) {
        int after_scan = sample_direction(&in_range);
        if (in_range) direction = after_scan;
        if (!direction || music_touch_down()) finish_wait(host);
    }
    if (!host->pending_landscape || state != HB_NAV_SETTLED || visible != origin ||
        cf_music_source_for_top(visible) != source) {
        cf_page_end();
        if (host->pending_landscape) {
            if (state == HB_NAV_UNAVAILABLE || (visible && cf_music_source_for_top(visible) == CF_MUSIC_OTHER))
                finish_wait(host);
            else
                schedule_retry(host);
        }
        return;
    }
    finish_wait(host);
    host->consumed_landscape = 1;
    if (++host->ticket == 0) ++host->ticket;
    uint32_t ticket = host->ticket;
    host->active = 1;
    host->origin = origin;
    host->source = source;
    host->presenting = 1;
    /* A factory can synchronously cancel the ticket and dispatch a
     * fresh landscape notice. Serialize acquisition through handoff. */
    host->preparing = 1;
    void *page = host->spare_screen ? *host->spare_screen : NULL;
    if (page) {
        *host->spare_screen = NULL;
        if (host->trace) host->trace("CFREUSE ", ticket, 0);
    } else {
        page = hb_silver_create_screen_id(CF_MUSIC_SCREEN_ID, CF_MUSIC_LAYOUT_ID);
    }
    /* Reuse one confirmed side through one spike, never through two
     * consecutive invalid samples or a measured return to portrait. */
    if (owns_page(host, ticket)) {
        int scan_valid = in_range;
        int after_create = sample_direction(&in_range);
        if (in_range || !scan_valid) direction = after_create;
    }
    if (owns_page(host, ticket) && (!direction || music_touch_down())) {
        host->consumed_landscape = 0;
        cf_music_removed(host, ticket, CF_INTERRUPTED);
    }
    if (!page || page == origin || !owns_page(host, ticket) ||
        hb_silver_history_settled_top() != origin || cf_music_source_for_top(origin) != source) {
        if (page && page != origin && page != hb_silver_history_top())
            return_screen(host, page);
        cf_music_removed(host, ticket, CF_INTERRUPTED);
        host->preparing = 0;
        return;
    }
    host->page = page;
    cf_page_set_entry_direction(direction);
    if (host->trace) host->trace("CFPUSH  ", ticket, source);
    /* The player and its landscape presentation share a navigation slot.
     * Retaining another player here would expose it after a wake pushes a
     * fresh one and the old landscape page withdraws on back. Lists keep
     * their original controller, selection and scroll offset. */
    if (source == CF_MUSIC_NOW_PLAYING) {
        if (!hb_silver_replace_top(origin, page)) {
            return_screen(host, page);
            cf_music_removed(host, ticket, CF_INTERRUPTED);
            host->preparing = 0;
            return;
        }
        /* The outgoing player may have been destroyed during replacement.
         * Its address can legitimately be reused by a later factory. */
        if (owns_page(host, ticket)) host->origin = NULL;
    } else {
        hb_silver_slide_controller(origin, page);
    }
    host->preparing = 0;
    if (owns_page(host, ticket)) host->presenting = 0;
}

void cf_music_motion(CFMusicHost *host, enum cf_motion_kind kind, uint32_t value, void *origin)
{
    if (kind != CF_ORIENTATION_NOTICE) return;
    if (value == CF_PORTRAIT) {
        if (host->presenting && !host->page)
            cf_music_removed(host, host->ticket, CF_INTERRUPTED);
        finish_wait(host);
        host->consumed_landscape = 0;
        return;
    }
    if (value != CF_LANDSCAPE || !origin || host->active || host->preparing || host->in_callback ||
        host->consumed_landscape || !host->discard_unpushed) return;
    void *top;
    enum hb_silver_navigation_state state = hb_silver_navigation_snapshot(&top);
    if (!top || state == HB_NAV_UNAVAILABLE || cf_music_source_for_top(top) == CF_MUSIC_OTHER) {
        finish_wait(host);
        return;
    }
    if (top != origin && state != HB_NAV_BACK) return;
    int first_notice = !host->pending_landscape;
    host->pending_landscape = 1;
    try_pending(host, top, state, first_notice);
}

void cf_music_navigation_retry(CFMusicHost *host, uint32_t token)
{
    if (!token || token != host->armed_retry) return;
    host->armed_retry = 0;
    void *top;
    enum hb_silver_navigation_state state = hb_silver_navigation_snapshot(&top);
    try_pending(host, top, state, 0);
}

void cf_music_navigation_changed(CFMusicHost *host, void *origin)
{
    if (!origin) {
        if (host->active && host->page && !host->interrupted) {
            host->interrupted = 1;
            close_frame_timer(host);
            cf_page_cancel_input();
        }
        if (host->presenting && !host->page)
            cf_music_removed(host, host->ticket, CF_INTERRUPTED);
        finish_wait(host);
        return;
    }
    if (!host->pending_landscape || host->preparing) return;
    void *top;
    enum hb_silver_navigation_state state = hb_silver_navigation_snapshot(&top);
    if (top == origin || state == HB_NAV_UNAVAILABLE || (top && cf_music_source_for_top(top) == CF_MUSIC_OTHER))
        try_pending(host, top, state, 0);
}

static int can_deliver(CFMusicHost *host, uint32_t ticket)
{
    if (host->visibility != CF_VIEW_VISIBLE || !owns_page(host, ticket) || host->presenting || host->closing || host->interrupted || !host->page) return 0;
    if (hb_silver_history_settled_top() == host->page) return 1;
    cf_page_cancel_input();
    return 0;
}

static void arm_frame(CFMusicHost *host)
{
    host->frame_start_us = hb_time_uptime_us();
    host->frame_armed = 1;
    int slow = host->visibility == CF_VIEW_RETURNING ? !host->resume_ticks :
               host->ticks_without_paint >= CF_PAINT_LIMIT;
    host->frame_delay_ms = slow ? CF_SLOW_RESUME_MS : CF_FRAME_PERIOD_MS;
    hb_silver_timer_arm(&host->frame_timer, host->frame_delay_ms);
}

CFMusicView cf_music_view_attach(CFMusicHost *host, uint32_t ticket, void *page, void *native_view)
{
    if (!native_view || !page || page != host->page || !owns_page(host, ticket) || host->closing ||
        host->interrupted || host->view_attached || host->in_callback)
        return (CFMusicView){0};
    if (++host->view_generation == 0) ++host->view_generation;
    host->view_attached = 1;
    host->visibility = CF_VIEW_VISIBLE;
    host->view_touch = (hb_spoint_t){0};
    host->ticks_without_paint = 0;
    host->frame_receiver = native_view;
    hb_silver_timer_open(&host->frame_timer, native_view);
    arm_frame(host);
    return (CFMusicView){page, ticket, host->view_generation};
}

static int owns_view(const CFMusicHost *host, CFMusicView view)
{
    return host->view_attached && view.generation == host->view_generation &&
           view.page == host->page && owns_page(host, view.ticket);
}

void cf_music_view_hide(CFMusicHost *host, CFMusicView view)
{
    if (!owns_view(host, view) || host->closing || host->interrupted ||
        host->visibility == CF_VIEW_HIDDEN) return;
    int release = host->visibility == CF_VIEW_VISIBLE;
    host->visibility = CF_VIEW_HIDDEN;
    host->ticks_without_paint = 0;
    host->frame_armed = 0;
    hb_silver_timer_stop(&host->frame_timer);
    host->view_touch = (hb_spoint_t){0};
    /* Silver may destroy GL while keeping the view and later reuse the
     * same context address. Drop the texture bank, keep this page/timer. */
    if (host->in_callback) host->reset_view = 1;
    else cf_page_context_lost();
    if (release && host->set_back_swipe) host->set_back_swipe(1);
}

/* Show can precede both the history update and the final finger-up.
 * No media work, input, or edge gesture ownership before all three agree. */
static int resume_if_ready(CFMusicHost *host, CFMusicView view)
{
    if (host->visibility != CF_VIEW_RETURNING || host->in_callback ||
        hb_silver_history_settled_top() != view.page || music_touch_down()) return 0;
    host->visibility = CF_VIEW_VISIBLE;
    if (host->set_back_swipe) host->set_back_swipe(0);
    return 1;
}

void cf_music_view_show(CFMusicHost *host, CFMusicView view)
{
    if (!owns_view(host, view) || host->closing || host->interrupted ||
        host->visibility == CF_VIEW_VISIBLE || host->frame_armed) return;
    host->visibility = CF_VIEW_RETURNING;
    host->resume_ticks = CF_RESUME_TICKS;
    arm_frame(host);
    if (resume_if_ready(host, view)) hb_silver_invalidate_view(host->frame_receiver);
}

/* Keep release coordinates in this binding. Never consume native list events
 * or poll for a preview frame while a Music gesture may still own the touch. */
static void read_view_touch(hb_spoint_t *point)
{
    hb_touch_state_t latched;
    hb_touch_t sample;
    if (hb_touch_mb_read(&latched)) {
        point->down = latched.down;
        if (point->down) { point->x = (int16_t)latched.x; point->y = (int16_t)latched.y; }
    } else {
        point->down = hb_touch_get_coords(&sample) && sample.status != 1;
        if (point->down) { point->x = sample.x; point->y = sample.y; }
    }
}

void cf_music_view_frame(CFMusicHost *host, CFMusicView view, void *context)
{
    if (!owns_view(host, view) || host->interrupted || host->in_callback ||
        host->closing || !context) return;
    if (host->visibility == CF_VIEW_RETURNING) {
        /* The player can slide aside before our page owns input again. */
        void *top = NULL;
        if (hb_silver_navigation_snapshot(&top) == HB_NAV_BACK &&
            (top == view.page || cf_music_source_for_top(top) == CF_MUSIC_NOW_PLAYING)) {
            host->in_callback = 1;
            cf_page_draw(context, NULL);
            finish_callback(host);
        }
        return;
    }
    if (host->visibility != CF_VIEW_VISIBLE) return;
    void *page = view.page;
    const hb_spoint_t *input = NULL;
    if (host->presenting) {
        void *top = hb_silver_history_top();
        if (top != host->origin && top != page) return;
    } else if (can_deliver(host, view.ticket)) {
        read_view_touch(&host->view_touch);
        input = &host->view_touch;
    } else if (hb_silver_history_top() != page) {
        return;
    }
    /* Visibility can remain true while the compositor stops drawing.
     * A real paint also revives a view without a matching show notice. */
    int slow = host->ticks_without_paint >= CF_PAINT_LIMIT;
    host->ticks_without_paint = 0;
    if (slow && host->frame_armed) {
        hb_silver_timer_stop(&host->frame_timer);
        arm_frame(host);
    }
    /* A slide can still be animating after push returns. Preview only. */
    host->in_callback = 1;
    cf_page_draw(context, input);
    finish_callback(host);
}

void cf_music_view_lost(CFMusicHost *host, CFMusicView view)
{
    if (!owns_view(host, view)) return;
    host->visibility = CF_VIEW_VISIBLE;
    host->view_attached = 0;
    close_frame_timer(host);
    if (host->in_callback) host->reset_view = 1;
    else cf_page_context_lost();
}

static void update_view(CFMusicHost *host, CFMusicView view)
{
    uint32_t ticket = view.ticket;
    void *page = view.page;
    if (host->in_callback || !owns_view(host, view) || !can_deliver(host, ticket)) return;
    host->in_callback = 1;
    enum cf_page_request destination = cf_page_update();
    finish_callback(host);
    if (destination == CF_KEEP_PAGE || !owns_view(host, view) || !can_deliver(host, ticket)) return;
    void *origin = host->origin;
    host->closing = 1;
    if (host->discard_unpushed && (destination == CF_SHOW_NOW_PLAYING ||
                                   host->source == CF_MUSIC_NOW_PLAYING)) {
        void (*discard)(void *, void *) = host->discard_unpushed;
        void *navigation = host->navigation;
        void *next = hb_silver_create_now_playing();
        /* The factory can run a nested UI dispatch. Never replace another
         * session's top or free either of the existing history entries. */
        if (next && next != page && next != origin) {
            if (owns_view(host, view) && !host->interrupted && hb_silver_replace_top(page, next))
                return;
            discard(navigation, next);
            if (owns_page(host, ticket)) host->closing = 0;
            return;
        }
    }
    /* If the player is unavailable, fall back to the underlying Music page. */
    if (owns_view(host, view) && !host->interrupted && hb_silver_pop_top(page, HB_SILVER_POP_SLIDE)) return;
    if (owns_page(host, ticket)) host->closing = 0;
}

int cf_music_view_tick(CFMusicHost *host, CFMusicView view, void *receiver, const void *timer)
{
    if (!receiver || receiver != host->frame_receiver || timer != &host->frame_timer) return 0;
    if (!owns_view(host, view) || !host->frame_armed || host->closing) return 1;
    uint32_t elapsed = hb_time_uptime_us() - host->frame_start_us;
    host->frame_armed = 0;
    if (elapsed < host->frame_delay_ms * 1000u) {
        /* A queued wake can arrive after a stop/rearm at the same address. */
        unsigned remaining_ms = (host->frame_delay_ms * 1000u - elapsed + 999u) / 1000u;
        hb_silver_timer_stop(&host->frame_timer);
        host->frame_armed = 1;
        hb_silver_timer_arm(&host->frame_timer, remaining_ms);
        return 1;
    }
    if (host->visibility == CF_VIEW_HIDDEN) return 1;
    if (host->visibility == CF_VIEW_RETURNING && !resume_if_ready(host, view)) {
        /* A long swipe may end without a final show or repaint. Keep the
         * visible return alive at low frequency until it settles or hides. */
        if (host->resume_ticks) --host->resume_ticks;
        arm_frame(host);
        return 1;
    }
    if (!host->in_callback) {
        update_view(host, view);
        if (!owns_view(host, view) || host->interrupted || host->closing ||
            host->visibility != CF_VIEW_VISIBLE) return 1;
        /* Count delivered ticks without a paint, including a different
         * top before hide. A paused timer or one slow upload cannot trigger
         * backoff. Invalidation can synchronously reset the count. */
        if (host->ticks_without_paint < CF_PAINT_LIMIT)
            host->ticks_without_paint++;
        if (hb_silver_history_top() == view.page) hb_silver_invalidate_view(receiver);
    }
    /* Media service and repaint may synchronously cover or dispose this view. */
    if (owns_view(host, view) && !host->interrupted && !host->closing &&
        host->visibility == CF_VIEW_VISIBLE && !host->frame_armed)
        arm_frame(host);
    return 1;
}
