"""Draws the app icon: a white paw print dashing right on an orange badge.

    python tools/make_icon.py        writes icons/app.png and icons/app.ico

Our own drawing (paths below), so the icon carries nothing from the game.
Needs Pillow.
"""
import os
from PIL import Image, ImageDraw, ImageFilter

S = 1024                                    # drawing size; scaled down after
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "icons")


import math


def rotated_ellipse(d, cx, cy, rx, ry, angle, fill):
    """An ellipse at (cx, cy), radii rx, ry, turned by angle degrees."""
    a = math.radians(angle)
    pts = []
    for i in range(96):
        t = 2 * math.pi * i / 96
        x, y = rx * math.cos(t), ry * math.sin(t)
        pts.append((cx + x * math.cos(a) - y * math.sin(a), cy + x * math.sin(a) + y * math.cos(a)))
    d.polygon(pts, fill=fill)


def paw(d, ox, oy, k):
    """A paw print leaning forward (to the right): a heel pad and four toes."""
    def e(cx, cy, rx, ry, ang):
        rotated_ellipse(d, ox + cx * k, oy + cy * k, rx * k, ry * k, ang, 255)
    # heel pad: rounded on top, three lobes along its bottom edge
    e(0, 20, 135, 95, 0)
    e(-80, 80, 62, 62, 0)
    e(0, 100, 66, 62, 0)
    e(80, 80, 62, 62, 0)
    # toes, fanned over the pad
    e(-175, -95, 52, 68, -25)
    e(-75, -175, 56, 74, -8)
    e(45, -180, 56, 74, 8)
    e(150, -110, 52, 68, 25)


def draw(size_px):
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse((24, 24, S - 24, S - 24), fill=(232, 98, 28, 255))      # orange badge
    d.ellipse((24, 24, S - 24, S - 24), outline=(255, 205, 60, 255), width=22)
    mark = Image.new("L", (S, S), 0)
    md = ImageDraw.Draw(mark)
    # speed streaks behind it: it is dashing to the right
    for y, x0, w in ((400, 110, 210), (530, 80, 230), (660, 120, 200)):
        md.rounded_rectangle((x0, y - 22, x0 + w, y + 22), radius=22, fill=255)
    layer = Image.new("L", (S, S), 0)
    paw(ImageDraw.Draw(layer), 590, 560, 1.25)
    layer = layer.rotate(-18, resample=Image.BICUBIC, center=(590, 540))
    mark = Image.composite(Image.new("L", (S, S), 255), mark, layer)
    shadow = mark.filter(ImageFilter.GaussianBlur(10))
    img.paste((120, 40, 10, 255), (10, 14), shadow.point(lambda v: v * 0.55))
    img.paste((255, 250, 240, 255), (0, 0), mark)
    return img.resize((size_px, size_px), Image.LANCZOS)


def main():
    os.makedirs(OUT, exist_ok=True)
    big = draw(256)
    big.save(os.path.join(OUT, "app.png"))
    big.save(os.path.join(OUT, "app.ico"), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])


if __name__ == "__main__":
    main()
