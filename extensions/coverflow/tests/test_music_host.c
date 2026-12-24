#include "music_host.h"
#include "music_history.h"
#include "music_watch.h"
#include "music_retry.h"
#include "hb_silver_app.h"
#include "hb_silver_history_state.h"
#include "hb_touch_mb.h"
#include <stddef.h>
#include <assert.h>
#include <stdio.h>

static int latch_valid = 1, finger_down, queued_status = -1, fallback_reads;
static int latch_reads, finger_x, finger_y;
static int touch_on_scan, touch_on_create;
int hb_touch_mb_read(hb_touch_state_t *out)
{
    latch_reads++;
    *out = (hb_touch_state_t){.valid = latch_valid, .down = finger_down, .x = finger_x, .y = finger_y};
    return latch_valid;
}
bool hb_touch_get_coords(hb_touch_t *out)
{
    fallback_reads++;
    if (queued_status < 0) return false;
    *out = (hb_touch_t){.status = (uint8_t)queued_status, .x = 7, .y = 8};
    return true;
}

static int32_t physical_pose[3] = {65536, 0, 0};
static uint32_t now_us;
uint32_t hb_time_uptime_us(void) { return now_us; }
static int reads, turn_during_scan, turn_in_factory, lock_during_push;
static int spike_during_scan, spike_in_factory, invalid_sample_at;
void hb_accel_read_raw(int32_t out[3])
{
    reads++;
    for (unsigned i = 0; i < 3; i++) out[i] = reads == invalid_sample_at ? 0 : physical_pose[i];
}

static void set_pose(int degrees)
{
    physical_pose[0] = degrees == 90 ? -65536 : degrees == 270 ? 65536 : 0;
    physical_pose[1] = degrees == 0 ? 65536 : 0;
    physical_pose[2] = degrees == -1 ? 65536 : 0;
}
static int library_ready = 1;
static int previews;
static int begins, ends, draws, updates, context_losses, shows, hides;
static int allow_present = 1, allow_dismiss = 1, synchronous_remove;
static enum cf_page_request request = CF_KEEP_PAGE;
static enum cf_page_request last_destination;
static hb_spoint_t last_touch;

/* Synthetic Silver objects with the 39A10023 fields consumed by the reader. */
struct controller { uint32_t class_id; unsigned char padding[0x44], busy; };
static struct controller music, flow, lock, player;
static struct controller *new_page = &flow;
static struct {
    unsigned char padding[0x10];
    unsigned char *top;
    /* On ARM the four bytes after top precede the busy flag. */
#if UINTPTR_MAX == UINT32_MAX
    unsigned char after_top[4];
#endif
    unsigned char busy;
} history;
static unsigned char gesture[0x10d];
_Static_assert(offsetof(struct controller, busy) == 0x48, "controller fixture");
static void *top = &music;
static int drag_on_begin;
static CFMusicHost *notify_during_scan;
static int covered_on_begin, covered_on_update, cancellations, remove_on_present;
void *hb_silver_history_top(void) { return top; }
enum hb_silver_navigation_state hb_silver_navigation_snapshot(void **visible)
{
    history.top = top;
    assert((unsigned char *)&history.busy - (unsigned char *)&history == 0x18);
    return hb_silver_read_navigation((const unsigned char *)&history, gesture, visible);
}
void *hb_silver_history_settled_top(void)
{
    void *visible;
    return hb_silver_navigation_snapshot(&visible) == HB_NAV_SETTLED ? visible : NULL;
}
void cf_page_cancel_input(void) { cancellations++; }

int cf_page_begin(void)
{
    begins++;
    if (touch_on_scan) finger_down = 1;
    if (turn_during_scan) set_pose(0);
    if (spike_during_scan) physical_pose[0] = 150000;
    if (notify_during_scan) {
        CFMusicHost *host = notify_during_scan;
        notify_during_scan = NULL;
        cf_music_navigation_changed(host, top);
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    }
    if (drag_on_begin) gesture[0x10c] = 1;
    if (covered_on_begin) top = &lock;
    return library_ready;
}
static CFMusicHost *owner;
static CFMusicView binding;
static char native_view;
static unsigned frame_opens, frame_closes, frame_delay, repaints;
static int lose_on_repaint;

void hb_silver_invalidate_view(void *view)
{
    assert(view == &native_view && owner->frame_receiver == view);
    repaints++;
    if (lose_on_repaint) cf_music_view_lost(owner, binding);
}

static void frame_tick(CFMusicHost *host, CFMusicView view)
{
    now_us += 16000;
    cf_music_view_tick(host, view, &native_view, &host->frame_timer);
}
/* Most scenarios test page identity. Keep the view generation unchanged
 * when delivering deliberately late tickets and foreign page pointers. */
static CFMusicView delivery(uint32_t ticket, void *page)
{
    return (CFMusicView){page, ticket, binding.generation};
}
static int interrupt_draw, interrupt_update, lose_view_in_callback;
static void lose_during_callback(void)
{
    if (!lose_view_in_callback) return;
    lose_view_in_callback = 0;
    int old_losses = context_losses;
    cf_music_view_lost(owner, binding);
    assert(context_losses == old_losses);
    assert(!cf_music_view_attach(owner, binding.ticket, binding.page, &native_view).generation);
}
static void remove_inside_callback(void)
{
    uint32_t ticket = owner->ticket;
    int before = ends, old_draws = draws, old_updates = updates;
    cf_music_view_frame(owner, delivery(ticket, &flow), owner);
    frame_tick(owner, delivery(ticket, &flow));
    assert(draws == old_draws && updates == old_updates);
    cf_music_removed(owner, ticket, CF_INTERRUPTED);
    cf_music_removed(owner, ticket, CF_INTERRUPTED);
    assert(!owner->active && ends == before);
    top = &music;
    cf_music_motion(owner, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    cf_music_motion(owner, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    assert(!owner->active && owner->ticket == ticket);
}

void cf_page_end(void) { ends++; }
void cf_page_context_lost(void) { context_losses++; cf_page_cancel_input(); }
enum cf_page_request cf_page_update(void)
{
    updates++;
    lose_during_callback();
    if (interrupt_update) {
        interrupt_update = 0;
        remove_inside_callback();
    }
    if (covered_on_update) top = &lock;
    return request;
}
void cf_page_draw(void *context, const hb_spoint_t *touch)
{
    assert(context);
    if (!touch) { previews++; return; }
    draws++;
    lose_during_callback();
    if (interrupt_draw) {
        interrupt_draw = 0;
        remove_inside_callback();
    }
    last_touch = *touch;
}


static int reenter_factory;
static int takeover_in_factory, upright_in_factory, null_session_in_factory, alias_origin;
static int skip_binding, refuse_player_entry, player_entries;
static int pushes, discards, entry_direction, flip_in_factory;
void cf_page_set_entry_direction(int direction)
{
    assert(owner->presenting && owner->page == new_page && !entry_direction);
    entry_direction = direction;
}


void *hb_silver_create_screen_id(long screen_id, long layout_id)
{
    assert(screen_id == CF_MUSIC_SCREEN_ID && layout_id == CF_MUSIC_LAYOUT_ID);
    assert(owner->active && owner->presenting && !owner->page);
    assert(owner->origin == top && (top == &music || top == &player));
    shows++;
    if (touch_on_create) finger_down = 1;
    if (flip_in_factory) set_pose(flip_in_factory);
    if (turn_in_factory) set_pose(0);
    if (spike_in_factory) physical_pose[0] = 150000;
    else if (spike_during_scan) set_pose(270);
    if (takeover_in_factory) top = &lock;
    if (upright_in_factory) cf_music_motion(owner, CF_ORIENTATION_NOTICE, CF_PORTRAIT, &music);
    if (null_session_in_factory) cf_music_navigation_changed(owner, NULL);
    if (reenter_factory) {
        reenter_factory = 0;
        cf_music_motion(owner, CF_ORIENTATION_NOTICE, CF_PORTRAIT, &music);
        cf_music_motion(owner, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(!owner->active && !owner->pending_landscape);
    }
    if (alias_origin) return &music;
    return allow_present ? new_page : NULL;
}

static void discard_unpushed(void *navigation, void *page)
{
    assert(navigation == owner && (page == &flow || page == &player));
    discards++;
}

/* Only the wake scenarios need a stack below the current controller. */
static void *stack[6];
static unsigned depth;
static void stack_push(void *page)
{
    assert(depth < sizeof(stack) / sizeof(stack[0]));
    stack[depth++] = page;
}

static void stack_pop(void)
{
    assert(depth > 1 && top == stack[depth - 1]);
    stack[--depth] = NULL;
    top = stack[depth - 1];
}

static void realize(void *origin, void *page)
{
    CFMusicHost *host = owner;
    uint32_t ticket = host->ticket;
    assert(origin == host->origin && top == origin && page == new_page);
    assert(host->active && host->presenting && host->page == page);
    assert(!host->spare_screen || !*host->spare_screen);
    assert(entry_direction == (physical_pose[0] > 0 ? -1 : 1));
    entry_direction = 0;
    pushes++;
    if (skip_binding) {
        top = page;
        return;
    }
    int before = previews, prior_updates = updates;
    binding = cf_music_view_attach(host, ticket, page, &native_view);
    assert(binding.generation && !cf_music_view_attach(host, ticket, page, &native_view).generation);
    int old_reads = latch_reads;
    cf_music_view_frame(host, delivery(ticket, page), host);
    assert(previews == before + 1);
    top = &lock;
    cf_music_view_frame(host, delivery(ticket, page), host);
    assert(previews == before + 1);
    top = page;
    cf_music_view_frame(host, delivery(ticket, page), host);
    frame_tick(host, delivery(ticket, page));
    assert(previews == before + 2 && updates == prior_updates && latch_reads == old_reads);
    if (lock_during_push) {
        int before_draw = draws, before_cancel = cancellations;
        before = previews;
        cf_music_navigation_changed(host, NULL);
        cf_music_navigation_changed(host, NULL);
        cf_music_view_frame(host, delivery(ticket, page), host);
        frame_tick(host, delivery(ticket, page));
        assert(previews == before && draws == before_draw && updates == prior_updates);
        assert(cancellations == before_cancel + 1);
    }
    if (remove_on_present) {
        cf_music_removed(host, ticket, CF_INTERRUPTED);
        return;
    }
    top = page;
}

void hb_silver_slide_controller(void *origin, void *page)
{
    if (depth) stack_push(page);
    realize(origin, page);
}

static int player_factories, player_factory_failed, cover_in_player_factory, remove_in_player_factory;

void *hb_silver_create_now_playing(void)
{
    assert(owner->closing && top == new_page);
    player_factories++;
    if (cover_in_player_factory) {
        cf_music_navigation_changed(owner, NULL);
        top = &lock;
    }
    if (remove_in_player_factory) {
        cf_music_removed(owner, owner->ticket, CF_INTERRUPTED);
        top = &lock;
    }
    return player_factory_failed ? NULL : &player;
}

static int submit_return(void *page, void *next, enum cf_page_request destination)
{
    assert(owner->closing && page == new_page);
    assert(owner->origin == (owner->source == CF_MUSIC_NOW_PLAYING ? NULL : &music));
    if (top != page) return 0;
    hides++;
    last_destination = destination;
    if (!allow_dismiss) return 0;
    if (depth) {
        assert(stack[depth - 1] == page);
        if (destination == CF_RETURN_TO_MUSIC) {
            stack_pop();
            next = top;
        } else {
            stack[depth - 1] = next;
        }
    }
    top = next;
    if (synchronous_remove) cf_music_removed(owner, owner->ticket, CF_DISMISS_COMPLETED);
    return 1;
}
int hb_silver_pop_top(void *page, enum hb_silver_pop_style style)
{
    assert(style == HB_SILVER_POP_SLIDE);
    return submit_return(page, &music, CF_RETURN_TO_MUSIC);
}
int hb_silver_replace_top(void *page, void *replacement)
{
    if (replacement == new_page) {
        assert(page == top && owner->source == CF_MUSIC_NOW_PLAYING);
        if (refuse_player_entry) { entry_direction = 0; return 0; }
        if (depth) {
            assert(stack[depth - 1] == page);
            stack[depth - 1] = replacement;
        }
        ++player_entries;
        realize(page, replacement);
        return 1;
    }
    assert(replacement == &player);
    return submit_return(page, replacement, CF_SHOW_NOW_PLAYING);
}

static uint32_t queued_retry;
static unsigned schedules, stops;

static void set_retry(void *navigation, uint32_t token, unsigned delay_ms)
{
    assert(navigation == owner);
    if (token) {
        assert(!queued_retry && delay_ms == 50);
        schedules++;
    } else {
        assert(queued_retry && delay_ms == 0);
        stops++;
    }
    queued_retry = token;
}

static void deliver_retry(int degrees)
{
    uint32_t token = queued_retry;
    assert(token);
    queued_retry = 0;
    set_pose(degrees);
    cf_music_navigation_retry(owner, token);
}

static hb_silver_timer_t *open_timer;
static void *timer_owner;
static unsigned timer_delay, timer_opens, timer_closes;
void hb_silver_timer_open(hb_silver_timer_t *timer, void *receiver)
{
    if (timer == &owner->frame_timer) {
        assert(receiver == &native_view && frame_opens == frame_closes);
        frame_opens++;
        return;
    }
    assert(!open_timer && receiver);
    open_timer = timer;
    timer_owner = receiver;
    timer_opens++;
}
void hb_silver_timer_arm(hb_silver_timer_t *timer, unsigned ms)
{
    if (timer == &owner->frame_timer) {
        assert(frame_opens == frame_closes + 1 && ms && ms <= 160);
        frame_delay = ms;
        return;
    }
    assert(timer == open_timer && ms && ms <= 1000);
    timer_delay = ms;
}
void hb_silver_timer_stop(hb_silver_timer_t *timer)
{
    if (timer == &owner->frame_timer) {
        assert(frame_opens == frame_closes + 1);
        frame_delay = 0;
        return;
    }
    assert(timer == open_timer);
    timer_delay = 0;
}
void hb_silver_timer_close(hb_silver_timer_t *timer)
{
    if (timer == &owner->frame_timer) {
        assert(frame_opens == frame_closes + 1 && !frame_delay);
        frame_closes++;
        return;
    }
    assert(timer == open_timer && !timer_delay);
    open_timer = NULL;
    timer_closes++;
}

static void test_native_retry(CFMusicHost *host)
{
    CFMusicRetry timer = {0};
    host->set_retry = NULL;
    host->retry_context = NULL;
    top = &music;
    queued_status = -1;
    finger_down = 0;
    latch_valid = 1;
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    assert(cf_music_retry_bind(&timer, host, &music));
    assert(!cf_music_retry_bind(&timer, host, &lock));
    assert(!timer_opens);
    set_pose(-1);
    now_us = UINT32_MAX - 10000u;
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    assert(timer_opens == 1 && timer_owner == top && timer_delay == 50);
    assert(host->armed_retry && host->armed_retry == timer.token);
    assert(!cf_music_retry_fired(&timer, &lock, open_timer));
    assert(!cf_music_retry_fired(&timer, top, &gesture));
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    assert(!timer_delay && !timer.token);
    assert(cf_music_retry_fired(&timer, top, open_timer));
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    uint32_t second = timer.token;
    int start = begins;
    set_pose(90);
    now_us += 12700;
    assert(cf_music_retry_fired(&timer, top, open_timer));
    assert(begins == start && timer_delay == 38 && timer.token == second);
    now_us += 37299;
    assert(cf_music_retry_fired(&timer, top, open_timer));
    assert(begins == start && timer_delay == 1);
    now_us++;
    assert(cf_music_retry_fired(&timer, top, open_timer));
    assert(begins == start + 1 && host->active && !timer.token);
    assert(cf_music_retry_fired(&timer, &music, open_timer) && begins == start + 1);
    cf_music_removed(host, host->ticket, CF_INTERRUPTED);
    top = &music;
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    set_pose(-1);
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    assert(timer.token && timer_delay);
    hb_silver_timer_t *old = open_timer;
    cf_music_retry_unbind(&timer);
    cf_music_retry_unbind(&timer);
    assert(!host->armed_retry && !host->pending_landscape && !host->set_retry);
    assert(!cf_music_retry_fired(&timer, &music, old) && timer_closes == 1);
    assert(cf_music_retry_bind(&timer, host, &lock));
    cf_music_retry_unbind(&timer);
    assert(timer_opens == 1 && timer_closes == 1);
}

static void test_sensor_lag(CFMusicHost *host)
{
    top = &music;
    music.class_id = 0x087ced24u;
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    for (int sample = 0; sample < 3; ++sample) {
        int initial = begins;
        set_pose(sample == 0 ? 0 : -1);
        if (sample == 2) physical_pose[0] = 150000;
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(queued_retry && begins == initial);
        now_us += 50000;
        deliver_retry(270);
        assert(host->active && !queued_retry && begins == initial + 1);
        cf_music_removed(host, host->ticket, CF_INTERRUPTED);
        top = &music;
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    }

    int initial = begins;
    now_us = UINT32_MAX - 200000;
    physical_pose[0] = 150000;
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    for (int i = 1; i < 10; ++i) {
        now_us += 50000;
        uint32_t token = queued_retry;
        assert(token);
        queued_retry = 0;
        cf_music_navigation_retry(host, token);
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(queued_retry && begins == initial);
    }
    now_us += 50000;
    deliver_retry(270);
    assert(!host->pending_landscape && !queued_retry && begins == initial);

    for (int cause = 0; cause < 4; ++cause) {
        physical_pose[0] = 150000;
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(queued_retry);
        uint32_t stale = queued_retry;
        if (cause == 0) cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        if (cause == 1) cf_music_navigation_changed(host, NULL);
        if (cause == 2) deliver_retry(0);
        if (cause == 3) {
            finger_down = 1;
            deliver_retry(90);
            finger_down = 0;
        }
        cf_music_navigation_retry(host, stale);
        assert(!host->pending_landscape && !queued_retry && begins == initial);
    }

    for (int when = 1; when <= 3; ++when) {
        set_pose(270);
        spike_during_scan = when & 1;
        spike_in_factory = when & 2;
        int discarded = discards;
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(host->active == (when != 3));
        assert(discards == discarded + (when == 3));
        if (host->active) cf_music_removed(host, host->ticket, CF_INTERRUPTED);
        top = &music;
        cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
    }
    spike_during_scan = spike_in_factory = 0;
}

static void test_borrowed_posture(void)
{
    uint8_t storage[] = {0xff, 0x54, 0x17, 0x7a, 0x08, 0x1c, 0, 0, 0, 3};
    uint8_t *message = storage + 1;
    assert(cf_music_read_posture(NULL, 9) == CF_UNKNOWN_POSTURE);
    for (size_t len = 0; len < 9; ++len)
        assert(cf_music_read_posture(message, len) == CF_UNKNOWN_POSTURE);
    enum cf_posture saved = cf_music_read_posture(message, 9);
    message[8] = 2;
    assert(saved == CF_LANDSCAPE && cf_music_read_posture(message, 9) == CF_PORTRAIT);
    for (size_t i = 0; i < 8; ++i) {
        message[i] ^= 1;
        assert(cf_music_read_posture(message, 9) == CF_UNKNOWN_POSTURE);
        message[i] ^= 1;
    }
    message[8] = 90;
    assert(cf_music_read_posture(message, 9) == CF_UNKNOWN_POSTURE);
}

static void watch_tick(CFMusicWatch *watch)
{
    assert(open_timer == &watch->timer && timer_delay);
    now_us += timer_delay * 1000u;
    timer_delay = 0;
    assert(cf_music_watch_fired(watch, &history, &watch->timer));
}

static void test_music_history(void)
{
    CFMusicHistory h = {0};
    int pages[CF_HISTORY_LIMIT + 1];
    assert(!cf_history_take(&h, NULL));
    for (unsigned i = 0; i < CF_HISTORY_LIMIT; ++i) {
        assert(cf_history_admit(&h, &pages[i]));
        cf_history_retire(&h, &pages[i]);
        assert(!cf_history_take(&h, &player));
    }
    assert(!cf_history_admit(&h, &pages[CF_HISTORY_LIMIT]));
    assert(!cf_history_take(&h, &pages[0]));
    /* Reusing a stale address revokes that one identity only. The new
     * visible session exits normally and never enters this history. */
    assert(cf_history_admit(&h, &pages[1]));
    for (unsigned i = CF_HISTORY_LIMIT; i-- > 0;) {
        if (i == 1) assert(!cf_history_take(&h, &pages[i]));
        else assert(cf_history_take(&h, &pages[i]));
    }
    assert(!h.count && !cf_history_last(&h));
    puts("PASS: cached canvas, independent retired pages and recycled identity");
}

/* Replay the two observed player wake paths. The wake pushes a player,
 * and the user swipes once. Neither landscape entry may push a player
 * onto history. The retired controller belongs to the first turn only. */
static void test_player_wake_back(CFMusicHost *host, CFMusicWatch *w, int reenter)
{
    struct controller songs = {.class_id = 0x087c8fe4u}, second = {0};
    CFMusicHistory retired = {0};
    int replacements = player_entries;
    assert(!depth);
    stack_push(&songs);
    stack_push(&music);
    music.class_id = player.class_id = 0x087d2c58u;
    top = &music;
    set_pose(0);
    watch_tick(w);
    set_pose(270);
    watch_tick(w);
    watch_tick(w);
    assert(top == &flow && host->view_attached && player_entries == replacements + 1);
    CFMusicView old = binding;
    cf_history_retire(&retired, old.page);
    stack_push(&player); /* System wake */
    top = &player;
    cf_music_removed(host, old.ticket, CF_INTERRUPTED);
    cf_music_watch_returned(w);
    watch_tick(w);
    assert(!host->active && host->consumed_landscape);
    set_pose(0);
    watch_tick(w);
    if (reenter) {
        new_page = &second;
        assert(cf_history_admit(&retired, new_page));
        set_pose(90);
        watch_tick(w);
        watch_tick(w);
        assert(top == new_page && player_entries == replacements + 2);
        assert(binding.ticket != old.ticket && host->view_attached);
        cf_music_removed(host, old.ticket, CF_INTERRUPTED);
        assert(host->active && host->page == new_page);
        set_pose(0);
        request = CF_RETURN_TO_MUSIC;
        frame_tick(host, binding);
        cf_music_watch_returned(w);
        assert(!host->active && top == &player && last_destination == CF_SHOW_NOW_PLAYING);
        new_page = &flow;
    }
    /* The covering player is never a withdrawal target, even during back. */
    assert(!cf_history_take(&retired, hb_silver_history_settled_top()));
    gesture[0xd5] = 1;
    stack_pop(); /* One manual back */
    assert(!cf_history_take(&retired, hb_silver_history_settled_top()));
    gesture[0xd5] = 0;
    assert(cf_history_take(&retired, hb_silver_history_settled_top()));
    assert(!retired.count && !cf_history_take(&retired, old.page));
    stack_pop(); /* Withdrawal of the exact settled retired page */
    assert(depth == 1 && top == &songs);
    watch_tick(w);
    assert(w->sample_top == &songs && !host->active && timer_delay == 300);
    stack[--depth] = NULL;
    top = &music;
    watch_tick(w);
}

/* The first withdrawal has already happened. Two older pages can share
 * the visible canvas without ever receiving another show or paint. */
struct wake_chain {
    CFMusicWatch *watch;
    CFMusicHistory retired;
    unsigned calls;
};

static void next_retired(void *context, void *settled)
{
    struct wake_chain *chain = context;
    CFMusicWatch *watch = chain->watch;
    assert(!watch->followup && settled == top);
    ++chain->calls;
    if (!cf_history_take(&chain->retired, settled)) return;
    stack_pop();
    if (chain->retired.count) {
        watch->leaving_page = settled;
        watch->followup = next_retired;
    }
}

static void test_cached_wake_chain(CFMusicWatch *w)
{
    struct controller pages[3] = {0};
    struct wake_chain chain = {.watch = w};
    assert(!depth);
    stack_push(&music);
    for (unsigned i = 0; i < 2; ++i) {
        stack_push(&pages[i]);
        cf_history_retire(&chain.retired, &pages[i]);
    }
    w->followup_context = &chain;
    w->followup = next_retired;
    w->leaving_page = top = &pages[2]; /* stale outgoing page */
    int before = reads;
    w->return_preview = &pages[2];
    for (int i = 0; i < 320; ++i) {
        history.busy = i & 1;
        watch_tick(w);
        assert(w->receiver && timer_delay == 300 && reads == before && !chain.calls);
    }
    history.busy = 0;
    w->return_preview = NULL;
    watch_tick(w);
    top = &pages[1];
    history.busy = 1;
    watch_tick(w);
    history.busy = 0;
    gesture[0xd5] = 1;
    watch_tick(w);
    gesture[0xd5] = 0;
    assert(!chain.calls && w->followup && depth == 3);
    watch_tick(w);
    assert(chain.calls == 1 && w->followup && depth == 2);
    watch_tick(w);
    assert(chain.calls == 2 && !w->followup && !chain.retired.count);
    assert(reads == before && depth == 1 && top == &music);
    stack[--depth] = NULL;
    w->followup = next_retired;
    set_pose(0);
    watch_tick(w);
    assert(!w->followup && chain.calls == 2 && reads == before + 1);
    w->followup_context = w->leaving_page = NULL;
    puts("PASS: one cached wake withdrawal per settled tick, stale top, busy, swipe and Music takeover");
}

static void test_missing_player_canvas(CFMusicHost *host, CFMusicWatch *watch)
{
    music.class_id = player.class_id = 0x087d2c58u;
    skip_binding = 1;
    for (int i = 0; i < 3; ++i) {
        int factory_count = player_factories, old_discards = discards;
        top = &music;
        set_pose(0);
        watch_tick(watch);
        set_pose(90);
        watch_tick(watch);
        watch_tick(watch);
        assert(host->active && top == &flow && !host->view_attached);
        remove_in_player_factory = i == 1;
        player_factory_failed = i == 2;
        watch_tick(watch);
        assert(!host->active && player_factories == factory_count + 1);
        assert(discards == old_discards + (i == 1));
        assert(top == (i == 0 ? &player : i == 1 ? &lock : &music));
        assert(last_destination == (i == 2 ? CF_RETURN_TO_MUSIC : CF_SHOW_NOW_PLAYING));
        remove_in_player_factory = player_factory_failed = 0;
        cf_music_watch_returned(watch);
        watch_tick(watch);
        assert(!host->active && player_factories == factory_count + 1);
    }
    set_pose(0);
    watch_tick(watch);
    skip_binding = 0;
    puts("PASS: unavailable player canvas restores one slot, respects takeover and handles missing factory");
}

static void test_music_watch(CFMusicHost *host)
{
    CFMusicWatch w = {0};
    int previous_reads = reads, start = begins;
    host->set_retry = NULL;
    top = &lock;
    cf_music_watch_start(&w, host, &history, NULL);
    cf_music_watch_start(&w, host, &history, "sbitem.hb.Files.clicked");
    cf_music_watch_start(&w, host, &history, "sbitem.Music.changed");
    cf_music_watch_start(&w, host, &history, "sbitem.Music.clicked.x");
    assert(!open_timer);
    cf_music_watch_start(&w, host, &history, "sbitem.Settings.clicked");
    for (int i = 0; i < 12; ++i) watch_tick(&w);
    assert(!w.receiver && !open_timer && reads == previous_reads);
    assert(!cf_music_watch_fired(&w, &history, &w.timer));

    lose_on_repaint = 0;
    synchronous_remove = 1;
    music.class_id = 0x087c9be8u;
    top = &music;
    latch_valid = 1;
    finger_down = 0;
    now_us = UINT32_MAX - 2000;
    set_pose(0);
    cf_music_watch_start(&w, host, &history, "sbitem.Music.clicked");
    assert(!cf_music_watch_fired(&w, &music, &w.timer));
    assert(!cf_music_watch_fired(&w, &history, &lock));
    now_us += 32500u;
    assert(cf_music_watch_fired(&w, &history, &w.timer));
    assert(timer_delay == 68 && reads == previous_reads);
    /* A second early wake must round once against the original deadline. */
    now_us += 32500u;
    assert(cf_music_watch_fired(&w, &history, &w.timer));
    assert(timer_delay == 35 && reads == previous_reads);
    watch_tick(&w);
    assert(!host->consumed_landscape && timer_delay == 300 && host->set_retry);
    for (int side = 90; side <= 270; side += 180) {
        set_pose(360 - side);
        watch_tick(&w);
        set_pose(side);
        watch_tick(&w);
        assert(!host->active);
        gesture[0xd5] = 1;
        previous_reads = reads;
        for (int i = 0; i < 16; ++i) watch_tick(&w);
        assert(w.receiver && previous_reads == reads);
        gesture[0xd5] = 0;
        watch_tick(&w);
        assert(!host->active);
        finger_down = 1;
        watch_tick(&w);
        assert(!host->active);
        finger_down = 0;
        /* The second sampled side is confirmed, then the independent
         * pre-scan reading spikes. Retry on the same UI one-shot. */
        invalid_sample_at = reads + 2;
        watch_tick(&w);
        assert(!host->active && host->armed_retry && timer_delay == 50);
        now_us += 10000;
        assert(cf_music_watch_fired(&w, &history, &w.timer));
        assert(timer_delay == 40 && !host->active);
        watch_tick(&w);
        assert(!host->armed_retry && !w.retry_token);
        ++start;
        assert(host->active && top == &flow && begins == start);
        previous_reads = reads;
        assert(!timer_delay && cf_music_watch_fired(&w, &history, &w.timer));
        assert(reads == previous_reads && begins == start);
        request = CF_RETURN_TO_MUSIC;
        frame_tick(host, binding);
        cf_music_watch_returned(&w);
        assert(!host->active && top == &music && !host->consumed_landscape);
    }
    /* An externally covered page ends its session. A new player owns the
     * foreground and must stay in place until a deliberate fresh turn. */
    for (int i = 0; i < 4; ++i) {
        static const unsigned sources[] = {0x087ced24u, 0x087c9be8u, 0x087c8fe4u, 0x087d2c58u};
        music.class_id = sources[i];
        set_pose(90);
        watch_tick(&w);
        watch_tick(&w);
        ++start;
        assert(host->active && top == &flow && begins == start);
        top = &player;
        player.class_id = 0x087d2c58u;
        int finished = ends;
        cf_music_removed(host, binding.ticket, CF_INTERRUPTED);
        cf_music_watch_returned(&w);
        assert(!host->active && ends == finished + 1 && !frame_delay);
        now_us += 180000000u;
        watch_tick(&w);
        watch_tick(&w);
        assert(!host->active && host->consumed_landscape && top == &player);
        gesture[0xd5] = 1;
        watch_tick(&w);
        gesture[0xd5] = 0;
        set_pose(0);
        watch_tick(&w);
        assert(!host->consumed_landscape && timer_delay && top == &player);
        top = &music;
        watch_tick(&w);
    }
    test_cached_wake_chain(&w);
    test_missing_player_canvas(host, &w);
    test_player_wake_back(host, &w, 0);
    test_player_wake_back(host, &w, 1);
    puts("PASS: one retired page after player wake, direct back and fresh landscape before back");
    music.class_id = 0x087c9be8u;
    player.class_id = 0;
    /* Rejected template on wake. The blank screen goes away, but a held
     * turn cannot loop and a fresh turn still works without relaunch. */
    int attempts = pushes;
    skip_binding = 1;
    set_pose(90);
    watch_tick(&w);
    watch_tick(&w);
    assert(host->active && !host->view_attached && top == &flow);
    watch_tick(&w);
    assert(!host->active && top == &music && w.receiver && timer_delay);
    watch_tick(&w);
    watch_tick(&w);
    assert(host->consumed_landscape && pushes == attempts + 1);
    skip_binding = 0;
    set_pose(0);
    watch_tick(&w);
    set_pose(270);
    watch_tick(&w);
    watch_tick(&w);
    assert(pushes == attempts + 2 && host->view_attached);
    request = CF_RETURN_TO_MUSIC;
    frame_tick(host, binding);
    cf_music_watch_returned(&w);
    assert(!host->active && top == &music);
    puts("PASS: no view after wake, fresh turn retries without a Home relaunch");
    puts("PASS: four cover sources, delayed wake, cancelled back and fresh portrait");
    top = &lock;
    previous_reads = reads;
    for (int i = 0; i < 20; ++i) watch_tick(&w);
    assert(timer_delay == 1000 && reads == previous_reads);
    top = &music;
    set_pose(0);
    watch_tick(&w);
    assert(reads == previous_reads + 1 && timer_delay == 300);
    top = &lock;
    previous_reads = reads;
    for (int i = 0; i < 72; ++i) watch_tick(&w);
    assert(!host->set_retry && !host->retry_context);
    assert(!open_timer && reads == previous_reads && timer_opens == timer_closes);
    /* Stop while dormant closes no timer twice. Returning after a
     * cancellation or a stale wake cannot resurrect the old watch. */
    cf_music_watch_start(&w, host, &history, "sbitem.Music.clicked");
    cf_music_watch_suspend(&w);
    cf_music_watch_suspend(&w);
    assert(!open_timer && timer_closes == timer_opens);
    assert(cf_music_watch_fired(&w, &history, &w.timer) && !open_timer);
    cf_music_watch_returned(&w);
    cf_music_watch_returned(&w);
    assert(open_timer && timer_delay == 100 && timer_opens == timer_closes + 1);
    cf_music_watch_suspend(&w);
    cf_music_watch_stop(&w);
    cf_music_watch_returned(&w);
    assert(!open_timer && timer_opens == timer_closes && !host->set_retry);
    assert(!cf_music_watch_fired(&w, &history, &w.timer));
    puts("PASS: suspended watch, stale wake, cancellation and original deadline");
    puts("PASS: stock taps, bounded detour, shared timer retry, half swipe, two sides, exit and reentry");
}

static int swipe_enabled, swipe_calls;
static void remember_swipe(int enabled)
{
    swipe_enabled = enabled;
    swipe_calls++;
}

static void test_music_cover(CFMusicHost *host)
{
    top = &music;
    host->set_back_swipe = remember_swipe;
    request = CF_KEEP_PAGE;
    set_pose(90);
    cf_music_motion(host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    assert(host->active && host->frame_armed);
    int old_draws = draws, old_updates = updates, start = begins;
    int old_ends = ends, old_cancels = cancellations;
    unsigned old_opens = frame_opens;
    CFMusicView old = binding;
    int losses = context_losses;
    top = &player;
    cf_music_view_hide(host, old);
    cf_music_view_hide(host, old);
    assert(swipe_calls == 1 && swipe_enabled && cancellations == old_cancels + 1);
    assert(!frame_delay && !host->frame_armed && host->view_attached);
    assert(context_losses == losses + 1);
    frame_tick(host, old);
    cf_music_view_frame(host, old, host);
    assert(draws == old_draws && updates == old_updates && ends == old_ends);

    /* Early show, then a gesture and a held touch. The parent keeps input. */
    cf_music_view_show(host, old);
    cf_music_view_show(host, old);
    int before_preview = previews, before_touch = latch_reads;
    player.class_id = 0x087d2c58u;
    gesture[0xd5] = 1;
    cf_music_view_frame(host, old, host);
    assert(previews == before_preview + 1 && latch_reads == before_touch && swipe_enabled);
    player.class_id = 0;
    cf_music_view_frame(host, old, host);
    assert(previews == before_preview + 1 && updates == old_updates);
    gesture[0xd5] = 0;
    frame_tick(host, old);
    top = &flow;
    gesture[0xd5] = 1;
    frame_tick(host, old);
    gesture[0xd5] = 0;
    finger_down = 1;
    frame_tick(host, old);
    assert(swipe_enabled && updates == old_updates && host->frame_armed);
    finger_down = 0;
    frame_tick(host, old);
    cf_music_view_frame(host, old, host);
    assert(swipe_calls == 2 && !swipe_enabled && !last_touch.down);
    assert(updates == old_updates + 1 && draws == old_draws + 1);

    /* No show or paint arrives after a slow return. The timer must
     * notice finger-up on its own without resuming work under the player. */
    top = &player;
    cf_music_view_hide(host, old);
    cf_music_view_show(host, old);
    for (int n = 0; n < 125; n++) frame_tick(host, old);
    assert(host->frame_armed && frame_delay == 160 && swipe_enabled);
    cf_music_view_frame(host, old, host);
    assert(draws == old_draws + 1 && updates == old_updates + 1);
    top = &flow;
    finger_down = 1;
    frame_tick(host, old);
    assert(frame_delay == 144);
    now_us += 144000;
    cf_music_view_tick(host, old, &native_view, &host->frame_timer);
    assert(frame_delay == 160 && updates == old_updates + 1);
    finger_down = 0;
    now_us += 160000;
    cf_music_view_tick(host, old, &native_view, &host->frame_timer);
    assert(frame_delay == 16 && !swipe_enabled && updates == old_updates + 2);
    cf_music_view_frame(host, old, host);
    assert(draws == old_draws + 2 && context_losses == losses + 2);
    assert(frame_opens == old_opens && begins == start && ends == old_ends);

    /* Never resurrect an old context or a removed session. */
    cf_music_view_hide(host, old);
    cf_music_view_lost(host, old);
    binding = cf_music_view_attach(host, host->ticket, top, &native_view);
    assert(binding.generation && old.generation != binding.generation);
    cf_music_view_hide(host, old);
    assert(host->frame_armed);
    cf_music_view_hide(host, binding);
    cf_music_view_show(host, old);
    assert(!host->frame_armed);
    cf_music_removed(host, host->ticket, CF_INTERRUPTED);
    cf_music_view_show(host, binding);
    assert(!host->active && !host->frame_armed && frame_opens == frame_closes);
    assert(ends == old_ends + 1);
    puts("PASS: temporary cover, early show, touch release without paint, same-address context reset, stale views and teardown");
}

static void test_retired_contact(void)
{
    unsigned held = 0, elapsed = 0;
    assert(!cf_history_contact_delay(&held, 0));
    for (unsigned i = 0; i < 220; ++i) {
        unsigned delay = cf_history_contact_delay(&held, 1);
        assert(delay == (i < 79 ? 32u : 250u));
        elapsed += delay;
    }
    assert(elapsed > 30000 && held == 80);
    assert(cf_history_contact_delay(&held, 0) == 16);
    assert(cf_history_contact_delay(&held, 1) == 32);
    assert(cf_history_contact_delay(&held, 0) == 16);
    assert(!cf_history_contact_delay(&held, 0));
    puts("PASS: sustained contact, slow sampling, release deferral and re-touch");
}

static void test_spare_screen(void)
{
    void *spare = NULL;
    CFMusicHost host = {.discard_unpushed = discard_unpushed, .spare_screen = &spare};
    host.navigation = owner = &host;
    top = &music;
    music.class_id = 0x087c9be8u;
    new_page = &flow;
    request = CF_KEEP_PAGE;
    latch_valid = 1;
    finger_down = 0;
    set_pose(90);
    int initial = shows, prior = discards, submitted = pushes;
    for (int k = 0; k < 6; k++) {
        top = &music;
        music.class_id = 0x087c9be8u;
        set_pose(90);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        touch_on_create = k == 0;
        turn_in_factory = k == 1;
        takeover_in_factory = k == 2;
        reenter_factory = k == 3;
        null_session_in_factory = k == 4;
        upright_in_factory = k == 5;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(!host.active && !host.preparing && !host.view_attached);
        assert(spare == &flow && shows == initial + k + 1 && discards == prior);
        uint32_t expired = host.ticket;
        cf_music_navigation_changed(&host, NULL);
        finger_down = touch_on_create = turn_in_factory = takeover_in_factory = 0;
        null_session_in_factory = upright_in_factory = 0;
        top = &music;
        set_pose(270);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        touch_on_scan = 1;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(!host.active && spare == &flow && shows == initial + k + 1);
        finger_down = touch_on_scan = 0;
        music.class_id = 0x087d2c58u;
        refuse_player_entry = 1;
        for (int j = 0; j < 100; ++j) {
            cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
            cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
            assert(!host.active && !host.preparing && spare == &flow);
            assert(shows == initial + k + 1 && discards == prior);
        }
        refuse_player_entry = 0;
        music.class_id = 0x087c9be8u;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(!spare && host.active && host.ticket != expired && top == &flow);
        assert(pushes == submitted + k + 1 && shows == initial + k + 1);
        /* A delivered paint, including a spontaneous one, restores the
         * fast cadence. Stale ticks, previews and foreign views cannot. */
        cf_music_view_frame(&host, binding, &host);
        if (k == 4) top = &lock;
        for (int j = 0; j < 32; j++) {
            assert(frame_delay == 16);
            frame_tick(&host, binding);
        }
        assert(frame_delay == 160 && host.ticks_without_paint == 32);
        top = &flow;
        cf_music_view_frame(&host, delivery(expired, &flow), &host);
        assert(frame_delay == 160 && host.ticks_without_paint == 32);
        now_us += 160000;
        cf_music_view_tick(&host, binding, &native_view, &host.frame_timer);
        assert(frame_delay == 160 && host.ticks_without_paint == 32);
        if (k & 1) {
            cf_music_view_hide(&host, binding);
            assert(!frame_delay && !host.ticks_without_paint);
            cf_music_view_show(&host, binding);
        }
        cf_music_view_frame(&host, binding, &host);
        assert(frame_delay == 16 && !host.ticks_without_paint);
        unsigned previous_repaints = repaints;
        cf_music_view_tick(&host, binding, &native_view, &host.frame_timer);
        assert(frame_delay == 16 && repaints == previous_repaints);
        cf_music_removed(&host, expired, CF_INTERRUPTED);
        assert(host.active && host.view_attached);
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
        assert(!spare && !host.active && frame_opens == frame_closes);
    }
    owner = NULL;
    puts("PASS: unanswered redraws slow down and a live paint or hide/show restores cadence");
    puts("PASS: reuse only an unsubmitted screen across cancellation, nested notifications and declined entries");
}

int main(void)
{
    test_retired_contact();
    test_borrowed_posture();
    CFMusicHost host = {.discard_unpushed = discard_unpushed};
    owner = &host;
    host.navigation = &host;
    /* The same landscape becomes eligible when the interactive back gesture settles. */
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, 0);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(begins == 0); /* Unrecognized top controller. */
    music.class_id = 0x087c9be8u;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    uint32_t first = host.ticket;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(first && begins == 1 && shows == 1);
    finger_down = 1; finger_x = 17; finger_y = 96;
    cf_music_view_frame(&host, delivery(first, &flow), &host);
    assert(draws == 1 && last_touch.x == 17 && last_touch.y == 96 && last_touch.down);
    finger_down = 0;
    CFMusicView old_view = binding;
    cf_music_view_lost(&host, old_view);
    assert(context_losses == 1 && host.active);
    frame_tick(&host, old_view);
    assert(!updates);
    binding = cf_music_view_attach(&host, first, &flow, &native_view);
    assert(binding.generation && binding.generation != old_view.generation);
    int before_reads = latch_reads;
    cf_music_view_frame(&host, old_view, &host);
    frame_tick(&host, old_view);
    cf_music_view_lost(&host, old_view);
    assert(draws == 1 && !updates && context_losses == 1 && latch_reads == before_reads);
    frame_tick(&host, delivery(first, &flow));
    assert(updates == 1 && hides == 0);

    request = CF_RETURN_TO_MUSIC;
    allow_dismiss = 0;
    frame_tick(&host, delivery(first, &flow));
    assert(!host.closing && last_destination == CF_RETURN_TO_MUSIC);
    allow_dismiss = 1;
    frame_tick(&host, delivery(first, &flow));
    frame_tick(&host, delivery(first, &flow));
    cf_music_view_frame(&host, delivery(first, &flow), &host);
    assert(host.closing && hides == 2 && draws == 1);
    cf_music_removed(&host, first, CF_DISMISS_COMPLETED);
    cf_music_removed(&host, first, CF_DISMISS_COMPLETED);
    assert(!host.active && !host.consumed_landscape && ends == 1 && shows == 1);
    /* Upright was observed by the page alone. */
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    uint32_t second = host.ticket;
    assert(second != first && host.active && shows == 2);
    cf_music_view_frame(&host, delivery(first, &flow), &host);
    cf_music_view_lost(&host, delivery(first, &flow));
    cf_music_removed(&host, first, CF_DISMISS_COMPLETED);
    assert(host.active && draws == 1 && context_losses == 1 && ends == 1);
    request = CF_SHOW_NOW_PLAYING;
    synchronous_remove = 1;
    frame_tick(&host, delivery(second, &flow));
    assert(!host.active && !host.closing && ends == 2 && last_destination == CF_SHOW_NOW_PLAYING);

    assert(top == &player && player_factories == 1);
    top = &music; /* navigate back to Albums for the next case */
    assert(!host.consumed_landscape);
    allow_present = 0;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(!host.active && ends == 3 && shows == 3);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, &music);
    library_ready = 0;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(!host.active && shows == 3 && begins == 4);

    /* External takeover while drawing is still scheduled. */
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, 0);
    library_ready = allow_present = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    assert(host.consumed_landscape);
    cf_music_view_frame(&host, delivery(host.ticket, &flow), &host);
    frame_tick(&host, delivery(host.ticket, &flow));
    assert(!host.active && ends == 4 && draws == 1 && hides == 3);
    assert(host.page == NULL && host.origin == NULL);

    /* A stale eligibility notification cannot open over another native page. */
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    top = &lock;
    int before = begins;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(begins == before && !host.active);
    top = &music;
    covered_on_begin = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(begins == before + 1 && !host.active && ends == 5 && shows == 4);
    covered_on_begin = 0; /* Music regains the top while the device is still sideways. */
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    uint32_t current = host.ticket;
    assert(host.active && host.page == &flow);
    int previous_updates = updates, previous_draws = draws, previous_hides = hides;
    int previous_cancels = cancellations;
    top = NULL; /* Transition with no visible controller yet. */
    frame_tick(&host, delivery(current, &flow));
    cf_music_view_frame(&host, delivery(current, &flow), &host);
    assert(updates == previous_updates && draws == previous_draws && cancellations == previous_cancels + 2);
    top = &flow;
    covered_on_update = 1; /* Cover during a media update, just before dismissal. */
    frame_tick(&host, delivery(current, &flow));
    assert(updates == previous_updates + 1 && hides == previous_hides && !host.closing);
    assert(cancellations == previous_cancels + 3);
    cf_music_removed(&host, current, CF_INTERRUPTED);
    assert(ends == 6 && !host.active);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    top = &music;
    remove_on_present = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(host.consumed_landscape && ends == 7 && !host.active && !host.page && !host.origin);
    music.class_id = 0x087d2c58u;
    /* An unavailable replacement keeps the original player. */
    int failed_entries = discards, initial_entries = player_entries;
    remove_on_present = covered_on_update = 0;
    refuse_player_entry = 1;
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(!host.active && top == &music && failed_entries + 1 == discards);
    refuse_player_entry = 0;
    /* Restore the player even if no song was selected. */
    synchronous_remove = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(host.active && !host.origin && player_entries == initial_entries + 1);
    request = CF_RETURN_TO_MUSIC;
    frame_tick(&host, delivery(host.ticket, &flow));
    assert(!host.active && top == &player && last_destination == CF_SHOW_NOW_PLAYING);
    puts("PASS: one player slot, declined entry and portrait without a track choice");
    /* A confirmed play restores the player by the same route. */
    remove_on_present = covered_on_update = synchronous_remove = 0;
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    request = CF_SHOW_NOW_PLAYING;
    frame_tick(&host, delivery(host.ticket, &flow));
    assert(host.closing && last_destination == CF_SHOW_NOW_PLAYING && top == &player);
    /* A lock interrupting this outstanding dismissal must not rearm landscape. */
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    assert(!host.active && host.consumed_landscape);
    /* Same origin during a right-swipe, with an upright notification missed by
     * Music. The gesture may settle back on Albums or commit to Music home. */
    void *visible;
    assert(hb_silver_read_navigation(NULL, gesture, &visible) == HB_NAV_UNAVAILABLE && !visible);
    assert(hb_silver_read_navigation((unsigned char *)&history, NULL, &visible) == HB_NAV_UNAVAILABLE);
    struct controller previous = { .class_id = 0x087c9be8u };
    top = &previous;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    int baseline = begins;
    history.busy = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    history.busy = 0;
    previous.busy = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    previous.busy = 0;
    gesture[0xd5] = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    gesture[0xd5] = 0;
    gesture[0x10c] = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    gesture[0x10c] = 0;
    assert(begins == baseline);
    /* A new gesture even after admission revokes the pending presentation. */
    int prior_shows = shows;
    drag_on_begin = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    assert(begins == baseline + 1 && shows == prior_shows && !host.consumed_landscape);
    drag_on_begin = 0;
    gesture[0x10c] = 0;
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    assert(begins == baseline + 1); /* A late Albums notification after commit. */
    uint32_t classes[] = {0x087ced24u, 0x087c8fe4u, 0x087c9be8u};
    enum cf_music_source sources[] = {CF_MUSIC_MAIN, CF_MUSIC_SONGS, CF_MUSIC_ALBUMS};
    for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
        music.class_id = classes[i];
        int prior_begins = begins;
        gesture[0xd5] = 1; /* The top stays identical while the user drags. */
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        gesture[0xd5] = 0;
        assert(!host.active && begins == prior_begins);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(host.active && host.source == sources[i]);
        int before_preview = previews, before_draw = draws, before_update = updates;
        flow.busy = 1;
        cf_music_view_frame(&host, delivery(host.ticket, &flow), &host);
        frame_tick(&host, delivery(host.ticket, &flow));
        assert(previews == before_preview + 1 && draws == before_draw && updates == before_update);
        flow.busy = 0;
        cf_music_view_frame(&host, delivery(host.ticket, &flow), &host);
        assert(draws == before_draw + 1);
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        top = &music;
    }
    /* One physical rotation, followed solely by navigation notifications. */
    int prior = begins;
    top = &music;
    gesture[0xd5] = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    cf_music_navigation_changed(&host, &music);
    assert(host.pending_landscape && begins == prior);
    gesture[0xd5] = 0;
    cf_music_navigation_changed(&host, &music); /* cancelled back to Albums */
    cf_music_navigation_changed(&host, &music);
    assert(host.active && host.source == CF_MUSIC_ALBUMS && begins == prior + 1);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);

    top = &previous;
    previous.busy = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &previous);
    music.class_id = 0x087ced24u;
    top = &music;
    cf_music_navigation_changed(&host, &previous); /* late event from Albums */
    assert(!host.active && host.pending_landscape);
    cf_music_navigation_changed(&host, &music); /* committed to Music home */
    assert(host.active && host.source == CF_MUSIC_MAIN && host.origin == &music);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);

    prior = begins;
    for (int exit = 0; exit < 3; exit++) {
        top = &music;
        music.busy = 1;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(host.pending_landscape);
        if (exit == 0) cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        if (exit == 1) cf_music_navigation_changed(&host, NULL);
        if (exit == 2) {
            top = &lock;
            cf_music_navigation_changed(&host, &lock);
        }
        music.busy = 0;
        top = &music;
        cf_music_navigation_changed(&host, &music);
        assert(!host.active && !host.pending_landscape && begins == prior);
    }
    int previous_ends = ends;
    notify_during_scan = &host;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(!host.active && !host.pending_landscape && !host.preparing);
    assert(begins == prior + 1 && ends == previous_ends + 1);
    int pushes_before = pushes;
    int ends_before = ends;
    assert(discards == failed_entries + 1);
    for (int cause = 0; cause < 5; cause++) {
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        takeover_in_factory = cause == 0;
        upright_in_factory = cause == 1;
        null_session_in_factory = cause == 2;
        alias_origin = cause == 3;
        allow_present = cause != 4;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(!host.active && !host.presenting && !host.page);
        assert(pushes == pushes_before && ends == ends_before + cause + 1);
        assert(discards == failed_entries + 1 + (cause < 3 ? cause + 1 : 3));
    }
    /* A stale controller may no longer be readable. Only the live top is
     * inspected. Mismatch can defer on a physical rotation during a back
     * gesture, and can never launch from a settled page by itself. */
    alias_origin = 0;
    allow_present = 1;
    host.retry_context = owner;
    host.set_retry = set_retry;
    void *obsolete = (void *)(uintptr_t)1;
    for (int commit = 0; commit <= 1; commit++) {
        top = commit ? &previous : &music;
        previous.busy = 0;
        music.class_id = 0x087c9be8u;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, obsolete);
        assert(!queued_retry && !host.pending_landscape);
        gesture[0xd5] = 1;
        prior = begins;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, obsolete);
        assert(queued_retry && !host.active && begins == prior);
        uint32_t initial = queued_retry;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(queued_retry == initial);
        deliver_retry(270); /* still dragging */
        assert(queued_retry && queued_retry != initial);
        cf_music_navigation_retry(&host, initial); /* delayed duplicate */
        assert(queued_retry && host.pending_landscape && begins == prior);
        gesture[0xd5] = 0;
        if (commit) {
            top = NULL;
            history.busy = 1;
            deliver_retry(270);
            assert(queued_retry && begins == prior);
            history.busy = 0;
            top = &music;
            music.class_id = 0x087ced24u;
        }
        deliver_retry(270); /* gesture ended without any navigation event */
        assert(host.active && !queued_retry && begins == prior + 1);
        assert(host.source == (commit ? CF_MUSIC_MAIN : CF_MUSIC_ALBUMS));
        int saved_draws = draws, saved_updates = updates, saved_losses = context_losses;
        int saved_cancels = cancellations;
        cf_music_view_frame(&host, delivery(host.ticket, &lock), &host);
        frame_tick(&host, delivery(host.ticket, &lock));
        cf_music_view_lost(&host, delivery(host.ticket, &lock));
        assert(draws == saved_draws && updates == saved_updates &&
               context_losses == saved_losses && cancellations == saved_cancels);
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    }
    prior = begins;
    for (int exit = 0; exit < 5; exit++) {
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        history.busy = 1;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        uint32_t stale = queued_retry;
        assert(stale);
        if (exit == 0) cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        if (exit == 1) cf_music_navigation_changed(&host, NULL);
        if (exit == 2) { top = &lock; deliver_retry(90); }
        if (exit == 3) deliver_retry(0);  /* missed upright notification */
        if (exit == 4) deliver_retry(-1); /* unavailable physical orientation */
        history.busy = 0;
        top = &music;
        cf_music_navigation_retry(&host, stale);
        assert(!host.pending_landscape && !queued_retry && begins == prior);
    }
    assert(schedules == 10 && stops == 2);
    set_pose(90);
    music.busy = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    uint32_t late = queued_retry;
    music.busy = 0;
    cf_music_navigation_changed(&host, &music);
    assert(host.active && !queued_retry && stops == 3);
    int on_enter = begins;
    cf_music_navigation_retry(&host, late);
    assert(host.active && begins == on_enter);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    /* A navigation-complete event can beat both the one-shot and the next
     * orientation notification. Test physical pose at the point of use. */
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    set_pose(90);
    music.busy = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    late = queued_retry;
    assert(late);
    music.busy = 0;
    set_pose(0);
    prior = begins;
    cf_music_navigation_changed(&host, &music);
    assert(!host.pending_landscape && !queued_retry && !host.active && begins == prior);
    int idle_reads = reads;
    cf_music_navigation_retry(&host, late);
    cf_music_navigation_changed(&host, &music);
    assert(reads == idle_reads);
    for (int at_factory = 0; at_factory <= 1; at_factory++) {
        set_pose(270);
        turn_during_scan = !at_factory;
        turn_in_factory = at_factory;
        int old_discards = discards, old_ends = ends, old_pushes = pushes;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(!host.active && !host.consumed_landscape && ends == old_ends + 1);
        assert(discards == old_discards + at_factory && pushes == old_pushes);
    }
    turn_in_factory = turn_during_scan = 0;
    set_pose(270);
    lock_during_push = 1;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(host.active && host.interrupted && !host.presenting && top == &flow);
    int before_draw = draws, before_update = updates, before_preview = previews;
    cf_music_view_frame(&host, delivery(host.ticket, &flow), &host);
    frame_tick(&host, delivery(host.ticket, &flow));
    assert(draws == before_draw && updates == before_update && previews == before_preview);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    top = &music;
    lock_during_push = 0;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(host.active && !host.interrupted);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    for (int side = 90; side <= 270; side += 180) {
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, NULL);
        set_pose(side);
        flip_in_factory = 360 - side;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(host.active && top == &flow);
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    }
    /* Two recorded Music Home cycles: orientation(3), rotation(90/270),
     * orientation(2). Sensor readings and page removals below are simulated. */
    flip_in_factory = 0;
    music.class_id = 0x087ced24u;
    for (int side = 90; side <= 270; side += 180) {
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        set_pose(side);
        int initial_pushes = pushes, initial_reads = reads;
        cf_music_motion(&host, CF_ROTATION_NOTICE, side, top);
        cf_music_motion(&host, CF_ROTATION_NOTICE, CF_LANDSCAPE, top);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, 99, top);
        assert(pushes == initial_pushes && reads == initial_reads);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(pushes == initial_pushes + 1 && host.active);
        cf_music_motion(&host, CF_ROTATION_NOTICE, side, &music);
        assert(pushes == initial_pushes + 1);
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
        top = &music;
        cf_music_motion(&host, CF_ROTATION_NOTICE, 0, top);
        assert(host.consumed_landscape);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        assert(!host.consumed_landscape);
    }

    /* A list press can start before the notice, while scanning, or while
     * the factory is running. At each boundary the native list keeps it. */
    int old_fallback = fallback_reads;
    for (int when = 0; when < 3; when++) {
        int initial_pushes = pushes, initial_begins = begins;
        int initial_ends = ends, initial_discards = discards;
        finger_down = when == 0;
        touch_on_scan = when == 1;
        touch_on_create = when == 2;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(!host.active && !host.pending_landscape && !queued_retry);
        assert(initial_pushes == pushes && finger_down == 1);
        assert(begins == initial_begins + (when != 0) && ends == initial_ends + (when != 0));
        assert(discards == initial_discards + (when == 2));
    }
    assert(fallback_reads == old_fallback);
    finger_down = touch_on_scan = touch_on_create = 0;
    latch_valid = 0;
    for (int status = -1; status <= 2; status++) {
        queued_status = status; /* empty, press, release, move */
        int expected = status == -1 || status == 1;
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(host.active == expected && queued_status == status);
        if (host.active) cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    }
    assert(fallback_reads > old_fallback);
    latch_valid = 1;
    music.class_id = 0x087c9be8u;
    request = CF_SHOW_NOW_PLAYING;
    for (int failure = 0; failure < 5; ++failure) {
        top = &music;
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_PORTRAIT, top);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
        assert(host.active && top == &flow);
        player_factory_failed = failure == 0 || failure == 3;
        cover_in_player_factory = failure == 1 || failure == 3;
        remove_in_player_factory = failure == 4;
        allow_dismiss = failure != 2;
        int old_discards = discards, old_hides = hides;
        frame_tick(&host, delivery(host.ticket, &flow));
        if (failure == 0) {
            assert(top == &music && host.closing && last_destination == CF_RETURN_TO_MUSIC);
        } else if (failure == 2) {
            assert(top == &flow && !host.closing && discards == old_discards + 1);
            allow_dismiss = 1;
            frame_tick(&host, delivery(host.ticket, &flow));
            assert(top == &player && host.closing && last_destination == CF_SHOW_NOW_PLAYING);
        } else {
            assert(top == &lock && hides == old_hides);
            assert(discards == old_discards + !player_factory_failed);
        }
        cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    }
    player_factory_failed = cover_in_player_factory = remove_in_player_factory = 0;
    test_sensor_lag(&host);
    request = CF_SHOW_NOW_PLAYING;
    for (int draw = 0; draw <= 1; draw++) {
        int old_ends = ends, old_hides = hides, old_factories = player_factories;
        set_pose(90);
        cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
        assert(host.active && top == &flow);
        interrupt_draw = draw;
        interrupt_update = !draw;
        if (draw) cf_music_view_frame(&host, delivery(host.ticket, &flow), &host);
        else frame_tick(&host, delivery(host.ticket, &flow));
        assert(!host.active && ends == old_ends + 1 && !interrupt_draw && !interrupt_update);
        assert(hides == old_hides && player_factories == old_factories);
    }
    top = &music;
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, &music);
    assert(host.active);
    for (int draw = 0; draw <= 1; draw++) {
        int old_losses = context_losses, old_factories = player_factories;
        lose_view_in_callback = 1;
        if (draw) cf_music_view_frame(&host, binding, &host);
        else frame_tick(&host, binding);
        assert(host.active && !host.closing && !host.view_attached && !host.reset_view);
        assert(context_losses == old_losses + 1 && player_factories == old_factories);
        binding = cf_music_view_attach(&host, host.ticket, top, &native_view);
        assert(binding.generation);
    }
    /* Release uses the last point from this surface only. A preview never
     * samples the fallback and a new surface cannot inherit the old tap. */
    latch_valid = 0;
    queued_status = 0;
    int polls = fallback_reads;
    history.busy = 1;
    cf_music_view_frame(&host, binding, &host);
    assert(fallback_reads == polls);
    history.busy = 0;
    cf_music_view_frame(&host, binding, &host);
    assert(last_touch.down && last_touch.x == 7 && last_touch.y == 8);
    queued_status = 1;
    cf_music_view_frame(&host, binding, &host);
    assert(!last_touch.down && last_touch.x == 7 && last_touch.y == 8);
    cf_music_view_lost(&host, binding);
    binding = cf_music_view_attach(&host, host.ticket, top, &native_view);
    cf_music_view_frame(&host, binding, &host);
    assert(!last_touch.down && last_touch.x == 0 && last_touch.y == 0);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    test_native_retry(&host);
    /* A frame event can arrive early, belong to another view, or lose its
     * own binding during repaint. Re-arming must survive only a live frame. */
    set_pose(90);
    cf_music_motion(&host, CF_ORIENTATION_NOTICE, CF_LANDSCAPE, top);
    assert(host.active && frame_delay == 16);
    int old_updates = updates;
    unsigned old_paints = repaints;
    now_us = host.frame_start_us + 11101;
    assert(!cf_music_view_tick(&host, binding, &lock, &host.frame_timer));
    assert(!cf_music_view_tick(&host, binding, &native_view, &lock));
    assert(cf_music_view_tick(&host, binding, &native_view, &host.frame_timer));
    assert(frame_delay == 5 && updates == old_updates && repaints == old_paints);
    request = CF_KEEP_PAGE;
    lose_on_repaint = 1;
    now_us = host.frame_start_us + 16000;
    assert(cf_music_view_tick(&host, binding, &native_view, &host.frame_timer));
    assert(updates == old_updates + 1 && repaints == old_paints + 1);
    assert(!host.view_attached && !host.frame_armed && frame_closes == frame_opens);
    cf_music_removed(&host, host.ticket, CF_INTERRUPTED);
    assert(frame_closes == frame_opens);
    test_music_history();
    test_music_watch(&host);
    test_music_cover(&host);
    test_spare_screen();
    puts("PASS: timer updates visible page before repaint, closes on loss, never rearms a removed view");
    puts("PASS: lazy UI timer, receiver identity, cancel/rearm, early stale notice, wrap and teardown");
    puts("PASS: same-page view replacement rejects late draw, update and loss, including nested loss");
    puts("PASS: preview never polls touch; release coordinates belong to one interactive view");
    puts("PASS: nested draw/update removal revokes immediately and releases once after return");
    puts("PASS: single notice, sensor lag, spikes, cancellation and wrap-safe 500 ms deadline");
    puts("PASS: retained Music entry, atomic Now Playing replacement and factory takeover");
    puts("PASS: posture starts both entries before angle delivery; native list retains held touch");
    puts("PASS: both first-frame directions follow the physical pose at push");
    puts("PASS: physical pose during settle, scan and factory; immediate revoke on lock");
    puts("PASS: 50 ms one-shot, stale source during back, idle cancellation and foreign surface");
    puts("PASS: resource factory failure, abandoned controller disposal and synchronous native push");
    puts("PASS: single rotation with gesture cancel/commit, portrait or takeover during deferral");
    puts("PASS: Music page identity, drag-back cancel/commit, interrupted catalog scan and return destinations");
}
