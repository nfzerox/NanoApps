#ifndef CF_ALBUM_CARD_H
#define CF_ALBUM_CARD_H

#include <stdint.h>

typedef enum { CF_CARD_SOLID, CF_CARD_COVER, CF_CARD_PANEL } CFCardImage;

typedef struct {
    CFCardImage image;
    float x, y, width, height;
    float u0, v0, u1, v1;
    uint32_t rgba;
} CFCardQuad;

/* Apply translation, rotation around Y, scale, then translation by -pivot.
 * Draw quads in array order. On the back face, draw text and rows last. */
typedef struct {
    float x, y, angle, scale_x, scale_y, pivot_x, pivot_y;
    int back, count;
    CFCardQuad quads[4];
} CFCardFrame;

/* progress runs from 0 (cover) to 1 (track list). cover_u and cover_v
 * delimit the actual artwork inside its padded texture. */
void cf_album_card(float progress, float cover_u, float cover_v, CFCardFrame *out);

/* Place a glyph strip from the 256 by 64 text atlas. align is 0 for left,
 * 1 for centre and 2 for right. The caller supplies a valid atlas region.
 * Returns zero when the strip has no visible pixels. */
typedef struct {
    float x, y, width, height;
    float u0, v0, u1, v1;
} CFCardStrip;

int cf_card_strip(int atlas_x, int atlas_y, int width, int height, float x, float y,
                  int align, float clip_top, float clip_bottom, CFCardStrip *out);

#endif
