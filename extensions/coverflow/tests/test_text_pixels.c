#include "text_pixels.h"
#include <assert.h>
#include <stdio.h>

static uint32_t line[CF_NTXT_BUF_W * CF_NTXT_SURFACE_H];
static _Alignas(16) uint16_t workspace[CF_NTXT_BUF_W * CF_NTXT_BUF_H * 2];

int main(void)
{
    const int w = CF_NTXT_BUF_W, h = CF_NTXT_SURFACE_H;
    const int tile_words = w * CF_NTXT_BUF_H;
    for (int i = 0; i < tile_words * 2; i++) workspace[i] = 0xcafe;
    cf_text_clear_tile(workspace, CF_NTXT_BUF_H);
    /* Place the only glyph at the bottom-right pixel of the system surface. */
    line[w * h - 1] = 0x001122ee;
    int width, height;
    cf_text_crop(line, w, h, w, CF_NTXT_LINE_H, h, 15, &width, &height);
    assert(width == w && height == 2 && line[w * 2 - 1] == 0xeeffffffu);
    /* Compose five separately cropped lines, including the last texture row. */
    for (int n = 0; n < 5; n++)
        cf_text_blit(line, workspace, 0, 26 + n * 25, width, height, CF_NTXT_BUF_H);
    for (int i = 0; i < tile_words; i++) {
        int row = i / w;
        int ink = i % w == w - 1 && row >= 27 && (row - 27) % 25 == 0;
        assert(workspace[i] == (ink ? 0xffff : 0));
    }
    for (int i = tile_words; i < tile_words * 2; i++) assert(workspace[i] == 0xcafe);
    cf_text_clear_tile(workspace, 64);
    assert(workspace[w * 128 - 1] == 0xffff);
    puts("PASS: bottom-edge glyph, five text lines and packed texture bounds");
    return 0;
}
