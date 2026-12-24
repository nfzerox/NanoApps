/* Music, artwork and text services specific to RetailOS 39A10023. */
#ifndef CF_NATIVE_API_H
#define CF_NATIVE_API_H
#include <stdint.h>
#define CF_THUMB(addr) ((uintptr_t)((addr) | 1u))
#define CF_ADDR_MP_GET          0x08414f40u /* TPodMediaPlayer* (void) */
#define CF_ADDR_LIB_FOR_MODE    0x0841966cu /* owned SMusicLibrary* (unsigned mode) */
#define CF_ADDR_LIB_GET_TRACK   0x08400310u /* void (void *out88, void *lib, int32_t idx) */
#define CF_ADDR_TRACK_GET_PID   0x0840131cu /* uint64_t (const void *trk88) */
#define CF_ADDR_TRACK_GET_TITLE 0x08400360u /* void (void *out_tstr8, const void *trk88) */
#define CF_ADDR_TRACK_GET_ALBUM 0x083f3a6au /* void (void *out_tstr8, const void *trk88) */
#define CF_ADDR_TRACK_GET_ART   0x083f393au /* void (void *out_tstr8, const void *trk88) */
#define CF_ADDR_TRACK_GET_DUR   0x083fcb6cu /* uint32_t (const void *trk88) — duration seconds */
#define CF_ADDR_TRACK_GET_NUM   0x084aff68u /* uint16_t (const void *trk88) — per-disc track_number (col #6) */
#define CF_ADDR_TRACK_GET_ARTID 0x083c3204u /* uint32_t (const void *trk88) — ArtworkDB artwork_cache_id (col #4) */
#define CF_ADDR_TRACK_CTOR      0x084109a8u /* void (void *trk88) */
#define CF_ADDR_TRACK_DTOR      0x0841b3f8u /* void (void *trk88) */
#define CF_ADDR_TSTRING_CSTR    0x0842d510u /* const char* (const void *tstr8) */
#define CF_ADDR_OUTERR_CTOR     0x0840971eu /* void (void *err12) */
#define CF_ADDR_FILTER_CTOR     0x0840c240u /* void (void *flt12) */
#define CF_ADDR_FILTER_DTOR     0x0842d96cu /* void (void *flt12_or_tstr8) */
#define CF_MP_OFF_DBCTX         0x108u      /* void *db_ctx */
#define CF_MP_VT_PLAY_QUEUE     0x070u      /* int (mp, err12*, idx, 0, shuffle, repeat, lib) */
#define CF_MP_VT_POST_PLAY      0x078u      /* void (mp, int 0) */
#define CF_MP_VT_START_PLAY     0x10cu      /* int (mp, int idx=-1, 0, 0, 0, int async=1, 0) */
#define CF_MP_VT_TOGGLE_PAUSE   0x120u      /* void (mp) — native TogglePlayPause (updates [mp+0x79] + HUD!) */
#define CF_MP_VT_GET_CUR_TRACK  0x1b4u      /* int (mp, void *out_trk88) */
#define CF_MP_VT_IS_PLAYING     0x1ecu      /* int (mp) — [mp+0x79] == 1 */
#define CF_MP_VT_IS_PAUSED      0x1f0u      /* int (mp) — [mp+0x79] == 2 */
#define CF_LIB_VT_DTOR_DEL      0x004u      /* void (lib) — deleting destructor */
#define CF_LIB_VT_CLEAR_PRIVATE   0x04cu      /* void (lib) */
#define CF_LIB_VT_MEDIA_MASK      0x074u      /* void (lib, allowed, excluded) */
#define CF_LIB_VT_SET_ALBUM     0x058u      /* void (lib, const void *flt12) */
#define CF_LIB_VT_TRACK_COUNT   0x12cu      /* uint32_t (lib) */
#define CF_LIB_VT_ALBUM_COUNT   0x134u      /* uint32_t (lib) */
#define CF_LIB_VT_GET_ALBUM     0x168u      /* void (void *out12, void *lib, int32_t idx) */
#define CF_ADDR_FOBJ_OPEN       0x084137a8u /* void (o, path, ro=1, vol=0, 0x1000, 1, cache) */
#define CF_ADDR_FOBJ_CLOSE      0x08423be0u /* void (o) */
#define CF_ADDR_FOBJ_READY      0x08417e18u /* int (o) */
#define CF_ADDR_FOBJ_SEEK       0x0841448au /* int (o, int64_t offset, int whence) */
#define CF_ADDR_FOBJ_READ       0x0841cddcu /* int (o, uint32_t n, void *buf, uint32_t *got) */
#define CF_ADDR_COLOR_CTOR      0x0842496cu /* void* (void *clr4, uint8_t r, g, b, a) */
#define CF_ADDR_GFX_SET_FG      0x0841c0dau /* void (void *gfx, const void *clr4) */
#define CF_ADDR_FONT_STYLE      0x0840de0cu /* void* (void *fs4, int bits: 0=reg, 1=bold, 2=italic) */
#define CF_ADDR_GET_FONT        0x084139c4u /* void* (int face_id=0, uint32_t fs_val, int px) */
#define CF_ADDR_GFX_SET_FONT    0x08418fe8u /* void (void *gfx, void *font) */
#define CF_ADDR_TTEXT_CTOR      0x0840b614u /* void* (void *txt, const int32_t wh[2], void *font, const char *utf8) */
#define CF_ADDR_TTEXT_MEASURE   0x083f9eccu /* void (int32_t out_wh[2], void *txt) */
#define CF_ADDR_GFX_MOVETO      0x083fad18u /* void (void *gfx, int32_t x, int32_t y) */
#define CF_ADDR_GFX_DRAWTEXT    0x083f82f4u /* void (void *gfx, void *txt) */
#define CF_ADDR_TTEXT_DTOR      0x083e3854u /* void (void *txt) */
#endif
