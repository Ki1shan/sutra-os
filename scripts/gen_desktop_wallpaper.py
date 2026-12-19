#!/usr/bin/env python3
"""Generate the SUTRA desktop wallpaper: a fully synthetic FLAT 2D scene.

No photographic source. Everything is drawn procedurally (deterministic seed)
so the asset is reproducible: dark-blue gradient sky, stars, a pale flat sun
on the horizon, flat-shaded layered mountain silhouettes, pine-tree
silhouettes on the foreground sides, a glowing cyan winding river, and a flat
cyan line-art hexagonal "S" logo baked at centre.

Output is written as raw RGBA (R,G,B,A byte order) to user/splash.bgra, which
the Makefile objcopies into user/init.elf. A PNG preview is also written for
eyeballing. Supersampled 2x then LANCZOS-downscaled for clean flat edges.

  python3 scripts/gen_desktop_wallpaper.py
"""
import math
import os
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

W, H = 1280, 720
SS = 2                      # supersample factor
OUT_BGRA = os.environ.get("OUT_BGRA", "splash.bgra")  # Makefile embeds root splash.bgra
# PNG preview is a developer aid, not a product: default to the system temp dir
# so the generator runs on any host (CI runners have no /mnt/c).
OUT_PNG = os.environ.get("OUT_PNG", os.path.join(tempfile.gettempdir(), "wp_gen.png"))
SEED = 7

# Palette (flat, cool blues + cyan accent)
SKY_TOP = (8, 14, 34)
SKY_HORIZON = (26, 60, 108)
SUN = (150, 215, 235)
SUN_GLOW = (70, 150, 190)
CYAN = (60, 200, 240)
RIVER_CORE = (150, 235, 250)
STAR = (200, 230, 245)
HORIZON_Y = 0.66          # fraction of H where sun sits / ranges meet

# Mountain ranges: (base_y_frac, peak_up_frac, color, jag)
RANGES = [
    (0.70, 0.20, (44, 92, 146), 0.55),   # back
    (0.74, 0.16, (30, 64, 116), 0.70),   # mid
    (0.80, 0.13, (18, 40, 82), 0.85),    # front
]


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def sky_gradient(w, h):
    """Vertical dark-blue gradient, top -> horizon color."""
    hz = int(HORIZON_Y * h)
    col = np.empty((h, 3), np.float32)
    for y in range(h):
        t = min(1.0, y / max(1, hz))
        col[y] = lerp(SKY_TOP, SKY_HORIZON, t)
    return np.repeat(col[:, None, :], w, axis=1).astype(np.uint8)


def ridge_points(rng, base_yf, upf, jag, w, h):
    """Deterministic flat mountain ridge across the full width.
    base_yf/upf are fractions of h; returns polygon-ready (x,y) point list."""
    n = 11
    xs = np.linspace(0, w, n)
    pts = []
    for x in xs:
        r = rng.random()
        centre = 1.0 - abs((x / w) - 0.5) * 0.6      # taller near middle
        peak = base_yf * h - upf * h * (0.4 + r * jag) * centre
        pts.append((float(x), float(peak)))
    return pts


def draw_range(dr, pts, color, w, h):
    poly = [(0, h)] + pts + [(w, h)]
    dr.polygon(poly, fill=color)


def draw_fir(dr, cx, base_y, height, color):
    """A flat pine/fir silhouette: stacked triangles + trunk."""
    tiers = 4
    tw = height * 0.34            # half-width at bottom tier
    seg = height / (tiers + 0.4)
    top = base_y - height
    for i in range(tiers):
        ty = top + i * seg * 0.82
        by = ty + seg
        hw = tw * (0.35 + 0.65 * i / (tiers - 1))
        dr.polygon([(cx, ty), (cx - hw, by), (cx + hw, by)], fill=color)
    dr.rectangle([cx - height * 0.04, base_y - seg * 0.2,
                  cx + height * 0.04, base_y], fill=color)


def s_logo_points(cx, cy, size):
    """Flat geometric 'S': three horizontal bars linked by diagonals.
    Returns an ordered outline point list (single stroke path)."""
    x0, x1 = cx - size * 0.30, cx + size * 0.30
    yt, ym, yb = cy - size * 0.34, cy, cy + size * 0.34
    return [(x1, yt), (x0, yt), (x0, ym), (x1, ym), (x1, yb), (x0, yb)]


def draw_hex(dr, cx, cy, r, color, width):
    pts = [(cx + r * math.cos(math.radians(60 * k - 90)),
            cy + r * math.sin(math.radians(60 * k - 90))) for k in range(6)]
    dr.line(pts + [pts[0]], fill=color, width=width, joint="curve")


def river_polygon(sun_x, sun_y, w, h):
    """Winding cyan river from the sun down to the bottom, widening."""
    left, right = [], []
    n = 40
    for i in range(n + 1):
        t = i / n
        y = sun_y + t * (h - sun_y)
        cx = sun_x + math.sin(t * math.pi * 1.6) * w * 0.10 * (1 - t * 0.3)
        half = (0.006 + t * t * 0.05) * w
        left.append((cx - half, y))
        right.append((cx + half, y))
    return left + right[::-1]


def build():
    # Prefer a user-supplied wallpaper image if present (user/wallpaper_src.*):
    # load it, scale to the panel geometry, and emit splash.bgra directly. Falls
    # back to the procedural flat-2D scene below when no source image exists, so a
    # clean checkout still builds. Reproducible either way.
    for _ext in ("webp", "png", "jpg", "jpeg"):
        _src = "user/wallpaper_src." + _ext
        if os.path.exists(_src):
            _img = Image.open(_src).convert("RGB").resize((W, H), Image.LANCZOS)
            _img.save(OUT_PNG)
            np.dstack([np.asarray(_img, np.uint8),
                       np.full((H, W), 255, np.uint8)]).tofile(OUT_BGRA)
            print("wrote", OUT_BGRA, os.path.getsize(OUT_BGRA),
                  "from", _src, "(user wallpaper)")
            return

    w, h = W * SS, H * SS
    rng = __import__("random").Random(SEED)

    base = Image.fromarray(sky_gradient(w, h), "RGB")
    dr = ImageDraw.Draw(base, "RGBA")

    # stars in the upper sky
    star_rng = __import__("random").Random(SEED + 1)
    for _ in range(220):
        sx = star_rng.random() * w
        sy = star_rng.random() * HORIZON_Y * h * 0.95
        s = star_rng.choice([1, 1, 1, 2, 2, 3]) * SS
        a = star_rng.randint(90, 220)
        dr.ellipse([sx - s, sy - s, sx + s, sy + s], fill=STAR + (a,))

    # sun: soft glow halo + flat disc on the horizon
    sun_x, sun_y = w * 0.5, HORIZON_Y * h
    glow = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    R = 0.11 * h
    gd.ellipse([sun_x - R * 2.6, sun_y - R * 2.6, sun_x + R * 2.6, sun_y + R * 2.6],
               fill=SUN_GLOW + (120,))
    glow = glow.filter(ImageFilter.GaussianBlur(R * 0.7))
    base = Image.alpha_composite(base.convert("RGBA"), glow).convert("RGB")
    dr = ImageDraw.Draw(base, "RGBA")
    dr.ellipse([sun_x - R, sun_y - R, sun_x + R, sun_y + R], fill=SUN)

    # layered flat mountains, back -> front
    for base_yf, upf, color, jag in RANGES:
        pts = ridge_points(rng, base_yf, upf, jag, w, h)
        draw_range(dr, pts, color, w, h)

    # glowing river on its own layer (bloom), sits over the ranges
    rlayer = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    rd = ImageDraw.Draw(rlayer)
    rd.polygon(river_polygon(sun_x, sun_y, w, h), fill=RIVER_CORE + (235,))
    bloom = rlayer.filter(ImageFilter.GaussianBlur(6 * SS))
    base = Image.alpha_composite(base.convert("RGBA"), bloom)
    base = Image.alpha_composite(base, rlayer).convert("RGB")
    dr = ImageDraw.Draw(base, "RGBA")

    # pine silhouettes on the foreground sides (leave centre for the river)
    fg = (10, 22, 46)
    fir_rng = __import__("random").Random(SEED + 2)
    for side in (0, 1):
        for _ in range(9):
            if side == 0:
                fx = fir_rng.random() * w * 0.34
            else:
                fx = w * 0.66 + fir_rng.random() * w * 0.34
            fh = (0.10 + fir_rng.random() * 0.14) * h
            fbase = (0.82 + fir_rng.random() * 0.20) * h
            draw_fir(dr, fx, fbase, fh, fg)

    # flat cyan hex-S logo (exact shape extracted from the reference into
    # user/logo_s.png), screen-composited so its glow adds onto the scene.
    logo = Image.open("user/logo_s.png").convert("RGBA")
    lh = int(0.34 * h)
    lw = int(lh * logo.width / logo.height)
    logo = logo.resize((lw, lh), Image.LANCZOS)
    lx, ly = int(w * 0.5 - lw / 2), int(0.40 * h - lh / 2)
    llayer = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    llayer.alpha_composite(logo, (lx, ly))
    base = Image.alpha_composite(base.convert("RGBA"), llayer).convert("RGB")

    img = base.resize((W, H), Image.LANCZOS)
    img.save(OUT_PNG)
    rgba = np.dstack([np.asarray(img, np.uint8),
                      np.full((H, W), 255, np.uint8)])
    rgba.tofile(OUT_BGRA)
    print("wrote", OUT_BGRA, os.path.getsize(OUT_BGRA), "and preview", OUT_PNG)


if __name__ == "__main__":
    build()
