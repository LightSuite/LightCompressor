"""Regenerate resources/lightcompressor.ico and the sparse-package PNGs.

Family style (LightAPM/LightSuite/LightMonitor...): saturated gradient
rounded tile, one big white Fluent-style glyph, one secondary element in a
lighter tint. Glyph = two arrows compressing inward onto a solid core.
"""
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
S = 1024  # supersampling canvas; downscaled for antialiasing


def lerp(a, b, t):
    return tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(3))


def make_tile(size=S):
    top = (147, 99, 245)      # violet
    mid = (109, 59, 227)
    bot = (63, 48, 199)       # indigo
    grad = Image.new("RGB", (size, size))
    gd = ImageDraw.Draw(grad)
    for y in range(size):
        t = y / (size - 1)
        c = lerp(top, mid, t * 2) if t < 0.5 else lerp(mid, bot, (t - 0.5) * 2)
        gd.line([(0, y), (size, y)], fill=c)
    mask = Image.new("L", (size, size), 0)
    md = ImageDraw.Draw(mask)
    # Near-full-bleed tile: at taskbar sizes a floating tile with a
    # transparent margin reads small and lets the shell's button frame
    # dominate the icon. Only rounded corners stay transparent.
    inset = 4
    md.rounded_rectangle([inset, inset, size - inset, size - inset],
                         radius=224, fill=255)
    tile = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    tile.paste(grad, (0, 0), mask)
    return tile


def draw_glyph(im):
    d = ImageDraw.Draw(im)
    c = S // 2
    white = (255, 255, 255, 255)
    tint = (196, 181, 253, 255)  # secondary element, family tint style
    # Left/right compression arrows (shaft + head), tips stop short of core.
    for sign in (-1, 1):
        x_tip = c + sign * 150
        x_base = c + sign * 290
        shaft_y0, shaft_y1 = c - 40, c + 40
        head_hw = 112
        shaft_outer = c + sign * 415
        d.rectangle([min(x_base, shaft_outer), shaft_y0,
                     max(x_base, shaft_outer), shaft_y1], fill=white)
        d.polygon([(x_base, c - head_hw), (x_tip, c), (x_base, c + head_hw)],
                  fill=white)
    # Solid core being compressed into.
    half = 118
    d.rounded_rectangle([c - half, c - half, c + half, c + half],
                        radius=56, fill=tint)


def main():
    tile = make_tile()
    draw_glyph(tile)
    master = tile.resize((256, 256), Image.LANCZOS)
    master.save(ROOT / "resources" / "lightcompressor.ico",
                sizes=[(16, 16), (20, 20), (24, 24), (32, 32), (48, 48),
                       (64, 64), (128, 128), (256, 256)])
    assets = ROOT / "resources" / "shellext" / "Assets"
    assets.mkdir(parents=True, exist_ok=True)
    for name, size in [("Square44x44Logo.png", (44, 44)),
                       ("Square150x150Logo.png", (150, 150)),
                       ("Wide310x150Logo.png", (310, 150)),
                       ("StoreLogo.png", (50, 50))]:
        canvas = Image.new("RGBA", size, (0, 0, 0, 0))
        thumb = master.copy()
        thumb.thumbnail((min(size), min(size)), Image.LANCZOS)
        canvas.paste(thumb, ((size[0] - thumb.width) // 2,
                             (size[1] - thumb.height) // 2), thumb)
        canvas.save(assets / name)
    master.save(ROOT / "build" / "icon-preview.png") if (ROOT / "build").exists() else None
    print("icon + assets regenerated")


if __name__ == "__main__":
    main()
