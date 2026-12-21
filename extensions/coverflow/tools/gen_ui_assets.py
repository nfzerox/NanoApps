#!/usr/bin/env python3
"""
Generate 100% clean-room original UI assets into assets/ui_assets.h (~40 KB total):
- panel_pixels[64*64] (RGB565: steel-blue header + radial dark graphite tracklist backdrop)
- transport_pixels[32*64*4] (RGBA: original dark-glass Play + Pause circular pills)
- info_icon_pixels[32*32*4] (RGBA: original dark-glass italic serif 'i' circular pill)
- placeholder_cover_pixels[128*128] (RGB565: original obsidian sheen + double eighth-note cover)

ZERO Apple copyrighted assets, ZERO external asset dependencies, ZERO songs/covers/fonts!
"""
import argparse
import hashlib
import math
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

def to_rgb565(r, g, b):
    r = max(0, min(255, int(round(r))))
    g = max(0, min(255, int(round(g))))
    b = max(0, min(255, int(round(b))))
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def make_panel_64():
    """Clean-room procedural 64x64 RGB565 tracklist panel texture:
    rows 0..12 = metallic steel-blue header gradient, rows 13..63 = dark radial graphite."""
    out = []
    im = Image.new("RGB", (64, 64))
    px = im.load()
    for y in range(64):
        for x in range(64):
            if y < 13:
                t = y / 12.0
                # Soft top specular sheen fading into steel blue
                sheen = math.exp(-((t - 0.12) / 0.28) ** 2) * 28.0
                r = 82.0 + (1.0 - t) * 44.0 + sheen * 0.9
                g = 112.0 + (1.0 - t) * 48.0 + sheen * 0.95
                b = 152.0 + (1.0 - t) * 46.0 + sheen
                if y == 0:
                    r, g, b = min(255, r + 28), min(255, g + 28), min(255, b + 28)
                elif y == 12:
                    r, g, b = r * 0.72, g * 0.75, b * 0.80
            else:
                nx = (x - 31.5) / 32.0
                ny = (y - 13.0) / 50.0
                d = math.sqrt(nx * nx * 0.55 + ny * ny * 1.15)
                v = max(12.0, 56.0 - d * 42.0)
                r, g, b = v * 0.97, v * 0.99, v * 1.05
            ri = max(0, min(255, int(round(r))))
            gi = max(0, min(255, int(round(g))))
            bi = max(0, min(255, int(round(b))))
            px[x, y] = (ri, gi, bi)
            out.append(to_rgb565(ri, gi, bi))
    return out, im


def make_glass_pill(ss=256):
    """Original dark translucent circular glass pill (true smooth alpha, 8x supersampled)."""
    im = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    px = im.load()
    cx = cy = (ss - 1) * 0.5
    rad = ss * 0.455
    for y in range(ss):
        dy = y - cy
        for x in range(ss):
            dx = x - cx
            dist = math.hypot(dx, dy)
            cov = max(0.0, min(1.0, (rad - dist) / 2.2 + 0.5))
            if cov <= 0.0:
                continue
            # Subtle vertical dark-glass tone + delicate inner rim highlight
            ny = (y - (cy - rad)) / (2.0 * rad)
            base = 66.0 - ny * 26.0
            rim = max(0.0, 1.0 - abs(dist - (rad - 3.5)) / 4.2) * (1.0 - ny * 0.55)
            v = min(255.0, base + rim * 48.0)
            a = int(round((118.0 + rim * 26.0) * cov))
            vi = int(round(v))
            px[x, y] = (vi, int(round(v * 1.01)), int(round(min(255.0, v * 1.04))), a)
    return im


def make_play_icon_32():
    ss = 256
    im = make_glass_pill(ss)
    glyph = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    d = ImageDraw.Draw(glyph)
    # Optically centered play triangle (+5% right shift for visual balance inside circle)
    pts = [(94, 72), (186, 128), (94, 184)]
    d.polygon(pts, fill=(255, 255, 255, 255))
    # Slightly soften vertices via small discs at corners
    for x, y in pts:
        d.ellipse([x - 4, y - 4, x + 4, y + 4], fill=(255, 255, 255, 255))
    im = Image.alpha_composite(im, glyph)
    out_im = im.resize((32, 32), Image.Resampling.LANCZOS)
    return [c for p in out_im.get_flattened_data() for c in p], im, out_im


def make_pause_icon_32():
    ss = 256
    im = make_glass_pill(ss)
    glyph = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    d = ImageDraw.Draw(glyph)
    d.rounded_rectangle([84, 76, 114, 180], radius=5, fill=(255, 255, 255, 255))
    d.rounded_rectangle([142, 76, 172, 180], radius=5, fill=(255, 255, 255, 255))
    im = Image.alpha_composite(im, glyph)
    out_im = im.resize((32, 32), Image.Resampling.LANCZOS)
    return [c for p in out_im.get_flattened_data() for c in p], im, out_im


def make_info_icon_32():
    """Clean-room crisp italic serif 'i' inside matching dark-glass pill."""
    ss = 256
    im = make_glass_pill(ss)
    glyph = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    d = ImageDraw.Draw(glyph)
    # Bold italic serif 'i' designed specifically to stay razor-sharp at 32x32:
    # 1. Round-oval tilted dot at top-right
    d.ellipse([126, 56, 160, 88], fill=(255, 255, 255, 255))
    # 2. Gently slanted main stem (leaning ~10 deg right)
    stem = [(116, 108), (147, 108), (132, 188), (101, 188)]
    d.polygon(stem, fill=(255, 255, 255, 255))
    # 3. Classic top-left serif flag
    d.polygon([(94, 108), (146, 108), (144, 124), (91, 122)], fill=(255, 255, 255, 255))
    d.ellipse([88, 108, 102, 122], fill=(255, 255, 255, 255))
    # 4. Balanced bottom serif foot
    d.polygon([(84, 176), (156, 176), (153, 194), (81, 194)], fill=(255, 255, 255, 255))
    d.ellipse([78, 176, 92, 194], fill=(255, 255, 255, 255))
    d.ellipse([146, 176, 160, 194], fill=(255, 255, 255, 255))
    im = Image.alpha_composite(im, glyph)
    out_im = im.resize((32, 32), Image.Resampling.LANCZOS)
    return [c for p in out_im.get_flattened_data() for c in p], im, out_im


def make_placeholder_cover(out_size=128):
    """Original obsidian-sheen album placeholder with crisp beamed double eighth-note."""
    ss = 512
    # 1. Background: deep obsidian with soft top-center spotlight + subtle bezel
    bg = Image.new("RGB", (ss, ss), (0, 0, 0))
    px = bg.load()
    for y in range(ss):
        ny = y / float(ss - 1)
        for x in range(ss):
            nx = (x - (ss - 1) * 0.5) / float(ss * 0.5)
            d = math.hypot(nx * 0.92, (ny - 0.14) * 1.18)
            glow = max(0.0, 1.0 - d * 0.95)
            glow = glow * glow * 0.75 + max(0.0, 1.0 - d) * 0.25
            base = 8.0 + glow * 54.0
            # Subtle cool-slate tint
            r = base * 0.96
            g = base * 1.00
            b = base * 1.08
            # Hairline inner dark frame
            if x < 4 or x >= ss - 4 or y < 4 or y >= ss - 4:
                r *= 0.55; g *= 0.55; b *= 0.55
            px[x, y] = (int(r), int(g), int(b))

    # 2. Vector beamed double eighth-note mask (with tilted elliptical noteheads!)
    note_mask = Image.new("L", (ss, ss), 0)
    md = ImageDraw.Draw(note_mask)

    # Beam bar (top, rising slightly left-to-right)
    md.polygon([(192, 134), (354, 108), (354, 152), (192, 178)], fill=255)
    # Left & right stems
    md.rectangle([192, 140, 218, 344], fill=255)
    md.rectangle([328, 114, 354, 316], fill=255)

    # Tilted elliptical noteheads (drawn via clean analytical rotation!)
    mpx = note_mask.load()
    for (ncx, ncy) in [(177.0, 350.0), (313.0, 322.0)]:
        ca, sa = math.cos(-0.42), math.sin(-0.42)
        rx, ry = 46.0, 33.0
        for y in range(int(ncy - 52), int(ncy + 52)):
            for x in range(int(ncx - 58), int(ncx + 58)):
                dx, dy = x - ncx, y - ncy
                ux = dx * ca - dy * sa
                uy = dx * sa + dy * ca
                v = (ux / rx) ** 2 + (uy / ry) ** 2
                if v <= 1.0:
                    mpx[x, y] = 255
                elif v < 1.07:
                    alpha = int((1.07 - v) / 0.07 * 255)
                    if alpha > mpx[x, y]:
                        mpx[x, y] = alpha

    # 3. Soft drop shadow underneath note
    shadow = note_mask.filter(ImageFilter.GaussianBlur(radius=9))
    bg_rgba = bg.convert("RGBA")
    shad_layer = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    shad_layer.paste((0, 0, 0, 135), (0, 10), shadow)
    bg_rgba = Image.alpha_composite(bg_rgba, shad_layer)

    # 4. Metallic cool silver-blue vertical gradient fill for the note
    fill_im = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    fpx = fill_im.load()
    for y in range(ss):
        t = max(0.0, min(1.0, (y - 108.0) / 285.0))
        r = int(146 - t * 44)
        g = int(158 - t * 46)
        b = int(178 - t * 46)
        for x in range(ss):
            a = mpx[x, y]
            if a:
                fpx[x, y] = (r, g, b, a)
    comp = Image.alpha_composite(bg_rgba, fill_im).convert("RGB")
    out_im = comp.resize((out_size, out_size), Image.Resampling.LANCZOS)
    out_565 = [to_rgb565(r, g, b) for (r, g, b) in out_im.get_flattened_data()]
    return out_565, comp, out_im


def main():
    parser = argparse.ArgumentParser(description="Draw Cover Flow UI assets and verify the generated header.")
    parser.add_argument("output", type=Path, nargs="?", default=Path("build/ui_assets.h"))
    args = parser.parse_args()
    out_header = args.output
    preview_dir = out_header.parent / "previews"
    out_header.parent.mkdir(parents=True, exist_ok=True)
    preview_dir.mkdir(parents=True, exist_ok=True)

    panel_565, panel_im = make_panel_64()
    play_rgba, play_hi, play_32 = make_play_icon_32()
    pause_rgba, pause_hi, pause_32 = make_pause_icon_32()
    transport_rgba = play_rgba + pause_rgba
    info_rgba, info_hi, info_32 = make_info_icon_32()
    placeholder_size = 128
    placeholder_565, ph_hi, ph_128 = make_placeholder_cover(placeholder_size)

    # Save clean-room PNG previews + contact sheet
    ph_hi.save(preview_dir / "1_placeholder_512.png")
    play_hi.save(preview_dir / "2a_play_256.png")
    pause_hi.save(preview_dir / "2b_pause_256.png")
    info_hi.save(preview_dir / "3_info_256.png")
    panel_im.save(preview_dir / "4_panel_64.png")

    sheet = Image.new("RGB", (920, 320), (18, 20, 24))
    sd = ImageDraw.Draw(sheet)
    items = [
        (ph_128,   20,  "1. Placeholder (128x128)"),
        (play_32,  200, "2a. Play (32x32 actual)"),
        (pause_32, 380, "2b. Pause (32x32 actual)"),
        (info_32,  560, "3. Info i (32x32 actual)"),
        (panel_im, 740, "4. Panel (64x64 actual)"),
    ]
    for im, x, label in items:
        y, box_sz = 30, 160
        sd.rectangle([x - 2, y - 2, x + box_sz + 1, y + box_sz + 1], outline=(85, 92, 108), width=1)
        for cy in range(0, box_sz, 12):
            for cx in range(0, box_sz, 12):
                c = (36, 40, 46) if ((cx // 12 + cy // 12) % 2 == 0) else (24, 27, 32)
                sd.rectangle([x + cx, y + cy, min(x + cx + 11, x + box_sz - 1), min(y + cy + 11, y + box_sz - 1)], fill=c)
        scaled = im.resize((box_sz, box_sz), Image.Resampling.NEAREST if im.size[0] <= 64 else Image.Resampling.LANCZOS)
        if scaled.mode == "RGBA":
            sheet.paste(scaled, (x, y), scaled)
        else:
            sheet.paste(scaled, (x, y))
        sd.text((x, y + box_sz + 8), label, fill=(220, 226, 238))
    sheet.save(preview_dir / "0_CLEANROOM_PREVIEW.png")

    with open(out_header, "w") as f:
        f.write("/* 100% clean-room original procedural UI chrome for Dynamic Cover Flow (zero Apple assets). */\n")
        f.write("#ifndef GEMINI_CF_UI_ASSETS_H\n#define GEMINI_CF_UI_ASSETS_H\n#include <stdint.h>\n\n")
        f.write(f"enum {{ CF_PLACEHOLDER_SIZE = {placeholder_size} }};\n\n")

        f.write("static const uint16_t panel_pixels[64*64] __attribute__((aligned(16))) = {\n")
        for i in range(0, len(panel_565), 16):
            f.write(",".join(f"0x{v:04x}" for v in panel_565[i:i + 16]) + ",\n")
        f.write("};\n\n")

        f.write("static const uint8_t transport_pixels[32*64*4] __attribute__((aligned(16))) = {\n")
        for i in range(0, len(transport_rgba), 24):
            f.write(",".join(hex(v) for v in transport_rgba[i:i + 24]) + ",\n")
        f.write("};\n\n")

        f.write("static const uint8_t info_icon_pixels[32*32*4] __attribute__((aligned(16))) = {\n")
        for i in range(0, len(info_rgba), 24):
            f.write(",".join(hex(v) for v in info_rgba[i:i + 24]) + ",\n")
        f.write("};\n\n")

        f.write("static const uint16_t placeholder_cover_pixels[CF_PLACEHOLDER_SIZE*CF_PLACEHOLDER_SIZE] __attribute__((aligned(16))) = {\n")
        for i in range(0, len(placeholder_565), 16):
            f.write(",".join(f"0x{v:04x}" for v in placeholder_565[i:i + 16]) + ",\n")
        f.write("};\n\n#endif /* GEMINI_CF_UI_ASSETS_H */\n")

    if hashlib.sha256(out_header.read_bytes()).hexdigest() != "4760ebca7cf850ec5bd358a493903ca05642596c9611865583996fee82e89a4b":
        raise SystemExit("Generated UI assets differ from the reference")
    print(f"Verified {out_header} ({out_header.stat().st_size} bytes). Previews in {preview_dir}")


if __name__ == "__main__":
    main()
