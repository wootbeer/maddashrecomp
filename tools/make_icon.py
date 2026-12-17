"""Draws the app icon: an orange paw print with a dark outline.

    python tools/make_icon.py        writes icons/app.png and icons/app.ico, and
                                     the Android launcher icons (android/app/src/
                                     main/res: the adaptive icon's foreground, and
                                     the old square one)

Our own drawing (paths below), so the icon carries nothing from the game.
Needs Pillow.
"""
import os
from PIL import Image, ImageDraw, ImageFilter

S = 1024                                    # drawing size; scaled down after
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "icons")
RES = os.path.join(ROOT, "android", "app", "src", "main", "res")
# The Android icon's background (res/values/ic_launcher_background.xml says
# the same): a deep purple, as the game's menus.
BACKGROUND = (43, 22, 64, 255)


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


def android_icons():
    """The adaptive icon's foreground (432 px, 108 dp at xxxhdpi): the paw in
    the middle 60%, inside the 66% every launcher's mask shows. The old
    square icon (144 px, xxhdpi): the paw on the background colour."""
    fg = Image.new("RGBA", (432, 432), (0, 0, 0, 0))
    paw_px = int(432 * 0.60)
    fg.alpha_composite(draw(paw_px), ((432 - paw_px) // 2, (432 - paw_px) // 2))
    fg.save(os.path.join(RES, "drawable-nodpi", "ic_launcher_foreground.png"))
    sq = Image.new("RGBA", (144, 144), BACKGROUND)
    sq.alpha_composite(draw(120), (12, 12))
    sq.convert("RGB").save(os.path.join(RES, "mipmap-xxhdpi", "ic_launcher.png"))


def main():
    os.makedirs(OUT, exist_ok=True)
    big = draw(256)
    big.save(os.path.join(OUT, "app.png"))
    big.save(os.path.join(OUT, "app.ico"), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    if os.path.isdir(RES):
        android_icons()


if __name__ == "__main__":
    main()
