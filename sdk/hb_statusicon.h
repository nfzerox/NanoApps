/*
 * hb_statusicon.h — add icons to the OS status bar (the strip with the clock,
 * Bluetooth and battery), drawn in the same style as the stock icons.
 *
 * The resident paints your icon on every status bar (Home, Settings, ...), places
 * it next to the stock icons (right after Bluetooth on the left of the Home bar,
 * left of the Bluetooth icon on the right of other bars), and renders the colours
 * and shadow the way that bar renders its own glyphs. You only provide the shape:
 *
 *     const hb_statusicon_api_t *sb = hb_statusicon();
 *     if (sb) {
 *         int id = sb->add(mask, 16, 12);   // 8-bit coverage, 0 = empty, 255 = solid
 *         sb->set_visible(id, 1);
 *     }
 *
 * Rules:
 *   - Call from the UI task (the same rule as the resident's other UI helpers).
 *   - Masks are w x h bytes, w <= HB_STATUSICON_MAX_W, h <= HB_STATUSICON_MAX_H.
 *     Stock icons are about 10-15 px wide and 11-19 px tall; keep the stroke about
 *     1.5 px wide so it sits with them.
 *   - Up to HB_STATUSICON_MAX icons exist at once, system wide. Icons are laid out
 *     in the order they were added, nearest the stock icons first.
 *   - Icons belong to the boot, not to your app: remove() yours when you exit.
 */
#ifndef HB_STATUSICON_H
#define HB_STATUSICON_H

#include <stdint.h>

#define HB_STATUSICON_API_MAGIC    0x4349534bu   /* 'KSIC' */
#define HB_STATUSICON_API_VERSION  1u
#define HB_STATUSICON_MAX          4
#define HB_STATUSICON_MAX_W        24
#define HB_STATUSICON_MAX_H        20

typedef struct {
    uint32_t magic;                 /* HB_STATUSICON_API_MAGIC */
    uint32_t version;               /* HB_STATUSICON_API_VERSION */
    uint32_t size;                  /* sizeof(hb_statusicon_api_t) */
    /* Add an icon (hidden). Returns its id (>= 0) or a negative error. */
    int (*add)(const uint8_t *mask, int w, int h);
    /* Show or hide an icon; the bars repaint at once. Returns 0 or a negative error. */
    int (*set_visible)(int id, int visible);
    /* Remove an icon and free its slot. */
    int (*remove)(int id);
} hb_statusicon_api_t;

/* The resident's slot in hb_shared (check magic first: older residents end before it). */
#define HB_STATUSICON_SLOT_MAGIC   0x4349535bu   /* '[SIC' */
typedef struct {
    uint32_t magic;
    const hb_statusicon_api_t *(*get)(void);
} hb_statusicon_slot_t;

/* NULL when the resident is too old or the API is unavailable. */
const hb_statusicon_api_t *hb_statusicon(void);

#endif
