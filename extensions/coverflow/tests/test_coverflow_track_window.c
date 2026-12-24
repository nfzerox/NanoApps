#include "track_window.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { ALBUMS = 2000, LONG_ALBUM = 1200, SHORT_ALBUM = 10 };
enum ReadMode { NORMAL, SHORT_READ, CHANGED_GENERATION, BAD_ORDINAL, BAD_TITLE };
typedef struct {
    uint64_t generation;
    uint32_t calls, rows_read, max_batch;
    enum ReadMode mode;
} Library;

static uint64_t pid_for(CFAlbumSnapshot src, uint32_t row)
{
    return (src.generation << 52) + (src.album << 32) + row + 1;
}

static uint32_t fetch(void *ctx, CFAlbumSnapshot src, uint32_t first, uint32_t n,
                      CFWindowRow *rows)
{
    Library *lib = ctx;
    assert(n <= CF_WINDOW_ROWS && first < src.total && n <= src.total - first);
    lib->calls++;
    lib->rows_read += n;
    if (n > lib->max_batch) lib->max_batch = n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ordinal = first + i;
        rows[i] = (CFWindowRow){ .pid = pid_for(src, ordinal), .ordinal = ordinal,
                                .seconds = 180, .disc_track = ordinal % 10 + 1 };
        snprintf(rows[i].title, sizeof(rows[i].title), "曲目 %u", ordinal + 1);
    }
    switch (lib->mode) {
    case SHORT_READ: return n - 1;
    case CHANGED_GENERATION: lib->generation++; break;
    case BAD_ORDINAL: rows[n - 1].ordinal = first + n; break;
    case BAD_TITLE: memset(rows[n - 1].title, 'x', sizeof(rows[0].title)); break;
    default: break;
    }
    return src.generation == lib->generation ? n : 0;
}

int main(void)
{
    static CFTrackWindow window;
    Library lib = { .generation = 1 };
    CFAlbumSnapshot album = { .generation = 1, .album = ALBUMS, .total = LONG_ALBUM };
    assert(!cf_window_row(&window, album, 0) && lib.calls == 0);
    assert(cf_window_load(&window, album, 127, 5, fetch, &lib));
    assert(cf_window_row(&window, album, 128)->pid == pid_for(album, 128));
    assert(cf_window_load(&window, album, 129, 5, fetch, &lib) && lib.calls == 1);

    /* A detached preview only sees a complete, matching cached range. */
    assert(cf_window_load(&window, album, 129, 5, NULL, NULL));
    assert(!cf_window_load(&window, album, 1195, 5, NULL, NULL));
    CFAlbumSnapshot foreign = album;
    --foreign.album;
    assert(!cf_window_load(&window, foreign, 129, 5, NULL, NULL));
    assert(lib.calls == 1 && cf_window_row(&window, album, 128)->pid == pid_for(album, 128));

    assert(cf_window_load(&window, album, 1195, 5, fetch, &lib));
    assert(!cf_window_row(&window, album, 128));
    const CFWindowRow *end = cf_window_row(&window, album, 1199);
    assert(end && !strcmp(end->title, "曲目 1200") && end->pid == pid_for(album, 1199));
    assert(end->disc_track == 10);
    CFAlbumSnapshot other = { .generation = 1, .album = ALBUMS - 1, .total = SHORT_ALBUM };
    for (enum ReadMode m = SHORT_READ; m <= BAD_TITLE; m++) {
        lib.mode = m;
        lib.generation = 1;
        assert(!cf_window_load(&window, other, 0, 5, fetch, &lib));
        assert(!cf_window_row(&window, other, 0));
        assert(cf_window_row(&window, album, 1199) == end && end->pid == pid_for(album, 1199));
    }
    lib.mode = NORMAL;
    lib.generation = 2;
    other.generation = 2;
    assert(cf_window_load(&window, other, 0, 5, fetch, &lib));
    assert(!cf_window_row(&window, album, 1199));
    CFAlbumSnapshot refreshed = other;
    refreshed.generation++;
    assert(!cf_window_row(&window, refreshed, 0));
    CFAlbumSnapshot empty = other;
    empty.total = 0;
    assert(!cf_window_load(&window, empty, 0, 1, fetch, &lib));

    /* Visit every row of every synthetic album. No backing song array. */
    uint32_t total_rows = 0;
    for (uint32_t id = 1; id <= ALBUMS; id++) {
        CFAlbumSnapshot s = { .generation = 2, .album = id,
                              .total = id == ALBUMS ? LONG_ALBUM : SHORT_ALBUM };
        for (uint32_t r = 0; r < s.total; r++) {
            uint32_t visible = s.total - r < 5 ? s.total - r : 5;
            assert(cf_window_load(&window, s, r, visible, fetch, &lib));
            assert(cf_window_row(&window, s, r)->pid == pid_for(s, r));
            assert(cf_window_row(&window, s, r + visible - 1)->ordinal == r + visible - 1);
            total_rows++;
        }
    }
    CFAlbumSnapshot limit = { .generation = 2, .album = 1, .total = UINT32_MAX };
    assert(!cf_window_load(&window, limit, UINT32_MAX - 5, 6, fetch, &lib));
    assert(cf_window_load(&window, limit, UINT32_MAX - 5, 5, fetch, &lib));
    assert(!cf_window_row(&window, limit, UINT32_MAX));
    assert(lib.max_batch == CF_WINDOW_ROWS);
    printf("PASS: %u albums, %u track identities, %u rows max per fetch, %zu bytes for both banks and state\n",
           ALBUMS, total_rows, lib.max_batch, sizeof(window));
    return 0;
}
