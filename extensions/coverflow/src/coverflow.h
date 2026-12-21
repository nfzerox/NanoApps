#ifndef COVERFLOW_H
#define COVERFLOW_H

#include "hb_surface_input.h"

enum cf_page_request {
    CF_KEEP_PAGE,
    CF_RETURN_TO_MUSIC,
    CF_SHOW_NOW_PLAYING
};

/* One session per host. Serialize all calls on the Music UI task.
 * Begin only after the originating page settles and the library is available. */
int cf_page_begin(void);
/* Supply the final calibrated landscape sign before push can deliver a frame. */
void cf_page_set_entry_direction(int direction);
/* Call before drawing, outside a GL scene. Service media requests from the
 * last frame. The host owns the navigation decision and original page. */
enum cf_page_request cf_page_update(void);
/* A NULL touch draws the entry transition without granting input ownership. */
void cf_page_draw(void *context, const hb_spoint_t *touch);
/* Withdraw queued touch actions if this page temporarily loses input ownership. */
void cf_page_cancel_input(void);
/* The host destroys the page-owned GL context on loss or exit. A recreated
 * context can reuse the same address, so signal loss before the next draw. */
void cf_page_context_lost(void);
/* Call on cover, sleep, USB takeover or exit before releasing the module. */
void cf_page_end(void);
/* Called only in the draw callback of a retired GL surface. */
void cf_page_clear_idle(void);
#endif
