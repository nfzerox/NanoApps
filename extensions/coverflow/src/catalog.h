/*
 * cf_dyn_library.h — Milestone 2 Scalable Clean-Room Dynamic Music Library,
 * Streaming ArtworkDB Parser (>128 KiB), Lightweight Album Index (up to 4,096
 * albums), On-Demand CFTrackWindow Reader, Fast External Track-Change Locator,
 * Atomic Generation Publisher, and PID-Verified Playback Engine.
 *
 * Milestone 2 architecture:
 *  - ZERO full-library tracks[] array in .bss or heap! Cover Flow only holds a
 *    compact heap-allocated album index (~40 B/album + packed UTF-8 str_pool +
 *    28 B/artwork entry) -> ~2.1 KB for 17 albums, ~226 KB for 2,000 albums!
 *  - Track rows are fetched strictly on demand via cf_dyn_read_window_rows()
 *    (at most CF_WINDOW_ROWS = 12 rows per fetch) for apps/coverflow_popup/track_window.c.
 *  - Streaming ArtworkDB ('mhfd') parser uses a 4 KiB sequential stream window
 *    inside static scratch RAM -> handles arbitrary multi-MB ArtworkDB files
 *    past 128 KiB, with strict mid-stream short-read rejection preserving the
 *    previous catalog generation atomically.
 *  - External track-change lookup (cf_dyn_get_playing) uses O(1) PID cache +
 *    album (title, artist) hash narrowing -> probes ONLY the matching album's
 *    PIDs (0 full-library title reads!).
 *  - Supports #define CF_HOST_TEST for direct Mac-host ASan/UBSan verification
 *    of the exact production code (including 2,000-album / 21,190-track /
 *    >128 KiB ArtworkDB stress suites).
 */
#ifndef GEMINI_CF_DYN_LIBRARY_H
#define GEMINI_CF_DYN_LIBRARY_H

#include <stdint.h>
#include <stddef.h>
#include "track_window.h"
#ifndef CF_HOST_TEST
#include "hb_sdk.h"
#include "hb_heap.h"
#include "music_query.h"
#endif

/* ---- Scalable dynamic capacity limits (allocated to exact needed size on heap!) ---- */
enum {
    CF_DYN_MAX_ALBUMS    = 4096,   /* 32x larger than Milestone 1 (supports 2,000+ albums!) */
    CF_MAX_ART_ENTRIES   = 8192,   /* 32x larger than Milestone 1 (multi-MB ArtworkDB!)     */
    CF_MAX_ITHMB_FILES   = 16,     /* deduplicated .ithmb filename table (512 B total)      */
    CF_STR_BYTES         = 192,    /* max single UTF-8 title/album/artist (matches window)  */
    CF_ART_SCRATCH_BYTES = 131072, /* 128 KiB shared scratch: 240x240 cover OR 4K+8K stream */
    CF_STREAM_BUF_BYTES  = 4096,   /* streaming ArtworkDB read-ahead window inside scratch  */
    CF_MHII_REC_MAX      = 8192,   /* inline single-mhii buffer inside scratch              */
    CF_HASH_FULL_LIMIT   = 65536,  /* full-file hash <= 64 KiB; 16x64B multi-point above    */
};

/* ---- Native C++ function pointer typedefs ---- */
typedef void *(*cf_get_void_t)(void);
typedef void  (*cf_void_p_t)(void *p);
typedef void  (*cf_void_u32_t)(uint32_t v);
typedef int   (*cf_int_p_t)(void *p);
typedef uint32_t (*cf_u32_p_t)(void *p);
typedef uint32_t (*cf_u32_cp_t)(const void *p);
typedef void  (*cf_void_pp_t)(void *a, const void *b);
typedef void *(*cf_p_pp_t)(void *a, const void *b);
typedef void  (*cf_void_pi_t)(void *a, int b);
typedef void  (*cf_void_ppi_t)(void *out, void *lib, int32_t idx);
typedef uint64_t (*cf_u64_cp_t)(const void *trk);
typedef const char *(*cf_cstr_cp_t)(const void *tstr);
typedef int   (*cf_mp_playq_t)(void *mp, void *err12, int32_t idx, int32_t a3,
                               int32_t shuffle, int32_t repeat, void *lib);
typedef int   (*cf_mp_start_t)(void *mp, int32_t idx, int32_t a2, int32_t a3,
                               int32_t a4, int32_t async, int32_t a6);
typedef int   (*cf_mp_cur_t)(void *mp, void *out_trk88);

/* Native FOBJ with Seek */
typedef void (*cf_fobj_open_t)(void *o, const char *path, int ro, int vol,
                               uint32_t cache_sz, uint32_t a5, void *cache);
typedef void (*cf_fobj_close_t)(void *o);
typedef int  (*cf_fobj_ready_t)(void *o);
typedef int  (*cf_fobj_seek_t)(void *o, int64_t offset, int whence);
typedef int  (*cf_fobj_read_t)(void *o, uint32_t n, void *buf, uint32_t *got);

/* Compact lightweight album index entry: 40 bytes/album (strings live in packed str_pool) */
typedef struct {
    uint64_t sample_pid;    /* Track 0 PID (fallback ArtworkDB match)                */
    uint32_t album_key;     /* live SMusicLibrary flt12[2] key                       */
    uint32_t track_count;   /* exact track count in album (unlimited: 1,200+ OK!)    */
    uint32_t title_off;     /* byte offset into cat->str_pool                        */
    uint32_t artist_off;    /* byte offset into cat->str_pool                        */
    uint32_t title_hash;    /* FNV-1a(title) for O(1) external-track candidate match */
    uint32_t artist_hash;   /* FNV-1a(artist)                                        */
    int32_t  art_idx;       /* >=0: index into cat->art[]; -1: clean-room placeholder*/
    uint32_t art_id;        /* sample track artwork_cache_id                         */
} cf_dyn_album_t;

/* Compact ArtworkDB entry: 28 bytes/entry (filename deduplicated into ithmb_files[]) */
typedef struct {
    uint64_t song_pid;
    uint32_t img_id;        /* mhii+16: matches SMusicTrack::GetArtworkCacheId()     */
    uint32_t offset;
    uint32_t size;
    uint16_t w;
    uint16_t h;
    uint8_t  file_idx;      /* index into cat->ithmb_files[]                         */
    uint8_t  pad[3];
} cf_art_entry_t;

/* Heap-allocated swappable catalog generation (atomic pointer swap on publish!) */
typedef struct {
    uint32_t album_count;
    uint32_t album_cap;
    uint32_t total_track_count;
    uint32_t art_count;
    uint32_t art_cap;
    uint32_t art_matched_albums;
    uint32_t str_len;
    uint32_t str_cap;
    uint32_t last_artist_off;
    uint32_t last_artist_hash;
    uint32_t ithmb_file_count;
    uint32_t alloc_bytes;   /* exact total heap bytes owned by this catalog          */
    char     ithmb_files[CF_MAX_ITHMB_FILES][32];
    cf_dyn_album_t *albums;
    cf_art_entry_t *art;
    char           *str_pool;
} cf_dyn_catalog_t;

/* Runtime memory & I/O telemetry for offline benchmarking and B-device comparison */
typedef struct {
    uint32_t cur_heap_bytes;
    uint32_t peak_heap_bytes;
    uint32_t last_scan_peak_bytes;
    uint32_t live_catalog_bytes;
    uint32_t scan_io_ops;
    uint32_t scan_io_bytes;
    uint32_t cover_io_ops;
    uint32_t cover_io_bytes;
    uint32_t window_fetches;
    uint32_t window_rows_read;
    uint32_t playing_cache_hits;
    uint32_t playing_lookups;
    uint32_t playing_albums_probed;
    uint32_t playing_tracks_probed;
    uint32_t frame_io_ops;
    uint32_t frame_io_bytes;
    uint32_t max_frame_io_ops;
    uint32_t max_frame_io_bytes;
} cf_dyn_metrics_t;

typedef struct {
    uint32_t scanned;
    uint32_t play_count;
    int32_t  last_play_album;
    int32_t  last_play_row;
    uint64_t last_play_pid;
    uint32_t generation;       /* bumps ONLY when a complete scan commits */
    uint32_t failed_scans;     /* diagnostic counter for aborted/incomplete rescans */
    volatile uint32_t usb_dirty;
    volatile uint32_t manual_dirty;
    uint32_t fp_files_hash;    /* multi-point FNV-1a of DBs + ArtworkDB + .ithmb samples */
    uint32_t fp_live_digest;   /* live SMusicLibrary count + track metadata digest */
    uint32_t fp_live_acnt;
    /* O(1) playing-track lookup cache */
    uint32_t playing_cache_gen;
    uint64_t playing_cache_pid;
    int32_t  playing_cache_album;
    int32_t  playing_cache_row;
    uint8_t  playing_cache_found;
    uint8_t  pad[3];
    cf_dyn_catalog_t *cat;     /* active published generation (heap-owned!) */
    cf_dyn_metrics_t  metrics;
} cf_dyn_library_t;

/* The catalog and cover uploader share a workspace on the serialized UI task. */
static cf_dyn_library_t s_dyn;
enum { CF_ART_ALLOC_BYTES = CF_ART_SCRATCH_BYTES + 15 };
static void    *s_art_allocation;
static uint8_t *s_art_scratch;
#ifndef CF_HOST_TEST
static uint8_t  s_fobj_obj[0x400]                   __attribute__((aligned(8)));
static uint8_t  s_fobj_cache[0x1010]                __attribute__((aligned(32)));
#endif

/* ---- Small freestanding helpers ---- */
static inline uint16_t cf_rd16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t cf_rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t cf_rd64le(const uint8_t *p)
{
    return (uint64_t)cf_rd32le(p) | ((uint64_t)cf_rd32le(p + 4) << 32);
}

static inline int cf_tag4(const uint8_t *p, char a, char b, char c, char d)
{
    return p[0] == (uint8_t)a && p[1] == (uint8_t)b &&
           p[2] == (uint8_t)c && p[3] == (uint8_t)d;
}

static inline uint32_t cf_fnv_bytes(uint32_t h, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static inline uint32_t cf_fnv_u32(uint32_t h, uint32_t v)
{
    h = (h ^ (v & 0xffu)) * 16777619u;
    h = (h ^ ((v >> 8) & 0xffu)) * 16777619u;
    h = (h ^ ((v >> 16) & 0xffu)) * 16777619u;
    h = (h ^ ((v >> 24) & 0xffu)) * 16777619u;
    return h;
}

static inline uint32_t cf_fnv_cstr(uint32_t h, const char *s)
{
    if (!s) return cf_fnv_u32(h, 0u);
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return (h ^ 0xffu) * 16777619u;
}

static inline uint32_t cf_hash_str(const char *s)
{
    return cf_fnv_cstr(2166136261u, s);
}

static void cf_copy_bytes(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n >= 4u && (((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        *(uint32_t *)d = *(const uint32_t *)s;
        d += 4; s += 4; n -= 4;
    }
    while (n--) *d++ = *s++;
}

static void cf_zero_bytes(void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n >= 4u && ((uintptr_t)d & 3u) == 0u) {
        *(uint32_t *)d = 0u;
        d += 4; n -= 4;
    }
    while (n--) *d++ = 0u;
}

static int cf_streq_c(const char *a, const char *b)
{
    if (!a || !b) return a == b;
    while (*a && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static uint32_t cf_strlen_c(const char *s)
{
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void cf_str_copy_clean(char *dst, const char *src, unsigned max_bytes)
{
    if (!dst || max_bytes == 0) return;
    if (!src) { dst[0] = 0; return; }
    unsigned i = 0;
    while (src[i] && i + 1 < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 32 || c == 127) ? ' ' : (char)c;
        i++;
    }
    /* Never leave an incomplete trailing UTF-8 sequence when truncated! */
    if (src[i] != 0 && i > 0) {
        unsigned j = i;
        while (j > 0 && ((unsigned char)dst[j - 1] & 0xc0u) == 0x80u)
            j--;
        if (j > 0) {
            unsigned char lead = (unsigned char)dst[j - 1];
            unsigned need = 1;
            if ((lead & 0xe0u) == 0xc0u) need = 2;
            else if ((lead & 0xf0u) == 0xe0u) need = 3;
            else if ((lead & 0xf8u) == 0xf0u) need = 4;
            if (need > 1 && (i - (j - 1)) < need)
                i = j - 1;
        }
    }
    dst[i] = 0;
}

/* ---- Safe catalog accessors ---- */
static inline uint32_t cf_dyn_album_count(void)
{
    return s_dyn.cat ? s_dyn.cat->album_count : 0u;
}

static inline const char *cf_dyn_album_title(int album)
{
    if (!s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count)
        return "";
    return s_dyn.cat->str_pool + s_dyn.cat->albums[album].title_off;
}

static inline const char *cf_dyn_album_artist(int album)
{
    if (!s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count)
        return "";
    return s_dyn.cat->str_pool + s_dyn.cat->albums[album].artist_off;
}

static inline uint32_t cf_dyn_album_track_count(int album)
{
    if (!s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count)
        return 0u;
    return s_dyn.cat->albums[album].track_count;
}

static inline CFAlbumSnapshot cf_dyn_album_snapshot(int album)
{
    CFAlbumSnapshot snap = { 0, 0, 0 };
    if (!s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count)
        return snap;
    snap.generation = s_dyn.generation;
    snap.album      = (uint64_t)(uint32_t)(album + 1);
    snap.total      = s_dyn.cat->albums[album].track_count;
    return snap;
}

static inline void cf_dyn_frame_io_begin(void)
{
    s_dyn.metrics.frame_io_ops = 0u;
    s_dyn.metrics.frame_io_bytes = 0u;
}

static inline void cf_dyn_frame_io_end(void)
{
    if (s_dyn.metrics.frame_io_ops > s_dyn.metrics.max_frame_io_ops)
        s_dyn.metrics.max_frame_io_ops = s_dyn.metrics.frame_io_ops;
    if (s_dyn.metrics.frame_io_bytes > s_dyn.metrics.max_frame_io_bytes)
        s_dyn.metrics.max_frame_io_bytes = s_dyn.metrics.frame_io_bytes;
}

/* ---- Platform hooks (real RetailOS vs CF_HOST_TEST mocks) ---- */
#ifdef CF_HOST_TEST
/* Host test defines these helpers before/after including cf_dyn_library.h */
static void    *cf_os_alloc(uint32_t sz);
static void     cf_os_free(void *p);
static int      cf_fs_is_dir(const char *path);
static uint32_t cf_fs_size(const char *path);
static uint32_t cf_fs_read(const char *path, void *buf, uint32_t max_len);
static uint32_t cf_fobj_read_at(const char *path, uint32_t offset, void *buf, uint32_t len);
static int      cf_host_scan_albums(cf_dyn_catalog_t *stage, uint32_t *out_raw_acnt);
static int      cf_host_live_digest(uint32_t *out_digest, uint32_t *out_raw_acnt);
static uint32_t cf_host_read_window_rows(uint32_t album_idx, uint32_t album_key,
                                         uint32_t expected_total, uint32_t first,
                                         uint32_t count, CFWindowRow *out);
static int      cf_host_current_track(uint64_t *out_pid, char *out_album, unsigned album_cap,
                                      char *out_artist, unsigned artist_cap, uint32_t *out_art_id);
static int      cf_host_find_pid_in_album(uint32_t album_idx, uint32_t album_key,
                                          uint64_t want_pid, int *out_row,
                                          uint32_t *out_tracks_probed);
static int      cf_host_play_pid(int hint_album, uint32_t album_key, int hint_row,
                                 uint64_t want_pid, int *out_played_album, int *out_played_row);
#else
static void *cf_os_alloc(uint32_t sz) { return hb_os_alloc(sz); }
static void  cf_os_free(void *p)      { if (p) hb_os_free(p); }
static int   cf_fs_is_dir(const char *path) { return hb_fs_is_dir(path) ? 1 : 0; }
static uint32_t cf_fs_size(const char *path) { return hb_fs_size(path); }
static uint32_t cf_fs_read(const char *path, void *buf, uint32_t max_len)
{
    return hb_fs_read(path, buf, max_len);
}

/* Give the inline helper a named C callback. With GCC 15.2 -Os, passing
 * the numeric Thumb entry as the callback lets IPA turn the ready path
 * into __builtin_unreachable() and fold every query to NULL. */
static void *cf_create_music_library(uint32_t mode)
{
    return ((cf_lib_create_t)CF_THUMB(CF_ADDR_LIB_FOR_MODE))(mode);
}

static void *cf_open_music_query(void *player)
{
    int ready = player && *(void **)((char *)player + CF_MP_OFF_DBCTX);
    return cf_music_query_begin(ready, cf_create_music_library);
}

static void cf_track_read_str(uint32_t getter_addr, const void *trk88,
                              char *dst, unsigned max_bytes)
{
    uint32_t tstr[2] = {0, 0};
    ((cf_void_pp_t)CF_THUMB(getter_addr))(tstr, trk88);
    const char *s = ((cf_cstr_cp_t)CF_THUMB(CF_ADDR_TSTRING_CSTR))(tstr);
    cf_str_copy_clean(dst, s, max_bytes);
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(tstr);
}

/* Native FOBJ seek+read helper (reads arbitrary byte slice of DBs / .ithmb!) */
static uint32_t cf_fobj_read_at(const char *path, uint32_t offset, void *buf, uint32_t len)
{
    for (unsigned i = 0; i < sizeof(s_fobj_cache); i++) s_fobj_cache[i] = 0;
    ((cf_fobj_open_t)CF_THUMB(CF_ADDR_FOBJ_OPEN))(
        s_fobj_obj, path, 1 /* ro */, 0 /* main vol */, 0x1000u, 1u, s_fobj_cache);
    if (!((cf_fobj_ready_t)CF_THUMB(CF_ADDR_FOBJ_READY))(s_fobj_obj)) {
        ((cf_fobj_close_t)CF_THUMB(CF_ADDR_FOBJ_CLOSE))(s_fobj_obj);
        return 0;
    }
    uint64_t got64 = 0;
    int src = ((cf_fobj_seek_t)CF_THUMB(CF_ADDR_FOBJ_SEEK))(s_fobj_obj, (int64_t)offset, 0);
    if (src == 0) {
        if (((cf_fobj_read_t)CF_THUMB(CF_ADDR_FOBJ_READ))(
                s_fobj_obj, len, buf, (uint32_t *)&got64) != 0)
            got64 = 0;
    }
    ((cf_fobj_close_t)CF_THUMB(CF_ADDR_FOBJ_CLOSE))(s_fobj_obj);
    return (uint32_t)got64;
}
#endif

/* ---- Tracked heap helpers (exact staging peak & steady-state accounting) ---- */
static void *cf_mem_alloc(uint32_t sz)
{
    if (sz == 0) return (void *)0;
    void *p = cf_os_alloc(sz);
    if (p) {
        s_dyn.metrics.cur_heap_bytes += sz;
        if (s_dyn.metrics.cur_heap_bytes > s_dyn.metrics.peak_heap_bytes)
            s_dyn.metrics.peak_heap_bytes = s_dyn.metrics.cur_heap_bytes;
    }
    return p;
}

static void cf_mem_free(void *p, uint32_t sz)
{
    if (!p) return;
    if (s_dyn.metrics.cur_heap_bytes >= sz)
        s_dyn.metrics.cur_heap_bytes -= sz;
    else
        s_dyn.metrics.cur_heap_bytes = 0u;
    cf_os_free(p);
}

static void cf_cat_destroy(cf_dyn_catalog_t *cat)
{
    if (!cat) return;
    if (cat->albums)
        cf_mem_free(cat->albums, cat->album_cap * (uint32_t)sizeof(cf_dyn_album_t));
    if (cat->art)
        cf_mem_free(cat->art, cat->art_cap * (uint32_t)sizeof(cf_art_entry_t));
    if (cat->str_pool)
        cf_mem_free(cat->str_pool, cat->str_cap);
    cf_mem_free(cat, (uint32_t)sizeof(*cat));
}

static inline void cf_dyn_free_catalog(void)
{
    if (s_dyn.cat) {
        cf_cat_destroy(s_dyn.cat);
        s_dyn.cat = (cf_dyn_catalog_t *)0;
    }
    cf_mem_free(s_art_allocation, CF_ART_ALLOC_BYTES);
    s_art_allocation = NULL;
    s_art_scratch = NULL;
    s_dyn.metrics.live_catalog_bytes = 0u;
    s_dyn.scanned = 0u;
    s_dyn.playing_cache_gen = 0u;
}

static uint32_t cf_cat_recompute_bytes(const cf_dyn_catalog_t *cat)
{
    if (!cat) return 0u;
    return (uint32_t)sizeof(*cat) +
           cat->album_cap * (uint32_t)sizeof(cf_dyn_album_t) +
           cat->art_cap   * (uint32_t)sizeof(cf_art_entry_t) +
           cat->str_cap;
}

static int cf_cat_reserve_albums(cf_dyn_catalog_t *cat, uint32_t cap)
{
    if (cap == 0) return 1;
    if (cap <= cat->album_cap) return 1;
    if (cap > CF_DYN_MAX_ALBUMS) cap = CF_DYN_MAX_ALBUMS;
    cf_dyn_album_t *nb = (cf_dyn_album_t *)cf_mem_alloc(cap * (uint32_t)sizeof(cf_dyn_album_t));
    if (!nb) return 0;
    if (cat->albums && cat->album_count > 0)
        cf_copy_bytes(nb, cat->albums, cat->album_count * (uint32_t)sizeof(cf_dyn_album_t));
    if (cat->albums)
        cf_mem_free(cat->albums, cat->album_cap * (uint32_t)sizeof(cf_dyn_album_t));
    cat->albums = nb;
    cat->album_cap = cap;
    return 1;
}

static int cf_cat_reserve_art(cf_dyn_catalog_t *cat, uint32_t need)
{
    if (need <= cat->art_cap) return 1;
    uint32_t cap = cat->art_cap ? cat->art_cap : 32u;
    while (cap < need) {
        if (cap >= CF_MAX_ART_ENTRIES) { cap = CF_MAX_ART_ENTRIES; break; }
        cap = (cap * 2u > CF_MAX_ART_ENTRIES) ? CF_MAX_ART_ENTRIES : (cap * 2u);
    }
    if (cap < need) return 0;
    cf_art_entry_t *nb = (cf_art_entry_t *)cf_mem_alloc(cap * (uint32_t)sizeof(cf_art_entry_t));
    if (!nb) return 0;
    if (cat->art && cat->art_count > 0)
        cf_copy_bytes(nb, cat->art, cat->art_count * (uint32_t)sizeof(cf_art_entry_t));
    if (cat->art)
        cf_mem_free(cat->art, cat->art_cap * (uint32_t)sizeof(cf_art_entry_t));
    cat->art = nb;
    cat->art_cap = cap;
    return 1;
}

static int cf_cat_intern_str(cf_dyn_catalog_t *cat, const char *s, int dedup_last_artist,
                             uint32_t hash, uint32_t *out_off)
{
    if (!s) s = "";
    if (dedup_last_artist && cat->str_pool && cat->str_len > 0 &&
        cat->last_artist_hash == hash &&
        cf_streq_c(cat->str_pool + cat->last_artist_off, s)) {
        *out_off = cat->last_artist_off;
        return 1;
    }
    uint32_t len = cf_strlen_c(s) + 1u;
    if (cat->str_len + len > cat->str_cap) {
        uint32_t cap = cat->str_cap ? cat->str_cap : 1024u;
        while (cap < cat->str_len + len) {
            if (cap > 0x100000u) return 0; /* 1 MiB sanity cap */
            cap *= 2u;
        }
        char *nb = (char *)cf_mem_alloc(cap);
        if (!nb) return 0;
        if (cat->str_pool && cat->str_len > 0)
            cf_copy_bytes(nb, cat->str_pool, cat->str_len);
        if (cat->str_pool)
            cf_mem_free(cat->str_pool, cat->str_cap);
        cat->str_pool = nb;
        cat->str_cap = cap;
    }
    uint32_t off = cat->str_len;
    cf_copy_bytes(cat->str_pool + off, s, len);
    cat->str_len += len;
    if (dedup_last_artist) {
        cat->last_artist_off = off;
        cat->last_artist_hash = hash;
    }
    *out_off = off;
    return 1;
}

static int cf_cat_intern_ithmb(cf_dyn_catalog_t *cat, const char *fname, uint8_t *out_idx)
{
    for (uint32_t i = 0; i < cat->ithmb_file_count; i++) {
        if (cf_streq_c(cat->ithmb_files[i], fname)) {
            *out_idx = (uint8_t)i;
            return 1;
        }
    }
    if (cat->ithmb_file_count >= CF_MAX_ITHMB_FILES)
        return 0;
    uint32_t idx = cat->ithmb_file_count++;
    cf_str_copy_clean(cat->ithmb_files[idx], fname, sizeof(cat->ithmb_files[idx]));
    *out_idx = (uint8_t)idx;
    return 1;
}

/* Pack oversized dynamic buffers down to exact used size before atomic publish */
static void cf_cat_shrink_to_fit(cf_dyn_catalog_t *cat)
{
    if (cat->art && cat->art_count > 0 && cat->art_cap > cat->art_count + 32u) {
        uint32_t nsz = cat->art_count * (uint32_t)sizeof(cf_art_entry_t);
        cf_art_entry_t *nb = (cf_art_entry_t *)cf_mem_alloc(nsz);
        if (nb) {
            cf_copy_bytes(nb, cat->art, nsz);
            cf_mem_free(cat->art, cat->art_cap * (uint32_t)sizeof(cf_art_entry_t));
            cat->art = nb;
            cat->art_cap = cat->art_count;
        }
    }
    if (cat->str_pool && cat->str_len > 0 && cat->str_cap > cat->str_len + 1024u) {
        uint32_t ncap = (cat->str_len + 15u) & ~15u;
        char *nb = (char *)cf_mem_alloc(ncap);
        if (nb) {
            cf_copy_bytes(nb, cat->str_pool, cat->str_len);
            cf_mem_free(cat->str_pool, cat->str_cap);
            cat->str_pool = nb;
            cat->str_cap = ncap;
        }
    }
    cat->alloc_bytes = cf_cat_recompute_bytes(cat);
}

/* ---- Buffered sequential file stream (4 KiB window inside s_art_scratch) ---- */
typedef struct {
    const char *path;
    uint32_t    file_size;
    uint32_t    buf_off;
    uint32_t    buf_len;
    uint32_t    cur_pos;
    int         open;
    uint8_t    *buf;
} cf_art_stream_t;

static int cf_stream_open(cf_art_stream_t *st, const char *path, uint32_t fsz)
{
    st->path      = path;
    st->file_size = fsz;
    st->buf_off   = 0u;
    st->buf_len   = 0u;
    st->cur_pos   = 0u;
    st->open      = 0;
    st->buf       = s_art_scratch; /* [0 .. CF_STREAM_BUF_BYTES-1] */
#ifndef CF_HOST_TEST
    for (unsigned i = 0; i < sizeof(s_fobj_cache); i++) s_fobj_cache[i] = 0;
    ((cf_fobj_open_t)CF_THUMB(CF_ADDR_FOBJ_OPEN))(
        s_fobj_obj, path, 1 /* ro */, 0 /* main vol */, 0x1000u, 1u, s_fobj_cache);
    if (!((cf_fobj_ready_t)CF_THUMB(CF_ADDR_FOBJ_READY))(s_fobj_obj)) {
        ((cf_fobj_close_t)CF_THUMB(CF_ADDR_FOBJ_CLOSE))(s_fobj_obj);
        return 0;
    }
#endif
    st->open = 1;
    return 1;
}

static void cf_stream_close(cf_art_stream_t *st)
{
    if (!st || !st->open) return;
#ifndef CF_HOST_TEST
    ((cf_fobj_close_t)CF_THUMB(CF_ADDR_FOBJ_CLOSE))(s_fobj_obj);
#endif
    st->open = 0;
}

static int cf_stream_fill(cf_art_stream_t *st, uint32_t offset)
{
    if (!st->open || offset >= st->file_size) return 0;
    uint32_t want = st->file_size - offset;
    if (want > CF_STREAM_BUF_BYTES) want = CF_STREAM_BUF_BYTES;
    uint32_t got = 0;
#ifdef CF_HOST_TEST
    got = cf_fobj_read_at(st->path, offset, st->buf, want);
#else
    if (offset != st->cur_pos) {
        if (((cf_fobj_seek_t)CF_THUMB(CF_ADDR_FOBJ_SEEK))(s_fobj_obj, (int64_t)offset, 0) != 0)
            return 0;
        st->cur_pos = offset;
    }
    uint64_t got64 = 0;
    if (((cf_fobj_read_t)CF_THUMB(CF_ADDR_FOBJ_READ))(
            s_fobj_obj, want, st->buf, (uint32_t *)&got64) != 0)
        return 0;
    got = (uint32_t)got64;
    st->cur_pos += got;
#endif
    s_dyn.metrics.scan_io_ops++;
    s_dyn.metrics.scan_io_bytes += got;
    if (got == 0) return 0;
    st->buf_off = offset;
    st->buf_len = got;
    return 1;
}

static int cf_stream_read_exact(cf_art_stream_t *st, uint32_t offset, void *dst, uint32_t len)
{
    if (len == 0) return 1;
    if (offset > st->file_size || len > st->file_size - offset) return 0;
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        if (offset < st->buf_off || offset >= st->buf_off + st->buf_len) {
            if (!cf_stream_fill(st, offset)) return 0;
        }
        uint32_t in_buf = offset - st->buf_off;
        uint32_t avail  = st->buf_len - in_buf;
        uint32_t take   = (len < avail) ? len : avail;
        cf_copy_bytes(out, st->buf + in_buf, take);
        out    += take;
        offset += take;
        len    -= take;
    }
    return 1;
}

/* ---- Pure-C Apple /iPod_Control/Artwork/ArtworkDB ('mhfd') Streaming Parser ---- */
typedef struct {
    cf_art_entry_t entry;
    char           fname[32];
} cf_art_best_t;

static void cf_parse_mhni(const uint8_t *raw, uint32_t pos, uint32_t end,
                          cf_art_best_t *best)
{
    if (pos > end || end - pos < 40u) return;
    uint32_t hlen = cf_rd32le(raw + pos + 4);
    uint32_t tlen = cf_rd32le(raw + pos + 8);
    if (hlen < 40u || tlen < hlen || tlen > end - pos) return;

    uint32_t ithmb_off = cf_rd32le(raw + pos + 20);
    uint32_t img_sz    = cf_rd32le(raw + pos + 24);
    uint16_t img_h     = cf_rd16le(raw + pos + 32);
    uint16_t img_w     = cf_rd16le(raw + pos + 34);
    if (img_w == 0 || img_h == 0 || img_w > 256 || img_h > 256) return;
    if (img_sz == 0 || (img_sz & 1u) != 0 || img_sz > CF_ART_SCRATCH_BYTES) return;

    /* Derive physical square/strided .ithmb frame dimensions for Windows non-square covers. */
    uint16_t phys_w = 0, phys_h = 0;
    uint32_t pixels = img_sz >> 1;
    uint32_t side = 1;
    while (side < 256u && side * side < pixels) side++;
    if (side * side == pixels && side >= img_w && side >= img_h && side <= 256u) {
        phys_w = (uint16_t)side;
        phys_h = (uint16_t)side;
    } else if (img_sz == (uint32_t)img_w * (uint32_t)img_h * 2u) {
        phys_w = img_w;
        phys_h = img_h;
    } else if ((img_sz % ((uint32_t)img_h * 2u)) == 0) {
        uint32_t stride = img_sz / ((uint32_t)img_h * 2u);
        if (stride >= img_w && stride <= 256u) {
            phys_w = (uint16_t)stride;
            phys_h = img_h;
        }
    }
    if (phys_w == 0 || phys_h == 0) return;

    /* Find child mhod type==3 carrying UTF-16LE ithmb filename (e.g. ":F1010_1.ithmb") */
    char fname[32];
    fname[0] = 0;
    uint32_t cpos = pos + hlen;
    uint32_t cend = pos + tlen;
    while (cpos <= cend && cend - cpos >= 16u) {
        uint32_t ch = cf_rd32le(raw + cpos + 4);
        uint32_t ct = cf_rd32le(raw + cpos + 8);
        if (ch < 12u || ct < ch || ct > cend - cpos) break;
        if (cf_tag4(raw + cpos, 'm', 'h', 'o', 'd') && cf_rd16le(raw + cpos + 12) == 3u &&
            ct - ch >= 12u) {
            uint32_t slen = cf_rd32le(raw + cpos + ch);
            uint32_t soff = cpos + ch + 12u;
            uint32_t avail = (cpos + ct) - soff;
            if (slen > avail) slen = avail;
            unsigned o = 0;
            int valid = 1;
            for (uint32_t k = 0; k + 1u < slen && o + 1u < sizeof(fname); k += 2u) {
                uint16_t ch16 = cf_rd16le(raw + soff + k);
                if (o == 0 && (ch16 == ':' || ch16 == '/')) continue;
                int ok = (ch16 >= '0' && ch16 <= '9') || (ch16 >= 'A' && ch16 <= 'Z') ||
                         (ch16 >= 'a' && ch16 <= 'z') || ch16 == '_' || ch16 == '-' || ch16 == '.';
                if (!ok) { valid = 0; break; }
                if (ch16 == '.' && (o == 0 || fname[o - 1] == '.')) { valid = 0; break; }
                fname[o++] = (char)ch16;
            }
            fname[valid ? o : 0] = 0;
            break;
        }
        cpos += ct;
    }
    if (!fname[0]) return;

    /* Prefer highest resolution thumbnail <= 256x256 (e.g. 240x240 F1010_1.ithmb) */
    uint32_t cur_area  = (uint32_t)best->entry.w * (uint32_t)best->entry.h;
    uint32_t cand_area = (uint32_t)phys_w * (uint32_t)phys_h;
    if (cand_area > cur_area || (cand_area == cur_area && img_sz > best->entry.size)) {
        best->entry.offset = ithmb_off;
        best->entry.size   = img_sz;
        best->entry.w      = phys_w;
        best->entry.h      = phys_h;
        for (unsigned i = 0; i < sizeof(best->fname); i++)
            best->fname[i] = fname[i];
    }
}

/* Iterative in-place heapsort of stage->art[] by img_id (0 recursion, O(M log M)) */
static void cf_sort_art_by_img_id(cf_art_entry_t *a, uint32_t n)
{
    if (!a || n < 2u) return;
    uint32_t start = n / 2u;
    uint32_t end   = n;
    while (end > 1u) {
        if (start > 0u) {
            start--;
        } else {
            end--;
            cf_art_entry_t tmp = a[end];
            a[end] = a[0];
            a[0] = tmp;
        }
        uint32_t root = start;
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < end && a[child].img_id < a[child + 1u].img_id)
                child++;
            if (a[root].img_id < a[child].img_id) {
                cf_art_entry_t tmp = a[root];
                a[root] = a[child];
                a[child] = tmp;
                root = child;
            } else {
                break;
            }
        }
    }
}

static int32_t cf_find_art_by_img_id(const cf_dyn_catalog_t *cat, uint32_t img_id)
{
    if (!cat || !cat->art || cat->art_count == 0 || img_id == 0) return -1;
    uint32_t lo = 0u, hi = cat->art_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t v = cat->art[mid].img_id;
        if (v == img_id) return (int32_t)mid;
        if (v < img_id) lo = mid + 1u;
        else hi = mid;
    }
    return -1;
}

/*
 * Stream-parse /iPod_Control/Artwork/ArtworkDB ('mhfd') of ARBITRARY size
 * (supports multi-MB files far past 128 KiB!) into stage->art[].
 *
 * Returns 1 if absent (valid no-artwork library) or parsed completely,
 * returns 0 on any truncation, corrupt header, or mid-stream short read so the
 * caller keeps the previous known-good catalog generation atomically.
 */
static int cf_parse_artworkdb_into(cf_dyn_catalog_t *stage)
{
    stage->art_count = 0;
    const char *path = "/iPod_Control/Artwork/ArtworkDB";
    uint32_t fsz = cf_fs_size(path);
    if (fsz == 0) return 1;  /* legitimately no artwork database */
    if (fsz < 16u) return 0; /* truncated or mid-sync */

    cf_art_stream_t st;
    if (!cf_stream_open(&st, path, fsz)) return 0;

    uint8_t hdr[28];
    uint8_t *rec_buf = s_art_scratch + CF_STREAM_BUF_BYTES; /* [4K .. 12K) */
    int ok = 0;

    if (!cf_stream_read_exact(&st, 0u, hdr, 16u)) goto done;
    if (!cf_tag4(hdr, 'm', 'h', 'f', 'd')) goto done;

    uint32_t hdr_len = cf_rd32le(hdr + 4);
    uint32_t tot_len = cf_rd32le(hdr + 8);
    if (hdr_len < 16u || hdr_len > fsz || tot_len < hdr_len || tot_len > fsz)
        goto done; /* truncated mhfd => incomplete sync! */

    uint32_t pos = hdr_len;
    while (pos < tot_len) {
        if (tot_len - pos < 16u) goto done;
        if (!cf_stream_read_exact(&st, pos, hdr, 16u)) goto done;
        if (!cf_tag4(hdr, 'm', 'h', 's', 'd')) goto done;
        uint32_t sh = cf_rd32le(hdr + 4);
        uint32_t st_len = cf_rd32le(hdr + 8);
        uint32_t stype = cf_rd32le(hdr + 12);
        if (sh < 16u || st_len < sh || st_len > tot_len - pos) goto done;

        /* mhsd type == 1 is the Image List (mhli -> mhii -> mhod(2)/mhni) */
        if (stype == 1u) {
            uint32_t lpos = pos + sh;
            uint32_t lend = pos + st_len;
            if (lend - lpos < 12u) goto done;
            if (!cf_stream_read_exact(&st, lpos, hdr, 12u)) goto done;
            if (!cf_tag4(hdr, 'm', 'h', 'l', 'i')) goto done;
            uint32_t lh    = cf_rd32le(hdr + 4);
            uint32_t count = cf_rd32le(hdr + 8);
            if (lh < 12u || lh > lend - lpos) goto done;

            uint32_t reserve_n = count;
            if (reserve_n > CF_MAX_ART_ENTRIES) reserve_n = CF_MAX_ART_ENTRIES;
            if (reserve_n > 0 && !cf_cat_reserve_art(stage, reserve_n)) goto done;

            uint32_t ipos = lpos + lh;
            for (uint32_t idx = 0; idx < count; idx++) {
                if (lend - ipos < 28u) goto done;
                if (!cf_stream_read_exact(&st, ipos, hdr, 28u)) goto done;
                uint32_t ih = cf_rd32le(hdr + 4);
                uint32_t it = cf_rd32le(hdr + 8);
                if (ih < 28u || it < ih || it > lend - ipos) goto done;
                if (!cf_tag4(hdr, 'm', 'h', 'i', 'i')) { ipos += it; continue; }

                if (stage->art_count >= CF_MAX_ART_ENTRIES) {
                    /* Still validate readable tail of file before accepting! */
                    ipos += it;
                    continue;
                }

                cf_art_best_t best;
                cf_zero_bytes(&best, (uint32_t)sizeof(best));
                best.entry.img_id   = cf_rd32le(hdr + 16);
                best.entry.song_pid = cf_rd64le(hdr + 20);

                if (it <= CF_MHII_REC_MAX) {
                    if (!cf_stream_read_exact(&st, ipos, rec_buf, it)) goto done;
                    uint32_t mpos = ih;
                    while (mpos <= it && it - mpos >= 16u) {
                        uint32_t mh = cf_rd32le(rec_buf + mpos + 4);
                        uint32_t mt = cf_rd32le(rec_buf + mpos + 8);
                        if (mh < 12u || mt < mh || mt > it - mpos) break;
                        if (cf_tag4(rec_buf + mpos, 'm', 'h', 'o', 'd') &&
                            cf_rd16le(rec_buf + mpos + 12) == 2u) {
                            cf_parse_mhni(rec_buf, mpos + mh, mpos + mt, &best);
                        } else if (cf_tag4(rec_buf + mpos, 'm', 'h', 'n', 'i')) {
                            cf_parse_mhni(rec_buf, mpos, mpos + mt, &best);
                        }
                        mpos += mt;
                    }
                } else {
                    /* Oversized mhii record (>8 KiB): stream its children safely */
                    uint32_t mpos = ipos + ih;
                    uint32_t mend = ipos + it;
                    while (mpos <= mend && mend - mpos >= 16u) {
                        uint8_t chdr[16];
                        if (!cf_stream_read_exact(&st, mpos, chdr, 16u)) goto done;
                        uint32_t mh = cf_rd32le(chdr + 4);
                        uint32_t mt = cf_rd32le(chdr + 8);
                        if (mh < 12u || mt < mh || mt > mend - mpos) break;
                        if (mt <= CF_MHII_REC_MAX) {
                            if (!cf_stream_read_exact(&st, mpos, rec_buf, mt)) goto done;
                            if (cf_tag4(rec_buf, 'm', 'h', 'o', 'd') &&
                                cf_rd16le(rec_buf + 12) == 2u) {
                                cf_parse_mhni(rec_buf, mh, mt, &best);
                            } else if (cf_tag4(rec_buf, 'm', 'h', 'n', 'i')) {
                                cf_parse_mhni(rec_buf, 0u, mt, &best);
                            }
                        }
                        mpos += mt;
                    }
                }

                if (best.entry.w > 0 && best.fname[0]) {
                    uint8_t fidx = 0;
                    if (cf_cat_intern_ithmb(stage, best.fname, &fidx)) {
                        best.entry.file_idx = fidx;
                        if (!cf_cat_reserve_art(stage, stage->art_count + 1u)) goto done;
                        stage->art[stage->art_count++] = best.entry;
                    }
                }
                ipos += it;
            }
        }
        pos += st_len;
    }

    /* Confirm final byte of tot_len is actually readable (catches tail truncation!) */
    if (tot_len > 0) {
        uint8_t tail_byte = 0;
        if (!cf_stream_read_exact(&st, tot_len - 1u, &tail_byte, 1u)) goto done;
    }

    cf_sort_art_by_img_id(stage->art, stage->art_count);
    ok = 1;

done:
    cf_stream_close(&st);
    return ok;
}

/* Hash file size + complete contents (if <= full_limit) or N evenly spaced 64B windows */
static uint32_t cf_hash_file_multipoint(uint32_t h, const char *path,
                                        uint32_t full_limit, uint32_t windows)
{
    uint32_t sz = cf_fs_size(path);
    h = cf_fnv_u32(h, sz);
    if (sz == 0) return h;

    if (sz <= full_limit && sz <= CF_ART_SCRATCH_BYTES) {
        uint32_t got = cf_fs_read(path, s_art_scratch, sz);
        h = cf_fnv_u32(h, got);
        return cf_fnv_bytes(h, s_art_scratch, got);
    }

    uint8_t win[64];
    if (windows < 2u) windows = 2u;
    uint32_t span = (sz > sizeof(win)) ? (sz - sizeof(win)) : 0u;
    for (uint32_t w = 0; w < windows; w++) {
        uint32_t off = (windows > 1u) ? (uint32_t)(((uint64_t)span * w) / (windows - 1u)) : 0u;
        uint32_t want = (sz - off < sizeof(win)) ? (sz - off) : (uint32_t)sizeof(win);
        uint32_t got = cf_fobj_read_at(path, off, win, want);
        h = cf_fnv_u32(h, got);
        h = cf_fnv_bytes(h, win, got);
    }
    return h;
}

/* Multi-point DB + ArtworkDB + .ithmb fingerprint (catches same-length renames & cover swaps!) */
static uint32_t cf_dyn_files_fingerprint(const cf_dyn_catalog_t *cur)
{
    if (!cf_fs_is_dir("/iPod_Control")) return 0u;

    uint32_t h = 2166136261u;
    /* Full hash <= 64 KiB, or 16 evenly-spaced 64B windows across multi-MB DBs */
    h = cf_hash_file_multipoint(h, "/iPod_Control/Artwork/ArtworkDB", CF_HASH_FULL_LIMIT, 16u);
    h = cf_hash_file_multipoint(h, "/iPod_Control/iTunes/iTunesCDB", CF_HASH_FULL_LIMIT, 16u);
    h = cf_hash_file_multipoint(h, "/iPod_Control/iTunes/iTunes Library.itlp/Library.itdb",
                                CF_HASH_FULL_LIMIT, 16u);
    h = cf_hash_file_multipoint(h, "/iPod_Control/iTunes/iTunes Library.itlp/Locations.itdb",
                                CF_HASH_FULL_LIMIT, 16u);

    /* Sample referenced .ithmb files + representative cover midpoints (catches cover-only swaps!) */
    if (cur && cur->art_count > 0 && cur->art) {
        uint32_t fn_n = cur->ithmb_file_count < 4u ? cur->ithmb_file_count : 4u;
        for (uint32_t i = 0; i < fn_n; i++) {
            const char *fn = cur->ithmb_files[i];
            if (!fn[0]) continue;
            char path[64] = "/iPod_Control/Artwork/";
            unsigned plen = 22u;
            for (unsigned k = 0; fn[k] && plen + 1u < sizeof(path); k++)
                path[plen++] = fn[k];
            path[plen] = 0;
            h = cf_hash_file_multipoint(h, path, 0u, 4u);
        }
        uint32_t sample_n = cur->art_count < 4u ? cur->art_count : 4u;
        uint8_t px64[64];
        for (uint32_t s = 0; s < sample_n; s++) {
            uint32_t idx = (sample_n > 1u) ? ((cur->art_count - 1u) * s) / (sample_n - 1u) : 0u;
            const cf_art_entry_t *e = &cur->art[idx];
            if (e->file_idx >= cur->ithmb_file_count || e->size == 0) continue;
            const char *fn = cur->ithmb_files[e->file_idx];
            if (!fn[0]) continue;
            char path[64] = "/iPod_Control/Artwork/";
            unsigned plen = 22u;
            for (unsigned k = 0; fn[k] && plen + 1u < sizeof(path); k++)
                path[plen++] = fn[k];
            path[plen] = 0;
            uint32_t off = e->offset + (e->size / 2u);
            uint32_t want = (e->size >= 64u) ? 64u : e->size;
            if (off + want > e->offset + e->size) off = e->offset;
            uint32_t got = cf_fobj_read_at(path, off, px64, want);
            h = cf_fnv_u32(h, got);
            h = cf_fnv_bytes(h, px64, got);
        }
    }
    return h ? h : 1u;
}

#ifndef CF_HOST_TEST
/* Lightweight live SMusicLibrary digest (catches same-length renames in RAM DB!) */
static int cf_dyn_live_digest(uint32_t *out_digest, uint32_t *out_raw_acnt)
{
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    if (!mp) return 0;
    void *lib = cf_open_music_query(mp);
    if (!lib) return 0;
    uint32_t *lvt = *(uint32_t **)lib;

    uint32_t empty_flt[3] = {0, 0, 0};
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_CTOR))(empty_flt);
    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);

    uint32_t acnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_ALBUM_COUNT / 4u])(lib);
    uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
    uint32_t h = 2166136261u;
    h = cf_fnv_u32(h, acnt);
    h = cf_fnv_u32(h, tcnt);

    /* Hash up to 64 evenly-spaced unfiltered tracks' PID + art_id + title + album */
    uint32_t sample_n = tcnt <= 64u ? tcnt : 64u;
    char tmp_s[CF_STR_BYTES];
    for (uint32_t s = 0; s < sample_n; s++) {
        uint32_t idx = (sample_n == tcnt) ? s : (uint32_t)(((uint64_t)(tcnt - 1u) * s) / (sample_n - 1u));
        uint8_t trk[96];
        ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)idx);
        uint64_t pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
        uint32_t art_id = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_ARTID))(trk);
        h = cf_fnv_u32(h, (uint32_t)pid);
        h = cf_fnv_u32(h, (uint32_t)(pid >> 32));
        h = cf_fnv_u32(h, art_id);
        cf_track_read_str(CF_ADDR_TRACK_GET_TITLE, trk, tmp_s, sizeof(tmp_s));
        h = cf_fnv_cstr(h, tmp_s);
        cf_track_read_str(CF_ADDR_TRACK_GET_ALBUM, trk, tmp_s, sizeof(tmp_s));
        h = cf_fnv_cstr(h, tmp_s);
        ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
    }

    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(empty_flt);
    ((cf_void_p_t)(uintptr_t)lvt[CF_LIB_VT_DTOR_DEL / 4u])(lib);

    if (out_digest) *out_digest = h ? h : 1u;
    if (out_raw_acnt) *out_raw_acnt = acnt;
    return 1;
}
#else
static int cf_dyn_live_digest(uint32_t *out_digest, uint32_t *out_raw_acnt)
{
    return cf_host_live_digest(out_digest, out_raw_acnt);
}
#endif

static void cf_match_album_art(cf_dyn_catalog_t *stage, cf_dyn_album_t *alb,
                               uint32_t art_id, uint64_t track_pid)
{
    if (alb->art_idx < 0 && art_id != 0) {
        int32_t hit = cf_find_art_by_img_id(stage, art_id);
        if (hit >= 0) {
            alb->art_idx = hit;
            stage->art_matched_albums++;
            return;
        }
    }
    if (alb->art_idx < 0 && track_pid != 0 && stage->art) {
        for (uint32_t ai = 0; ai < stage->art_count; ai++) {
            if (stage->art[ai].song_pid == track_pid) {
                alb->art_idx = (int32_t)ai;
                stage->art_matched_albums++;
                return;
            }
        }
    }
}

/* Helper to append a lightweight album entry into a staged catalog */
static int cf_stage_push_album(cf_dyn_catalog_t *stage, uint32_t album_key,
                               uint32_t track_count, const char *title,
                               const char *artist, uint32_t art_id, uint64_t sample_pid)
{
    if (stage->album_count >= stage->album_cap) {
        uint32_t next = stage->album_cap ? stage->album_cap * 2u : 32u;
        if (next > CF_DYN_MAX_ALBUMS) next = CF_DYN_MAX_ALBUMS;
        if (next <= stage->album_count || !cf_cat_reserve_albums(stage, next))
            return 0;
    }
    const char *t = (title && title[0]) ? title : "Unknown Album";
    const char *r = (artist && artist[0]) ? artist : "Unknown Artist";
    uint32_t th = cf_hash_str(t);
    uint32_t rh = cf_hash_str(r);
    uint32_t toff = 0, aoff = 0;
    if (!cf_cat_intern_str(stage, t, 0, th, &toff)) return 0;
    if (!cf_cat_intern_str(stage, r, 1, rh, &aoff)) return 0;

    cf_dyn_album_t *alb = &stage->albums[stage->album_count++];
    alb->sample_pid  = sample_pid;
    alb->album_key   = album_key;
    alb->track_count = track_count;
    alb->title_off   = toff;
    alb->artist_off  = aoff;
    alb->title_hash  = th;
    alb->artist_hash = rh;
    alb->art_idx     = -1;
    alb->art_id      = art_id;
    stage->total_track_count += track_count;

    cf_match_album_art(stage, alb, art_id, sample_pid);
    return 1;
}

/* ---- Atomic Lightweight Album Index Scanner ----
 * Scans ONLY album metadata (Track 0 per album, 0 full-library track list!)
 * into a heap-staged cf_dyn_catalog_t, then swaps s_dyn.cat atomically.
 * Returns 1 if a new generation was published, 0 if aborted (last-good kept). */
static int cf_dyn_scan_library(void)
{
    if (!cf_fs_is_dir("/iPod_Control")) {
        s_dyn.failed_scans++;
        return 0;
    }

    uint32_t saved_peak = s_dyn.metrics.peak_heap_bytes;
    s_dyn.metrics.peak_heap_bytes = s_dyn.metrics.cur_heap_bytes;
    s_dyn.metrics.scan_io_ops = 0u;
    s_dyn.metrics.scan_io_bytes = 0u;

    cf_dyn_catalog_t *stage = (cf_dyn_catalog_t *)cf_mem_alloc((uint32_t)sizeof(*stage));
    if (!stage) {
        if (saved_peak > s_dyn.metrics.peak_heap_bytes)
            s_dyn.metrics.peak_heap_bytes = saved_peak;
        s_dyn.failed_scans++;
        return 0;
    }
    cf_zero_bytes(stage, (uint32_t)sizeof(*stage));

    if (!cf_parse_artworkdb_into(stage)) {
        cf_cat_destroy(stage);
        if (saved_peak > s_dyn.metrics.peak_heap_bytes)
            s_dyn.metrics.peak_heap_bytes = saved_peak;
        s_dyn.failed_scans++;
        return 0; /* ArtworkDB truncated / mid-sync — keep last good catalog! */
    }

    uint32_t raw_acnt = 0;
    int scan_ok = 0;

#ifdef CF_HOST_TEST
    scan_ok = cf_host_scan_albums(stage, &raw_acnt);
#else
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    void *lib = cf_open_music_query(mp);
    if (lib) {
        uint32_t *lvt = *(uint32_t **)lib;

        uint32_t empty_flt[3] = {0, 0, 0};
        ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_CTOR))(empty_flt);
        ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);

        raw_acnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_ALBUM_COUNT / 4u])(lib);
        uint32_t acnt = raw_acnt;
        if (acnt > CF_DYN_MAX_ALBUMS) acnt = CF_DYN_MAX_ALBUMS;

        uint32_t flts_bytes = acnt * 3u * (uint32_t)sizeof(uint32_t);
        uint32_t *flts = (acnt > 0) ? (uint32_t *)cf_mem_alloc(flts_bytes) : (uint32_t *)0;
        if (acnt > 0 && flts && cf_cat_reserve_albums(stage, acnt)) {
            /* PHASE 1: Collect ALL album filter objects UNFILTERED */
            for (uint32_t a = 0; a < acnt; a++) {
                uint32_t *f = flts + a * 3u;
                f[0] = f[1] = f[2] = 0u;
                ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(f, lib, (int32_t)a);
            }

            /* PHASE 2: Lightweight album index — read ONLY Track 0 metadata per album! */
            char tbuf[CF_STR_BYTES];
            char abuf[CF_STR_BYTES];
            int push_ok = 1;
            for (uint32_t a = 0; a < acnt && push_ok; a++) {
                uint32_t *f = flts + a * 3u;
                ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, f);
                uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
                if (tcnt == 0) continue;

                uint8_t trk[96];
                ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, 0);
                uint64_t pid    = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
                uint32_t art_id = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_ARTID))(trk);
                cf_track_read_str(CF_ADDR_TRACK_GET_ALBUM, trk, tbuf, sizeof(tbuf));
                cf_track_read_str(CF_ADDR_TRACK_GET_ART,   trk, abuf, sizeof(abuf));
                ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);

                if (!cf_stage_push_album(stage, f[2], tcnt, tbuf, abuf, art_id, pid)) {
                    push_ok = 0;
                    break;
                }

                /* If Track 0 had no art match, probe up to 3 more tracks' art_id/pid (0 strings!) */
                cf_dyn_album_t *alb = &stage->albums[stage->album_count - 1u];
                uint32_t probe_lim = tcnt < 4u ? tcnt : 4u;
                for (uint32_t t = 1u; t < probe_lim && alb->art_idx < 0; t++) {
                    ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)t);
                    uint64_t p2 = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
                    uint32_t a2 = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_ARTID))(trk);
                    ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
                    if (a2 != 0 && alb->art_id == 0) alb->art_id = a2;
                    cf_match_album_art(stage, alb, a2, p2);
                }
            }

            /* PHASE 3: Release selection and album filters on this private query */
            ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
            for (uint32_t a = 0; a < acnt; a++)
                ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(flts + a * 3u);
            scan_ok = push_ok;
        }
        if (flts) cf_mem_free(flts, flts_bytes);
        ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(empty_flt);
        ((cf_void_p_t)(uintptr_t)lvt[CF_LIB_VT_DTOR_DEL / 4u])(lib);
    }
#endif

    if (!scan_ok || stage->album_count == 0 || stage->total_track_count == 0) {
        cf_cat_destroy(stage);
        if (saved_peak > s_dyn.metrics.peak_heap_bytes)
            s_dyn.metrics.peak_heap_bytes = saved_peak;
        s_dyn.failed_scans++;
        return 0; /* Preserve last-known-good s_dyn.cat and s_dyn.generation! */
    }

    cf_cat_shrink_to_fit(stage);

    /* Compute post-scan fingerprints before committing atomically */
    uint32_t fhash = cf_dyn_files_fingerprint(stage);
    uint32_t ldig = 0, lacnt = raw_acnt;
    if (!cf_dyn_live_digest(&ldig, &lacnt) || fhash == 0u) {
        cf_cat_destroy(stage);
        if (saved_peak > s_dyn.metrics.peak_heap_bytes)
            s_dyn.metrics.peak_heap_bytes = saved_peak;
        s_dyn.failed_scans++;
        return 0;
    }

    s_dyn.metrics.last_scan_peak_bytes = s_dyn.metrics.peak_heap_bytes;
    if (saved_peak > s_dyn.metrics.peak_heap_bytes)
        s_dyn.metrics.peak_heap_bytes = saved_peak;

    /* Atomic generation publish: swap catalog pointer, bump generation, then free old! */
    cf_dyn_catalog_t *old = s_dyn.cat;
    s_dyn.cat = stage;
    s_dyn.fp_files_hash  = fhash;
    s_dyn.fp_live_digest = ldig;
    s_dyn.fp_live_acnt   = lacnt;
    s_dyn.usb_dirty      = 0u;
    s_dyn.manual_dirty   = 0u;
    s_dyn.last_play_album = -1;
    s_dyn.last_play_row   = -1;
    s_dyn.last_play_pid   = 0u;
    s_dyn.playing_cache_gen = 0u;
    s_dyn.generation++;
    s_dyn.scanned = 1u;
    if (old) cf_cat_destroy(old);
    s_dyn.metrics.live_catalog_bytes = s_dyn.cat->alloc_bytes;
    return 1;
}

static inline void cf_dyn_notify_usb_return(void) { s_dyn.usb_dirty = 1u; }
static inline void cf_dyn_request_refresh(void)   { s_dyn.manual_dirty = 1u; }

/*
 * Check for library/artwork updates and atomically publish a new generation if
 * changed. Returns 1 ONLY if a new generation was actually published.
 */
static int cf_dyn_check_refresh(int probe_live_lib)
{
    if (!s_art_allocation) {
        s_art_allocation = cf_mem_alloc(CF_ART_ALLOC_BYTES);
        if (!s_art_allocation) {
            s_dyn.failed_scans++;
            return 0;
        }
        s_art_scratch = (uint8_t *)(((uintptr_t)s_art_allocation + 15u) & ~(uintptr_t)15u);
        int published = cf_dyn_scan_library();
        if (!published) cf_dyn_free_catalog();
        return published;
    }
    if (!s_dyn.scanned || !s_dyn.cat || s_dyn.usb_dirty || s_dyn.manual_dirty)
        return cf_dyn_scan_library();

    uint32_t fhash = cf_dyn_files_fingerprint(s_dyn.cat);
    if (fhash == 0u)
        return 0; /* storage temporarily unavailable — retain last-good catalog */
    if (fhash != s_dyn.fp_files_hash)
        return cf_dyn_scan_library();

    if (probe_live_lib) {
        uint32_t ldig = 0, lacnt = 0;
        if (!cf_dyn_live_digest(&ldig, &lacnt))
            return 0; /* library temporarily unreadable — retain last-good catalog */
        if (ldig != s_dyn.fp_live_digest || lacnt != s_dyn.fp_live_acnt)
            return cf_dyn_scan_library();
    }
    return 0;
}

/* ---- On-Demand CFReadRows Adapter for apps/coverflow_popup/track_window.c ----
 * Fetches strictly [first .. first+count-1] (<=12 rows) for one album without
 * holding any full-album or full-library track array in RAM! */
static uint32_t cf_dyn_read_window_rows(void *ctx, CFAlbumSnapshot snap,
                                        uint32_t first, uint32_t count,
                                        CFWindowRow *out)
{
    (void)ctx;
    if (!s_dyn.cat || !out || count == 0 || count > CF_WINDOW_ROWS) return 0u;
    if (snap.generation != (uint64_t)s_dyn.generation) return 0u;
    if (snap.album == 0 || snap.album > (uint64_t)s_dyn.cat->album_count) return 0u;
    uint32_t album_idx = (uint32_t)(snap.album - 1u);
    const cf_dyn_album_t *alb = &s_dyn.cat->albums[album_idx];
    if (snap.total != alb->track_count || first >= snap.total || count > snap.total - first)
        return 0u;

    uint32_t got = 0u;
#ifdef CF_HOST_TEST
    got = cf_host_read_window_rows(album_idx, alb->album_key, snap.total, first, count, out);
#else
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    void *lib = cf_open_music_query(mp);
    if (lib) {
        uint32_t *lvt = *(uint32_t **)lib;
        uint32_t empty_flt[3] = {0, 0, 0};
        uint32_t alb_flt[3]   = {0, 0, 0};
        int have_flt = 0;

        ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_CTOR))(empty_flt);
        ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);

        uint32_t live_acnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_ALBUM_COUNT / 4u])(lib);
        if (album_idx < live_acnt) {
            ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(alb_flt, lib, (int32_t)album_idx);
            if (alb_flt[2] == alb->album_key) {
                have_flt = 1;
            } else {
                ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(alb_flt);
            }
        }
        if (!have_flt) {
            for (uint32_t a = 0; a < live_acnt; a++) {
                alb_flt[0] = alb_flt[1] = alb_flt[2] = 0u;
                ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(alb_flt, lib, (int32_t)a);
                if (alb_flt[2] == alb->album_key) {
                    have_flt = 1;
                    break;
                }
                ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(alb_flt);
            }
        }
        if (have_flt) {
            ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, alb_flt);
            uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
            if (tcnt == snap.total) {
                for (uint32_t i = 0; i < count; i++) {
                    uint32_t ord = first + i;
                    uint8_t trk[96];
                    ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)ord);
                    uint64_t pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
                    uint32_t dur = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_DUR))(trk);
                    uint32_t num = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_NUM))(trk) & 0xffffu;
                    out[i].pid        = pid;
                    out[i].ordinal    = ord;
                    out[i].seconds    = dur;
                    out[i].disc_track = (uint16_t)((num > 0u && num <= 999u) ? num : (ord + 1u));
                    cf_track_read_str(CF_ADDR_TRACK_GET_TITLE, trk,
                                      out[i].title, sizeof(out[i].title));
                    if (!out[i].title[0])
                        cf_str_copy_clean(out[i].title, "Track", sizeof(out[i].title));
                    ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
                    got++;
                }
            }
            ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
            ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(alb_flt);
        }
        ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(empty_flt);
        ((cf_void_p_t)(uintptr_t)lvt[CF_LIB_VT_DTOR_DEL / 4u])(lib);
    }
#endif
    if (got > 0u) {
        s_dyn.metrics.window_fetches++;
        s_dyn.metrics.window_rows_read += got;
    }
    return got;
}

/* ---- Clean-Room 2-Tier Cover Loader (ArtworkDB/.ithmb -> procedural placeholder) ---- */
/* Return a borrowed RGB565 texture. Consume it before another catalog or cover read. */
static const uint16_t *cf_dyn_load_cover_256(int album, int *out_w, int *out_h)
{
    if (!s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count) return NULL;
    const cf_dyn_album_t *alb = &s_dyn.cat->albums[album];
    if (alb->art_idx < 0 || (uint32_t)alb->art_idx >= s_dyn.cat->art_count) return NULL;
    const cf_art_entry_t *e = &s_dyn.cat->art[alb->art_idx];
    int w = e->w, h = e->h;
    if (!w || !h || w > 256 || h > 256 || e->size != 2u * (unsigned)w * (unsigned)h ||
        e->file_idx >= s_dyn.cat->ithmb_file_count) return NULL;

    char path[64] = "/iPod_Control/Artwork/";
    const char *name = s_dyn.cat->ithmb_files[e->file_idx];
    unsigned end = sizeof("/iPod_Control/Artwork/") - 1;
    for (unsigned i = 0; name[i] && end + 1 < sizeof(path); i++)
        path[end++] = name[i];
    path[end] = 0;
    uint32_t got = cf_fobj_read_at(path, e->offset, s_art_scratch, e->size);
    s_dyn.metrics.cover_io_ops++;
    s_dyn.metrics.cover_io_bytes += got;
    s_dyn.metrics.frame_io_ops++;
    s_dyn.metrics.frame_io_bytes += got;
    if (got != e->size) return NULL;

    uint16_t *pixels = (uint16_t *)s_art_scratch;
    /* Expand packed rows bottom-up. Right-to-left also handles overlap inside a row. */
    if (w < 256) {
        for (int y = h - 1; y >= 0; y--) {
            uint16_t *row = pixels + y * 256;
            const uint16_t *src = pixels + y * w;
            if (y)
                for (int x = w - 1; x >= 0; x--) row[x] = src[x];
            for (int x = w; x < 256; x++) row[x] = row[w - 1];
        }
    }
    for (int y = h; y < 256; y++) {
        const uint16_t *edge = pixels + (h - 1) * 256;
        for (int x = 0; x < 256; x++) pixels[y * 256 + x] = edge[x];
    }
    *out_w = w;
    *out_h = h;
    return pixels;
}

/* ---- Fast External Track-Change Locator (0 full-library title reads!) ---- */
#ifndef CF_HOST_TEST
static int cf_native_find_pid_in_album(void *lib, uint32_t *lvt, uint32_t *empty_flt,
                                       uint32_t live_acnt, uint32_t album_idx,
                                       uint32_t album_key, uint64_t want_pid,
                                       int *out_row, uint32_t *out_tracks_probed)
{
    uint32_t flt[3] = {0, 0, 0};
    int have = 0;
    if (album_idx < live_acnt) {
        ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(flt, lib, (int32_t)album_idx);
        if (flt[2] == album_key) have = 1;
        else ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(flt);
    }
    if (!have) {
        for (uint32_t a = 0; a < live_acnt; a++) {
            flt[0] = flt[1] = flt[2] = 0u;
            ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(flt, lib, (int32_t)a);
            if (flt[2] == album_key) { have = 1; break; }
            ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(flt);
        }
    }
    if (!have) return 0;

    int found = 0;
    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, flt);
    uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
    for (uint32_t t = 0; t < tcnt; t++) {
        uint8_t trk[96];
        ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)t);
        uint64_t pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
        ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
        if (out_tracks_probed) (*out_tracks_probed)++;
        if (pid == want_pid) {
            if (out_row) *out_row = (int)t;
            found = 1;
            break;
        }
    }
    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(flt);
    return found;
}
#endif

static inline int cf_dyn_get_playing(int *out_album, int *out_row)
{
    if (!s_dyn.scanned || !s_dyn.cat || s_dyn.cat->album_count == 0) return 0;

    uint64_t cur_pid = 0;
    uint32_t cur_art_id = 0;
    char cur_alb[CF_STR_BYTES];
    char cur_art[CF_STR_BYTES];
    cur_alb[0] = 0;
    cur_art[0] = 0;

#ifdef CF_HOST_TEST
    if (!cf_host_current_track(&cur_pid, cur_alb, sizeof(cur_alb),
                               cur_art, sizeof(cur_art), &cur_art_id) || !cf_track_pid_valid(cur_pid))
        return 0;
#else
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    if (!mp) return 0;
    uint32_t *mvt = *(uint32_t **)mp;
    uint8_t trk[96];
    ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_CTOR))(trk);
    int has = ((cf_mp_cur_t)(uintptr_t)mvt[CF_MP_VT_GET_CUR_TRACK / 4u])(mp, trk);
    if (has) {
        cur_pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
        /* Fast path: if PID matches cached playing track, skip even reading its strings! */
        if (cf_track_pid_valid(cur_pid) && s_dyn.playing_cache_gen == s_dyn.generation &&
            s_dyn.playing_cache_pid == cur_pid) {
            ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
            s_dyn.metrics.playing_cache_hits++;
            if (s_dyn.playing_cache_found) {
                if (out_album) *out_album = s_dyn.playing_cache_album;
                if (out_row)   *out_row   = s_dyn.playing_cache_row;
                return 1;
            }
            return 0;
        }
        cur_art_id = ((cf_u32_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_ARTID))(trk);
        cf_track_read_str(CF_ADDR_TRACK_GET_ALBUM, trk, cur_alb, sizeof(cur_alb));
        cf_track_read_str(CF_ADDR_TRACK_GET_ART,   trk, cur_art, sizeof(cur_art));
    }
    ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
    if (!has || !cf_track_pid_valid(cur_pid)) return 0;
#endif

    if (s_dyn.playing_cache_gen == s_dyn.generation && s_dyn.playing_cache_pid == cur_pid) {
        s_dyn.metrics.playing_cache_hits++;
        if (s_dyn.playing_cache_found) {
            if (out_album) *out_album = s_dyn.playing_cache_album;
            if (out_row)   *out_row   = s_dyn.playing_cache_row;
            return 1;
        }
        return 0;
    }

    /* Cache miss (external track change / auto-advance): narrow candidates by album index! */
    s_dyn.metrics.playing_lookups++;
    const cf_dyn_catalog_t *cat = s_dyn.cat;
    uint32_t ah = cf_hash_str(cur_alb);
    uint32_t rh = cf_hash_str(cur_art);

    int found = 0;
    int found_album = -1;
    int found_row = -1;

#ifndef CF_HOST_TEST
    void *lib = cf_open_music_query(mp);
    if (!lib) return 0;
    uint32_t *lvt = *(uint32_t **)lib;
    uint32_t empty_flt[3] = {0, 0, 0};
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_CTOR))(empty_flt);
    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
    uint32_t live_acnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_ALBUM_COUNT / 4u])(lib);
#endif

    /* Pass 0: exact (album, artist) hash + string match (typically 1 album out of 2,000!)
     * Pass 1: album title only (handles compilations / featuring artists!)
     * Pass 2: artwork_cache_id match (handles untagged / empty album strings!) */
    for (int pass = 0; pass < 3 && !found; pass++) {
        for (uint32_t a = 0; a < cat->album_count && !found; a++) {
            const cf_dyn_album_t *alb = &cat->albums[a];
            const char *t = cat->str_pool + alb->title_off;
            const char *r = cat->str_pool + alb->artist_off;
            int match_exact = (cur_alb[0] && alb->title_hash == ah && cf_streq_c(t, cur_alb)) &&
                              (cur_art[0] && alb->artist_hash == rh && cf_streq_c(r, cur_art));
            int match_title = (cur_alb[0] && alb->title_hash == ah && cf_streq_c(t, cur_alb));
            int match_art   = (cur_art_id != 0 && alb->art_id == cur_art_id);

            int try_now = 0;
            if (pass == 0)      try_now = match_exact;
            else if (pass == 1) try_now = match_title && !match_exact;
            else                try_now = match_art && !match_title;
            if (!try_now) continue;

            s_dyn.metrics.playing_albums_probed++;
            uint32_t probed = 0;
            int row = -1;
#ifdef CF_HOST_TEST
            int hit = cf_host_find_pid_in_album(a, alb->album_key, cur_pid, &row, &probed);
#else
            int hit = cf_native_find_pid_in_album(lib, lvt, empty_flt, live_acnt,
                                                  a, alb->album_key, cur_pid, &row, &probed);
#endif
            s_dyn.metrics.playing_tracks_probed += probed;
            if (hit) {
                found = 1;
                found_album = (int)a;
                found_row = row;
            }
        }
    }

#ifndef CF_HOST_TEST
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(empty_flt);
    ((cf_void_p_t)(uintptr_t)lvt[CF_LIB_VT_DTOR_DEL / 4u])(lib);
#endif

    s_dyn.playing_cache_gen   = s_dyn.generation;
    s_dyn.playing_cache_pid   = cur_pid;
    s_dyn.playing_cache_album = found_album;
    s_dyn.playing_cache_row   = found_row;
    s_dyn.playing_cache_found = (uint8_t)found;

    if (found) {
        if (out_album) *out_album = found_album;
        if (out_row)   *out_row   = found_row;
        return 1;
    }
    return 0;
}

typedef struct {
    uint64_t pid;
    int album, row;
} CFPlayingTrack;

/* One observation supplies both the album position and the ID for the marker. */
static inline CFPlayingTrack cf_dyn_observe_playing(void)
{
    CFPlayingTrack observed = { .album = -1, .row = -1 };
    if (cf_dyn_get_playing(&observed.album, &observed.row))
        observed.pid = s_dyn.playing_cache_pid;
    return observed;
}

static inline int cf_playing_matches_row(CFPlayingTrack observed, int album, uint64_t row_pid)
{
    return observed.album == album && cf_track_pid_valid(row_pid) && observed.pid == row_pid;
}

/* ---- PID-Verified Specific-Track Playback (Immune to Reorders, Duplicates & Refreshes!) ---- */
static inline int cf_dyn_play_pid(int hint_album, int hint_row, uint64_t want_pid)
{
    if (!s_dyn.scanned || !s_dyn.cat || !cf_track_pid_valid(want_pid)) return 0;
    uint32_t hint_key = 0u;
    if (hint_album >= 0 && (uint32_t)hint_album < s_dyn.cat->album_count)
        hint_key = s_dyn.cat->albums[hint_album].album_key;

#ifdef CF_HOST_TEST
    int pa = -1, pr = -1;
    if (!cf_host_play_pid(hint_album, hint_key, hint_row, want_pid, &pa, &pr))
        return 0;
    s_dyn.play_count++;
    s_dyn.last_play_album = pa;
    s_dyn.last_play_row   = pr;
    s_dyn.last_play_pid   = want_pid;
    s_dyn.playing_cache_gen = 0u;
    return 1;
#else
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    if (!mp) return 0;
    void *lib = cf_open_music_query(mp);
    if (!lib) return 0;
    uint32_t *lvt = *(uint32_t **)lib;
    uint32_t *mvt = *(uint32_t **)mp;

    uint32_t empty_flt[3] = {0, 0, 0};
    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_CTOR))(empty_flt);
    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);

    int ok = 0;
    int32_t play_idx = -1;
    int matched_album = hint_album;
    uint32_t live_acnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_ALBUM_COUNT / 4u])(lib);
    if (live_acnt > CF_DYN_MAX_ALBUMS) live_acnt = CF_DYN_MAX_ALBUMS;

    uint32_t chosen_flt[3] = {0, 0, 0};
    int have_chosen_flt = 0;

    /* Path 1: Fast path (hint_album + hint_row) and same-album reorder scan */
    if (hint_album >= 0 && (uint32_t)hint_album < live_acnt) {
        ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(chosen_flt, lib, hint_album);
        ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, chosen_flt);
        uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
        if (hint_row >= 0 && (uint32_t)hint_row < tcnt) {
            uint8_t trk[96];
            ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, hint_row);
            uint64_t got_pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
            ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
            if (got_pid == want_pid) {
                play_idx = hint_row;
                have_chosen_flt = 1;
            }
        }
        if (play_idx < 0) {
            for (uint32_t t = 0; t < tcnt; t++) {
                uint8_t trk[96];
                ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)t);
                uint64_t got_pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
                ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
                if (got_pid == want_pid) {
                    play_idx = (int32_t)t;
                    have_chosen_flt = 1;
                    break;
                }
            }
        }
        if (!have_chosen_flt) {
            ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
            ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(chosen_flt);
        }
    }

    /* Path 2: Album shifted after refresh — find by album_key first, then full PID scan */
    if (!have_chosen_flt && live_acnt > 0 && live_acnt <= CF_DYN_MAX_ALBUMS) {
        uint32_t flts_bytes = live_acnt * 3u * (uint32_t)sizeof(uint32_t);
        uint32_t *flts = (uint32_t *)cf_mem_alloc(flts_bytes);
        if (flts) {
            for (uint32_t a = 0; a < live_acnt; a++) {
                uint32_t *f = flts + a * 3u;
                f[0] = f[1] = f[2] = 0u;
                ((cf_void_ppi_t)(uintptr_t)lvt[CF_LIB_VT_GET_ALBUM / 4u])(f, lib, (int32_t)a);
            }
            for (int pass = 0; pass < 2 && play_idx < 0; pass++) {
                for (uint32_t a = 0; a < live_acnt && play_idx < 0; a++) {
                    uint32_t *f = flts + a * 3u;
                    if (pass == 0 && (hint_key == 0 || f[2] != hint_key)) continue;
                    if (pass == 1 && hint_key != 0 && f[2] == hint_key) continue;
                    ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, f);
                    uint32_t tcnt = ((cf_u32_p_t)(uintptr_t)lvt[CF_LIB_VT_TRACK_COUNT / 4u])(lib);
                    for (uint32_t t = 0; t < tcnt; t++) {
                        uint8_t trk[96];
                        ((cf_void_ppi_t)CF_THUMB(CF_ADDR_LIB_GET_TRACK))(trk, lib, (int32_t)t);
                        uint64_t got_pid = ((cf_u64_cp_t)CF_THUMB(CF_ADDR_TRACK_GET_PID))(trk);
                        ((cf_void_p_t)CF_THUMB(CF_ADDR_TRACK_DTOR))(trk);
                        if (got_pid == want_pid) {
                            play_idx = (int32_t)t;
                            matched_album = (int)a;
                            break;
                        }
                    }
                }
            }
            if (play_idx >= 0) {
                uint32_t err12[3] = {0, 0, 0};
                ((cf_void_p_t)CF_THUMB(CF_ADDR_OUTERR_CTOR))(err12);
                ((cf_mp_playq_t)(uintptr_t)mvt[CF_MP_VT_PLAY_QUEUE / 4u])(mp, err12, play_idx, 0, 0, 3, lib);
                ((cf_void_pi_t)(uintptr_t)mvt[CF_MP_VT_POST_PLAY / 4u])(mp, 0);
                ((cf_mp_start_t)(uintptr_t)mvt[CF_MP_VT_START_PLAY / 4u])(mp, -1, 0, 0, 0, 1, 0);
                ok = 1;
            }
            ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
            for (uint32_t a = 0; a < live_acnt; a++)
                ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(flts + a * 3u);
            cf_mem_free(flts, flts_bytes);
        }
    } else if (have_chosen_flt && play_idx >= 0) {
        uint32_t err12[3] = {0, 0, 0};
        ((cf_void_p_t)CF_THUMB(CF_ADDR_OUTERR_CTOR))(err12);
        ((cf_mp_playq_t)(uintptr_t)mvt[CF_MP_VT_PLAY_QUEUE / 4u])(mp, err12, play_idx, 0, 0, 3, lib);
        ((cf_void_pi_t)(uintptr_t)mvt[CF_MP_VT_POST_PLAY / 4u])(mp, 0);
        ((cf_mp_start_t)(uintptr_t)mvt[CF_MP_VT_START_PLAY / 4u])(mp, -1, 0, 0, 0, 1, 0);
        ok = 1;
        ((cf_void_pp_t)(uintptr_t)lvt[CF_LIB_VT_SET_ALBUM / 4u])(lib, empty_flt);
        ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(chosen_flt);
    }

    ((cf_void_p_t)CF_THUMB(CF_ADDR_FILTER_DTOR))(empty_flt);
    ((cf_void_p_t)(uintptr_t)lvt[CF_LIB_VT_DTOR_DEL / 4u])(lib);

    if (ok) {
        s_dyn.play_count++;
        s_dyn.last_play_album = matched_album;
        s_dyn.last_play_row   = play_idx;
        s_dyn.last_play_pid   = want_pid;
        s_dyn.playing_cache_gen = 0u;
    }
    return ok;
#endif
}

static inline int cf_dyn_play_album_first(int album)
{
    if (!s_dyn.scanned || !s_dyn.cat || album < 0 || (uint32_t)album >= s_dyn.cat->album_count)
        return 0;
    return cf_dyn_play_pid(album, 0, s_dyn.cat->albums[album].sample_pid);
}

#ifndef CF_HOST_TEST
/* Native transport state: 0=playing, 1=paused, 2=stopped */
static int cf_dyn_get_transport_state(void)
{
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    if (!mp) return 2;
    uint32_t *mvt = *(uint32_t **)mp;
    if (((cf_int_p_t)(uintptr_t)mvt[CF_MP_VT_IS_PLAYING / 4u])(mp)) return 0;
    if (((cf_int_p_t)(uintptr_t)mvt[CF_MP_VT_IS_PAUSED  / 4u])(mp)) return 1;
    return 2;
}

static void cf_dyn_toggle_pause(void)
{
    void *mp = ((cf_get_void_t)CF_THUMB(CF_ADDR_MP_GET))();
    if (!mp) return;
    uint32_t *mvt = *(uint32_t **)mp;
    ((cf_void_p_t)(uintptr_t)mvt[CF_MP_VT_TOGGLE_PAUSE / 4u])(mp);
}
#endif /* !CF_HOST_TEST */

#endif /* GEMINI_CF_DYN_LIBRARY_H */
