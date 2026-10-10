import sys
from PIL import Image

def convert_to_bgra(in_path, out_path, target_w, target_h):
    img = Image.open(in_path)
    img = img.resize((target_w, target_h), Image.Resampling.LANCZOS)
    img = img.convert("RGBA")
    r, g, b, a = img.split()
    bgra = Image.merge("RGBA", (b, g, r, a))
    with open(out_path, "wb") as f:
        f.write(bgra.tobytes())

if __name__ == "__main__":
    convert_to_bgra(sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))

