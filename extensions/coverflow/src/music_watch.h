#ifndef CF_MUSIC_WATCH_H
#define CF_MUSIC_WATCH_H
#include "music_host.h"

/* Owned by the Home UI receiver. A stock tap only opens a short search
 * window. Only a settled, supported Music controller can supply samples. */
typedef struct {
    hb_silver_timer_t timer;
    CFMusicHost *host;
    void *receiver, *sample_top;
    /* Identity only, scoped to a visible retired view's pending return. */
    void *return_preview;
    uint32_t start_us;
    uint32_t retry_token;
    unsigned remaining, delay_ms, parked_checks;
    int first_wake, seen_music, suspended;
    int previous;
    /* One settled observation after retiring a page. A normal Music page
     * cancels this without an extra sensor read or timer. */
    void (*followup)(void *context, void *settled);
    void *followup_context, *leaving_page;
} CFMusicWatch;

int cf_music_stock_tap(const char *event);
void cf_music_watch_start(CFMusicWatch *, CFMusicHost *, void *receiver, const char *event);
void cf_music_watch_suspend(CFMusicWatch *);
void cf_music_watch_returned(CFMusicWatch *);
void cf_music_watch_stop(CFMusicWatch *);
int cf_music_watch_fired(CFMusicWatch *, void *receiver, const void *timer);
#endif
