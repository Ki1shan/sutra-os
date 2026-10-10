#!/usr/bin/env python3
"""Regenerate the 7 dock glyphs (asset_dock_*_data) in user/assets.h as clean
flat cyan icons matching the 3.webp reference dock: open folder, terminal,
SUTRA hex-S (from user/logo_s.png), stacked layers, note/edit, monitor, gear.

50x50 RGBA (byte0=R), transparent bg, 4x supersampled -> LANCZOS, faint glow so
they read on the dark dock pill and compose via draw_bitmap's alpha path.
Rerun after editing a glyph.  ponytail: rerun this if the dock look changes.
"""
import math
import re
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

SS = 4
G = 50
W = H = G * SS
LW = int(2.6 * SS)
CYAN = (0x3A, 0xC8, 0xF0)      # flat cyan fill/stroke


def canvas():
    img = Image.new("L", (W, H), 0)
    return img, ImageDraw.Draw(img)


def folder():
    img, d = canvas()
    x0, x1 = W * 0.16, W * 0.84
    top, bot = H * 0.34, H * 0.76
    d.polygon([(x0, top - H * 0.10), (x0 + W * 0.24, top - H * 0.10),
               (x0 + W * 0.32, top), (x1, top)], fill=255)   # tab
    d.rounded_rectangle([x0, top, x1, bot], radius=W * 0.06, fill=255)
    # open-folder front flap (darker cut so it reads as open)
    d.polygon([(x0 + W * 0.04, bot), (x1 - W * 0.02, bot),
               (x1 + W * 0.02, top + H * 0.12),
               (x0 + W * 0.12, top + H * 0.12)], fill=180)
    return img


def terminal():
    img, d = canvas()
    d.rounded_rectangle([W * 0.14, H * 0.22, W * 0.86, H * 0.78],
                        radius=W * 0.12, outline=255, width=LW)
    d.line([(W * 0.28, H * 0.40), (W * 0.42, H * 0.50), (W * 0.28, H * 0.60)],
           fill=255, width=LW, joint="curve")
    d.line([(W * 0.50, H * 0.62), (W * 0.68, H * 0.62)], fill=255, width=LW)
    return img


def layers():
    img, d = canvas()
    cx = W * 0.5
    for i, cy in enumerate((H * 0.40, H * 0.56, H * 0.72)):
        hw, hh = W * 0.30, H * 0.12
        pts = [(cx, cy - hh), (cx + hw, cy), (cx, cy + hh), (cx - hw, cy)]
        d.polygon(pts, fill=255 if i == 0 else 150)
    return img


def note():
    img, d = canvas()
    d.rounded_rectangle([W * 0.24, H * 0.16, W * 0.72, H * 0.84],
                        radius=W * 0.06, fill=255)
    for ly in (0.34, 0.46, 0.58):
        d.line([(W * 0.32, H * ly), (W * 0.60, H * ly)], fill=120, width=int(LW * 0.9))
    # pencil across the corner
    d.line([(W * 0.58, H * 0.74), (W * 0.82, H * 0.50)], fill=255, width=int(LW * 1.8))
    d.polygon([(W * 0.80, H * 0.46), (W * 0.86, H * 0.52), (W * 0.82, H * 0.56)], fill=255)
    return img


def monitor():
    img, d = canvas()
    d.rounded_rectangle([W * 0.14, H * 0.22, W * 0.86, H * 0.64],
                        radius=W * 0.05, fill=255)
    d.line([(W * 0.24, H * 0.52), (W * 0.36, H * 0.40), (W * 0.48, H * 0.48),
            (W * 0.64, H * 0.30), (W * 0.76, H * 0.38)], fill=90,
           width=int(LW * 1.1), joint="curve")
    d.rectangle([W * 0.46, H * 0.64, W * 0.54, H * 0.76], fill=255)
    d.line([(W * 0.34, H * 0.80), (W * 0.66, H * 0.80)], fill=255, width=int(LW * 1.4))
    return img


def gear():
    img, d = canvas()
    cx, cy = W * 0.5, H * 0.5
    ro, ri = H * 0.34, H * 0.22
    for k in range(8):
        a = k * math.pi / 4
        d.line([(cx + ri * math.cos(a), cy + ri * math.sin(a)),
                (cx + ro * math.cos(a), cy + ro * math.sin(a))],
               fill=255, width=int(LW * 2.0))
    d.ellipse([cx - ri, cy - ri, cx + ri, cy + ri], fill=255)
    d.ellipse([cx - H * 0.09, cy - H * 0.09, cx + H * 0.09, cy + H * 0.09], fill=0)
    return img


def hex_s():
    """Flat line-art hexagonal S (the SUTRA mark), NOT the glowing wallpaper S --
    matches the other dock glyphs' flat cyan look (user: normal, not glowing)."""
    img, d = canvas()
    cx, cy = W * 0.5, H * 0.5
    r = H * 0.40
    hexpts = [(cx + r * math.cos(math.radians(60 * k - 90)),
               cy + r * math.sin(math.radians(60 * k - 90))) for k in range(6)]
    d.line(hexpts + [hexpts[0]], fill=255, width=LW, joint="curve")
    sx0, sx1 = cx - r * 0.42, cx + r * 0.42
    yt, ym, yb = cy - r * 0.44, cy, cy + r * 0.44
    d.line([(sx1, yt), (sx0, yt), (sx0, ym), (sx1, ym), (sx1, yb), (sx0, yb)],
           fill=255, width=LW, joint="curve")
    return img


def to_rgba_bytes(mask):
    halo = mask.filter(ImageFilter.GaussianBlur(SS * 1.5)).resize((G, G), Image.LANCZOS)
    core = mask.resize((G, G), Image.LANCZOS)
    ha = np.asarray(halo, np.float32) / 255.0
    ca = np.asarray(core, np.float32) / 255.0
    alpha = np.clip(ca + ha * 0.35, 0, 1)
    out = np.zeros((G, G, 4), np.uint8)
    out[..., 0], out[..., 1], out[..., 2] = CYAN
    out[..., 3] = (alpha * 255).astype(np.uint8)
    return out.reshape(-1)


ICONS = [
    ("asset_dock_files_data", to_rgba_bytes(folder())),
    ("asset_dock_term_data",  to_rgba_bytes(terminal())),
    ("asset_dock_sutra_data", to_rgba_bytes(hex_s())),
    ("asset_dock_stack_data", to_rgba_bytes(layers())),
    ("asset_dock_note_data",  to_rgba_bytes(note())),
    ("asset_dock_mon_data",   to_rgba_bytes(monitor())),
    ("asset_dock_set_data",   to_rgba_bytes(gear())),
]

src = open("user/assets.h").read()
for name, data in ICONS:
    body = ",".join(str(int(v)) for v in data)
    pat = re.compile(r"(" + re.escape(name) + r"\[\]\s*=\s*\{).*?(\};)", re.S)
    src, n = pat.subn(r"\g<1>" + body + r"\g<2>", src)
    if n != 1:
        raise SystemExit("could not patch " + name)
open("user/assets.h", "w").write(src)
print("patched", len(ICONS), "dock icons in user/assets.h (50x50 RGBA)")
