#!/usr/bin/env python3
"""
scripts/gen_quick_icons.py

Regenerates the six Quick-Access glyphs as clean, glowing cyan line icons and
patches them into user/assets.h in place (the six asset_icon_*_data arrays).

The array NAMES are legacy (intent/ast/bug/respect/mem/proc) but each now holds
art for the REAL app its tile launches — the mapping below matches init.c's
Quick-Access labels. 50x50 RGBA (byte0=R), transparent bg, drawn 4x-supersampled
then LANCZOS-downscaled with a soft outer glow, to match draw_bitmap's alpha compose.

ponytail: 6 tiny hand-drawn glyphs; rerun this if the Quick-Access look changes.
"""
import re
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

SS = 4
G = 50
W = H = G * SS
LW = int(2.4 * SS)          # final ~2.4px stroke
CORE = (0x5A, 0xEC, 0xFF)   # bright cyan core
GLOW = (0x00, 0xB4, 0xD8)   # dimmer cyan halo


def canvas():
    img = Image.new("L", (W, H), 0)
    return img, ImageDraw.Draw(img)


def _rrect(d, box, r, width):
    d.rounded_rectangle(box, radius=r, outline=255, width=width)


def terminal():
    img, d = canvas()
    _rrect(d, [W*0.14, H*0.20, W*0.86, H*0.80], W*0.10, LW)
    # prompt ">" and a cursor underscore
    d.line([(W*0.28, H*0.42), (W*0.40, H*0.52), (W*0.28, H*0.62)], fill=255, width=LW, joint="curve")
    d.line([(W*0.48, H*0.64), (W*0.66, H*0.64)], fill=255, width=LW)
    return img


def code():
    img, d = canvas()
    # </>  chevrons + slash
    d.line([(W*0.34, H*0.30), (W*0.18, H*0.50), (W*0.34, H*0.70)], fill=255, width=LW, joint="curve")
    d.line([(W*0.66, H*0.30), (W*0.82, H*0.50), (W*0.66, H*0.70)], fill=255, width=LW, joint="curve")
    d.line([(W*0.56, H*0.26), (W*0.44, H*0.74)], fill=255, width=LW)
    return img


def ai():
    img, d = canvas()
    # rounded chat bubble + a little tail + a spark
    _rrect(d, [W*0.16, H*0.20, W*0.84, H*0.66], W*0.16, LW)
    d.line([(W*0.30, H*0.66), (W*0.26, H*0.80), (W*0.44, H*0.66)], fill=255, width=LW, joint="curve")
    # spark (4-point)
    cx, cy, s = W*0.62, H*0.43, H*0.12
    d.line([(cx, cy-s), (cx, cy+s)], fill=255, width=LW)
    d.line([(cx-s, cy), (cx+s, cy)], fill=255, width=LW)
    d.line([(W*0.38, H*0.43-s*0.4), (W*0.38, H*0.43+s*0.4)], fill=255, width=LW)
    return img


def gear():
    img, d = canvas()
    cx, cy = W*0.5, H*0.5
    ro, ri = H*0.34, H*0.20
    d.ellipse([cx-ri, cy-ri, cx+ri, cy+ri], outline=255, width=LW)
    d.ellipse([cx-H*0.07, cy-H*0.07, cx+H*0.07, cy+H*0.07], outline=255, width=LW)
    import math
    for k in range(8):
        a = k * math.pi / 4
        x0, y0 = cx + ri*math.cos(a), cy + ri*math.sin(a)
        x1, y1 = cx + ro*math.cos(a), cy + ro*math.sin(a)
        d.line([(x0, y0), (x1, y1)], fill=255, width=int(LW*1.4))
    return img


def shield():
    img, d = canvas()
    top, bot = H*0.16, H*0.86
    l, r = W*0.22, W*0.78
    mid = H*0.30
    d.line([(W*0.5, top), (r, mid), (r, H*0.55), (W*0.5, bot),
            (l, H*0.55), (l, mid), (W*0.5, top)], fill=255, width=LW, joint="curve")
    # check mark
    d.line([(W*0.38, H*0.48), (W*0.47, H*0.60), (W*0.64, H*0.36)], fill=255, width=LW, joint="curve")
    return img


def system():
    img, d = canvas()
    _rrect(d, [W*0.14, H*0.20, W*0.86, H*0.68], W*0.08, LW)
    # rising activity line inside the screen
    d.line([(W*0.22, H*0.56), (W*0.36, H*0.44), (W*0.48, H*0.52),
            (W*0.62, H*0.32), (W*0.78, H*0.40)], fill=255, width=LW, joint="curve")
    # stand
    d.line([(W*0.40, H*0.68), (W*0.36, H*0.80), (W*0.64, H*0.80), (W*0.60, H*0.68)],
           fill=255, width=LW, joint="curve")
    d.line([(W*0.30, H*0.80), (W*0.70, H*0.80)], fill=255, width=LW)
    return img


# name in assets.h  ->  glyph (matches init.c Quick-Access labels)
ICONS = [
    ("asset_icon_intent_data",  terminal()),  # Terminal
    ("asset_icon_ast_data",     code()),      # Studio
    ("asset_icon_bug_data",     ai()),        # SUTRA AI
    ("asset_icon_respect_data", gear()),      # Settings
    ("asset_icon_mem_data",     shield()),    # Security
    ("asset_icon_proc_data",    system()),    # System
]


def to_rgba_bytes(mask):
    halo = mask.filter(ImageFilter.GaussianBlur(SS*2)).resize((G, G), Image.LANCZOS)
    core = mask.resize((G, G), Image.LANCZOS)
    ha = np.asarray(halo, np.float32) / 255.0
    ca = np.asarray(core, np.float32) / 255.0
    out = np.zeros((G, G, 4), np.uint8)
    # alpha: core opaque where drawn, halo fills a soft glow around it
    alpha = np.clip(ca + ha * 0.55, 0, 1)
    # blend RGB from GLOW (halo-dominated) to CORE (core-dominated)
    t = np.clip(ca, 0, 1)[..., None]
    rgb = (np.array(GLOW) * (1 - t) + np.array(CORE) * t)
    out[..., 0] = rgb[..., 0].astype(np.uint8)
    out[..., 1] = rgb[..., 1].astype(np.uint8)
    out[..., 2] = rgb[..., 2].astype(np.uint8)
    out[..., 3] = (alpha * 255).astype(np.uint8)
    return out.reshape(-1)


src = open("user/assets.h").read()
for name, mask in ICONS:
    body = ",".join(str(int(v)) for v in to_rgba_bytes(mask))
    pat = re.compile(r"(" + re.escape(name) + r"\[\]\s*=\s*\{).*?(\};)", re.S)
    new, n = pat.subn(r"\g<1>" + body + r"\g<2>", src)
    if n != 1:
        raise SystemExit("could not patch " + name)
    src = new
open("user/assets.h", "w").write(src)
print("patched", len(ICONS), "quick-access icons in user/assets.h (50x50 RGBA)")
