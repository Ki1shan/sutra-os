#!/usr/bin/env python3
"""Emit the 28x28 top-bar hex-S (asset_topbar_sutra_data) into user/assets.h from
the exact extracted logo (user/logo_s.png) — the clickable wordmark that replaces
the old "SUTRA" text and opens the Quick Access panel.

28x28 RGBA (byte0=R), transparent bg, composed by draw_bitmap's alpha path (native
size, no scaling — so the asset MUST be exactly the 28x28 draw size). Inserts the
array if absent, else replaces it in place. ponytail: rerun if the top-bar S look
or size changes. Sibling of gen_dock_icons.py (50x50 dock glyphs)."""
import re
import numpy as np
from PIL import Image

TS = 28   # top-bar draw size (see draw_shell: draw_bitmap(.,.,28,28,...))

logo = Image.open("user/logo_s.png").convert("RGBA")
s = TS - 2                              # CONTAIN within the cell (full S, never clipped)
logo = logo.resize((s, s), Image.LANCZOS)
out = Image.new("RGBA", (TS, TS), (0, 0, 0, 0))
out.alpha_composite(logo, ((TS - s) // 2, (TS - s) // 2))
data = np.asarray(out, np.uint8).reshape(-1)
body = ",".join(str(int(v)) for v in data)

decl = "static const uint8_t asset_topbar_sutra_data[] = {" + body + "};"
src = open("user/assets.h").read()
pat = re.compile(r"static const uint8_t asset_topbar_sutra_data\[\]\s*=\s*\{.*?\};", re.S)
if pat.search(src):
    src = pat.sub(decl, src)
else:
    src = src.replace("#endif", decl + "\n#endif", 1)  # insert before include guard end
open("user/assets.h", "w").write(src)
print("patched asset_topbar_sutra_data in user/assets.h (28x28 RGBA)")
