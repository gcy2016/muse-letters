#!/usr/bin/env python3
"""Generate compact LVGL v8 indexed-8bit sprites for lulu from front.png.

Produces:
  main/ui/assets/lulu_sprites.h
  main/ui/assets/lulu_sprites.c
And a visual preview collage (optional arg --preview <path>).
"""
import argparse
import os
from collections import deque
from PIL import Image, ImageDraw, ImageFilter, ImageEnhance

DAY_BG = (243, 248, 255)    # #F3F8FF soft blue-white
NIGHT_BG = (20, 28, 43)     # #141C2B deep slate blue
SLEEP_BG = (20, 28, 43)
BASE_W, BASE_H = 180, 180

# Exact slice coordinates inside the 180x180 base canvas (verified via lulu_grid.png)
EYE_X, EYE_Y, EYE_W, EYE_H = 48, 40, 68, 28
MOUTH_X, MOUTH_Y, MOUTH_W, MOUTH_H = 64, 66, 36, 16
TAIL_X, TAIL_Y, TAIL_W, TAIL_H = 128, 76, 46, 68
CHEEK_X, CHEEK_Y, CHEEK_W, CHEEK_H = 42, 60, 80, 18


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
    rgb = ImageEnhance.Color(rgb).enhance(0.85)
    out = rgb.convert("RGBA")
    out.putalpha(rgba.getchannel("A"))
    return out


def _inpaint_eye_region(rgb_img: Image.Image, ex1: int, ey1: int, ex2: int, ey2: int, top_frac: float = 1.0):
    """Seamlessly blend fur across an eye box using bilinear edge interpolation
    + slight Gaussian feather so lids look like real soft fur, never flat ovals."""
    w, h = rgb_img.size
    px = rgb_img.load()
    ey_end = int(ey1 + (ey2 - ey1) * top_frac)
    overlay = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    opx = overlay.load()
    cx = (ex1 + ex2) * 0.5
    cy = (ey1 + ey2) * 0.5
    rx = (ex2 - ex1) * 0.5 + 1.5
    ry = (ey2 - ey1) * 0.5 + 1.5

    # Horizontal linear interpolation from exact fur pixels outside left/right edges
    for y in range(max(0, ey1 - 1), min(h, ey_end + 1)):
        lx = max(0, ex1 - 2)
        rx_s = min(w - 1, ex2 + 2)
        lc = px[lx, y]
        rc = px[rx_s, y]
        tc = px[int(cx), max(0, ey1 - 2)]
        bc = px[int(cx), min(h - 1, ey2 + 2)]
        span = max(1, ex2 - ex1)
        for x in range(max(0, ex1 - 1), min(w, ex2 + 2)):
            # Soft ellipse alpha
            nx = (x - cx) / rx
            ny = (y - cy) / ry
            dist2 = nx * nx + ny * ny
            if dist2 > 1.15:
                continue
            t = max(0.0, min(1.0, (x - ex1) / float(span)))
            vt = max(0.0, min(1.0, (y - ey1) / float(max(1, ey2 - ey1))))
            # Blend horizontal fur interpolation (75%) + vertical tone (25%)
            hr = lc[0] * (1.0 - t) + rc[0] * t
            hg = lc[1] * (1.0 - t) + rc[1] * t
            hb = lc[2] * (1.0 - t) + rc[2] * t
            vr = tc[0] * (1.0 - vt) + bc[0] * vt
            vg = tc[1] * (1.0 - vt) + bc[1] * vt
            vb = tc[2] * (1.0 - vt) + bc[2] * vt
            r = int(hr * 0.78 + vr * 0.22)
            g = int(hg * 0.78 + vg * 0.22)
            b = int(hb * 0.78 + vb * 0.22)
            if top_frac < 0.99 and y >= ey_end - 2:
                a = int(max(0, min(255, (ey_end - y + 1) * 105)))
            else:
                a = 255 if dist2 <= 0.85 else int(max(0, min(255, (1.15 - dist2) / 0.30 * 255)))
            opx[x, y] = (r, g, b, a)

    overlay = overlay.filter(ImageFilter.GaussianBlur(radius=0.9))
    base_rgba = rgb_img.convert("RGBA")
    base_rgba.alpha_composite(overlay)
    return base_rgba.convert("RGB")


def make_sleep_pose(night_cutout: Image.Image) -> Image.Image:
    """Create a cozy curled-up sleeping lulu preserving original fur colors."""
    body = night_cutout.crop((14, 10, 166, 158))
    squashed = body.resize((156, 106), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (BASE_W, BASE_H), (0, 0, 0, 0))
    canvas.paste(squashed, (12, 62), squashed)

    comp = composite_on(canvas, SLEEP_BG)

    def map_pt(x, y):
        nx = 12 + (x - 14) * (156.0 / 152.0)
        ny = 62 + (y - 10) * (106.0 / 148.0)
        return int(round(nx)), int(round(ny))

    lx1, ly1 = map_pt(50, 41)
    lx2, ly2 = map_pt(79, 66)
    rx1, ry1 = map_pt(85, 41)
    rx2, ry2 = map_pt(114, 66)
    comp = _inpaint_eye_region(comp, lx1, ly1, lx2, ly2, 1.0)
    comp = _inpaint_eye_region(comp, rx1, ry1, rx2, ry2, 1.0)

    dr = ImageDraw.Draw(comp)
    dr.arc([lx1 + 4, ly1 + 3, lx2 - 4, ly2 - 3], start=15, end=165, fill=(42, 34, 32), width=2)
    dr.arc([rx1 + 4, ry1 + 3, rx2 - 4, ry2 - 3], start=15, end=165, fill=(42, 34, 32), width=2)
    return comp


def paint_eye_patch(base_rgb: Image.Image, state: str, night: bool = False) -> Image.Image:
    """Create a 68x28 eye patch seamlessly blended with surrounding cat fur."""
    patch = base_rgb.crop((EYE_X, EYE_Y, EYE_X + EYE_W, EYE_Y + EYE_H)).copy()
    if state == "open":
        return patch

    line_col = (44, 34, 30) if not night else (30, 24, 22)
    blush_col = (244, 152, 166)

    # Exact eye bounds inside the 68x28 patch: left (4..29, 2..25), right (38..63, 2..25)
    def cover_both(frac=1.0):
        nonlocal patch
        patch = _inpaint_eye_region(patch, 4, 2, 29, 25, frac)
        patch = _inpaint_eye_region(patch, 38, 2, 63, 25, frac)

    if state == "half":
        cover_both(0.50)
        dr = ImageDraw.Draw(patch)
        dr.arc([5, 8, 28, 18], start=190, end=350, fill=line_col, width=2)
        dr.arc([39, 8, 62, 18], start=190, end=350, fill=line_col, width=2)
    elif state == "blink":
        cover_both(1.0)
        dr = ImageDraw.Draw(patch)
        dr.arc([7, 10, 26, 20], start=15, end=165, fill=line_col, width=2)
        dr.arc([41, 10, 60, 20], start=15, end=165, fill=line_col, width=2)
    elif state == "smile":
        cover_both(1.0)
        dr = ImageDraw.Draw(patch)
        dr.arc([7, 9, 26, 22], start=200, end=340, fill=line_col, width=3)
        dr.arc([41, 9, 60, 22], start=200, end=340, fill=line_col, width=3)
    elif state == "enjoy":
        cover_both(1.0)
        dr = ImageDraw.Draw(patch)
        dr.arc([7, 9, 26, 21], start=15, end=165, fill=line_col, width=2)
        dr.arc([41, 9, 60, 21], start=15, end=165, fill=line_col, width=2)
        blush = Image.new("RGBA", patch.size, (0, 0, 0, 0))
        bd = ImageDraw.Draw(blush)
        bd.ellipse([2, 19, 13, 26], fill=blush_col + (155,))
        bd.ellipse([54, 19, 65, 26], fill=blush_col + (155,))
        blush = blush.filter(ImageFilter.GaussianBlur(radius=1.0))
        p_rgba = patch.convert("RGBA")
        p_rgba.alpha_composite(blush)
        patch = p_rgba.convert("RGB")
    elif state == "lookup":
        for ex1, ex2 in [(5, 29), (38, 62)]:
            eye = patch.crop((ex1, 4, ex2, 25))
            patch.paste(eye, (ex1, 1))
        dr = ImageDraw.Draw(patch)
        dr.ellipse([20, 5, 24, 9], fill=(255, 255, 255))
        dr.ellipse([53, 5, 57, 9], fill=(255, 255, 255))
    elif state == "confused":
        patch = _inpaint_eye_region(patch, 4, 2, 29, 25, 0.36)
        dr = ImageDraw.Draw(patch)
        dr.line([(6, 5), (27, 8)], fill=line_col, width=2)
        dr.line([(40, 6), (61, 3)], fill=line_col, width=2)
    elif state == "sad":
        patch = _inpaint_eye_region(patch, 4, 2, 29, 25, 0.32)
        patch = _inpaint_eye_region(patch, 38, 2, 63, 25, 0.32)
        dr = ImageDraw.Draw(patch)
        dr.line([(6, 10), (26, 4)], fill=line_col, width=2)
        dr.line([(41, 4), (61, 10)], fill=line_col, width=2)
    elif state == "surprise":
        dr = ImageDraw.Draw(patch)
        dr.ellipse([18, 6, 23, 11], fill=(255, 255, 255))
        dr.ellipse([11, 16, 14, 19], fill=(255, 255, 255))
        dr.ellipse([51, 6, 56, 11], fill=(255, 255, 255))
        dr.ellipse([44, 16, 47, 19], fill=(255, 255, 255))

    return patch


def paint_mouth_patch(base_rgb: Image.Image, state: str, night: bool = False) -> Image.Image:
    patch = base_rgb.crop((MOUTH_X, MOUTH_Y, MOUTH_X + MOUTH_W, MOUTH_Y + MOUTH_H)).copy()
    if state == "smile":
        return patch
    dr = ImageDraw.Draw(patch)
    # Softly cover original smile line with nearby white cheek fur
    fur = patch.getpixel((MOUTH_W // 2, 2))
    cheek = Image.new("RGBA", (MOUTH_W, MOUTH_H), (0, 0, 0, 0))
    cd = ImageDraw.Draw(cheek)
    cd.ellipse([6, 0, MOUTH_W - 6, 12], fill=fur + (255,))
    cheek = cheek.filter(ImageFilter.GaussianBlur(radius=1.0))
    p_rgba = patch.convert("RGBA")
    p_rgba.alpha_composite(cheek)
    patch.paste(p_rgba.convert("RGB"))
    dr = ImageDraw.Draw(patch)
    outline = (92, 66, 68) if not night else (70, 50, 52)
    inner = (224, 118, 128) if not night else (180, 92, 100)
    if state == "open_s":
        dr.ellipse([13, 3, 23, 10], fill=inner, outline=outline, width=1)
    elif state == "open_m":
        dr.ellipse([11, 2, 25, 13], fill=inner, outline=outline, width=1)
        dr.ellipse([14, 8, 22, 12], fill=(246, 162, 170))
    elif state == "o":
        dr.ellipse([13, 3, 23, 12], fill=inner, outline=outline, width=1)
    elif state == "flat":
        dr.arc([12, 6, 24, 14], start=195, end=345, fill=outline, width=2)
    return patch


def make_tail_patch(cutout_rgba: Image.Image, bg_rgb, angle_deg: float) -> Image.Image:
    # Crop just the tail region from cutout RGBA, rotate gently around bottom-left pivot
    tail_full = Image.new("RGBA", cutout_rgba.size, (0, 0, 0, 0))
    t_crop = cutout_rgba.crop((TAIL_X, TAIL_Y, TAIL_X + TAIL_W, TAIL_Y + TAIL_H))
    # Clear body edge pixels on very left (x < 6) before rotating so body doesn't tilt
    px = t_crop.load()
    # Copy body base background first
    base_bg = composite_on(cutout_rgba, bg_rgb)
    # Create clean bg area where tail sits by masking tail out on the right side
    clean_patch = Image.new("RGBA", (TAIL_W, TAIL_H), bg_rgb + (255,))
    # Preserve leftmost 4px of cat body edge untouched
    body_edge = cutout_rgba.crop((TAIL_X, TAIL_Y, TAIL_X + 6, TAIL_Y + TAIL_H))
    clean_patch.alpha_composite(body_edge, (0, 0))
    # Rotate only the tail pixels (x >= 2)
    tail_only = t_crop.copy()
    rot = tail_only.rotate(angle_deg, resample=Image.Resampling.BICUBIC, center=(2, TAIL_H - 12))
    clean_patch.alpha_composite(rot, (0, 0))
    return clean_patch.convert("RGB")


def make_cheek_blush(base_rgb: Image.Image) -> Image.Image:
    patch = base_rgb.crop((CHEEK_X, CHEEK_Y, CHEEK_X + CHEEK_W, CHEEK_Y + CHEEK_H)).copy().convert("RGBA")
    overlay = Image.new("RGBA", patch.size, (0, 0, 0, 0))
    od = ImageDraw.Draw(overlay)
    od.ellipse([2, 3, 20, 14], fill=(255, 132, 148, 175))
    od.ellipse([CHEEK_W - 20, 3, CHEEK_W - 2, 14], fill=(255, 132, 148, 175))
    # Cute diagonal blush hash marks
    for dx in (0, 5, 10):
        od.line([(5 + dx, 11), (8 + dx, 6)], fill=(235, 92, 112, 190), width=1)
        od.line([(CHEEK_W - 18 + dx, 11), (CHEEK_W - 15 + dx, 6)], fill=(235, 92, 112, 190), width=1)
    overlay = overlay.filter(ImageFilter.GaussianBlur(radius=0.8))
    patch.alpha_composite(overlay)
    return patch.convert("RGB")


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
    sleep_base = make_sleep_pose(night_cutout)

    sprites = []
    sprites.append(("img_lulu_day_base", day_base))
    sprites.append(("img_lulu_night_base", night_base))
    sprites.append(("img_lulu_sleep_base", sleep_base))

    eye_states = ["open", "half", "blink", "smile", "enjoy", "lookup", "confused", "sad", "surprise"]
    eye_imgs = {}
    for st in eye_states:
        e_img = paint_eye_patch(day_base, st, night=False)
        eye_imgs[st] = e_img
        sprites.append((f"img_lulu_eye_{st}", e_img))

    mouth_states = ["smile", "open_s", "open_m", "o", "flat"]
    mouth_imgs = {}
    for st in mouth_states:
        m_img = paint_mouth_patch(day_base, st, night=False)
        mouth_imgs[st] = m_img
        sprites.append((f"img_lulu_mouth_{st}", m_img))

    cheek_blush = make_cheek_blush(day_base)
    sprites.append(("img_lulu_cheek_blush", cheek_blush))

    tail_imgs = {}
    for st, ang in [("mid", 0.0), ("left", -9.0), ("right", 9.0)]:
        td = make_tail_patch(day_cutout, DAY_BG, ang)
        tn = make_tail_patch(night_cutout, NIGHT_BG, ang)
        tail_imgs[st] = td
        sprites.append((f"img_lulu_tail_{st}_day", td))
        sprites.append((f"img_lulu_tail_{st}_night", tn))

    # Write header
    h_lines = [
        "// Auto-generated by tools/gen_lulu_assets.py from assets/lulu-avatar/front.png.",
        "// Do not edit manually.",
        "#pragma once",
        '#include "lvgl.h"',
        "",
        f"#define LULU_BASE_W {BASE_W}",
        f"#define LULU_BASE_H {BASE_H}",
        f"#define LULU_EYE_X {EYE_X}",
        f"#define LULU_EYE_Y {EYE_Y}",
        f"#define LULU_EYE_W {EYE_W}",
        f"#define LULU_EYE_H {EYE_H}",
        f"#define LULU_MOUTH_X {MOUTH_X}",
        f"#define LULU_MOUTH_Y {MOUTH_Y}",
        f"#define LULU_MOUTH_W {MOUTH_W}",
        f"#define LULU_MOUTH_H {MOUTH_H}",
        f"#define LULU_CHEEK_X {CHEEK_X}",
        f"#define LULU_CHEEK_Y {CHEEK_Y}",
        f"#define LULU_CHEEK_W {CHEEK_W}",
        f"#define LULU_CHEEK_H {CHEEK_H}",
        f"#define LULU_TAIL_X {TAIL_X}",
        f"#define LULU_TAIL_Y {TAIL_Y}",
        f"#define LULU_TAIL_W {TAIL_W}",
        f"#define LULU_TAIL_H {TAIL_H}",
        "",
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
        os.makedirs(os.path.dirname(args.preview), exist_ok=True)
        # Render a collage of bases + composed expressions
        cols, rows = 5, 3
        cell_w, cell_h = 196, 204
        sheet = Image.new("RGB", (cols * cell_w, rows * cell_h), (230, 236, 245))
        dr = ImageDraw.Draw(sheet)

        def place(idx, label, img):
            cx = (idx % cols) * cell_w + 8
            cy = (idx // cols) * cell_h + 18
            dr.text((cx, cy - 14), label, fill=(20, 30, 50))
            sheet.paste(img, (cx, cy))

        place(0, "day_base", day_base)
        place(1, "night_base", night_base)
        place(2, "sleep_base", sleep_base)
        idx = 3
        for est, mst, blush, tail in [
            ("blink", "smile", False, "mid"),
            ("smile", "smile", True, "right"),
            ("enjoy", "smile", False, "left"),
            ("lookup", "smile", False, "mid"),
            ("open", "open_s", False, "mid"),
            ("open", "open_m", False, "mid"),
            ("confused", "flat", False, "left"),
            ("sad", "flat", False, "mid"),
            ("surprise", "o", False, "right"),
            ("half", "smile", False, "mid"),
            ("smile", "open_s", True, "right"),
            ("open", "smile", False, "left"),
        ]:
            comp = day_base.copy()
            comp.paste(tail_imgs[tail], (TAIL_X, TAIL_Y))
            if blush:
                comp.paste(cheek_blush, (CHEEK_X, CHEEK_Y))
            comp.paste(eye_imgs[est], (EYE_X, EYE_Y))
            comp.paste(mouth_imgs[mst], (MOUTH_X, MOUTH_Y))
            place(idx, f"{est}/{mst}{'+b' if blush else ''}", comp)
            idx += 1
        sheet.save(args.preview)
        print(f"Saved preview to {args.preview}")


if __name__ == "__main__":
    main()
