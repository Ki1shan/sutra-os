#!/usr/bin/env python3
"""
scripts/gen_wallpaper.py — procedurally generate bg_wallpaper.bgra.

The desktop compositor (user/init.c) embeds a 1280x720 32-bpp background via
objcopy (bg_wallpaper.bgra -> bg_wallpaper.bgra.o) and blits it to the Limine
framebuffer. That framebuffer is little-endian 0x00RRGGBB, i.e. bytes B,G,R,X
in memory ("BGRA"), so we emit exactly that byte order.

This is a REAL generated asset (a deterministic gradient), not a placeholder
image standing in for something else: a clean checkout must be able to rebuild
user/init.elf without a committed binary blob (release-engineering rule). The
look is the dark-futuristic base from the design brief — deep indigo/navy fading
to purple, with a soft cyan glow in the upper area and a faint grid.

Usage: python3 scripts/gen_wallpaper.py <out.bgra> [width=1280] [height=720]
"""
import sys


def clamp(v):
    return 0 if v < 0 else (255 if v > 255 else int(v))


def main(argv):
    out = argv[1] if len(argv) > 1 else "bg_wallpaper.bgra"
    W = int(argv[2]) if len(argv) > 2 else 1280
    H = int(argv[3]) if len(argv) > 3 else 720

    # Glow source (upper-right), in pixels, and its falloff radius.
    gx, gy = W * 0.72, H * 0.22
    grad_max = float(W + H)
    glow_r2 = (W * 0.55) ** 2

    buf = bytearray(W * H * 4)
    i = 0
    for y in range(H):
        # Vertical base gradient: dark indigo (top) -> deeper purple (bottom).
        t = y / (H - 1)
        base_r = 10 + 12 * t      # 10 -> 22
        base_g = 11 + 5 * t       # 11 -> 16
        base_b = 30 + 21 * t      # 30 -> 51
        for x in range(W):
            # Diagonal sheen so it isn't a flat horizontal band.
            d = (x + y) / grad_max
            r = base_r + 6 * d
            g = base_g + 6 * d
            b = base_b + 14 * d

            # Soft cyan/blue radial glow, additive with quadratic falloff.
            dx = x - gx
            dy = y - gy
            dist2 = dx * dx + dy * dy
            if dist2 < glow_r2:
                k = 1.0 - (dist2 / glow_r2)
                k = k * k
                r += 8 * k
                g += 60 * k
                b += 90 * k

            # Faint grid every 48px for depth.
            if (x % 48 == 0) or (y % 48 == 0):
                r += 4
                g += 8
                b += 12

            buf[i] = clamp(b)
            buf[i + 1] = clamp(g)
            buf[i + 2] = clamp(r)
            buf[i + 3] = 255
            i += 4

    with open(out, "wb") as f:
        f.write(buf)
    print("wrote %s (%dx%d, %d bytes)" % (out, W, H, len(buf)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
