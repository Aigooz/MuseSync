#!/usr/bin/env python3
"""Generate the deterministic multi-resolution MuseSync Windows icon."""

from __future__ import annotations

import math
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter


ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "source" / "win" / "MuseSync.ico"
PREVIEW = ROOT / "build-ms3" / "icon-preview.png"
SIZES = (16, 24, 32, 48, 64, 128, 256)


def lerp(a: tuple[int, int, int], b: tuple[int, int, int], t: float) -> tuple[int, int, int]:
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def arc_points(cx: float, cy: float, rx: float, ry: float, start: float, end: float) -> list[tuple[float, float]]:
    steps = max(24, int(abs(end - start) * 3.0))
    return [
        (cx + rx * math.cos(math.radians(start + (end - start) * i / steps)),
         cy + ry * math.sin(math.radians(start + (end - start) * i / steps)))
        for i in range(steps + 1)
    ]


def draw_icon() -> Image.Image:
    # Draw large and downsample so the small Windows frames retain smooth,
    # readable edges instead of looking like a resized 32 px bitmap.
    scale = 4
    size = 1024
    image = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)

    surface = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    top = (30, 40, 58, 255)
    bottom = (12, 15, 23, 255)
    # Pillow gradients are easiest as horizontal bands with small alpha/color
    # changes; this stays deterministic and avoids blur filters at tiny sizes.
    surface = Image.new("RGBA", (size, size), bottom)
    draw = ImageDraw.Draw(surface)
    for y in range(0, size):
        t = y / size
        c = lerp(top[:3], bottom[:3], t)
        draw.line((0, y, size, y), fill=c + (255,))
    mask = Image.new("L", (size, size), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, size, size), radius=218 * scale, fill=255)
    surface.putalpha(mask)
    image = surface
    draw = ImageDraw.Draw(image)

    center = size / 2
    # Two offset synchronization arcs suggest a score and an audio waveform
    # staying in step. The central play mark remains legible at 16 px.
    arc_color = (69, 222, 238, 255)
    blue_color = (66, 156, 255, 255)
    line_width = 15 * scale
    for center_offset, color, start, end in (
        ((-28 * scale, -24 * scale), arc_color, 207, 311),
        ((28 * scale, 24 * scale), blue_color, 27, 131),
    ):
        points = arc_points(center + center_offset[0], center + center_offset[1],
                            72 * scale, 72 * scale, start, end)
        draw.line(points, fill=color, width=line_width, joint="curve")
        # Round caps make the arcs look deliberate at all sizes.
        for x, y in (points[0], points[-1]):
            r = line_width / 2
            draw.ellipse((x - r, y - r, x + r, y + r), fill=color)

    # Play triangle with a subtle bright edge.
    play_mask = Image.new("L", (size, size), 0)
    play_points = [
        (center - 4 * scale, center - 88 * scale),
        (center + 94 * scale, center),
        (center - 4 * scale, center + 88 * scale),
    ]
    ImageDraw.Draw(play_mask).polygon(play_points, fill=255)
    play_mask = play_mask.filter(ImageFilter.GaussianBlur(0.8 * scale))
    play_fill = Image.new("RGBA", (size, size), (238, 246, 255, 0))
    play_fill.putalpha(play_mask)
    image.alpha_composite(play_fill)
    # A knocked-out triangle gives the mark a play glyph rather than a solid
    # wedge and stays distinct at Windows' 16 px tray and taskbar sizes.
    draw = ImageDraw.Draw(image)
    tunnel = [
        (center + 12 * scale, center - 55 * scale),
        (center + 68 * scale, center),
        (center + 12 * scale, center + 55 * scale),
    ]
    draw.polygon(tunnel, fill=(18, 24, 36, 255))
    return image


def main() -> None:
    master = draw_icon()
    OUTPUT.parent.mkdir(parents=True, exist_ok=True)
    frames = [master.resize((n, n), Image.Resampling.LANCZOS) for n in SIZES]
    frames[-1].save(
        OUTPUT,
        format="ICO",
        sizes=[(n, n) for n in SIZES],
        append_images=frames[:-1],
    )
    PREVIEW.parent.mkdir(parents=True, exist_ok=True)
    master.resize((512, 512), Image.Resampling.LANCZOS).save(PREVIEW)
    print(OUTPUT)
    print(PREVIEW)


if __name__ == "__main__":
    main()
