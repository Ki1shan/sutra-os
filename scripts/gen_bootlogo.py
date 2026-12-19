#!/usr/bin/env python3
"""Generate bootlogo.bgra: the SAME hex-S mark the desktop uses + "SUTRA".

The boot glyph now renders user/logo_s.png — the exact hex-S art baked into
the desktop wallpaper (scripts/gen_desktop_wallpaper.py) — instead of a
separately hand-drawn hexagon/S, so the boot screen and the desktop show an
identical S. A cyan glow (blurred copy of the logo's own alpha) sits behind it
for the glowing look; the "SUTRA" wordmark stays below.

Output is raw RGBA bytes (byte0=R,g,b,a) matching init.c draw_bitmap / the
kernel boot blitter. Transparent background so it blits over pure black.
Dimensions (W/H) are echoed into the C side (BOOT_LOGO_W/H) by hand — keep 340x440.
"""
import os
import tempfile

from PIL import Image, ImageDraw, ImageFont, ImageFilter

W, H = 340, 440
CYAN = (0, 224, 255, 255)

# ---- desktop hex-S mark (identical source art) ----
logo = Image.open("user/logo_s.png").convert("RGBA")
target_h = 300
lw = int(target_h * logo.width / logo.height)
logo = logo.resize((lw, target_h), Image.LANCZOS)
lx, ly = (W - lw) // 2, 12

art = Image.new("RGBA", (W, H), (0, 0, 0, 0))
art.alpha_composite(logo, (lx, ly))

# ---- cyan glow from the logo's own alpha ----
glow_src = Image.new("RGBA", (W, H), (0, 0, 0, 0))
alpha = art.split()[3]
glow_src.paste((0, 224, 255, 255), (0, 0), alpha)   # cyan wherever the logo is opaque
glow = glow_src.filter(ImageFilter.GaussianBlur(9))
out = Image.alpha_composite(glow, art)

# ---- "SUTRA" wordmark ----
def load_font(size):
    for p in ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"):
        try:
            return ImageFont.truetype(p, size)
        except OSError:
            continue
    return ImageFont.load_default()

d = ImageDraw.Draw(out)
font = load_font(64)
word = "SUTRA"
bb = d.textbbox((0, 0), word, font=font)
tw = bb[2] - bb[0]
d.text(((W - tw) // 2 - bb[0], 330), word, font=font, fill=(255, 255, 255, 255))

# Preview goes to the system temp dir: the generator must work on any host
# (CI runners have no /mnt/c); the preview is a developer aid, not a product.
out.save(os.path.join(tempfile.gettempdir(), "bootlogo_preview.png"))
with open("bootlogo.bgra", "wb") as f:
    f.write(out.tobytes())   # RGBA order
print("bootlogo.bgra", W, "x", H, "=", W * H * 4, "bytes")
