#!/usr/bin/env python3
"""Draw the installable app's icons from the brand mark in public/favicon.svg (a ring and a dot on the accent
blue), as PNG files in public/icons/. Run once after changing the mark; the files are committed.

    cd hub && uv run python ../webapp/scripts/make-icons.py      (Pillow comes with the hub's environment)

- icon-192.png, icon-512.png: the favicon's rounded square, for "any" purpose;
- maskable-512.png: full-bleed blue with the mark inside the central 80 % safe zone (Android crops it to a shape);
- apple-touch-icon.png (180): full square (iOS rounds the corners itself);
- badge-96.png: white mark on transparent, for Android's status bar (it uses only the alpha channel).
"""

from __future__ import annotations

from pathlib import Path

from PIL import Image, ImageDraw

ACCENT = (31, 111, 235, 255)  # --accent, #1f6feb
WHITE = (255, 255, 255, 255)
OUT = Path(__file__).resolve().parents[1] / "public" / "icons"
SS = 4  # draw 4x larger, then scale down: smooth edges


def icon(size: int, *, rounded: bool, scale: float, background: bool = True) -> Image.Image:
    big = size * SS
    img = Image.new("RGBA", (big, big), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    if background:
        if rounded:
            d.rounded_rectangle((0, 0, big - 1, big - 1), radius=big * 7 / 32, fill=ACCENT)
        else:
            d.rectangle((0, 0, big, big), fill=ACCENT)
    unit = big * scale / 32
    c = big / 2
    r_out, r_in, dot = (8 + 1.5) * unit, (8 - 1.5) * unit, 3 * unit
    hole = ACCENT if background else (0, 0, 0, 0)
    d.ellipse((c - r_out, c - r_out, c + r_out, c + r_out), fill=WHITE)
    d.ellipse((c - r_in, c - r_in, c + r_in, c + r_in), fill=hole)
    d.ellipse((c - dot, c - dot, c + dot, c + dot), fill=WHITE)
    return img.resize((size, size), Image.Resampling.LANCZOS)


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    files = {
        "icon-192.png": icon(192, rounded=True, scale=1.0),
        "icon-512.png": icon(512, rounded=True, scale=1.0),
        "maskable-512.png": icon(512, rounded=False, scale=0.85),
        "apple-touch-icon.png": icon(180, rounded=False, scale=0.8),
        "badge-96.png": icon(96, rounded=False, scale=1.25, background=False),
    }
    for name, img in files.items():
        img.save(OUT / name, optimize=True)
        print(f"wrote {OUT / name} ({(OUT / name).stat().st_size} bytes)")


if __name__ == "__main__":
    main()
