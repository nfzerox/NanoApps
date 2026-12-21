#ifndef CF_MUSIC_RETRY_H
#define CF_MUSIC_RETRY_H

#include "music_host.h"
#include "hb_silver_timer.h"

typedef struct {
    hb_silver_timer_t timer;
    CFMusicHost *host;
    void *receiver;
    uint32_t token, start_us, delay_ms;
    int open;
} CFMusicRetry;

/* Bind once to a live native UI receiver. The zero-initialized binding and
 * receiver must outlive delivery. No native timer is created until needed. */
int cf_music_retry_bind(CFMusicRetry *retry, CFMusicHost *host, void *receiver);
/* Call from ordinary UI timer delivery with the OS-reported receiver and
 * timer identity. Returns 0 for other timers, which keep their normal path. */
int cf_music_retry_fired(CFMusicRetry *retry, void *receiver, const void *timer);
/* Call before disposing the receiver, even if a retry is pending. */
void cf_music_retry_unbind(CFMusicRetry *retry);

#endif
