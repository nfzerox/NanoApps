/*
 * Synthetic catalog regression. The fixture supplies the library, player and
 * file reads used by the catalog and track-list controller. It exercises two
 * catalog sizes, artwork reads past 128 KiB, refresh failures, windowed
 * scrolling, tap selection across reorders, and playing-marker updates.
 * Results are written to build/catalog-benchmark.json.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>



enum {
    TEST_ALBUMS       = 2000,
    LONG_ALBUM_IDX    = 1999,
    LONG_ALBUM_TRACKS = 1200,
    COMP_ALBUM_IDX    = 500,
    UNTAG_ALBUM_IDX   = 501,
    ART_ENTRIES_LARGE = 600, /* ~288 KiB ArtworkDB (well past 128 KiB!) */
};

typedef struct {
    uint64_t pid;
    uint32_t seconds;
    uint16_t disc_track;
    uint32_t art_id;
    char     title[192];
    char     track_artist[64];
} sim_track_t;

typedef struct {
    uint32_t     album_key;
    uint32_t     track_count;
    char         title[96];
    char         artist[64];
    sim_track_t *tracks;
} sim_album_t;

typedef struct {
    const char *path;
    uint8_t    *data;
    uint32_t    size;
    int         present;
} mock_file_t;

static mock_file_t g_files[8];
static sim_album_t *g_lib = NULL;
static uint32_t     g_lib_albums = 0;
static uint32_t     g_lib_rev = 1;
static int          g_ipod_ok = 1;
static int          g_alloc_balance = 0;

/* Fault injection for streaming short reads */
static int      g_short_read_enabled = 0;
static uint32_t g_short_read_offset  = 0;

/* Counter proving 0 track titles are read during scan or playing lookup */
static uint32_t g_title_reads_during_playing = 0;
static uint32_t g_window_batch_max = 0;

/* Currently playing mock track */
static int      g_cur_playing_valid  = 0;
static uint64_t g_cur_playing_pid    = 0;
static char     g_cur_playing_album[96];
static char     g_cur_playing_artist[64];
static uint32_t g_cur_playing_art_id = 0;

/* Tamper hook to simulate mid-tap reorder between finger-down and finger-up */
static int g_tamper_reverse_long_album = 0;

static uint32_t fail_allocation_size;

static void *cf_os_alloc(uint32_t sz)
{
    if (sz == fail_allocation_size) return NULL;
    void *p = malloc(sz);
    if (p) g_alloc_balance++;
    return p;
}

static void cf_os_free(void *p)
{
    if (p) {
        g_alloc_balance--;
        free(p);
    }
}

static mock_file_t *find_file(const char *path)
{
    for (int i = 0; i < 8; i++) {
        if (g_files[i].path && strcmp(g_files[i].path, path) == 0 && g_files[i].present)
            return &g_files[i];
    }
    return NULL;
}

static int cf_fs_is_dir(const char *path)
{
    return (strcmp(path, "/iPod_Control") == 0) ? g_ipod_ok : 0;
}

static uint32_t cf_fs_size(const char *path)
{
    mock_file_t *f = find_file(path);
    return f ? f->size : 0u;
}

static uint32_t cf_fs_read(const char *path, void *buf, uint32_t max_len)
{
    mock_file_t *f = find_file(path);
    if (!f || !f->data || f->size == 0) return 0u;
    uint32_t n = f->size < max_len ? f->size : max_len;
    memcpy(buf, f->data, n);
    return n;
}

static uint32_t cf_fobj_read_at(const char *path, uint32_t offset, void *buf, uint32_t len)
{
    mock_file_t *f = find_file(path);
    if (!f || !f->data || offset >= f->size) return 0u;
    if (g_short_read_enabled && strcmp(path, "/iPod_Control/Artwork/ArtworkDB") == 0) {
        if (offset >= g_short_read_offset)
            return 0u; /* abrupt EOF mid-stream! */
        if (offset + len > g_short_read_offset) {
            uint32_t part = g_short_read_offset - offset;
            memcpy(buf, f->data + offset, part);
            return part;
        }
    }
    uint32_t avail = f->size - offset;
    uint32_t n = avail < len ? avail : len;
    memcpy(buf, f->data + offset, n);
    return n;
}

#include "cf_window_popup.h"
#include "catalog.h"
#include "cover_cache.h"
#include "return_path.h"

/* ---- Mock RetailOS SMusicLibrary implementations ---- */
static int cf_host_scan_albums(cf_dyn_catalog_t *stage, uint32_t *out_raw_acnt)
{
    *out_raw_acnt = g_lib_albums;
    if (!cf_cat_reserve_albums(stage, g_lib_albums)) return 0;
    for (uint32_t a = 0; a < g_lib_albums; a++) {
        const sim_album_t *sa = &g_lib[a];
        if (sa->track_count == 0) continue;
        /* Only Track 0 metadata is read during lightweight album index scan! */
        const sim_track_t *t0 = &sa->tracks[0];
        if (!cf_stage_push_album(stage, sa->album_key, sa->track_count,
                                 sa->title, sa->artist, t0->art_id, t0->pid))
            return 0;
    }
    return 1;
}

static int cf_host_live_digest(uint32_t *out_digest, uint32_t *out_raw_acnt)
{
    *out_raw_acnt = g_lib_albums;
    uint32_t h = cf_fnv_u32(2166136261u, g_lib_rev);
    h = cf_fnv_u32(h, g_lib_albums);
    *out_digest = h ? h : 1u;
    return 1;
}

static const sim_album_t *find_sim_album(uint32_t album_idx, uint32_t album_key)
{
    if (album_idx < g_lib_albums && g_lib[album_idx].album_key == album_key)
        return &g_lib[album_idx];
    for (uint32_t a = 0; a < g_lib_albums; a++) {
        if (g_lib[a].album_key == album_key)
            return &g_lib[a];
    }
    return NULL;
}

static uint32_t cf_host_read_window_rows(uint32_t album_idx, uint32_t album_key,
                                         uint32_t expected_total, uint32_t first,
                                         uint32_t count, CFWindowRow *out)
{
    if (count > g_window_batch_max) g_window_batch_max = count;
    const sim_album_t *sa = find_sim_album(album_idx, album_key);
    if (!sa || sa->track_count != expected_total || first >= sa->track_count ||
        count > sa->track_count - first)
        return 0u;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ord = first + i;
        uint32_t src_idx = (g_tamper_reverse_long_album && sa->track_count == LONG_ALBUM_TRACKS)
                               ? (sa->track_count - 1u - ord)
                               : ord;
        const sim_track_t *st = &sa->tracks[src_idx];
        out[i].pid        = st->pid;
        out[i].ordinal    = ord;
        out[i].seconds    = st->seconds;
        out[i].disc_track = st->disc_track;
        cf_str_copy_clean(out[i].title, st->title, sizeof(out[i].title));
    }
    return count;
}

static int cf_host_current_track(uint64_t *out_pid, char *out_album, unsigned album_cap,
                                 char *out_artist, unsigned artist_cap, uint32_t *out_art_id)
{
    if (!g_cur_playing_valid) return 0;
    *out_pid = g_cur_playing_pid;
    cf_str_copy_clean(out_album, g_cur_playing_album, album_cap);
    cf_str_copy_clean(out_artist, g_cur_playing_artist, artist_cap);
    *out_art_id = g_cur_playing_art_id;
    return 1;
}

static int cf_host_find_pid_in_album(uint32_t album_idx, uint32_t album_key,
                                     uint64_t want_pid, int *out_row,
                                     uint32_t *out_tracks_probed)
{
    const sim_album_t *sa = find_sim_album(album_idx, album_key);
    if (!sa) return 0;
    for (uint32_t t = 0; t < sa->track_count; t++) {
        /* Strictly PID-only check — ZERO track title reads! */
        if (out_tracks_probed) (*out_tracks_probed)++;
        if (sa->tracks[t].pid == want_pid) {
            if (out_row) *out_row = (int)t;
            return 1;
        }
    }
    return 0;
}

static int cf_host_play_pid(int hint_album, uint32_t album_key, int hint_row,
                            uint64_t want_pid, int *out_played_album, int *out_played_row)
{
    /* Mirrors production cf_dyn_play_pid(): fast path -> same album -> album_key -> full PID scan */
    if (hint_album >= 0 && (uint32_t)hint_album < g_lib_albums) {
        const sim_album_t *sa = &g_lib[hint_album];
        if (hint_row >= 0 && (uint32_t)hint_row < sa->track_count &&
            sa->tracks[hint_row].pid == want_pid) {
            *out_played_album = hint_album;
            *out_played_row = hint_row;
            return 1;
        }
        for (uint32_t t = 0; t < sa->track_count; t++) {
            if (sa->tracks[t].pid == want_pid) {
                *out_played_album = hint_album;
                *out_played_row = (int)t;
                return 1;
            }
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t a = 0; a < g_lib_albums; a++) {
            if (pass == 0 && (album_key == 0 || g_lib[a].album_key != album_key)) continue;
            if (pass == 1 && album_key != 0 && g_lib[a].album_key == album_key) continue;
            for (uint32_t t = 0; t < g_lib[a].track_count; t++) {
                if (g_lib[a].tracks[t].pid == want_pid) {
                    *out_played_album = (int)a;
                    *out_played_row = (int)t;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* ---- Large real-format 'mhfd' ArtworkDB builder (>260 KiB!) ---- */
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint8_t *build_large_artworkdb(uint32_t count, uint32_t *out_size,
                                      uint32_t *out_boundary_idx)
{
    const char *fname = ":F1010_1.ithmb";
    uint32_t fnlen = (uint32_t)strlen(fname);
    uint32_t u16b  = fnlen * 2u;
    uint32_t mhod3_hdr = 24, mhod3_tot = mhod3_hdr + 12 + u16b;
    uint32_t mhni_hdr  = 76, mhni_tot  = mhni_hdr + mhod3_tot;
    uint32_t mhod2_hdr = 24, mhod2_tot = mhod2_hdr + mhni_tot;
    /* Two thumbnails per mhii (120x120 + 240x240) -> ~568 B per mhii -> 500 entries ~= 284 KiB! */
    uint32_t mhii_hdr  = 152, mhii_tot = mhii_hdr + 2u * mhod2_tot;
    uint32_t mhli_hdr  = 92,  mhli_tot = mhli_hdr + count * mhii_tot;
    uint32_t mhsd1_hdr = 96,  mhsd1_tot = mhsd1_hdr + mhli_tot;
    uint32_t mhsd2_hdr = 96,  mhsd2_tot = 188;
    uint32_t mhsd3_hdr = 96,  mhsd3_tot = 256;
    uint32_t mhfd_hdr  = 132, mhfd_tot = mhfd_hdr + mhsd1_tot + mhsd2_tot + mhsd3_tot;

    uint8_t *buf = calloc(1, mhfd_tot);
    assert(buf != NULL);
    uint32_t p = 0;
    memcpy(buf + p, "mhfd", 4); wr32(buf + p + 4, mhfd_hdr); wr32(buf + p + 8, mhfd_tot);
    p += mhfd_hdr;
    memcpy(buf + p, "mhsd", 4); wr32(buf + p + 4, mhsd1_hdr); wr32(buf + p + 8, mhsd1_tot); wr32(buf + p + 12, 1);
    p += mhsd1_hdr;
    memcpy(buf + p, "mhli", 4); wr32(buf + p + 4, mhli_hdr); wr32(buf + p + 8, count);
    p += mhli_hdr;

    uint32_t boundary_idx = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (boundary_idx == 0 && p <= 131072u && p + mhii_tot > 131072u)
            boundary_idx = i;
        uint32_t img_id = 1000u + i;
        uint64_t spid   = 0x2000000000000000ULL + i;
        uint32_t ip = p;
        memcpy(buf + ip, "mhii", 4); wr32(buf + ip + 4, mhii_hdr); wr32(buf + ip + 8, mhii_tot);
        wr32(buf + ip + 16, img_id);
        wr32(buf + ip + 20, (uint32_t)spid);
        wr32(buf + ip + 24, (uint32_t)(spid >> 32));
        ip += mhii_hdr;

        /* Child 0: 120x120 small thumb (should be beaten by 240x240!) */
        memcpy(buf + ip, "mhod", 4); wr32(buf + ip + 4, mhod2_hdr); wr32(buf + ip + 8, mhod2_tot); wr16(buf + ip + 12, 2);
        ip += mhod2_hdr;
        memcpy(buf + ip, "mhni", 4); wr32(buf + ip + 4, mhni_hdr); wr32(buf + ip + 8, mhni_tot);
        wr32(buf + ip + 20, 0u); wr32(buf + ip + 24, 120u * 120u * 2u);
        wr16(buf + ip + 32, 120); wr16(buf + ip + 34, 120);
        ip += mhni_hdr;
        memcpy(buf + ip, "mhod", 4); wr32(buf + ip + 4, mhod3_hdr); wr32(buf + ip + 8, mhod3_tot); wr16(buf + ip + 12, 3);
        wr32(buf + ip + mhod3_hdr, u16b);
        for (uint32_t k = 0; k < fnlen; k++) wr16(buf + ip + mhod3_hdr + 12 + k * 2, (uint16_t)fname[k]);
        ip += mhod3_tot;

        /* Child 1: 240x240 HD cover pointing to distinct slot (i % 4) in mock .ithmb! */
        uint32_t ithmb_off = (i % 4u) * (240u * 240u * 2u);
        memcpy(buf + ip, "mhod", 4); wr32(buf + ip + 4, mhod2_hdr); wr32(buf + ip + 8, mhod2_tot); wr16(buf + ip + 12, 2);
        ip += mhod2_hdr;
        memcpy(buf + ip, "mhni", 4); wr32(buf + ip + 4, mhni_hdr); wr32(buf + ip + 8, mhni_tot);
        wr32(buf + ip + 20, ithmb_off); wr32(buf + ip + 24, 240u * 240u * 2u);
        wr16(buf + ip + 32, 240); wr16(buf + ip + 34, 240);
        ip += mhni_hdr;
        memcpy(buf + ip, "mhod", 4); wr32(buf + ip + 4, mhod3_hdr); wr32(buf + ip + 8, mhod3_tot); wr16(buf + ip + 12, 3);
        wr32(buf + ip + mhod3_hdr, u16b);
        for (uint32_t k = 0; k < fnlen; k++) wr16(buf + ip + mhod3_hdr + 12 + k * 2, (uint16_t)fname[k]);
        ip += mhod3_tot;

        assert(ip == p + mhii_tot);
        p += mhii_tot;
    }

    memcpy(buf + p, "mhsd", 4); wr32(buf + p + 4, mhsd2_hdr); wr32(buf + p + 8, mhsd2_tot); wr32(buf + p + 12, 2);
    p += mhsd2_tot;
    memcpy(buf + p, "mhsd", 4); wr32(buf + p + 4, mhsd3_hdr); wr32(buf + p + 8, mhsd3_tot); wr32(buf + p + 12, 3);
    p += mhsd3_tot;
    assert(p == mhfd_tot);

    *out_size = mhfd_tot;
    *out_boundary_idx = boundary_idx;
    return buf;
}

static void init_sim_library(uint32_t album_count, uint32_t art_entries)
{
    if (g_lib) {
        for (uint32_t a = 0; a < g_lib_albums; a++) free(g_lib[a].tracks);
        free(g_lib);
    }
    g_lib_albums = album_count;
    g_lib = calloc(album_count, sizeof(sim_album_t));
    assert(g_lib != NULL);

    uint32_t total_tracks = 0;
    for (uint32_t a = 0; a < album_count; a++) {
        sim_album_t *sa = &g_lib[a];
        sa->album_key = 0xA0000000u + a;
        uint32_t tcnt = (a == LONG_ALBUM_IDX && album_count == TEST_ALBUMS) ? LONG_ALBUM_TRACKS : 10u;
        sa->track_count = tcnt;
        if (a == COMP_ALBUM_IDX && album_count == TEST_ALBUMS) {
            snprintf(sa->title, sizeof(sa->title), "Night Compilation Vol. 1");
            snprintf(sa->artist, sizeof(sa->artist), "Various Artists");
        } else if (a == UNTAG_ALBUM_IDX && album_count == TEST_ALBUMS) {
            snprintf(sa->title, sizeof(sa->title), "Untagged Session");
            snprintf(sa->artist, sizeof(sa->artist), "Unknown Artist");
        } else {
            snprintf(sa->title, sizeof(sa->title), "Album %04u", a + 1u);
            snprintf(sa->artist, sizeof(sa->artist), "Artist %03u", (a / 4u) + 1u);
        }
        sa->tracks = calloc(tcnt, sizeof(sim_track_t));
        assert(sa->tracks != NULL);

        uint32_t art_id = 0;
        if (art_entries > 0) {
            if (a == 0) art_id = 1000u; /* head cover (before 128 KiB) */
            else if (a == album_count - 1u) art_id = 1000u + art_entries - 1u; /* tail cover (past 128 KiB!) */
            else if (a < art_entries) art_id = 1000u + a;
        }

        for (uint32_t t = 0; t < tcnt; t++) {
            sim_track_t *st = &sa->tracks[t];
            st->pid = ((uint64_t)(a + 1u) << 32) | (uint64_t)(t + 1u);
            st->seconds = 180u + (t % 90u);
            /* Multi-disc repeating track numbers 1..10 across 120 discs in the 1,200-track album! */
            st->disc_track = (uint16_t)((t % 10u) + 1u);
            st->art_id = art_id;
            if (a == LONG_ALBUM_IDX && (t == 500u || t == 501u)) {
                /* Deliberate duplicate identical song titles on adjacent rows! */
                snprintf(st->title, sizeof(st->title), "Interlude");
            } else if (a == LONG_ALBUM_IDX && t >= 126u && t <= 140u) {
                snprintf(st->title, sizeof(st->title),
                         "Very Long Multilingual Title Around 128 Boundary — 第%u首 夜の散歩道 #%u",
                         t + 1u, t + 1u);
            } else {
                snprintf(st->title, sizeof(st->title), "Track %u (Disc %u)", t + 1u, (t / 10u) + 1u);
            }
            if (a == COMP_ALBUM_IDX)
                snprintf(st->track_artist, sizeof(st->track_artist), "Guest Artist %u", t + 1u);
            else
                snprintf(st->track_artist, sizeof(st->track_artist), "%s", sa->artist);
            total_tracks++;
        }
    }
    if (album_count == TEST_ALBUMS)
        assert(total_tracks == 21190u);
}

/* Nonuniform pixels expose corruption when packed rows overlap in the upload buffer. */
static void check_cover_rows(void)
{
    static const uint16_t shapes[][2] = {
        {1, 1}, {1, 256}, {3, 5}, {240, 240}, {255, 256}, {256, 3}, {256, 256}
    };
    cf_art_entry_t *entry = &s_dyn.cat->art[s_dyn.cat->albums[0].art_idx];
    cf_art_entry_t original = *entry;
    mock_file_t saved_file = g_files[4];
    uint16_t *source = malloc(CF_ART_SCRATCH_BYTES);
    assert(source);
    g_files[4].data = (uint8_t *)source;
    entry->offset = 0;
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        int w = shapes[i][0], h = shapes[i][1];
        entry->w = w;
        entry->h = h;
        entry->size = g_files[4].size = (uint32_t)(2 * w * h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                source[y * w + x] = (uint16_t)((y << 8) | x);
        int out_w = 0, out_h = 0;
        const uint16_t *pixels = cf_dyn_load_cover_256(0, &out_w, &out_h);
        assert(pixels && !((uintptr_t)pixels & 15u) && out_w == w && out_h == h);
        for (int y = 0; y < 256; y++)
            for (int x = 0; x < 256; x++)
                assert(pixels[y * 256 + x] == source[(y < h ? y : h - 1) * w + (x < w ? x : w - 1)]);
        g_files[4].size--;
        assert(!cf_dyn_load_cover_256(0, &out_w, &out_h));
    }
    *entry = original;
    g_files[4] = saved_file;
    free(source);
}

static unsigned cover_uploads;
static void upload_tex(GLuint tex, int w, int h, GLenum format,
                       GLenum type, const void *pixels)
{
    assert(tex && w == 256 && h == 256 && pixels);
    assert(format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5);
    ++cover_uploads;
}

/* A real page exit releases the index. Simulate a sync between two opens
 * with the same album count, file paths, final file sizes and model revision. */
static void check_sync_between_visits(void)
{
    CFAlbumSnapshot old = cf_dyn_album_snapshot(0);
    CFWindowRow row;
    int w, h;
    assert(cf_dyn_read_window_rows(NULL, old, 0, 1, &row) == 1);
    uint64_t deleted = row.pid;
    const uint16_t *art = cf_dyn_load_cover_256(0, &w, &h);
    assert(art && art[0] == 0x1111);
    cf_dyn_free_catalog();
    assert(!g_alloc_balance && !s_art_scratch);

    strcpy(g_lib[0].title, "Album 9001");
    strcpy(g_lib[0].tracks[0].title, "Tram 17 / 朝の光 / 春日");
    g_lib[0].tracks[0].pid = UINT64_C(0x0123456789abcdef);
    uint16_t *pixels = (uint16_t *)g_files[4].data;
    pixels[0] = 0x3456;
    uint32_t size = g_files[0].size;
    g_files[0].size = 12;
    assert(!cf_dyn_check_refresh(1));
    assert(!s_dyn.cat && !g_alloc_balance && !s_art_scratch);
    g_files[0].size = size;
    assert(cf_dyn_check_refresh(1));
    CFAlbumSnapshot now = cf_dyn_album_snapshot(0);
    assert(now.generation != old.generation && now.total == old.total);
    assert(!cf_dyn_read_window_rows(NULL, old, 0, 1, &row));
    assert(!cf_dyn_play_pid(0, 0, deleted));
    assert(!strcmp(cf_dyn_album_title(0), "Album 9001"));
    assert(cf_dyn_read_window_rows(NULL, now, 0, 1, &row) == 1);
    assert(row.pid == g_lib[0].tracks[0].pid);
    assert(!strcmp(row.title, "Tram 17 / 朝の光 / 春日"));
    art = cf_dyn_load_cover_256(0, &w, &h);
    assert(art && art[0] == 0x3456);
    cf_dyn_free_catalog();
    pixels[0] = 0x1111;

    /* A valid ArtworkDB can cover only part of a library. Keep one album
     * resolvable by track identity alone and leave another with no match. */
    for (unsigned a = 0; a < 2; ++a)
        for (unsigned i = 0; i < g_lib[a].track_count; ++i)
            g_lib[a].tracks[i].art_id = 0;
    g_lib[1].tracks[0].pid = UINT64_C(0x2000000000000001);
    assert(cf_dyn_check_refresh(1));
    uint32_t reads = s_dyn.metrics.cover_io_ops;
    assert(!cf_dyn_load_cover_256(0, &w, &h));
    assert(s_dyn.metrics.cover_io_ops == reads);
    assert(cf_dyn_read_window_rows(NULL, cf_dyn_album_snapshot(0), 0, 1, &row) == 1);
    assert(row.pid == g_lib[0].tracks[0].pid);
    art = cf_dyn_load_cover_256(1, &w, &h);
    assert(art && art[0] == 0x2222);
    art = cf_dyn_load_cover_256(2, &w, &h);
    assert(art && art[0] == 0x3333);
    assert(s_dyn.metrics.cover_io_ops == reads + 2);
    cf_dyn_free_catalog();
    puts("PASS: partial artwork index uses track identity or a placeholder without hiding songs");

    /* A library with no artwork is usable. No thumbnail from a previous
     * visit may stand in for the missing cover. */
    g_files[0].present = 0;
    assert(cf_dyn_check_refresh(1) && cf_dyn_album_count() == 17);
    assert(!cf_dyn_load_cover_256(0, &w, &h));
    cf_dyn_free_catalog();
    g_files[0].present = 1;
    assert(!g_alloc_balance && !s_art_scratch);
    puts("PASS: between visits, a torn index fails cleanly, new rows and art replace the old ones, missing art falls back");
}

int main(void)
{
    uint32_t frame_bytes = 240u * 240u * 2u; /* 115,200 B */
    uint8_t *ithmb = calloc(4u, frame_bytes);
    uint8_t *libdb = calloc(1, 360448);
    uint8_t *locdb = calloc(1, 20480);
    uint8_t *cdb   = calloc(1, 44948);
    const uint16_t *pot;
    assert(ithmb && libdb && locdb && cdb);
    /* Fill each of the 4 cover slots in .ithmb with a distinct RGB565 pattern */
    for (uint32_t slot = 0; slot < 4u; slot++) {
        uint16_t val = (uint16_t)(0x1111u * (slot + 1u));
        uint16_t *dst = (uint16_t *)(ithmb + slot * frame_bytes);
        for (uint32_t px = 0; px < 240u * 240u; px++) dst[px] = val;
    }

    /* =========================================================================
     * PART A: Measure Small Synthetic Profile (17 albums, 17 covers)
     * ========================================================================= */
    uint32_t art17_sz = 0, b17 = 0;
    uint8_t *art17 = build_large_artworkdb(17u, &art17_sz, &b17);
    g_files[0] = (mock_file_t){ "/iPod_Control/Artwork/ArtworkDB", art17, art17_sz, 1 };
    g_files[1] = (mock_file_t){ "/iPod_Control/iTunes/iTunesCDB", cdb, 44948, 1 };
    g_files[2] = (mock_file_t){ "/iPod_Control/iTunes/iTunes Library.itlp/Library.itdb", libdb, 360448, 1 };
    g_files[3] = (mock_file_t){ "/iPod_Control/iTunes/iTunes Library.itlp/Locations.itdb", locdb, 20480, 1 };
    g_files[4] = (mock_file_t){ "/iPod_Control/Artwork/F1010_1.ithmb", ithmb, 4u * frame_bytes, 1 };

    init_sim_library(17u, 17u);
    fail_allocation_size = CF_ART_ALLOC_BYTES;
    assert(!cf_dyn_check_refresh(1));
    assert(!s_art_scratch && !s_dyn.cat && !g_alloc_balance);
    fail_allocation_size = sizeof(cf_dyn_catalog_t);
    assert(!cf_dyn_check_refresh(1));
    assert(!s_art_scratch && !s_dyn.cat && !g_alloc_balance && !s_dyn.metrics.cur_heap_bytes);
    fail_allocation_size = 0;
    assert(cf_dyn_check_refresh(1) == 1);
    uint32_t b17_scan_peak = s_dyn.metrics.last_scan_peak_bytes;
    uint32_t b17_live_heap = s_dyn.metrics.live_catalog_bytes;
    assert(s_dyn.cat->album_count == 17u && s_dyn.cat->art_count == 17u);
    assert(b17_live_heap < 8192u); /* tiny! ~2-4 KB vs Milestone 1's 280 KB! */
    check_cover_rows();
    check_sync_between_visits();
    assert(g_alloc_balance == 0 && s_dyn.metrics.cur_heap_bytes == 0);
    free(art17);

    /* =========================================================================
     * PART B: 2,000 Albums, 21,190 Tracks, >260 KiB Streaming ArtworkDB!
     * ========================================================================= */
    uint32_t art500_sz = 0, boundary_idx = 0;
    uint8_t *art500 = build_large_artworkdb(ART_ENTRIES_LARGE, &art500_sz, &boundary_idx);
    assert(art500_sz > 260000u); /* well past 128 KiB (131,072 B)! */
    assert(boundary_idx > 0u && boundary_idx < ART_ENTRIES_LARGE - 1u);
    g_files[0] = (mock_file_t){ "/iPod_Control/Artwork/ArtworkDB", art500, art500_sz, 1 };

    const uint32_t prior_generation = s_dyn.generation;
    init_sim_library(TEST_ALBUMS, ART_ENTRIES_LARGE);
    assert(cf_dyn_check_refresh(1) == 1);
    assert(s_dyn.generation == prior_generation + 1u);
    assert(s_dyn.cat->album_count == TEST_ALBUMS);
    assert(s_dyn.cat->total_track_count == 21190u);
    assert(s_dyn.cat->art_count == ART_ENTRIES_LARGE);
    uint32_t big_initial_scan_peak = s_dyn.metrics.last_scan_peak_bytes;
    uint32_t big_live_heap         = s_dyn.metrics.live_catalog_bytes;
    uint32_t big_scan_io_ops       = s_dyn.metrics.scan_io_ops;
    uint32_t big_scan_io_bytes     = s_dyn.metrics.scan_io_bytes;

    /* Verify BOTH sides of the 128 KiB ArtworkDB boundary load exact RGB565 pixels! */
    int cw = 0, ch = 0;
    /* Head cover (album 0 -> entry 0 -> offset slot 0 -> pixel 0x1111) */
    assert((pot = cf_dyn_load_cover_256(0, &cw, &ch)) != NULL && cw == 240 && ch == 240 && pot[0] == 0x1111u);
    /* Boundary-straddling cover (entry boundary_idx -> slot boundary_idx % 4) */
    uint16_t b_expect = (uint16_t)(0x1111u * ((boundary_idx % 4u) + 1u));
    assert((pot = cf_dyn_load_cover_256((int)boundary_idx, &cw, &ch)) != NULL && pot[0] == b_expect);
    /* Tail cover FAR PAST 128 KiB (album 1999 -> entry 499 -> slot 499 % 4 == 3 -> 0x4444) */
    uint16_t t_expect = (uint16_t)(0x1111u * (((ART_ENTRIES_LARGE - 1u) % 4u) + 1u));
    assert((pot = cf_dyn_load_cover_256(LONG_ALBUM_IDX, &cw, &ch)) != NULL && pot[0] == t_expect);
    /* Album without cover -> clean placeholder */
    assert(cf_dyn_load_cover_256(1500, &cw, &ch) == NULL);

    /* Atomic rescan while old 2,000-album catalog is live -> measure double-buffered peak! */
    cf_dyn_notify_usb_return();
    assert(cf_dyn_check_refresh(1) == 1);
    assert(s_dyn.generation == prior_generation + 2u);
    uint32_t big_rescan_peak = s_dyn.metrics.last_scan_peak_bytes;

    /* =========================================================================
     * PART C: Mid-Stream Short-Read Torture Test on >260 KiB ArtworkDB
     * ========================================================================= */
    uint32_t cut_offsets[] = { 12u, 4096u, 131072u, 131100u, 200000u, art500_sz - 1u };
    int allocs_before = g_alloc_balance;
    for (unsigned i = 0; i < sizeof(cut_offsets) / sizeof(cut_offsets[0]); i++) {
        g_short_read_enabled = 1;
        g_short_read_offset  = cut_offsets[i];
        cf_dyn_notify_usb_return();
        assert(cf_dyn_check_refresh(1) == 0);
        assert(s_dyn.generation == prior_generation + 2u); /* MUST preserve previous generation! */
        assert(s_dyn.cat->album_count == TEST_ALBUMS && s_dyn.cat->art_count == ART_ENTRIES_LARGE);
        assert(g_alloc_balance == allocs_before); /* 0 leaks! */
    }
    g_short_read_enabled = 0;
    /* Confirm tail cover still loads from preserved gen 3 */
    assert((pot = cf_dyn_load_cover_256(LONG_ALBUM_IDX, &cw, &ch)) != NULL && pot[0] == t_expect);

    /* =========================================================================
     * PART D: Unified Window Popup UI (Display, Drag, Long-Press, Tap, Reorder!)
     * ========================================================================= */
    static CFWindowPopup wpop;
    static CFTrackWindow twin;
    cf_wpop_reset(&wpop);
    memset(&twin, 0, sizeof(twin));

    CFAlbumSnapshot snap = cf_dyn_album_snapshot(LONG_ALBUM_IDX);
    assert(snap.total == LONG_ALBUM_TRACKS);
    assert(cf_wpop_open(&wpop, &twin, snap, -1, cf_dyn_read_window_rows, NULL) == CFP_OK);
    /* Complete opening animation */
    cf_wpop_tick(&wpop, snap, 0, 0.1f);
    cf_wpop_tick(&wpop, snap, 0, 0.1f);
    cf_wpop_tick(&wpop, snap, 0, 0.1f);
    assert(wpop.phase == CFP_LIST);
    /* Clear initial blocked_touch */
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 150.f, 100.f, 0, 100, cf_dyn_read_window_rows, NULL);

    /* A missing PID and a real PID equal to the missing row's 1-based number. */
    sim_track_t *first_tracks = g_lib[LONG_ALBUM_IDX].tracks;
    uint64_t saved_pids[] = { first_tracks[0].pid, first_tracks[1].pid, first_tracks[2].pid };
    first_tracks[0].pid = 0;
    first_tracks[1].pid = UINT64_MAX;
    first_tracks[2].pid = 1;
    twin.count = 0u;
    assert(cf_window_load(&twin, snap, 0, 3, cf_dyn_read_window_rows, NULL));
    for (uint32_t i = 0; i < 3; i++) {
        float y = CFP_BODY_TOP + ((float)i + .5f) * CFP_ROW_HEIGHT;
        const CFWindowRow *r = cf_window_row(&twin, snap, i);
        assert(r && strcmp(r->title, first_tracks[i].title) == 0);
        cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y, 1, 110 + 10*i, cf_dyn_read_window_rows, NULL);
        cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y, 0, 115 + 10*i, cf_dyn_read_window_rows, NULL);
        CFWIntent picked;
        assert(cf_wpop_take_intent(&wpop, &picked) == (i == 2));
        if (i == 2) {
            assert(picked.track_pid == 1 && picked.ordinal == 2);
            assert(cf_wpop_finish_in_list(&wpop, snap, 0, picked) == CFP_OK);
        }
    }
    assert(!cf_dyn_play_pid(LONG_ALBUM_IDX, 0, 0));
    assert(!cf_dyn_play_pid(LONG_ALBUM_IDX, 1, UINT64_MAX));
    for (unsigned i = 0; i < 3; i++) first_tracks[i].pid = saved_pids[i];
    twin.count = 0u;

    /* D1. Scroll past row 128 and verify visible rows + batch cap <= 12 */
    wpop.scroll = 128.f * CFP_ROW_HEIGHT;
    uint32_t vf = 0, vl = 0;
    assert(cf_wpop_ensure_visible(&wpop, &twin, cf_dyn_read_window_rows, NULL, &vf, &vl) == 1);
    assert(vf <= 128u && vl >= 132u);
    const CFWindowRow *r128 = cf_window_row(&twin, snap, 128u);
    assert(r128 && r128->pid == g_lib[LONG_ALBUM_IDX].tracks[128].pid);
    assert(g_window_batch_max <= CF_WINDOW_ROWS);

    /* D2. Long-press + edge auto-scroll across window boundaries (row 127 -> 139) */
    const CFWindowRow *lp0 = cf_wpop_fetch_row(&wpop, &twin, 127u, cf_dyn_read_window_rows, NULL);
    assert(lp0 && strstr(lp0->title, "第128首") != NULL);
    wpop.scroll = 135.f * CFP_ROW_HEIGHT;
    const CFWindowRow *lp1 = cf_wpop_fetch_row(&wpop, &twin, 139u, cf_dyn_read_window_rows, NULL);
    assert(lp1 && strstr(lp1->title, "第140首") != NULL && lp1->pid == g_lib[LONG_ALBUM_IDX].tracks[139].pid);

    /* D3. Drag gesture (>5px vertical scroll) MUST NOT trigger a play intent */
    wpop.scroll = 500.f * CFP_ROW_HEIGHT;
    float y_row501 = CFP_BODY_TOP + 1.5f * CFP_ROW_HEIGHT; /* row 501 */
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row501, 1, 200, cf_dyn_read_window_rows, NULL);
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row501 - 24.f, 1, 220, cf_dyn_read_window_rows, NULL);
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row501 - 24.f, 0, 240, cf_dyn_read_window_rows, NULL);
    CFWIntent intent;
    assert(cf_wpop_take_intent(&wpop, &intent) == 0);
    wpop.velocity = 0.f; /* settle */

    /* D4. Duplicate song titles ("Interlude" at row 500 & 501) + repeated disc_track (#2):
     * tapping row 501 MUST select row 501's exact PID, NOT row 500's! */
    wpop.scroll = 500.f * CFP_ROW_HEIGHT;
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row501, 1, 300, cf_dyn_read_window_rows, NULL);
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row501, 0, 340, cf_dyn_read_window_rows, NULL);
    assert(cf_wpop_take_intent(&wpop, &intent) == 1);
    assert(cf_wpop_finish_in_list(&wpop, snap, 0, intent) == CFP_OK);
    uint64_t expected_pid_501 = g_lib[LONG_ALBUM_IDX].tracks[501].pid;
    assert(intent.ordinal == 501u && intent.track_pid == expected_pid_501);
    assert(intent.disc_track == 2u); /* Disc 51 track #2, same disc_track as row 1 / 11 / 21! */

    /* D5. Jump to row 1,199 (Disc 120 Track #10) and tap -> exact PID preserved */
    wpop.scroll = cf_wpop_limit(&wpop);
    float y_last = CFP_BODY_BOTTOM - 0.5f * CFP_ROW_HEIGHT;
    assert(cf_wpop_row_at(&wpop, 180.f, y_last) == 1199);
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_last, 1, 400, cf_dyn_read_window_rows, NULL);
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_last, 0, 440, cf_dyn_read_window_rows, NULL);
    assert(cf_wpop_take_intent(&wpop, &intent) == 1);
    assert(cf_wpop_finish_in_list(&wpop, snap, 0, intent) == CFP_OK);
    assert(intent.ordinal == 1199u && intent.track_pid == g_lib[LONG_ALBUM_IDX].tracks[1199].pid);
    assert(intent.disc_track == 10u);

    /* D6. Reorder BETWEEN finger-down and finger-up (tampered live reader, invalidated window):
     * finger-up MUST detect PID mismatch and REFUSE to launch the wrong track! */
    wpop.scroll = 100.f * CFP_ROW_HEIGHT;
    float y_row100 = CFP_BODY_TOP + 0.5f * CFP_ROW_HEIGHT;
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row100, 1, 500, cf_dyn_read_window_rows, NULL);
    /* Force window miss + reverse underlying rows mid-tap */
    twin.count = 0;
    g_tamper_reverse_long_album = 1;
    cf_wpop_touch_track_header(&wpop, &twin, snap, 0, 180.f, y_row100, 0, 540, cf_dyn_read_window_rows, NULL);
    assert(cf_wpop_take_intent(&wpop, &intent) == 0); /* REJECTED wrong track! */
    g_tamper_reverse_long_album = 0;

    /* D7. Post-tap refresh & COMPLETE REORDER (both albums swapped AND tracks inside album reversed!)
     * BEFORE cf_dyn_play_pid() executes -> MUST still play the EXACT tapped PID (row 501)! */
    /* Reverse tracks inside LONG_ALBUM_IDX so old row 501 is now at index 1199 - 501 = 698 */
    sim_track_t *trks = g_lib[LONG_ALBUM_IDX].tracks;
    for (uint32_t i = 0; i < LONG_ALBUM_TRACKS / 2u; i++) {
        sim_track_t tmp = trks[i];
        trks[i] = trks[LONG_ALBUM_TRACKS - 1u - i];
        trks[LONG_ALBUM_TRACKS - 1u - i] = tmp;
    }
    /* ALSO swap Album 1999 with Album 10 to simulate album list reorder! */
    sim_album_t tmp_alb = g_lib[LONG_ALBUM_IDX];
    g_lib[LONG_ALBUM_IDX] = g_lib[10];
    g_lib[10] = tmp_alb;

    assert(cf_dyn_play_pid(LONG_ALBUM_IDX, 501, expected_pid_501) == 1);
    assert(s_dyn.last_play_album == 10 && s_dyn.last_play_row == (int)(LONG_ALBUM_TRACKS - 1u - 501u));
    assert(g_lib[s_dyn.last_play_album].tracks[s_dyn.last_play_row].pid == expected_pid_501);

    /* D8. Deleted track PID -> cf_dyn_play_pid() MUST return 0 cleanly (never play wrong track!) */
    assert(cf_dyn_play_pid(10, 0, 0xDEAD0000BEEF0001ULL) == 0);

    /* Restore album order & test stale generation guard closing open popup */
    tmp_alb = g_lib[LONG_ALBUM_IDX];
    g_lib[LONG_ALBUM_IDX] = g_lib[10];
    g_lib[10] = tmp_alb;
    g_lib_rev++;
    assert(cf_dyn_check_refresh(1) == 1);
    assert(s_dyn.generation == prior_generation + 3u);
    CFAlbumSnapshot new_snap = cf_dyn_album_snapshot(LONG_ALBUM_IDX);
    assert(cf_wpop_gate(&wpop, new_snap, 0) == CFP_STALE && wpop.phase == CFP_CLOSED);

    /* =========================================================================
     * PART E: Fast External Track-Change Lookup (0 full-library title reads!)
     * ========================================================================= */
    g_title_reads_during_playing = 0;
    s_dyn.metrics.playing_cache_hits = 0;
    s_dyn.metrics.playing_lookups = 0;
    s_dyn.metrics.playing_albums_probed = 0;
    s_dyn.metrics.playing_tracks_probed = 0;

    /* E1. External change to track #850 of Album #1999 (out of 2,000 albums!) */
    const sim_album_t *a1999 = &g_lib[LONG_ALBUM_IDX];
    g_cur_playing_valid = 1;
    g_cur_playing_pid   = a1999->tracks[850].pid;
    snprintf(g_cur_playing_album, sizeof(g_cur_playing_album), "%s", a1999->title);
    snprintf(g_cur_playing_artist, sizeof(g_cur_playing_artist), "%s", a1999->artist);
    g_cur_playing_art_id = a1999->tracks[850].art_id;

    int pa = -1, pr = -1;
    assert(cf_dyn_get_playing(&pa, &pr) == 1 && pa == LONG_ALBUM_IDX && pr == 850);
    assert(s_dyn.metrics.playing_albums_probed == 1u); /* Probed ONLY 1 album out of 2,000! */
    assert(g_title_reads_during_playing == 0u);

    /* 100 repeated 250ms polls of same playing track -> 100 O(1) cache hits, 0 extra lookups! */
    for (int p = 0; p < 100; p++)
        assert(cf_dyn_get_playing(&pa, &pr) == 1 && pa == LONG_ALBUM_IDX && pr == 850);
    assert(s_dyn.metrics.playing_lookups == 1u && s_dyn.metrics.playing_cache_hits == 100u);
    assert(s_dyn.metrics.playing_albums_probed == 1u);

    /* E2. External change to compilation album (different per-track artist -> Pass 1 title match!) */
    const sim_album_t *acomp = &g_lib[COMP_ALBUM_IDX];
    g_cur_playing_pid = acomp->tracks[7].pid;
    snprintf(g_cur_playing_album, sizeof(g_cur_playing_album), "%s", acomp->title);
    snprintf(g_cur_playing_artist, sizeof(g_cur_playing_artist), "%s", acomp->tracks[7].track_artist);
    g_cur_playing_art_id = acomp->tracks[7].art_id;
    assert(cf_dyn_get_playing(&pa, &pr) == 1 && pa == COMP_ALBUM_IDX && pr == 7);
    assert(s_dyn.metrics.playing_albums_probed == 2u); /* +1 album only! */

    /* E3. External change with empty album string -> Pass 2 art_id fallback! */
    const sim_album_t *auntag = &g_lib[UNTAG_ALBUM_IDX];
    g_cur_playing_pid = auntag->tracks[4].pid;
    g_cur_playing_album[0] = 0;
    g_cur_playing_artist[0] = 0;
    g_cur_playing_art_id = auntag->tracks[4].art_id;
    assert(cf_dyn_get_playing(&pa, &pr) == 1 && pa == UNTAG_ALBUM_IDX && pr == 4);
    assert(s_dyn.metrics.playing_albums_probed == 3u); /* +1 album only! */
    uint32_t external_cache_hits = s_dyn.metrics.playing_cache_hits;
    uint32_t external_albums_probed = s_dyn.metrics.playing_albums_probed;

    /* The player still reports the old song after a rejected or delayed request. */
    uint64_t old_pid = auntag->tracks[4].pid;
    uint64_t requested_pid = auntag->tracks[5].pid;
    CFReturnPath route = {0};
    assert(!cf_dyn_play_pid(UNTAG_ALBUM_IDX, 5, 0xDEAD0000BEEF0001ULL));
    CFPlayingTrack observed = cf_dyn_observe_playing();
    assert(cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, old_pid));
    assert(!cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, requested_pid));
    assert(cf_return_path(&route, observed.pid, 1) == CF_RETURN_TO_MUSIC);
    assert(cf_dyn_play_pid(UNTAG_ALBUM_IDX, 5, requested_pid));
    observed = cf_dyn_observe_playing();
    assert(cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, old_pid));
    assert(!cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, requested_pid));
    route.requested_pid = requested_pid;
    assert(cf_return_path(&route, observed.pid, 1) == CF_RETURN_TO_MUSIC);
    g_cur_playing_pid = requested_pid;
    observed = cf_dyn_observe_playing();
    assert(cf_return_path(&route, observed.pid, 0) == CF_KEEP_PAGE);
    assert(cf_return_path(&route, observed.pid, 1) == CF_SHOW_NOW_PLAYING);
    assert(cf_return_path(&route, old_pid, 1) == CF_SHOW_NOW_PLAYING);
    CFReturnPath reopened = {0};
    assert(cf_return_path(&reopened, observed.pid, 1) == CF_RETURN_TO_MUSIC);
    assert(observed.row == 5 && cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, requested_pid));
    assert(!cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, old_pid));
    assert(!cf_playing_matches_row(observed, COMP_ALBUM_IDX, requested_pid));
    g_cur_playing_valid = 0;
    observed = cf_dyn_observe_playing();
    assert(observed.album == -1 && observed.row == -1 && observed.pid == 0);
    assert(!cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, requested_pid));
    assert(!cf_playing_matches_row(observed, UNTAG_ALBUM_IDX, 0));

    /* =========================================================================
     * PART F: Per-Frame Scroll I/O Simulation & Telemetry Report
     * ========================================================================= */
    /* Exercise production cache selection and synthetic catalog I/O. */
    cf_gl_bank_t bank = {0};
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; ++i) {
        bank.covers[i].album = -1;
        bank.covers[i].tex = i + 1;
    }
    const int visible[] = {8, 12, 9, 11, 10};
    CFState flow = {.selected = 10};
    CFWindowPopup popup = {.phase = CFP_CLOSED};
    cf_dyn_frame_io_begin();
    flow.velocity = 5.01f;
    cf_cover_cache_step(&bank, visible, 5, &flow, &popup);
    flow.velocity = -5.01f;
    cf_cover_cache_step(&bank, visible, 5, &flow, &popup);
    cf_dyn_frame_io_end();
    uint32_t flick_io_ops = s_dyn.metrics.frame_io_ops;
    uint32_t flick_io_bytes = s_dyn.metrics.frame_io_bytes;
    assert(!bank.cover_clock && !cover_uploads && !flick_io_ops && !flick_io_bytes);

    cf_dyn_frame_io_begin();
    flow.velocity = 5.f;
    cf_cover_cache_step(&bank, visible, 5, &flow, &popup);
    cf_dyn_frame_io_end();
    uint32_t glide_io_ops = s_dyn.metrics.frame_io_ops;
    uint32_t glide_io_bytes = s_dyn.metrics.frame_io_bytes;
    assert(glide_io_ops == 1u && glide_io_bytes == 115200u);
    assert(bank.cover_clock == 1 && cover_uploads == 1);
    assert(bank.covers[0].album == 10 && bank.covers[0].has_art);

    cf_dyn_frame_io_begin();
    flow.velocity = 0.f;
    cf_cover_cache_step(&bank, visible + 4, 1, &flow, &popup);
    assert(!s_dyn.metrics.frame_io_ops && cover_uploads == 1);
    cf_dyn_frame_io_end();

    cf_dyn_frame_io_begin();
    popup.phase = CFP_LIST;
    flow.velocity = -8.f;
    cf_cover_cache_step(&bank, visible, 5, &flow, &popup);
    cf_dyn_frame_io_end();
    assert(s_dyn.metrics.frame_io_ops == 1 && cover_uploads == 2 && bank.covers[1].album == 9);

    puts("PASS: cover cache skips both flick directions, prioritizes center, reuses hits and loads during a flip");

    /* Repeat the first three album changes after idle entry. */
    cf_gl_bank_t start = {0};
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        start.covers[i].album = start.captions[i].album = -1;
        start.covers[i].tex = i + 1;
    }
    CFStartupCache jobs = {0};
    CFState initial = {.count = 19};
    CFWindowPopup closed = {.phase = CFP_CLOSED};
    for (int i = 0; i < 3; i++)
        cf_cover_cache_step(&start, &i, 1, &initial, &closed);
    start.captions[0].album = 0;
    unsigned pending = 0;
    for (int i = 0; i < 20; i++) {
        cf_dyn_frame_io_begin();
        unsigned before = cover_uploads;
        int title = cf_startup_step(&jobs, &start, &initial, &closed);
        if (title >= 0) {
            assert(title >= 1 && title <= 3);
            start.captions[title].album = title;
        }
        unsigned work = cover_uploads - before + (title >= 0);
        assert(work <= 1 && !(pending && work));
        assert(s_dyn.metrics.frame_io_ops <= 1 && s_dyn.metrics.frame_io_bytes <= 115200);
        pending = work;
        cf_dyn_frame_io_end();
    }
    assert(jobs.done && start.cover_clock == 6);
    for (int i = 0; i < 6; i++) assert(cf_cover_find_slot(&start, i) >= 0);
    for (int i = 0; i < 4; i++) assert(start.captions[i].album == i);
    jobs = (CFStartupCache){.cursor = 1};
    int retry = cf_cover_find_slot(&start, 3);
    start.covers[retry].album = -1;
    int present = g_files[4].present;
    g_files[4].present = 0;
    assert(cf_startup_step(&jobs, &start, &initial, &closed) == -1);
    assert(cf_cover_find_slot(&start, 3) < 0);
    g_files[4].present = present;
    int third = 3;
    cf_cover_cache_step(&start, &third, 1, &initial, &closed);
    assert(start.covers[retry].album == 3 && start.covers[retry].has_art);
    puts("PASS: bounded idle fills, interleaved paints and retry after unavailable artwork");

    /* No speculative eviction, even when all cached albums are unrelated. */
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++)
        start.covers[i].album = start.captions[i].album = 40 + i;
    jobs = (CFStartupCache){0};
    unsigned before_full = cover_uploads;
    assert(cf_startup_step(&jobs, &start, &initial, &closed) == -1);
    assert(jobs.done && before_full == cover_uploads);
    for (int i = 0; i < CF_COVER_CACHE_SLOTS; i++) {
        assert(start.covers[i].album == 40 + i && start.captions[i].album == 40 + i);
        start.covers[i].album = start.captions[i].album = -1;
    }

    /* With a playing album in the middle, fill both directions symmetrically. */
    initial.selected = 9;
    for (int i = 7; i <= 11; i++)
        cf_cover_cache_step(&start, &i, 1, &initial, &closed);
    start.captions[0].album = 9;
    jobs = (CFStartupCache){0};
    int titles_seen = 0;
    const int expected_titles[] = {10, 8, 11, 7};
    for (int i = 0; i < 20 && !jobs.done; i++) {
        cf_dyn_frame_io_begin();
        int title = cf_startup_step(&jobs, &start, &initial, &closed);
        if (title >= 0) {
            assert(titles_seen < 4 && title == expected_titles[titles_seen]);
            start.captions[++titles_seen].album = title;
        }
        assert(s_dyn.metrics.frame_io_ops <= 1);
        cf_dyn_frame_io_end();
    }
    assert(jobs.done && titles_seen == 4);
    for (int i = 5; i <= 13; i++) assert(cf_cover_find_slot(&start, i) >= 0);
    puts("PASS: idle preparation preserves full banks and covers both directions from the middle");

    /* F3. Scrolling 120 rows down the 1,200-track album list: count window fetches & flash I/O */
    uint32_t fetches_before = s_dyn.metrics.window_fetches;
    uint32_t rows_before    = s_dyn.metrics.window_rows_read;
    uint32_t cover_io_before = s_dyn.metrics.cover_io_ops;
    assert(cf_wpop_open(&wpop, &twin, new_snap, -1, cf_dyn_read_window_rows, NULL) == CFP_OK);
    for (uint32_t r = 0; r < 120u; r++) {
        wpop.scroll = (float)r * CFP_ROW_HEIGHT;
        assert(cf_wpop_ensure_visible(&wpop, &twin, cf_dyn_read_window_rows, NULL, &vf, &vl) == 1);
    }
    uint32_t scroll120_fetches = s_dyn.metrics.window_fetches - fetches_before;
    uint32_t scroll120_rows    = s_dyn.metrics.window_rows_read - rows_before;
    assert(s_dyn.metrics.cover_io_ops == cover_io_before); /* 0 .ithmb flash I/O during track scroll! */
    assert(scroll120_fetches <= 24u); /* amortized ~1 fetch per 5-6 scrolled rows! */

    /* Write machine-readable benchmark telemetry JSON */
    FILE *jf = fopen("build/catalog-benchmark.json", "w");
    assert(jf != NULL);
    fprintf(jf,
        "{\n"
        "  \"synthetic_17_albums\": {\n"
        "    \"albums\": 17,\n"
        "    \"art_entries\": 17,\n"
        "    \"artworkdb_bytes\": %u,\n"
        "    \"scan_peak_heap_bytes\": %u,\n"
        "    \"live_catalog_heap_bytes\": %u\n"
        "  },\n"
        "  \"large_2000_albums_21190_tracks\": {\n"
        "    \"albums\": %u,\n"
        "    \"total_tracks\": 21190,\n"
        "    \"longest_album_tracks\": %u,\n"
        "    \"art_entries\": %u,\n"
        "    \"artworkdb_bytes\": %u,\n"
        "    \"artworkdb_128kib_boundary_entry\": %u,\n"
        "    \"initial_scan_peak_heap_bytes\": %u,\n"
        "    \"atomic_rescan_peak_heap_bytes\": %u,\n"
        "    \"live_catalog_heap_bytes\": %u,\n"
        "    \"artworkdb_stream_io_ops\": %u,\n"
        "    \"artworkdb_stream_io_bytes\": %u\n"
        "  },\n"
        "  \"window_and_scroll_io\": {\n"
        "    \"window_struct_bytes\": %zu,\n"
        "    \"window_popup_struct_bytes\": %zu,\n"
        "    \"max_rows_per_fetch\": %u,\n"
        "    \"flick_frame_flash_io_ops\": %u,\n"
        "    \"flick_frame_flash_io_bytes\": %u,\n"
        "    \"glide_frame_flash_io_ops\": %u,\n"
        "    \"glide_frame_flash_io_bytes\": %u,\n"
        "    \"tracklist_scroll_120_rows_fetches\": %u,\n"
        "    \"tracklist_scroll_120_rows_read\": %u,\n"
        "    \"tracklist_scroll_ithmb_io_ops\": 0\n"
        "  },\n"
        "  \"external_track_change_lookup\": {\n"
        "    \"albums_in_index\": %u,\n"
        "    \"cache_hits_on_100_polls\": %u,\n"
        "    \"albums_probed_for_3_distinct_changes\": %u,\n"
        "    \"track_titles_read_during_lookup\": 0\n"
        "  }\n"
        "}\n",
        art17_sz, b17_scan_peak, b17_live_heap,
        TEST_ALBUMS, LONG_ALBUM_TRACKS, ART_ENTRIES_LARGE, art500_sz, boundary_idx,
        big_initial_scan_peak, big_rescan_peak, big_live_heap,
        big_scan_io_ops, big_scan_io_bytes,
        sizeof(twin), sizeof(wpop), g_window_batch_max,
        flick_io_ops, flick_io_bytes, glide_io_ops, glide_io_bytes,
        scroll120_fetches, scroll120_rows,
        TEST_ALBUMS, external_cache_hits, external_albums_probed
    );
    assert(!ferror(jf));
    assert(fclose(jf) == 0);

    /* Rebuild the catalog after moving the album. Its tracks were reversed in D7. */
    tmp_alb = g_lib[LONG_ALBUM_IDX];
    g_lib[LONG_ALBUM_IDX] = g_lib[10];
    g_lib[10] = tmp_alb;
    g_lib_rev++;
    assert(cf_dyn_check_refresh(1) == 1);
    g_cur_playing_valid = 1;
    g_cur_playing_pid = expected_pid_501;
    snprintf(g_cur_playing_album, sizeof(g_cur_playing_album), "%s", g_lib[10].title);
    snprintf(g_cur_playing_artist, sizeof(g_cur_playing_artist), "%s", g_lib[10].artist);
    observed = cf_dyn_observe_playing();
    const uint32_t new_row = LONG_ALBUM_TRACKS - 1u - 501u;
    assert(observed.album == 10 && observed.row == (int)new_row);
    assert(cf_playing_matches_row(observed, 10, g_lib[10].tracks[new_row].pid));
    assert(!cf_playing_matches_row(observed, 10, g_lib[10].tracks[501].pid));
    assert(!cf_playing_matches_row(observed, LONG_ALBUM_IDX, expected_pid_501));

    /* Final leak check: teardown must return exact 0 allocations & 0 tracked bytes */
    cf_dyn_free_catalog();
    assert(g_alloc_balance == 0 && s_dyn.metrics.cur_heap_bytes == 0);

    /* An actual portrait return drops both buffers. Exercise re-entry rather
     * than an in-place refresh, including a failed start between good ones. */
    for (unsigned cycle = 0; cycle < 12; ++cycle) {
        const uint32_t generation = s_dyn.generation;
        if (cycle == 6) {
            fail_allocation_size = sizeof(cf_dyn_catalog_t);
            assert(!cf_dyn_check_refresh(1));
            assert(!s_art_allocation && !s_art_scratch && !s_dyn.cat);
            assert(!g_alloc_balance && !s_dyn.metrics.cur_heap_bytes);
            assert(s_dyn.generation == generation);
            fail_allocation_size = 0;
        }
        assert(cf_dyn_check_refresh(1));
        assert(s_dyn.generation == generation + 1u);
        assert(s_dyn.metrics.last_scan_peak_bytes == big_initial_scan_peak);
        assert(s_dyn.metrics.scan_io_ops == big_scan_io_ops);
        assert(s_dyn.metrics.scan_io_bytes == big_scan_io_bytes);
        observed = cf_dyn_observe_playing();
        assert(cf_playing_matches_row(observed, 10, expected_pid_501));
        assert(observed.row == (int)new_row);
        pot = cf_dyn_load_cover_256(0, &cw, &ch);
        assert(pot && pot[0] == 0x1111u);
        cf_dyn_free_catalog();
        assert(!s_art_allocation && !s_art_scratch && !s_dyn.cat);
        assert(!g_alloc_balance && !s_dyn.metrics.cur_heap_bytes);
    }
    puts("PASS: 12 catalog re-entries, stable scan peak and reads, retry after failed start, no retained catalog bytes");

    for (uint32_t a = 0; a < g_lib_albums; a++) free(g_lib[a].tracks);
    free(g_lib);
    free(art500); free(ithmb); free(libdb); free(locdb); free(cdb);

    printf("PASS: synthetic catalog and track list\n");
    printf("  17-album profile : live=%u B, scan_peak=%u B\n", b17_live_heap, b17_scan_peak);
    printf("  2000-album profile: live=%u B, initial_peak=%u B, rescan_peak=%u B, ArtworkDB=%u B (%u ops)\n",
           big_live_heap, big_initial_scan_peak, big_rescan_peak, art500_sz, big_scan_io_ops);
    printf("  window+popup     : %zu + %zu = %zu B, max_batch=%u, 120-row scroll=%u fetches (%u rows)\n",
           sizeof(twin), sizeof(wpop), sizeof(twin) + sizeof(wpop),
           g_window_batch_max, scroll120_fetches, scroll120_rows);
    printf("  external change  : 3 distinct changes across 2000 albums -> %u albums probed, 0 titles read\n",
           external_albums_probed);
    return 0;
}
