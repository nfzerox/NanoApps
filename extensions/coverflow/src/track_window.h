#ifndef CF_TRACK_WINDOW_H
#define CF_TRACK_WINDOW_H

#include <stdint.h>

/* Four 3-row blocks match the track list's display cache. */
enum { CF_WINDOW_BLOCK = 3, CF_WINDOW_ROWS = 12 };

typedef struct {
    uint64_t pid;
    uint32_t ordinal, seconds;
    uint16_t disc_track;
    char title[192];
} CFWindowRow;

/* Rows with an unavailable identity can still display their metadata. */
static inline int cf_track_pid_valid(uint64_t pid)
{
    return pid != 0 && pid != UINT64_MAX;
}

typedef struct {
    uint64_t generation, album;
    uint32_t total;
} CFAlbumSnapshot;

/* Return the number of complete rows copied in source order. Return zero if
 * the source changed during the read. The caller serializes refresh and draw. */
typedef uint32_t (*CFReadRows)(void *, CFAlbumSnapshot, uint32_t first,
                              uint32_t count, CFWindowRow *out);

/* Zero-initialize once. Scratch lives with the window to keep it off the
 * drawing thread's stack. A failed refill leaves the previous page intact. */
typedef struct {
    CFAlbumSnapshot source;
    uint32_t first, count, bank;
    CFWindowRow rows[2][CF_WINDOW_ROWS];
} CFTrackWindow;

int cf_window_load(CFTrackWindow *, CFAlbumSnapshot, uint32_t first,
                   uint32_t visible, CFReadRows, void *reader);
/* The returned row remains valid until the next successful refill. */
const CFWindowRow *cf_window_row(const CFTrackWindow *, CFAlbumSnapshot, uint32_t ordinal);

#endif
