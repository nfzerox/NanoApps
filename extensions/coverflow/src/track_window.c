#include "track_window.h"
#include <string.h>

static int contains(const CFTrackWindow *window, CFAlbumSnapshot source, uint32_t ordinal)
{
    return window->source.generation == source.generation &&
           window->source.album == source.album && window->source.total == source.total &&
           ordinal >= window->first && ordinal - window->first < window->count;
}

const CFWindowRow *cf_window_row(const CFTrackWindow *window, CFAlbumSnapshot source,
                                 uint32_t ordinal)
{
    if (!contains(window, source, ordinal)) return NULL;
    return &window->rows[window->bank][ordinal - window->first];
}

int cf_window_load(CFTrackWindow *window, CFAlbumSnapshot source, uint32_t first,
                   uint32_t visible, CFReadRows read_rows, void *reader)
{
    if (!visible || visible > CF_WINDOW_ROWS || first >= source.total ||
        visible > source.total - first) return 0;
    if (contains(window, source, first) && contains(window, source, first + (visible - 1)))
        return 1;

    uint32_t start = first - first % CF_WINDOW_BLOCK;
    if (first - start + visible > CF_WINDOW_ROWS) start = first;
    uint32_t count = source.total - start;
    if (count > CF_WINDOW_ROWS) count = CF_WINDOW_ROWS;

    uint32_t next = window->bank ^ 1u;
    CFWindowRow *rows = window->rows[next];
    if (!read_rows || read_rows(reader, source, start, count, rows) != count) return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (rows[i].ordinal != start + i ||
            !memchr(rows[i].title, 0, sizeof(rows[i].title))) return 0;
    }
    window->source = source;
    window->first = start;
    window->count = count;
    window->bank = next;
    return 1;
}
