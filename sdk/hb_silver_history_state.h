/* Silver navigation state on 39A10023. These objects are borrowed on the UI
 * task. A private helper also lets host tests supply aligned object storage. */
#ifndef HB_SILVER_HISTORY_STATE_H
#define HB_SILVER_HISTORY_STATE_H

#include "hb_silver_app.h"

static inline enum hb_silver_navigation_state
hb_silver_read_navigation(const unsigned char *history, const unsigned char *back_gesture,
                          void **visible)
{
    enum {
        HISTORY_TOP = 0x10, HISTORY_TRANSITION = 0x18, CONTROLLER_TRANSITION = 0x48,
        BACK_DRAGGING = 0xd5, BACK_SUBGESTURE = 0x10c
    };
    unsigned char *top = history ? *(unsigned char *const *)(history + HISTORY_TOP) : 0;
    *visible = top;
    if (!history || !back_gesture) return HB_NAV_UNAVAILABLE;
    if (back_gesture[BACK_DRAGGING] || back_gesture[BACK_SUBGESTURE]) return HB_NAV_BACK;
    if (history[HISTORY_TRANSITION] || (top && top[CONTROLLER_TRANSITION]))
        return HB_NAV_TRANSITION;
    return top ? HB_NAV_SETTLED : HB_NAV_UNAVAILABLE;
}
#endif
