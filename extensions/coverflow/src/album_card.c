#include "album_card.h"
#include "flow_core.h"
#include "popup.h"

void cf_album_card(float progress, float cover_u, float cover_v, CFCardFrame *out)
{
    const float width = CFP_RIGHT - CFP_LEFT;
    const float height = CFP_BOTTOM - CFP_TOP;
    const float p = progress * progress * (3.f - 2.f * progress);
    const float center = (CFP_LEFT + CFP_RIGHT) * .5f;
    const float middle = (CFP_TOP + CFP_BOTTOM) * .5f;

    out->x = center - CF_WIDTH * .5f;
    out->y = CF_HEIGHT * .5f - (100.f + (middle - 100.f) * p);
    out->angle = 180.f * (p < .5f ? p : p - 1.f);
    out->scale_x = 1.f + (146.f / width - 1.f) * (1.f - p);
    out->scale_y = -(1.f + (146.f / height - 1.f) * (1.f - p));
    out->pivot_x = center;
    out->pivot_y = middle;
    out->back = p >= .5f;

    if (!out->back) {
        out->quads[0] = (CFCardQuad){CF_CARD_COVER, CFP_LEFT, CFP_TOP, width, height,
                                     0, 0, cover_u, cover_v, 0xffffffffu};
        out->count = 1;
        return;
    }

    const float header = CFP_BODY_TOP - CFP_TOP - 1.f;
    out->quads[0] = (CFCardQuad){CF_CARD_SOLID, CFP_LEFT, CFP_TOP, width, height,
                                 0, 0, 0, 0, 0xe8e8e8ffu};
    out->quads[1] = (CFCardQuad){CF_CARD_PANEL, CFP_LEFT + 1, CFP_TOP + 1, width - 2, header,
                                 0, 0, 1, 12.5f / 64, 0xffffffffu};
    out->quads[2] = (CFCardQuad){CF_CARD_PANEL, CFP_LEFT + 1, CFP_BODY_TOP,
                                 width - 2, CFP_BOTTOM - CFP_BODY_TOP - 1,
                                 0, 13.5f / 64, 1, 1, 0xffffffffu};
    out->quads[3] = (CFCardQuad){CF_CARD_COVER, CFP_RIGHT - 1 - header, CFP_TOP + 1,
                                 header, header, 0, 0, cover_u, cover_v, 0xffffffffu};
    out->count = 4;
}

int cf_card_strip(int atlas_x, int atlas_y, int width, int height, float x, float y,
                  int align, float clip_top, float clip_bottom, CFCardStrip *out)
{
    if (width <= 0 || height <= 0) return 0;
    const float top = y < clip_top ? clip_top : y;
    const float end = y + height > clip_bottom ? clip_bottom : y + height;
    if (end <= top) return 0;
    *out = (CFCardStrip){
        x - width * align * .5f, top, (float)width, end - top,
        (float)atlas_x / 256, ((float)atlas_y + top - y) / 64,
        (float)(atlas_x + width) / 256, ((float)atlas_y + end - y) / 64
    };
    return 1;
}
