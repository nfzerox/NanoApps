#ifndef CF_RETURN_PATH_H
#define CF_RETURN_PATH_H

#include "coverflow.h"
#include "track_window.h"

typedef struct {
    uint64_t requested_pid;
    int confirmed;
} CFReturnPath;

/* The caller records a PID only after its album-queue request succeeds.
 * A later external track change keeps the route earned by that selection. */
static inline enum cf_page_request cf_return_path(CFReturnPath *path,
                                                  uint64_t observed_pid,
                                                  int leave)
{
    if (cf_track_pid_valid(path->requested_pid) && path->requested_pid == observed_pid)
        path->confirmed = 1;
    if (!leave) return CF_KEEP_PAGE;
    return path->confirmed ? CF_SHOW_NOW_PLAYING : CF_RETURN_TO_MUSIC;
}

#endif
