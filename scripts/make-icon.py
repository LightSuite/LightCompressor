"""Regenerate the LightCompressor Win11 Fluent icon, ICO and shell-package PNGs.

Design: Windows 11 Fluent-style rounded-square tile (22-24% corner radius) with a soft
blue/cyan vertical gradient (#3EA8EE -> #2B88D8 -> #005A9E), a subtle inner highlight and a
gentle drop shadow, carrying a crisp white archive-box glyph (lid + body + blue zipper) with
a bold downward compression arrow. Rendered on a 2048 px supersample canvas and downsampled
with LANCZOS; 16-32 px frames use a simplified, bolder variant so the silhouette stays
legible in the taskbar/title bar.
"""
from io import BytesIO
from pathlib import Path
import struct

from PIL import Image, ImageDraw, ImageFilter

ROOT = Path(__file__).resolve().parent.parent
K = 2  # supersample scale over the 1024 nominal grid
S = 1024 * K

ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

# Unplated app-list icon target sizes (Windows taskbar/Start/context menus).
# Without these the shell falls back to the plated Square44x44Logo and paints
# the VisualElements BackgroundColor plate behind the icon on the taskbar;
# BackgroundColor="transparent" maps to the system accent color, which shows
# as a colored square around the rounded tile.
UNPLATED_SIZES = [16, 20, 24, 30, 32, 36, 40, 48, 60, 64, 72, 80, 96, 256]


def sc(v):
    return int(round(v * K))


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def gradient_rows(size, x0, y0, x1, y1, stops):
    """Vertical multi-stop gradient image (stops = [(pos0..1, (r,g,b)), ...])."""
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    px = img.load()
    span = max(1, y1 - y0)
    colors = []
    for y in range(y0, y1):
        t = (y - y0) / span
        for i in range(len(stops) - 1):
            p0, c0 = stops[i]
            p1, c1 = stops[i + 1]
            if t <= p1 or i == len(stops) - 2:
                u = 0.0 if p1 == p0 else max(0.0, min(1.0, (t - p0) / (p1 - p0)))
                colors.append(lerp(c0, c1, u))
                break
    for y in range(y0, y1):
        c = colors[y - y0] + (255,)
        for x in range(x0, x1):
            px[x, y] = c
    return img


def rounded_mask(size, box, radius):
    mask = Image.new("L", (size, size), 0)
    md = ImageDraw.Draw(mask)
    md.rounded_rectangle(box, radius=radius, fill=255)
    return mask


def paint_mask(base, mask, fill_img):
    base.paste(fill_img, (0, 0), mask)


def solid(size, color):
    return Image.new("RGBA", (size, size), color)


def render_master(small: bool):
    size = S
    canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))

    # ---- Drop shadow (large frames only; small icon frames stay clean so
    # the taskbar highlight never shows a square shadow halo) ---------------
    if not small:
        shadow = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        sd = ImageDraw.Draw(shadow)
        sd.rounded_rectangle([sc(54), sc(66), sc(964), sc(986)], radius=sc(232),
                             fill=(0, 30, 70, 95))
        shadow = shadow.filter(ImageFilter.GaussianBlur(sc(5)))
        canvas = Image.alpha_composite(canvas, shadow)

    # ---- Tile (rounded square, ~23% corner radius) ---------------------------
    inset = 44
    tile_box = [sc(inset), sc(inset), sc(1024 - inset), sc(1024 - inset)]
    radius = sc(232)
    mask = rounded_mask(size, tile_box, radius)
    grad = gradient_rows(
        size, 0, sc(inset), size, sc(1024 - inset),
        [(0.0, (70, 174, 240)), (0.38, (43, 136, 216)), (1.0, (0, 86, 152))],
    )
    # Soft top-left light wash for the Fluent depth cue.
    gloss = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    gd = ImageDraw.Draw(gloss)
    gd.ellipse([sc(20), sc(-140), sc(780), sc(560)], fill=(190, 235, 255, 58))
    gloss = gloss.filter(ImageFilter.GaussianBlur(sc(60)))
    grad = Image.alpha_composite(grad, gloss)
    tile = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    paint_mask(tile, mask, grad)
    canvas = Image.alpha_composite(canvas, tile)

    # Inner highlight rim + subtle bottom shade, clipped to the tile.
    rim = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    rd = ImageDraw.Draw(rim)
    rd.rounded_rectangle([sc(inset + 7), sc(inset + 7), sc(1024 - inset - 7),
                          sc(1024 - inset - 7)], radius=sc(226),
                         outline=(255, 255, 255, 72), width=sc(5))
    rd.rounded_rectangle([sc(inset + 4), sc(inset + 4), sc(1024 - inset - 4),
                          sc(1024 - inset - 4)], radius=sc(228),
                         outline=(0, 46, 96, 52), width=sc(4))
    rim.putalpha(Image.composite(rim.getchannel("A"), Image.new("L", (size, size), 0), mask))
    canvas = Image.alpha_composite(canvas, rim)

    # ---- White Fluent glyph: archive box + inward compression arrow ----------
    white = (255, 255, 255, 255)
    box_tint = (232, 245, 255, 255)
    zipper = (14, 104, 178, 255)
    zipper_hi = (56, 160, 232, 255)

    glyph = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    g = ImageDraw.Draw(glyph)

    if small:
        # Simplified, bolder silhouette for 16-32 px frames.
        g.rounded_rectangle([sc(462), sc(128), sc(562), sc(306)], radius=sc(34), fill=white)
        g.polygon([(sc(512), sc(436)), (sc(344), sc(268)), (sc(680), sc(268))], fill=white)
        g.rounded_rectangle([sc(236), sc(446), sc(788), sc(556)], radius=sc(44), fill=white)
        g.rounded_rectangle([sc(276), sc(576), sc(748), sc(842)], radius=sc(58), fill=box_tint)
        g.rounded_rectangle([sc(474), sc(456), sc(550), sc(820)], radius=sc(38), fill=zipper)
        g.rounded_rectangle([sc(474), sc(456), sc(550), sc(560)], radius=sc(38), fill=zipper_hi)
    else:
        # Arrow pointing down into the archive slot.
        g.rounded_rectangle([sc(474), sc(140), sc(550), sc(332)], radius=sc(38), fill=white)
        g.polygon([(sc(512), sc(438)), (sc(370), sc(316)), (sc(654), sc(316))], fill=white)
        # Archive lid + body with a crisp blue gap.
        g.rounded_rectangle([sc(256), sc(452), sc(768), sc(556)], radius=sc(46), fill=white)
        g.rounded_rectangle([sc(300), sc(578), sc(724), sc(840)], radius=sc(62), fill=box_tint)
        # Bottom inner shade on the body for depth.
        shade = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        shd = ImageDraw.Draw(shade)
        shd.rounded_rectangle([sc(300), sc(750), sc(724), sc(840)], radius=sc(62),
                              fill=(176, 216, 248, 120))
        shade.putalpha(Image.composite(shade.getchannel("A"), Image.new("L", (size, size), 0),
                                       rounded_mask(size, [sc(300), sc(578), sc(724), sc(840)], sc(62))))
        glyph = Image.alpha_composite(glyph, shade)
        g = ImageDraw.Draw(glyph)
        # Blue zipper channel spanning lid + body.
        g.rounded_rectangle([sc(486), sc(468), sc(538), sc(820)], radius=sc(26), fill=zipper)
        # Pull tab (lighter blue) at the top of the zipper.
        g.rounded_rectangle([sc(470), sc(480), sc(554), sc(588)], radius=sc(24), fill=zipper)
        g.rounded_rectangle([sc(482), sc(492), sc(542), sc(570)], radius=sc(18), fill=zipper_hi)
        # Small white zipper teeth on the body channel.
        for ty in (640, 690, 740, 790):
            g.rounded_rectangle([sc(498), sc(ty), sc(526), sc(ty + 10)], radius=sc(5), fill=white)

    canvas = Image.alpha_composite(canvas, glyph)
    return canvas


def downsample(master, size):
    # Small frames use BOX: LANCZOS ringing from the tile edge reaches the
    # canvas border and leaves a faint square halo (visible as an outline on
    # the taskbar). BOX averages only covered source pixels, keeping the
    # transparent border exactly alpha 0.
    method = Image.Resampling.BOX if size <= 64 else Image.Resampling.LANCZOS
    return master.resize((size, size), method)


def bmp_frame_bytes(img):
    rgba = img.convert("RGBA")
    w, h = rgba.size
    data = rgba.load()
    xor = bytearray()
    for y in range(h - 1, -1, -1):
        for x in range(w):
            r, g, b, a = data[x, y]
            xor += bytes((b, g, r, a))
    # AND mask: 1 bit per pixel, rows padded to 4 bytes (1 = transparent).
    row_bytes = ((w + 31) // 32) * 4
    and_mask = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray(row_bytes)
        for x in range(w):
            if data[x, y][3] == 0:
                row[x // 8] |= 0x80 >> (x % 8)
        and_mask += row
    header = struct.pack("<IiiHHIIiiII", 40, w, h * 2, 1, 32, 0,
                         len(xor) + len(and_mask), 0, 0, 0, 0)
    return header + bytes(xor) + bytes(and_mask)


def write_ico(path, frames):
    entries = []
    blobs = []
    offset = 6 + 16 * len(frames)
    for size, img in sorted(frames.items()):
        if size >= 256:
            buf = BytesIO()
            img.save(buf, format="PNG", optimize=True)
            blob = buf.getvalue()
        else:
            blob = bmp_frame_bytes(img)
        entries.append((size, len(blob), offset))
        blobs.append(blob)
        offset += len(blob)
    out = bytearray(struct.pack("<HHH", 0, 1, len(entries)))
    for size, length, off in entries:
        out += struct.pack("<BBBBHHII", 0 if size >= 256 else size,
                           0 if size >= 256 else size, 0, 0, 1, 32, length, off)
    for blob in blobs:
        out += blob
    Path(path).write_bytes(bytes(out))


def make_preview(masters, frames, path):
    """Contact sheet: light/dark backgrounds with 256/64/48/32/24/16 renders."""
    half_w = 450
    w, h = half_w * 2, 420
    sheet = Image.new("RGBA", (w, h), (243, 243, 243, 255))
    d = ImageDraw.Draw(sheet)
    d.rectangle([half_w, 0, w, h], fill=(32, 32, 32, 255))
    d.line([(half_w, 0), (half_w, h)], fill=(200, 200, 200, 255), width=1)
    small = [(64, 48), (48, 124), (32, 190), (24, 238), (16, 278)]
    for half, dark in ((0, False), (1, True)):
        ox = half * half_w
        ink = (232, 232, 232, 255) if dark else (40, 40, 40, 255)
        d.text((ox + 20, 14), "Dark theme" if dark else "Light theme", fill=ink)
        sheet.alpha_composite(frames[256], (ox + 20, 46))
        for sz, sy in small:
            sheet.alpha_composite(frames[sz], (ox + 300, sy))
            d.text((ox + 300 + sz + 10, sy + max(0, (sz - 12) // 2)), f"{sz}px", fill=ink)
        # taskbar-like pill with the 32 px icon + label.
        pill = (48, 48, 48, 255) if dark else (238, 238, 238, 255)
        d.rounded_rectangle([ox + 20, 326, ox + 430, 390], radius=8, fill=pill)
        sheet.alpha_composite(frames[32], (ox + 36, 342))
        d.text((ox + 82, 350), "LightCompressor", fill=ink)
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    sheet.convert("RGB").save(path)


def render_frame(normal_master, small_master, size):
    master = small_master if size <= 32 else normal_master
    return downsample(master, size)


def make_shell_assets(normal_master, small_master):
    assets = ROOT / "resources" / "shellext" / "Assets"
    assets.mkdir(parents=True, exist_ok=True)
    # Base tile assets (Start tile / file-association logos).
    for name, size in [("Square44x44Logo.png", (44, 44)),
                       ("Square150x150Logo.png", (150, 150)),
                       ("Wide310x150Logo.png", (310, 150)),
                       ("StoreLogo.png", (50, 50))]:
        canvas = Image.new("RGBA", size, (0, 0, 0, 0))
        thumb_size = min(size[0], size[1])
        thumb = downsample(normal_master, thumb_size)
        canvas.alpha_composite(thumb, ((size[0] - thumb.width) // 2,
                                       (size[1] - thumb.height) // 2))
        canvas.save(assets / name)
    # Unplated taskbar/app-list target sizes (transparent background, rounded
    # tile edge kept intact) for both theme variants Windows requests.
    for n in UNPLATED_SIZES:
        img = render_frame(normal_master, small_master, n)
        for suffix in ("_altform-unplated", "_altform-lightunplated"):
            img.save(assets / f"Square44x44Logo.targetsize-{n}{suffix}.png")


def main():
    normal_master = render_master(small=False)
    small_master = render_master(small=True)
    frames = {}
    for size in ICO_SIZES:
        frames[size] = render_frame(normal_master, small_master, size)

    write_ico(ROOT / "resources" / "lightcompressor.ico", frames)

    # Standalone preview/source PNGs.
    resources = ROOT / "resources"
    frames[256].save(resources / "icon-256.png")
    make_preview(normal_master, frames, ROOT / "docs" / "screenshots" / "icon.png")
    build_dir = ROOT / "build"
    if build_dir.exists():
        frames[256].save(build_dir / "icon-preview.png")
        make_preview(normal_master, frames, build_dir / "icon-preview-sheet.png")

    # Sparse package tile + unplated app-list assets.
    make_shell_assets(normal_master, small_master)
    print("icon + assets regenerated")


if __name__ == "__main__":
    main()
