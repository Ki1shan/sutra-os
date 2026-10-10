#!/usr/bin/env python3
"""One-off: extract the SUTRA hex-S logo from the user's 3.webp reference into
a clean RGBA asset (user/logo_s.png). Isolates the bright-cyan strokes+glow as
alpha so it composites onto the wallpaper with the exact shape the user showed.
"""
import numpy as np
from PIL import Image

REF = ("/mnt/c/Users/kisha/AppData/Local/Temp/claude/"
       "C--My-projects-SUTRA-OS-V0-8-Clean/"
       "dace45ef-2f88-4d1a-b387-60713d10c5e6/images/3.webp")
OUT = "user/logo_s.png"

im = Image.open(REF).convert("RGB")
a = np.asarray(im, np.float32)
R, G, B = a[..., 0], a[..., 1], a[..., 2]

# "cyan-ness": bright, blue+green dominate red. Background dark-blue scores low.
cyan = np.clip((G + B) * 0.5 - R, 0, 255) * (np.clip(B - 60, 0, 255) / 195.0)
mask = cyan > 25

# central-upper region only (ignore top-bar logo, dock, river)
H, W = mask.shape
reg = np.zeros_like(mask)
reg[int(0.25 * H):int(0.60 * H), int(0.40 * W):int(0.60 * W)] = True
m = mask & reg
ys, xs = np.where(m)
x0, x1, y0, y1 = xs.min() - 12, xs.max() + 12, ys.min() - 12, ys.max() + 12
print("logo bbox", x0, y0, x1, y1, "size", x1 - x0, y1 - y0)

crop = a[y0:y1, x0:x1]
cc = cyan[y0:y1, x0:x1]
alpha = np.clip((cc / cc.max() - 0.24) / 0.76, 0, 1) ** 0.8   # high floor: no box halo
# uniform clean cyan; shape+glow carried entirely by alpha
CY = np.array([90, 218, 250], np.float32)
rgb = np.broadcast_to(CY, crop.shape).copy()
rgba = np.dstack([rgb, alpha * 255]).astype(np.uint8)
Image.fromarray(rgba, "RGBA").save(OUT)
print("wrote", OUT)
