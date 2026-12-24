#!/usr/bin/env python3
"""Build the homebrew /Apps image for the relocatable LVGL surface model.

Each app lives in /Apps/<Display Name>.nanoapp/ with manifest.napp, app.hbapp and icon.bin.
The same folder is used for developer installs and independently shared ZIPs.
Each manifest is complete; no shared catalog is generated.

For every app that builds (apps/<name>/build/<name>.hbapp):
  - generate a 112x112 home icon (glossy 90x90 color disc + white FontAwesome
    glyph, OS-sampled palette) -> /tmp/hbapps/Apps/<Display Name>.nanoapp/icon.bin,
  - copy the relocatable blob -> /tmp/hbapps/Apps/<Display Name>.nanoapp/app.hbapp,
  - make a bundle (label + a SHARED custom screen; NO icon/code section — those
    are separate disk files) with compatibility metadata in manifest.napp.

Everything we install lives under /Apps — nothing of ours is written to
/iPod_Control.

Usage: build_apps.py [app1 app2 ...]   (default: every app with a built .hbapp)
"""
import sys, os, struct, subprocess, json, plistlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools" / "dependencies" / "ipodhax"))
from ipodhax.silverdb import pack_silverdb
from PIL import Image, ImageDraw, ImageFont, ImageChops, ImageFilter

# shared custom screen the resident injects into (all surface apps reuse it)
# Surface screen DB id, generated from tools/screens/ by build_screens() below.
# One screen shared by all surface apps; apps that
# should stay lit call hb_wake_lock(true) at entry (a runtime idle-timer reset —
# the OS dim-permission screen flag can't gate a homebrew-pushed controller).
HBSCREEN = 229474306        # HBCustom_Screen (0x0dad8002)
HBLAYOUT = 229474305        # HBCustom_Layout (0x0dad8001)
HBAP = 0x48426170     # 'HBap' label chain tag
HBSD = 0x48425344     # 'HBSD' screen chain tag

# Source metadata lives next to each app in apps/<name>/Info.plist and is compiled
# into its on-device manifest. Keys:
#   CFBundleIdentifier  stable bundle id (identity)
#   CFBundleName        home-screen label
#   CFBundleExecutable  executable name
#   HBAppKind           1 = X+ framebuffer surface (default; LVGL or raw
#                           direct-draw — same composited view), 2 = GL surface
#   HBIconGlyph         FontAwesome glyph name for the generated icon
#   HBIconColor         icon disc color, "#rrggbb"
# The GLYPH/PALETTE tables below are now only FALLBACKS for an app with no plist.
SCREEN = ROOT / "tools" / "hb_silverdb.bin"
SIZE = 112            # match the stock springboard icon size
FMT = 0x1888          # 32-bit pixel-format token used in icon filenames
ICON_BASE_ID = 229441873   # placeholder ids for pack_silverdb; the registrar
                           # extends the bitmap cache at a custom offset and
                           # reassigns the real ids (see register_bitmaps)

# Vibrant tile colors sampled from the stock iPod springboard icons:
# gold, purple, cyan, red, sky/azure blue,
# green, brown, steel — assigned round-robin so adjacent apps differ.
PALETTE = [
    (0xf2, 0xbc, 0x02), (0xc4, 0x68, 0xee), (0x38, 0xc8, 0xf5), (0xe6, 0x5d, 0x53),
    (0x0d, 0xa5, 0xf5), (0x33, 0xc0, 0x59), (0xa0, 0x54, 0x34), (0x69, 0x80, 0x9d),
    (0xe6, 0x99, 0x34), (0x29, 0x80, 0xb9), (0xc0, 0x39, 0x2b), (0x8e, 0x44, 0xad),
]

# Per-app FontAwesome (Free Solid 900) glyph. Names validated against the
# bundled icons.json; "_default" covers anything not listed.
FA_DIR = ROOT / "tools" / "dependencies" / "fontawesome"
FA_OTF = str(FA_DIR / "otfs" / "Font Awesome 7 Free-Solid-900.otf")
FA_META = json.load(open(FA_DIR / "metadata" / "icons.json"))
GLYPH = {
    "benchmark": "gauge-high", "books": "book", "bowling": "bowling-ball",
    "breakout": "cubes-stacked", "calculator": "calculator", "calculator2": "calculator",
    "calendar": "calendar-days", "chess": "chess-knight", "clock": "clock",
    "connect4": "circle", "contacts": "address-book", "converter": "right-left",
    "countdown_days": "hourglass-half", "counter": "hashtag", "crosswords": "table-cells",
    "dictionary": "book-open", "file_browser": "folder-open", "freecell": "diamond",
    "g2048": "table-cells", "gba": "gamepad", "golf": "golf-ball-tee",
    "heads_up": "lightbulb", "holdem": "coins", "keypad_encoder": "keyboard",
    "lawn": "seedling", "lv_surface": "display", "mahjong": "border-all",
    "match3": "gem", "minesweeper": "bomb", "music_remote": "music",
    "notes": "note-sticky", "paint": "paintbrush", "passwords": "key",
    "periodic_table": "atom", "pinball": "circle-dot", "pong": "table-tennis-paddle-ball",
    "quiz": "circle-question", "reminders": "list-check", "rhythm": "drum",
    "screenshot": "camera", "settings": "gear", "showcase": "wand-magic-sparkles", "simon_says": "clone",
    "skateboard": "bolt", "slicer": "scissors", "slide_clicker": "arrow-pointer",
    "snake": "worm", "solitaire": "clover", "spirit_level": "ruler-horizontal",
    "streamdeck": "table-cells-large", "sudoku": "border-all", "tetris": "shapes",
    "tictactoe": "hashtag", "tilt_ball": "circle", "toolbox": "toolbox",
    "tower": "layer-group", "wallet": "wallet", "wav_player": "play",
    "widgets": "shapes", "wiki": "book-open-reader", "wordle": "font", "zuma": "circle-dot",
    "_default": "shapes",
}

# disc geometry within the 112x112 tile (top-left origin): 88x88 disc at (12, 6)
CIRC_X0, CIRC_Y0, CIRC_W, CIRC_H = 12, 6, 88, 88
CIRC_X1, CIRC_Y1 = CIRC_X0 + CIRC_W, CIRC_Y0 + CIRC_H


def app_path(name):
    for tree in ('apps', 'harnesses', 'ports'):
        folder = ROOT / tree / name
        if (folder / 'Info.plist').is_file():
            return folder
    raise ValueError(f'no packaged app target: {name}')


def nice(name):
    return name.replace("_", " ").title()[:23]

def hex_rgb(s, fallback):
    """'#rrggbb' -> (r,g,b); fallback tuple on anything malformed."""
    try:
        s = s.lstrip("#")
        return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16))
    except Exception:
        return fallback

def load_meta(app, i):
    """Per-app metadata from apps/<app>/Info.plist, with table fallbacks for any
    app that hasn't got one yet (keeps unmigrated apps building)."""
    fb_color = PALETTE[i % len(PALETTE)]
    meta = {
        "bundle_id": f"org.nanoapps.{app}",
        "label":     LABELS_FALLBACK.get(app, nice(app)),
        "kind":      1,
        "glyph":     GLYPH.get(app, GLYPH["_default"]),
        "color":     fb_color,
        "minimum_resident": 0,
    }
    p = app_path(app) / "Info.plist"
    if p.exists():
        d = plistlib.loads(p.read_bytes())
        meta["bundle_id"] = d.get("CFBundleIdentifier", meta["bundle_id"])
        meta["label"]     = d.get("CFBundleName", meta["label"])[:23]
        meta["kind"]      = int(d.get("HBAppKind", meta["kind"]))
        meta["minimum_resident"] = int(d.get("HBMinimumResidentVersion", 0))
        meta["glyph"]     = d.get("HBIconGlyph", meta["glyph"])
        meta["color"]     = hex_rgb(d.get("HBIconColor", ""), fb_color)
    return meta

LABELS_FALLBACK = {"agl": "AGL"}

# sbid: the springboard item identity the OS persists home-screen position by, and
# the resident's tap router matches. Name-based ("hb.<folder>") — stable per app
# (folder names don't change), unique, and never a bare number. No registry file.
def sbid_for(app_dir):
    return "hb." + app_dir

def _glyph_mask(fa_name, px):
    """Render a FontAwesome glyph as a tight alpha (L) mask at `px`."""
    name = fa_name if fa_name in FA_META else GLYPH["_default"]
    cp = chr(int(FA_META[name]["unicode"], 16))
    font = ImageFont.truetype(FA_OTF, px)
    big = Image.new("L", (px * 3, px * 3), 0)
    d = ImageDraw.Draw(big)
    bb = d.textbbox((0, 0), cp, font=font)
    d.text((-bb[0], -bb[1]), cp, font=font, fill=255)
    return big.crop((0, 0, max(1, bb[2] - bb[0]), max(1, bb[3] - bb[1])))

def _over(img, rgb, alpha):
    """Composite a flat colour through an L mask."""
    layer = Image.new("RGBA", img.size, rgb + (0,)); layer.putalpha(alpha)
    return Image.alpha_composite(img, layer)

def _inner_shadow(shape, hole, sigma, opacity):
    """Inner shadow: what the blurred hole leaves uncovered inside the shape."""
    a = ImageChops.invert(hole.filter(ImageFilter.GaussianBlur(sigma)))
    return ImageChops.multiply(shape, a).point(lambda v: int(v * opacity + 0.5))

def make_png(fa_name, rgb, path, art=None):
    """Springboard icon bubble, modelled on the stock ones: a flat colour disc on a hard
    1px shadow, with a glow rising from the bottom, a faint light edge, a bright line
    inside the top edge and a gloss that fades down to a curved lower edge. Everything
    is derived from the one colour, so it works on any HBIconColor. Rendered 4x
    supersampled; all numbers below are in 112x112 tile pixels."""
    SS = 4
    S  = SIZE * SS
    x0, y0, x1, y1 = CIRC_X0, CIRC_Y0, CIRC_X1, CIRC_Y1
    cx = CIRC_X0 + CIRC_W / 2.0
    BLACK, WHITE = (0, 0, 0), (255, 255, 255)

    def ellipse(l, t, r, b):
        m = Image.new("L", (S, S), 0)
        ImageDraw.Draw(m).ellipse([l * SS, t * SS, r * SS - 1, b * SS - 1], fill=255)
        return m

    def soft(mask, sigma, opacity):
        return mask.filter(ImageFilter.GaussianBlur(sigma * SS)).point(lambda v: int(v * opacity + 0.5))

    def radial(cy, rx, ry, stops):
        """Elliptical gradient around (cx, cy) as an L mask; stops are (distance, value)."""
        def at(v):
            t = v * 2 ** 0.5 / 255    # Pillow's reaches 255 at the corners, not the sides
            for (p, a), (q, b) in zip(stops, stops[1:]):
                if t <= q:
                    return int((a + (b - a) * (t - p) / (q - p)) * 255 + 0.5)
            return int(stops[-1][1] * 255 + 0.5)
        rx, ry = int(rx * SS), int(ry * SS)
        m = Image.new("L", (S, S), at(255))
        m.paste(Image.radial_gradient("L").point(at).resize((2 * rx, 2 * ry), Image.BICUBIC),
                (int(cx * SS) - rx, int(cy * SS) - ry))
        return m

    # soft drop shadow, the hard one that reads as the disc's lower edge, the colour
    disc = ellipse(x0, y0, x1, y1)
    img  = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    img  = _over(img, BLACK, soft(ellipse(cx - 43, 12.5, cx + 43, 98.5), 6, 0.30))
    img  = _over(img, BLACK, soft(ellipse(x0, y0 + 1, x1, y1 + 1), 0, 0.30))
    img  = _over(img, rgb, disc)

    # glow: a white to black gradient around the bottom of the disc, in Overlay blend at 60%.
    # Overlay is linear in the gradient's grey, so mix what black and white would give.
    glow = Image.composite(Image.new("RGB", (S, S), tuple(min(255, 2 * c) for c in rgb)),
                           Image.new("RGB", (S, S), tuple(max(0, 2 * c - 255) for c in rgb)),
                           radial(y1, 76, 88, [(0, 1.0), (0.5, 0.655), (1, 0.0)])).convert("RGBA")
    glow.putalpha(soft(disc, 0, 0.60))
    img  = Image.alpha_composite(img, glow)

    # a barely there white veil, and a faint light edge, strongest along the bottom
    img  = _over(img, WHITE, soft(disc, 0, 0.02))
    img  = _over(img, WHITE, _inner_shadow(
        disc, ellipse(x0 + 0.5, y0, x1 - 0.5, y1 - 1), 0.25 * SS, 0.06))

    # white glyph, under the gloss, with a tight soft shadow
    if art is None:
        gm = _glyph_mask(fa_name, int(CIRC_W * SS * 0.50))
        ga = Image.new("L", (S, S), 0)
        ga.paste(gm, (x0 * SS + (CIRC_W * SS - gm.size[0]) // 2,
                      y0 * SS + (CIRC_H * SS - gm.size[1]) // 2))
        img = _over(img, BLACK, soft(ga, 0.5, 0.72))
        img = _over(img, WHITE, ga)

    # the lens the gloss sits in, inset from the disc except at the bottom: a bright line
    # inside its top edge and a wider, fainter one, with the rim around it a touch darker
    l, t, r, b = x0 + 0.75, y0 + 0.75, x1 - 0.75, y1
    lens = ellipse(l, t, r, b)
    img  = _over(img, BLACK, soft(ImageChops.subtract(disc, lens), 0, 0.06))
    img  = _over(img, WHITE, _inner_shadow(lens, ellipse(l, t + 8, r, b + 8), 5 * SS, 0.15))
    img  = _over(img, WHITE, _inner_shadow(lens, ellipse(l, t + 1.5, r, b + 1.5), 0.75 * SS, 0.36))

    # gloss: a white fade whose lower edge is two curves meeting at the middle, 46px down,
    # and which casts a faint shadow on the colour below it
    def curve(a, b, c, d, n=48):
        for k in range(n + 1):
            t = k / n; u = 1 - t
            yield tuple((u*u*u*a[i] + 3*u*u*t*b[i] + 3*u*t*t*c[i] + t*t*t*d[i] + (x0 - 0.25, y0 + 0.5)[i]) * SS
                        for i in (0, 1))
    edge = [*curve((88.5, 38), (86.667, 40.667), (78.5, 46), (44, 46)),
            *curve((44, 46), (9.5, 46), (0, 39), (0, 39))]
    area = Image.new("L", (S, S), 0)
    ImageDraw.Draw(area).polygon([(S, 0)] + edge + [(0, edge[-1][1]), (0, 0)], fill=255)
    img  = _over(img, BLACK, ImageChops.multiply(
        soft(area, 12, 0.08), ImageChops.subtract(lens, area)))
    fade = radial(y0, 155, 46.5, [(0, 0.80), (0.14, 0.52), (0.22, 0.44), (0.32, 0.36),
                                  (0.739, 0.20), (1, 0.05)])
    img = _over(img, WHITE, ImageChops.multiply(fade, ImageChops.multiply(area, lens)))

    # Logo art (apps/<name>/icon_art.png, RGBA): fitted inside the disc in place of a
    # glyph, over the gloss so the logo keeps its own colours.
    if art is not None:
        dw, dh = CIRC_W * SS, CIRC_H * SS
        aw, ah = art.size
        sc = min(dw * 0.94 / aw, dh * 0.74 / ah)
        a2 = art.resize((max(1, int(aw * sc)), max(1, int(ah * sc))), Image.LANCZOS)
        layer = Image.new("RGBA", (S, S), (0, 0, 0, 0))
        layer.paste(a2, (x0 * SS + (dw - a2.size[0]) // 2, y0 * SS + (dh - a2.size[1]) // 2 + SS), a2)
        layer.putalpha(ImageChops.multiply(layer.getchannel("A"), disc))
        img = Image.alpha_composite(img, layer)

    img.resize((SIZE, SIZE), Image.BOX).save(path)   # BOX: LANCZOS rings at the rim

def build_screens():
    """Generate the homebrew surface screen DB (tools/hb_silverdb.bin) from the
    source screens (tools/screens/*.yaml) using the silverutil resource
    compiler. Two screens share one layout (229474305):
      229474306  "dim"    — idle flag set (default apps may auto-dim)
      229474320  "no-dim" — idle flag clear (panel stays lit; video/slideshow)
    An app picks one via the screen id it pushes (see NODIM_APPS)."""
    su = ROOT / "tools" / "dependencies" / "silverutil" / "target" / "release" / "silverutil"
    if not su.is_file() or not os.access(su, os.X_OK):
        print("==> building silverutil")
        # --locked: honor the committed Cargo.lock, which is resolved MSRV-aware
        # (rust-version = 1.85) so deps like `image` don't float up to a release
        # that needs a newer rustc than the build machine has.
        subprocess.run(["cargo", "build", "--release", "--locked"],
                       cwd=str(su.parents[2]), check=True, stdout=subprocess.DEVNULL)
    subprocess.run([str(su), "create", str(ROOT / "tools" / "screens"),
                    str(ROOT / "tools" / "hb_silverdb.bin")], check=True)


def main(apps, out=None):
    # Regenerate the surface screen DB from the source screens (tools/screens/)
    # so the dim/no-dim screens always match the committed source.
    if (ROOT / "tools" / "screens").is_dir():
        build_screens()
    # Build each distributable folder from scratch; the temporary .app metadata
    # and combined staging index are build inputs, not public bundle contents.
    import shutil as _sh, tempfile
    out = Path(out) if out is not None else Path("/tmp/hbapps")
    _sh.rmtree(out, ignore_errors=True)
    appsd  = out / "Apps"            # == device /Apps
    appsd.mkdir(parents=True, exist_ok=True)
    # Throwaway scratch: the intermediate .app bundles + icon SilverDB that mkapp.py
    # (bundle->pack) and pack_silverdb hand off through files. Auto-deleted at the
    # end — nothing here ships, and it shouldn't linger to confuse the /Apps tree.
    scratch = Path(tempfile.mkdtemp(prefix="hbapps_build_"))
    icons_src = scratch / "icons_src"
    icons_src.mkdir(parents=True, exist_ok=True)

    # discover apps with a built relocatable blob (.hbapp)
    if not apps:
        apps = sorted(d.name for d in (ROOT / "apps").iterdir()
                      if (d / "build" / f"{d.name}.hbapp").exists())
    # keep only real surface apps (exclude the resident etc.)
    apps = [a for a in apps if (app_path(a) / "build" / f"{a}.hbapp").exists()
            and a != "silver_resident"]

    # per-app metadata (Info.plist next to each app, table fallback otherwise)
    metas = [load_meta(a, i) for i, a in enumerate(apps)]

    # Keep staging and icon generation deterministic; the resident discovers
    # app folders independently and sorts their names at runtime.
    order = sorted(range(len(apps)), key=lambda i: metas[i]["label"].lower())
    apps  = [apps[i]  for i in order]
    metas = [metas[i] for i in order]

    # 1. icons. An app may ship its own apps/<name>/icon.png (used verbatim,
    # resized to the springboard tile); otherwise we generate a glossy disc from
    # the Info.plist glyph + color.
    for i, a in enumerate(apps):
        dst = icons_src / f"{ICON_BASE_ID + i}_{FMT:04x}.png"
        custom = app_path(a) / "icon.png"
        if not custom.exists():
            custom = app_path(a) / "build/icon.png"
        art = app_path(a) / "icon_art.png"
        if art.exists():
            make_png(None, metas[i]["color"], dst, art=Image.open(art).convert("RGBA"))
        elif custom.exists():
            Image.open(custom).convert("RGBA").resize((SIZE, SIZE), Image.LANCZOS).save(dst)
        else:
            make_png(metas[i]["glyph"], metas[i]["color"], dst)
    icondb = scratch / "icons.bin"
    with open(icondb, "wb") as f: pack_silverdb(f, icons_src)
    data = open(icondb, "rb").read()
    ds = struct.unpack_from("<I", data, 4)[0]
    cnt = struct.unpack_from("<I", data, 16)[0]
    icon_blobs = []
    for k in range(cnt):
        off = struct.unpack_from("<I", data, 28 + k * 12 + 4)[0]
        ln = struct.unpack_from("<I", data, 28 + k * 12 + 8)[0]
        icon_blobs.append(data[ds + off:ds + off + ln])

    # Icons are read lazily from their app folders, keeping resident heap bounded.
    from package_app import manifest_for, validate_folder
    folder_names = [validate_folder(m['label'] + '.nanoapp') for m in metas]
    if len({n.casefold() for n in folder_names}) != len(folder_names):
        raise ValueError('app folder names collide on FAT; choose distinct CFBundleName values')
    if len({m['bundle_id'] for m in metas}) != len(metas) or len(set(apps)) != len(apps):
        raise ValueError('duplicate app identity')
    for i in range(len(apps)):
        folder = appsd / folder_names[i]
        folder.mkdir()
        (folder / 'icon.bin').write_bytes(icon_blobs[i])

    # 2. bundles (label + screen ref only) + per-app executable.
    #
    # Contract enforced by the resident (silver_resident.c):
    #   - label-id / app-id MUST be >= OUR_ID_BASE (0x0dad8000) or getres_hook
    #     passes the id through to the master DB and the springboard resolves it
    #     to a STOCK string. Independent IDs stay in [0x10000000, 0x20000000).
    #   - sbid is "hb.<folder>" (sbid_for) — a stable,
    #     unique, NON-numeric springboard identity. The OS persists home-screen
    #     reorder keyed by sbid, so a name-based sbid keeps an app's position across
    #     other apps being added/removed. The tap router matches it by STRING.
    #   - stable SBID remains inside metadata; folder names use the display label.
    # Independent authors need no shared registry or collision-probe order.
    # The resident rejects any collision before registering the app.
    import hashlib
    app_ids = {m['bundle_id']: 0x10000000 | (int.from_bytes(
        hashlib.sha256(m['bundle_id'].encode()).digest()[:4], 'little') & 0x0fffffff)
        for m in metas}
    mapping = []
    for i, a in enumerate(apps):
        app_id = app_ids[metas[i]["bundle_id"]]
        sbid = sbid_for(a)
        label = metas[i]["label"]
        key = sbid
        # The resident copies sbid/name into 24-byte launch-record fields (cap 23).
        # Fail loudly here rather than silently truncate (which would break tap
        # routing). label is already capped at 23 by load_meta.
        if len(sbid) > 23:
            sys.exit(f"sbid '{sbid}' > 23 chars — shorten the apps/{a} folder name")
        appf = scratch / f"{a}.app"
        subprocess.run(["python3", str(ROOT / "tools" / "mkapp.py"), "bundle",
            str(appf), "--id", hex(app_id), "--kind", str(metas[i]["kind"]),
            "--sbid", sbid, "--name", key,
            "--label-id", hex(app_id), "--label-tag", hex(HBAP), "--label-text", label,
            "--screen-id", str(HBSCREEN), "--layout-id", str(HBLAYOUT),
            "--screen-tag", hex(HBSD), "--screen", str(SCREEN)],
            check=True, stdout=subprocess.DEVNULL)
            # NOTE: no --icon — icons are served lazily from each app folder.
        # Publish the manifest after its executable and icon have been staged.
        binsrc = app_path(a) / "build" / f"{a}.hbapp"
        (appsd / folder_names[i] / 'app.hbapp').write_bytes(binsrc.read_bytes())
        (appsd / folder_names[i] / 'manifest.napp').write_bytes(manifest_for(
            appf.read_bytes(), binsrc.read_bytes(), icon_blobs[i], metas[i]['minimum_resident']))
        mapping.append(f"{label}({sbid})")

    print(f"staged {len(apps)} app folders -> {appsd}")
    print("  " + "  ".join(mapping))
    # NOTE: per-app data lives in the repo's top-level data/<Name>/ (PascalCase,
    # matching each app's /Data/<Name> path) and is copied to the device on
    # demand by `nano deploy --data` (skip-existing, so user edits survive) — never
    # wiped by a normal app deploy (see nano's _install_disk).
    _sh.rmtree(scratch, ignore_errors=True)   # drop build scratch; only Apps/ ships

if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('apps', nargs='*')
    args = parser.parse_args()
    main(args.apps)
