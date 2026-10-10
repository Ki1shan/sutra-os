#!/usr/bin/env python3
"""Extract the glowing neon S from the desktop wallpaper (user/wallpaper_src.*)
into user/logo_s.png (RGBA, transparent background) so the top-bar logo matches
the background exactly.

Alpha = boosted luminance: the dark night sky falls below the threshold and
becomes transparent, while the bright cyan S and its glow stay opaque/semi. The
RGB is kept, so the neon colour and glow carry over. gen_topbar_s.py then bakes
the 28x28 top-bar asset from this file. Tune CX/CY/HALF (crop around the S) or
THRESH/SCALE (sky cutoff) if the S is off-centre or the sky leaks through.

  python3 scripts/extract_logo_from_wallpaper.py
"""
import os
import sys
import numpy as np
from PIL import Image

src = next((f"user/wallpaper_src.{e}" for e in ("webp", "png", "jpg", "jpeg")
            if os.path.exists(f"user/wallpaper_src.{e}")), None)
if not src:
    sys.exit("extract_logo: no user/wallpaper_src.* found")

img = Image.open(src).convert("RGB")
W, H = img.size

# Square crop around the floating S (centre, upper-middle; above the horizon so
# the sun glow is not included).
CX, CY, HALF = 0.50, 0.43, 0.13
x0, x1 = int(CX * W - HALF * H), int(CX * W + HALF * H)
y0, y1 = int(CY * H - HALF * H), int(CY * H + HALF * H)
crop = np.asarray(img.crop((x0, y0, x1, y1)), np.float32)

lum = 0.2126 * crop[:, :, 0] + 0.7152 * crop[:, :, 1] + 0.0722 * crop[:, :, 2]
THRESH, SCALE = 68.0, 1.9       # higher cutoff drops faint sky stars
alpha = np.clip((lum - THRESH) * SCALE, 0, 255).astype(np.uint8)

img_rgba = Image.fromarray(np.dstack([crop.astype(np.uint8), alpha]), "RGBA")
# Auto-crop to the S's opaque bounds (drop empty sky margin) so the bakers show
# the COMPLETE S filling the frame, then pad back to a square.
bbox = img_rgba.split()[3].point(lambda a: 255 if a > 40 else 0).getbbox()
if bbox:
    pad = int(0.05 * max(bbox[2] - bbox[0], bbox[3] - bbox[1]))
    L, T = max(0, bbox[0] - pad), max(0, bbox[1] - pad)
    R, B = min(img_rgba.width, bbox[2] + pad), min(img_rgba.height, bbox[3] + pad)
    img_rgba = img_rgba.crop((L, T, R, B))
    side = max(img_rgba.width, img_rgba.height)
    sq = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    sq.alpha_composite(img_rgba, ((side - img_rgba.width) // 2, (side - img_rgba.height) // 2))
    img_rgba = sq
img_rgba.save("user/logo_s.png")
print("wrote user/logo_s.png", img_rgba.size, "from", src)
