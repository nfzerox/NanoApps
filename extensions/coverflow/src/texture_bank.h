#ifndef CF_TEXTURE_BANK_H
#define CF_TEXTURE_BANK_H

#include "gl.h"

/* Cover textures and text atlases owned by the current page context. */
enum {
    CF_COVER_CACHE_SLOTS = 9,
    CF_POPUP_BLK_ROWS   = 3,
    CF_POPUP_BLK_SLOTS  = 4,    /* 4 LRU blocks = 12 consecutive cached rows (128 KB VRAM) */
    CF_STRIP_NUM_X       = 0,
    CF_STRIP_TITLE_X     = 40,
    CF_STRIP_TIME_X      = 204,
};

typedef struct {
    GLuint   tex;
    int      album;      /* -1 = empty */
    int      has_art;    /* 1 = loaded RGB565 in tex, 0 = use placeholder */
    uint32_t last_use;
    float    u_max;
    float    v_max;
} cf_cover_slot_t;

typedef struct {
    GLuint   tex;
    int      album;      /* -1 = empty */
    uint32_t last_use;
    int      w;
    int      h;
    int      art_w;
    int      art_h;
    uint8_t  trunc;
} cf_caption_slot_t;

typedef struct {
    uint64_t pid; /* Track whose title was rasterized into this strip. */
    uint8_t num_w, num_h;
    uint8_t title_w, title_h;
    uint8_t time_w, time_h;
    uint8_t title_trunc;
} cf_popup_row_meta_t;

typedef struct {
    GLuint              tex;       /* 256x64 RGBA4444 (32 KB, 4:1 POT) */
    int16_t             block_idx; /* -1 = empty, else row / 3 */
    uint32_t            last_use;
    cf_popup_row_meta_t rows[CF_POPUP_BLK_ROWS];
} cf_popup_blk_slot_t;

typedef struct {
    void    *ctx;
    int      ready;
    uint32_t dyn_gen;              /* matches s_dyn.generation; auto-invalidates on USB sync! */
    GLuint   placeholder_tex;
    GLuint   panel_texture;
    GLuint   transport_texture;
    GLuint   info_texture;

    /* 9-slot sliding LRU 256x256 POT RGB565 HD cover cache */
    uint32_t        cover_clock;
    cf_cover_slot_t covers[CF_COVER_CACHE_SLOTS];

    /* 9-slot sliding LRU 256x64 POT RGBA4444 native-font caption cache */
    uint32_t          caption_clock;
    cf_caption_slot_t captions[CF_COVER_CACHE_SLOTS];

    /* Per-block virtualized 4x3-row LRU popup cache (all 256x64 RGBA4444, 32 KB/block!) */
    GLuint              popup_hdr_tex;
    int                 popup_album;
    int                 popup_header_ready;
    uint32_t            popup_clock;
    uint16_t            pop_artist_w, pop_artist_h;
    uint16_t            pop_title_w,  pop_title_h;
    uint8_t             pop_title_trunc;
    cf_popup_blk_slot_t pop_blocks[CF_POPUP_BLK_SLOTS];

    /* Dynamic native-font multi-line long-press callout texture (256x128 RGBA4444) */
    GLuint full_tex;
    int    full_w;
    int    full_h;
} cf_gl_bank_t;

#endif
