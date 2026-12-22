"""Builds app.ico from icon-source.webp: cuts out the rounded tile, the rest becomes transparent."""
from pathlib import Path

from PIL import Image, ImageDraw

here = Path(__file__).resolve().parent
source = Image.open(here / "icon-source.webp").convert("RGB")
red = source.getchannel("R")
width, height = source.size
EDGE = 55  # the tile's rim is brighter than this, the glow around it is not


def first_bright(points):
    return next(p for p in points if red.getpixel(p) > EDGE)


left = first_bright((x, height // 2) for x in range(width))[0]
right = first_bright((x, height // 2) for x in reversed(range(width)))[0] + 1
top = first_bright((width // 2, y) for y in range(height))[1]
bottom = first_bright((width // 2, y) for y in reversed(range(height)))[1] + 1
# On the diagonal a corner of radius r starts 0.293 r in from the box corner.
inset = first_bright((left + i, top + i) for i in range(200))[0] - left
radius = round(inset / 0.2929)
print("tile", left, top, right, bottom, "radius", radius)

tile = source.crop((left, top, right, bottom)).convert("RGBA")
w, h = tile.size
mask = Image.new("L", (w * 4, h * 4), 0)
ImageDraw.Draw(mask).rounded_rectangle((0, 0, w * 4 - 1, h * 4 - 1), radius * 4, fill=255)
tile.putalpha(mask.resize((w, h), Image.LANCZOS))

side = max(w, h)
square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
square.paste(tile, ((side - w) // 2, (side - h) // 2))
sizes = [256, 128, 64, 48, 40, 32, 24, 20, 16]
square.resize((256, 256), Image.LANCZOS).save(here / "app.ico", sizes=[(s, s) for s in sizes])
square.resize((256, 256), Image.LANCZOS).save(here / "icon.png")  # for the README

preview = Image.new("RGB", (660, 560), (32, 32, 32))
ImageDraw.Draw(preview).rectangle((0, 280, 660, 560), fill=(236, 236, 236))
for row in (0, 280):
    x = 16
    for s in (256, 128, 64, 48, 32, 24, 16):
        small = square.resize((s, s), Image.LANCZOS)
        preview.paste(small, (x, row + 140 - s // 2), small)
        x += s + 14
preview.save(here / "icon-preview.png")
