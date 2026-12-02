#!/usr/bin/env python3
"""Draws assets/launcher/icon0.png (512x512), the Media tab tile: a download arrow over a tray, on
blue. Needs Pillow. Usage: python tools/make_icon.py. Adapted from BlueBird."""
from pathlib import Path

from PIL import Image, ImageDraw

SIZE, SS = 512, 4                       # drawn 4x larger, then scaled down for smooth edges
OUT = Path(__file__).resolve().parent.parent / "assets" / "launcher" / "icon0.png"


def main():
    big = SIZE * SS
    u = big / 100
    img = Image.new("RGB", (big, big))
    d = ImageDraw.Draw(img)
    for y in range(big):                # vertical gradient
        t = y / big
        d.line([(0, y), (big, y)], fill=(int(18 + 12 * t), int(92 - 30 * t), int(214 - 50 * t)))
    white, accent = (255, 255, 255), (255, 196, 61)
    d.rounded_rectangle([42 * u, 14 * u, 58 * u, 50 * u], radius=3 * u, fill=white)            # shaft
    d.polygon([(26 * u, 46 * u), (74 * u, 46 * u), (50 * u, 70 * u)], fill=white)            # head
    d.rounded_rectangle([18 * u, 74 * u, 82 * u, 84 * u], radius=5 * u, fill=accent)          # tray
    for i, x in enumerate((30, 50, 70)):                                                    # speed marks
        d.rounded_rectangle([(x - 4) * u, 88 * u, (x + 4) * u, 91 * u], radius=1.5 * u, fill=white)
    img = img.resize((SIZE, SIZE), Image.LANCZOS)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    img.save(OUT)
    print(f"wrote {OUT}")


if __name__ == "__main__":
    main()
