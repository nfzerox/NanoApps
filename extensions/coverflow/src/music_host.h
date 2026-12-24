#ifndef CF_MUSIC_HOST_H
#define CF_MUSIC_HOST_H

#include "coverflow.h"
#include "music_notice.h"
#include "hb_silver_timer.h"

/* One zero-initialized host per Music navigator. Calls run on its UI task.
 * List origins stay on the stack. Now Playing shares its slot with the page. A successful
 * dismiss eventually delivers removed (possibly inside the call). A busy
 * navigator can decline dismissal and receive another request next update. */

enum { CF_MUSIC_LAYOUT_ID = 0x0dae0001, CF_MUSIC_SCREEN_ID = 0x0dae0002 };

enum cf_removal { CF_INTERRUPTED, CF_DISMISS_COMPLETED };

/* Copy by value into both the native view callback and its update timer.
 * A replacement view may have the same address and page as its predecessor. */
typedef struct {
    void *page;
    uint32_t ticket, generation;
} CFMusicView;

typedef struct {
    void *navigation;
    void (*trace)(const char *, uint32_t, uint32_t);
    /* Configure after registering the bundled screen and its renderer.
     * Discard is called only for a distinct controller never passed to push. */
    void (*discard_unpushed)(void *navigation, void *page);
    /* Optional single UI-task slot for the fixed SCRN/layout only. A
     * distinct, never-submitted result remains caller-owned. The slot
     * must outlive the navigator and must not hold a player or view. */
    void **spare_screen;
    /* Optional UI-task one-shot. Nonzero tokens are delivered asynchronously
     * after delay_ms. (0, 0) cancels the outstanding delivery. */
    void *retry_context;
    void (*set_retry)(void *retry_context, uint32_t token, unsigned delay_ms);
    uint32_t retry_sequence, armed_retry;
    uint32_t pose_wait_start_us;
    int waiting_for_pose;
    enum cf_music_source source;
    void *origin;
    void *page;
    uint32_t ticket, view_generation;
    int view_attached, reset_view;
    /* A covered view retains its page but may lose its GL context. Only a settled
     * return can take edge gestures back from the covering screen. */
    enum { CF_VIEW_VISIBLE, CF_VIEW_HIDDEN, CF_VIEW_RETURNING } visibility;
    unsigned resume_ticks, frame_delay_ms, ticks_without_paint;
    void (*set_back_swipe)(int enabled);
    hb_spoint_t view_touch;
    hb_silver_timer_t frame_timer;
    void *frame_receiver;
    uint32_t frame_start_us;
    int frame_armed;
    int active, presenting, closing, interrupted, consumed_landscape;
    int pending_landscape, preparing, in_callback;
} CFMusicHost;

/* Dispatch copied scalars on the Music UI task after normal message handling.
 * kind identifies the decoded message type. An orientation reports posture;
 * a rotation reports an angle within a posture and cannot request entry. */
enum cf_motion_kind { CF_ORIENTATION_NOTICE = 1, CF_ROTATION_NOTICE };
void cf_music_motion(CFMusicHost *host, enum cf_motion_kind kind, uint32_t value, void *origin);
/* Call on navigation settle with the current live controller, or with NULL
 * when Music loses its session (e.g. Home or lock). */
void cf_music_navigation_changed(CFMusicHost *host, void *origin);
/* Pass the original token. The coordinator samples physical pose on delivery. */
void cf_music_navigation_retry(CFMusicHost *host, uint32_t token);
/* Attach the native GL view once, before its first draw. This starts its
 * 16 ms one-shot update timer. A zero generation means rejected.
 * Lose the old binding before attaching a recreated GL context. All four
 * operations are serialized by the host, including draws on the UI task. */
CFMusicView cf_music_view_attach(CFMusicHost *host, uint32_t ticket, void *page, void *native_view);
void cf_music_view_frame(CFMusicHost *host, CFMusicView view, void *context);
/* From a UI timer message, pass its actual receiver and source timer. */
int cf_music_view_tick(CFMusicHost *host, CFMusicView view, void *receiver, const void *timer);
/* Hide and temporary exit can arrive in either order. A true exit
 * must still call cf_music_removed, including during a pending resume. */
void cf_music_view_hide(CFMusicHost *host, CFMusicView view);
void cf_music_view_show(CFMusicHost *host, CFMusicView view);
void cf_music_view_lost(CFMusicHost *host, CFMusicView view);
/* Called on exit or takeover, including Home, lock and USB. Cancel queued
 * work and destroy the page-owned GL context as part of removing its screen. */
void cf_music_removed(CFMusicHost *host, uint32_t ticket, enum cf_removal reason);

#endif
