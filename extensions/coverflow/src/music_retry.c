#include "music_retry.h"
#include "hb_sdk.h"
#include <stddef.h>

static void schedule(void *context, uint32_t token, unsigned delay_ms)
{
    CFMusicRetry *retry = context;
    if (retry->token) {
        retry->token = 0;
        hb_silver_timer_stop(&retry->timer);
    }
    if (!token) return;
    if (!retry->open) {
        hb_silver_timer_open(&retry->timer, retry->receiver);
        retry->open = 1;
    }
    retry->token = token;
    retry->start_us = hb_time_uptime_us();
    retry->delay_ms = delay_ms; /* The coordinator requests 50 ms. */
    hb_silver_timer_arm(&retry->timer, delay_ms);
}

int cf_music_retry_bind(CFMusicRetry *retry, CFMusicHost *host, void *receiver)
{
    if (!retry || !host || !receiver || retry->host || host->set_retry || host->pending_landscape)
        return 0;
    retry->host = host;
    retry->receiver = receiver;
    host->retry_context = retry;
    host->set_retry = schedule;
    return 1;
}

int cf_music_retry_fired(CFMusicRetry *retry, void *receiver, const void *timer)
{
    if (!retry->host || !retry->open || receiver != retry->receiver || timer != &retry->timer)
        return 0;
    if (!retry->token) return 1;
    uint32_t elapsed = hb_time_uptime_us() - retry->start_us;
    uint32_t due = retry->delay_ms * 1000u;
    /* The OS identifies the timer object, not the arm generation. Treat an
     * old queued notice as a wake-up only. It cannot advance the deadline. */
    hb_silver_timer_stop(&retry->timer);
    if (elapsed < due) {
        hb_silver_timer_arm(&retry->timer, (due - elapsed + 999u) / 1000u);
        return 1;
    }
    uint32_t token = retry->token;
    retry->token = 0;
    cf_music_navigation_retry(retry->host, token);
    return 1;
}

void cf_music_retry_unbind(CFMusicRetry *retry)
{
    CFMusicHost *host = retry->host;
    if (!host) return;
    host->set_retry = NULL;
    host->retry_context = NULL;
    host->pending_landscape = host->waiting_for_pose = host->armed_retry = 0;
    retry->host = NULL;
    retry->receiver = NULL;
    if (retry->token) hb_silver_timer_stop(&retry->timer);
    if (retry->open) hb_silver_timer_close(&retry->timer);
    retry->open = 0;
    retry->token = 0;
}
