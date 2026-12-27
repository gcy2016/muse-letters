#!/usr/bin/env python3
"""Generate compact LVGL v8 indexed-8bit sprites for lulu from front.png and expressions/*.png.

Produces:
  main/ui/assets/lulu_sprites.h
  main/ui/assets/lulu_sprites.c
And a visual preview collage (optional arg --preview <path>).
"""
import argparse
import os
from pathlib import Path
from collections import deque
from PIL import Image, ImageDraw, ImageFilter, ImageEnhance

DAY_BG = (243, 248, 255)    # #F3F8FF soft blue-white
NIGHT_BG = (20, 28, 43)     # #141C2B deep slate blue
BASE_W, BASE_H = 180, 180

TAIL_X, TAIL_Y, TAIL_W, TAIL_H = 128, 76, 46, 68

def remove_white_bg_flood(im_rgba: Image.Image) -> Image.Image:
    """Flood-fill background removal from borders so white cat fur stays opaque."""
    im = im_rgba.copy()
    w, h = im.size
    px = im.load()
    visited = bytearray(w * h)
    q = deque()

    def is_bg_pixel(r, g, b):
        # Pure/near-white studio background with low saturation
        mn = min(r, g, b)
        mx = max(r, g, b)
        return mn >= 232 and (mx - mn) <= 18

    for x in range(w):
        q.append((x, 0))
        q.append((x, h - 1))
    for y in range(h):
        q.append((0, y))
        q.append((w - 1, y))

    bg_mask = bytearray(w * h)
    while q:
        x, y = q.popleft()
        if x < 0 or x >= w or y < 0 or y >= h:
            continue
        idx = y * w + x
        if visited[idx]:
            continue
        visited[idx] = 1
        r, g, b, a = px[x, y]
        if is_bg_pixel(r, g, b):
            bg_mask[idx] = 1
            q.append((x - 1, y))
            q.append((x + 1, y))
            q.append((x, y - 1))
            q.append((x, y + 1))

    # Build alpha mask and softly feather 1px edge to prevent harsh halo
    alpha = Image.new("L", (w, h), 255)
    apx = alpha.load()
    for y in range(h):
        row = y * w
        for x in range(w):
            if bg_mask[row + x]:
                apx[x, y] = 0
    alpha = alpha.filter(ImageFilter.GaussianBlur(radius=1.2))
    # Tighten pure interior back to 255 and pure background back to 0
    apx = alpha.load()
    for y in range(h):
        row = y * w
        for x in range(w):
            if bg_mask[row + x]:
                # Keep soft anti-aliased fringe only right at boundary
                v = apx[x, y]
                apx[x, y] = 0 if v < 40 else min(160, v)
            else:
                v = apx[x, y]
                if v > 210:
                    apx[x, y] = 255

    # Carefully clean only very faint white border shadows OUTSIDE the paws
    # (only pixels already marked bg_mask adjacent to bottom floor).
    # Do NOT touch opaque interior white paw fur!
    for y in range(int(h * 0.92), h):
        row = y * w
        for x in range(w):
            if bg_mask[row + x]:
                apx[x, y] = 0

    im.putalpha(alpha)
    return im


def make_base_cutout(front_path: str) -> Image.Image:
    raw = Image.open(front_path).convert("RGBA")
    crop = raw.crop((150, 50, 1450, 1550))
    scale = 176.0 / max(crop.size)
    nw, nh = int(round(crop.size[0] * scale)), int(round(crop.size[1] * scale))
    small = crop.resize((nw, nh), Image.Resampling.LANCZOS)
    cutout = remove_white_bg_flood(small)
    canvas = Image.new("RGBA", (BASE_W, BASE_H), (0, 0, 0, 0))
    ox, oy = (BASE_W - nw) // 2, BASE_H - nh - 2
    canvas.paste(cutout, (ox, oy), cutout)
    return canvas


def composite_on(rgba: Image.Image, bg_rgb) -> Image.Image:
    bg = Image.new("RGBA", rgba.size, bg_rgb + (255,))
    bg.alpha_composite(rgba)
    return bg.convert("RGB")


def dim_for_night(rgba: Image.Image) -> Image.Image:
    rgb = ImageEnhance.Brightness(rgba.convert("RGB")).enhance(0.76)
    out = rgb.convert("RGBA")
    out.putalpha(rgba.getchannel("A"))
    return out


# Each atlas entry gives the nose anchor and the source pixels per output pixel.
# This registration keeps the tabby markings and body still during transitions.
PORTRAITS = {
    "smile": (291, 234, 3.55), "listen": (913, 238, 3.55),
    "shy": (287, 881, 3.55), "surprise": (913, 857, 3.55),
}
FACES = {
    "think": (217, 260, 4.25), "speak": (633, 251, 4.45),
    "music": (1050, 258, 4.3), "sleep": (214, 683, 4.25),
    "confused": (633, 677, 4.25), "sad": (1050, 680, 4.25),
    "wink": (217, 1103, 4.25), "half": (632, 1108, 4.25),
    "tongue": (1050, 1103, 4.25),
}
FACE_X, FACE_Y = 39, 23
FACE_BOX = (FACE_X, FACE_Y, 121, 91)
RESERVE = {"wink", "tongue"}


def face_frames(front, base):
    """Pack registered artwork into one whole-face tile per expression."""
    original = base.crop(FACE_BOX)
    tiles = {"idle": original}
    mask = Image.new("L", original.size, 0)
    ImageDraw.Draw(mask).polygon([(12, 4), (70, 4), (78, 25), (76, 44),
                                  (55, 63), (27, 63), (6, 44), (4, 25)], fill=255)
    mask = mask.filter(ImageFilter.GaussianBlur(2.4))
    for filename, poses in (("portraits.png", PORTRAITS), ("faces.png", FACES)):
        atlas = Image.open(front.parent / "expressions" / filename).convert("RGB")
        for name, (x, y, scale) in poses.items():
            box = (x - 41*scale, y - 42*scale, x + 41*scale, y + 26*scale)
            tile = atlas.resize(original.size, Image.Resampling.LANCZOS, box=box)
            tiles[name] = Image.composite(tile, original, mask)
    # Keep the same eyes across the three speech frames, and the same
    # muzzle across the three blink frames. All pixels come from artwork.
    muzzle = Image.new("L", original.size, 0)
    ImageDraw.Draw(muzzle).rectangle((21, 46, 61, 67), fill=255)
    muzzle = muzzle.filter(ImageFilter.GaussianBlur(1.5))
    for name in ("listen", "speak"):
        tiles[name] = Image.composite(tiles[name], original, muzzle)
    for name in ("half", "sleep"):
        tiles[name] = Image.composite(original, tiles[name], muzzle)
    return tiles


def make_tail_patch(cutout_rgba: Image.Image, bg_rgb, angle_deg: float) -> Image.Image:
    crop = cutout_rgba.crop((TAIL_X, TAIL_Y, TAIL_X + TAIL_W, TAIL_Y + TAIL_H))
    rotated = crop.rotate(angle_deg, resample=Image.Resampling.BICUBIC, center=(2, TAIL_H - 12))
    # Keep the body still where the base of the tail meets the flank.
    mask = Image.new("L", crop.size, 0)
    ImageDraw.Draw(mask).rectangle((12, 0, TAIL_W, TAIL_H), fill=255)
    return Image.composite(composite_on(rotated, bg_rgb), composite_on(crop, bg_rgb),
                           mask.filter(ImageFilter.GaussianBlur(1.5)))


def image_to_indexed8_bytes(img_rgb: Image.Image) -> bytes:
    """Convert RGB PIL Image to LVGL v8 LV_IMG_CF_INDEXED_8BIT payload:
    256 x 4-byte BGRA palette (alpha=0xFF) followed by w*h 1-byte indices."""
    pal_img = img_rgb.convert("RGB").quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG)
    raw_pal = pal_img.getpalette() or []
    # Pad palette to 256 RGB triplets
    while len(raw_pal) < 256 * 3:
        raw_pal.extend([0, 0, 0])
    out = bytearray()
    for i in range(256):
        r = raw_pal[i * 3]
        g = raw_pal[i * 3 + 1]
        b = raw_pal[i * 3 + 2]
        out.extend([b, g, r, 0xFF])  # LVGL v8 lv_color32_t layout on little-endian: B, G, R, A
    out.extend(pal_img.tobytes())
    return bytes(out)


def fmt_c_array(name: str, img_rgb: Image.Image) -> tuple[str, int]:
    w, h = img_rgb.size
    data = image_to_indexed8_bytes(img_rgb)
    lines = [f"static const LV_ATTRIBUTE_MEM_ALIGN LV_ATTRIBUTE_LARGE_CONST uint8_t {name}_map[] = {{"]
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    lines.append(f"const lv_img_dsc_t {name} = {{")
    lines.append("    .header.cf = LV_IMG_CF_INDEXED_8BIT,")
    lines.append("    .header.always_zero = 0,")
    lines.append("    .header.reserved = 0,")
    lines.append(f"    .header.w = {w},")
    lines.append(f"    .header.h = {h},")
    lines.append(f"    .data_size = {len(data)},")
    lines.append(f"    .data = {name}_map,")
    lines.append("};")
    return "\n".join(lines), len(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--preview", default="")
    args = ap.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    day_cutout = make_base_cutout(args.src)
    night_cutout = dim_for_night(day_cutout)

    day_base = composite_on(day_cutout, DAY_BG)
    night_base = composite_on(night_cutout, NIGHT_BG)
    tiles = face_frames(Path(args.src), day_base)
    sprites = [("img_lulu_base", day_base), ("img_lulu_night_base", night_base)]
    # Reuse the complete original face for idle by hiding the tile.
    for name, tile in tiles.items():
        if name != "idle" and name not in RESERVE:
            sprites.append(("img_lulu_face_" + name, tile))

    for st, ang in [("left", -9.0), ("right", 9.0)]:
        for theme, cut, bg in [("day", day_cutout, DAY_BG), ("night", night_cutout, NIGHT_BG)]:
            tail = make_tail_patch(cut, bg, ang)
            sprites.append((f"img_lulu_tail_{st}_{theme}", tail))

    h_lines = [
        "// Generated by tools/gen_lulu_assets.py. Do not edit.",
        "#pragma once",
        '#include "lvgl.h"',
        f"#define LULU_BASE_W {BASE_W}",
        f"#define LULU_BASE_H {BASE_H}",
        f"#define LULU_FACE_X {FACE_X}",
        f"#define LULU_FACE_Y {FACE_Y}",
        f"#define LULU_TAIL_X {TAIL_X}",
        f"#define LULU_TAIL_Y {TAIL_Y}",
    ]
    for name, _ in sprites:
        h_lines.append(f"LV_IMG_DECLARE({name});")
    h_lines.append("")

    with open(os.path.join(args.out_dir, "lulu_sprites.h"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(h_lines))

    c_parts = [
        "// Auto-generated by tools/gen_lulu_assets.py from assets/lulu-avatar/front.png.",
        "// Format: LVGL v8 LV_IMG_CF_INDEXED_8BIT (256-color palette + 1B indices).",
        '#include "lulu_sprites.h"',
        "",
        "#ifndef LV_ATTRIBUTE_MEM_ALIGN",
        "#define LV_ATTRIBUTE_MEM_ALIGN",
        "#endif",
        "#ifndef LV_ATTRIBUTE_LARGE_CONST",
        "#define LV_ATTRIBUTE_LARGE_CONST",
        "#endif",
        "",
    ]
    total_bytes = 0
    for name, img in sprites:
        code, sz = fmt_c_array(name, img)
        total_bytes += sz
        c_parts.append(code)
        c_parts.append("")

    with open(os.path.join(args.out_dir, "lulu_sprites.c"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(c_parts))

    print(f"Generated {len(sprites)} sprites, total {total_bytes:,} bytes ({total_bytes / 1024:.1f} KB)")

    if args.preview:
        path = Path(args.preview)
        path.parent.mkdir(parents=True, exist_ok=True)
        sheet = Image.new("RGB", (4*196, 4*206), "#f3f8ff")
        labels = ImageDraw.Draw(sheet)
        order = ["idle", "smile", "shy", "listen", "think", "speak", "music",
                 "sleep", "confused", "sad", "surprise", "half", "wink", "tongue"]
        for i, name in enumerate(order):
            cat = day_base.copy()
            cat.paste(tiles[name], (FACE_X, FACE_Y))
            if name in RESERVE:
                cat.save(path.with_name(f"{name}.png"))
            x, y = 8 + i % 4 * 196, i // 4 * 206
            sheet.paste(cat, (x, y))
            label = name + (" (reserve)" if name in RESERVE else "")
            labels.text((x+90, y+190), label, fill="#273955", anchor="mm")
        sheet.save(path)


if __name__ == "__main__":
    main()
