#include "album_card.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    CFCardFrame frame;
    cf_album_card(0.f, .9375f, .875f, &frame);
    assert(!frame.back && frame.count == 1 && frame.angle == 0.f);
    assert(frame.y == 20 && frame.pivot_x == 216 && frame.pivot_y == 123);
    assert(frame.quads[0].image == CF_CARD_COVER);
    assert(frame.quads[0].width * frame.scale_x == 146);
    assert(-frame.quads[0].height * frame.scale_y == 146);
    assert(frame.quads[0].u1 == .9375f && frame.quads[0].v1 == .875f);
    cf_album_card(.5f, 1, 1, &frame);
    assert(frame.back && frame.angle == -90.f);
    cf_album_card(1.f, .9375f, .875f, &frame);
    assert(frame.back && frame.count == 4 && frame.angle == 0.f && frame.y == -3);
    assert(frame.scale_x == 1.f && frame.scale_y == -1.f);
    assert(frame.quads[0].rgba == 0xe8e8e8ffu);
    assert(frame.quads[1].v1 == 12.5f / 64 && frame.quads[2].v0 == 13.5f / 64);
    const CFCardQuad *cover = &frame.quads[3];
    assert(cover->image == CF_CARD_COVER && cover->x == 312 && cover->y == 17);
    assert(cover->width == 43 && cover->height == 43);
    assert(cover->u1 == .9375f && cover->v1 == .875f);

    CFCardStrip strip;
    assert(cf_card_strip(40, 20, 50, 15, 100, 57, 0, 60, 230, &strip));
    assert(strip.x == 100 && strip.y == 60 && strip.height == 12);
    assert(strip.v0 == 23.f / 64 && strip.v1 == 35.f / 64);
    assert(cf_card_strip(204, 0, 24, 14, 348, 225, 2, 60, 230, &strip));
    assert(strip.x == 324 && strip.height == 5 && strip.v1 == 5.f / 64);
    assert(!cf_card_strip(40, 20, 50, 15, 100, 45, 0, 60, 230, &strip));
    assert(!cf_card_strip(40, 20, 0, 15, 100, 60, 0, 60, 230, &strip));
    puts("PASS: album flip, square cover, cropped artwork and clipped track labels");
}
