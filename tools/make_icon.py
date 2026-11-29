"""Draws the app icon: an orange paw print with a dark outline.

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


def smooth(mask, r):
    """Rounds a mask's corners: blurred, then cut at half."""
    return mask.filter(ImageFilter.GaussianBlur(r)).point(lambda v: 255 if v >= 128 else 0)


def grow(mask, r):
    """The mask made about r wider all round (for the outline)."""
    return mask.filter(ImageFilter.GaussianBlur(r)).point(lambda v: 255 if v >= 12 else 0)


def paw():
    """A paw print: one smooth heel pad, wider at the bottom, and four toes
    fanned over it."""
    m = Image.new("L", (S, S), 0)
    d = ImageDraw.Draw(m)
    # heel pad: a rounded trapezoid, its bottom gently curved
    top, bot, tl, tr, bl, br = 575, 815, 420, 604, 292, 732
    pts = [(tl, top), (tr, top)]
    for i in range(33):                      # the bottom curve, right to left
        t = i / 32
        pts.append((br - (br - bl) * t, bot + 45 * math.sin(math.pi * t)))
    d.polygon(pts, fill=255)
    m = smooth(m, 44)
    d = ImageDraw.Draw(m)
    for cx, cy, rx, ry, ang in ((232, 470, 62, 86, -32), (394, 300, 68, 94, -11),
                                (630, 300, 68, 94, 11), (792, 470, 62, 86, 32)):
        rotated_ellipse(d, cx, cy, rx, ry, ang, 255)
    return m


def draw(size_px):
    shape = paw()
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    img.paste((70, 30, 10, 255), (0, 0), grow(shape, 12))      # dark outline, so it shows on any background
    img.paste((240, 120, 30, 255), (0, 0), shape)
    return img.resize((size_px, size_px), Image.LANCZOS)


def main():
    os.makedirs(OUT, exist_ok=True)
    big = draw(256)
    big.save(os.path.join(OUT, "app.png"))
    big.save(os.path.join(OUT, "app.ico"), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])


if __name__ == "__main__":
    main()
