#!/usr/bin/env python3
"""Generate the Themaphack badge in the devtui title style.

The badge is a regular cream wordmark on a solid bar:
  background  #3685E3 (the devtui original was ANSI 62 #5F5FD7)
  foreground  ANSI 256 color 230 = #FFFFD7
  padding     one character cell left/right
  border      none
  corners     square

This script converts the text to SVG outlines with fontTools so the SVG does
not depend on fonts installed on the viewing machine, then renders a 2x PNG
and a straight-RGBA8 C++ include for ImGui.

Usage:
    python3 tools/gen_unixmod_logo.py
    python3 tools/gen_unixmod_logo.py --text "Themaphack" --size 20.5
"""

from __future__ import annotations

import argparse
import subprocess
from pathlib import Path

from fontTools.pens.boundsPen import BoundsPen
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.ttLib import TTFont

REPO_ROOT = Path(__file__).resolve().parent.parent

DEFAULT_FONT_CANDIDATES = (
    str(REPO_ROOT / "tools" / "fonts" / "PlusJakartaSans-Regular.ttf"),
)


def find_font(explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise SystemExit(f"font not found: {path}")
        return path
    for candidate in DEFAULT_FONT_CANDIDATES:
        path = Path(candidate)
        if path.is_file():
            return path
    raise SystemExit(
        "PlusJakartaSans-Regular.ttf not found; pass --font /path/to/font.ttf"
    )


def fmt(value: float) -> str:
    text = f"{value:.3f}".rstrip("0").rstrip(".")
    return text if text else "0"


def build_paths(text: str, font: TTFont) -> tuple[list[tuple[str, float]], tuple[float, float, float, float], float]:
    """Return (glyph, x_advance) pairs, the ink bbox in font units, and unitsPerEm."""
    cmap = font.getBestCmap()
    glyph_set = font.getGlyphSet()
    hmtx = font["hmtx"]
    units_per_em = font["head"].unitsPerEm

    glyphs: list[tuple[str, float]] = []
    ink: list[tuple[float, float, float, float]] = []
    pen_x = 0.0

    for char in text:
        glyph_name = cmap[ord(char)]
        advance, _lsb = hmtx[glyph_name]

        bounds_pen = BoundsPen(glyph_set)
        glyph_set[glyph_name].draw(bounds_pen)
        if bounds_pen.bounds is not None:
            x_min, y_min, x_max, y_max = bounds_pen.bounds
            ink.append((x_min + pen_x, y_min, x_max + pen_x, y_max))

        glyphs.append((glyph_name, pen_x))
        pen_x += advance

    if not ink:
        raise SystemExit(f"no ink for text {text!r}")

    x_min = min(b[0] for b in ink)
    y_min = min(b[1] for b in ink)
    x_max = max(b[2] for b in ink)
    y_max = max(b[3] for b in ink)
    return glyphs, (x_min, y_min, x_max, y_max), units_per_em


def make_svg(
    text: str,
    font: TTFont,
    size: float,
    pad_x: float,
    height: float,
    bg: str,
    fg: str,
) -> tuple[str, int, int]:
    glyphs, (x_min, y_min, x_max, y_max), units_per_em = build_paths(text, font)
    scale = size / units_per_em
    ink_width = (x_max - x_min) * scale
    width = int(round(ink_width + 2 * pad_x))
    height_i = int(round(height))

    bars: list[str] = []
    for glyph_name, pen_x in glyphs:
        pen = SVGPathPen(font.getGlyphSet())
        font.getGlyphSet()[glyph_name].draw(pen)
        path = pen.getCommands()
        if not path:
            continue
        tx = x_min * -scale + pad_x + pen_x * scale
        # Place the outline on its baseline, then flip font y-up to SVG y-down.
        baseline = (height_i - (y_max - y_min) * scale) / 2 + y_max * scale
        bars.append(
            f'    <path transform="translate({fmt(tx)} {fmt(baseline)}) '
            f'scale({fmt(scale)} {fmt(-scale)})" d="{path}"/>'
        )

    svg = "\n".join(
        [
            '<svg xmlns="http://www.w3.org/2000/svg" '
            f'width="{width}" height="{height_i}" '
            f'viewBox="0 0 {width} {height_i}">',
            f'  <rect width="{width}" height="{height_i}" fill="{bg}"/>',
            f'  <g fill="{fg}">',
            *bars,
            "  </g>",
            "</svg>",
            "",
        ]
    )
    return svg, width, height_i


def run(cmd: list[str]) -> None:
    print("+", " ".join(cmd))
    subprocess.run(cmd, check=True)


def png_to_rgba(png: Path, width: int, height: int) -> bytes:
    result = subprocess.run(
        ["magick", str(png), "-depth", "8", "rgba:-"],
        check=True,
        stdout=subprocess.PIPE,
    )
    data = result.stdout
    expected = width * height * 4
    if len(data) != expected:
        raise SystemExit(f"RGBA length {len(data)} != {expected}")
    return data


def write_inc(data: bytes, width: int, height: int, path: Path) -> None:
    lines = [
        "// Generated from assets/unixmod-logo.svg (2x, straight RGBA8).",
        "static const unsigned char kUnixModLogoRgba[] = {",
    ]
    for i in range(0, len(data), 12):
        chunk = data[i : i + 12]
        lines.append("  " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.extend(
        [
            "};",
            f"static const unsigned int kUnixModLogoRgbaLen = {len(data)};",
            f"static const int kUnixModLogoWidth = {width};",
            f"static const int kUnixModLogoHeight = {height};",
            "",
        ]
    )
    path.write_text("\n".join(lines), encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--text", default="Themaphack")
    parser.add_argument("--font", default=None)
    parser.add_argument("--size", type=float, default=20.5)
    parser.add_argument("--pad-x", type=float, default=8.5)
    parser.add_argument("--height", type=float, default=34.0)
    parser.add_argument("--bg", default="#3685E3")
    parser.add_argument("--fg", default="#FFFFD7")
    parser.add_argument("--scale", type=int, default=2, help="PNG supersampling factor")
    args = parser.parse_args()

    font_path = find_font(args.font)
    font = TTFont(font_path)

    svg, width, height = make_svg(
        args.text, font, args.size, args.pad_x, args.height, args.bg, args.fg
    )

    assets = REPO_ROOT / "assets"
    frontend = REPO_ROOT / "src" / "frontend"
    assets.mkdir(parents=True, exist_ok=True)
    frontend.mkdir(parents=True, exist_ok=True)

    svg_path = assets / "unixmod-logo.svg"
    png_path = assets / "unixmod-logo.png"
    inc_path = frontend / "unixmod_logo_rgba.inc"

    svg_path.write_text(svg, encoding="utf-8")
    print(f"wrote {svg_path.relative_to(REPO_ROOT)} ({width}x{height})")

    png_w = width * args.scale
    png_h = height * args.scale
    run(
        [
            "rsvg-convert",
            "--width",
            str(png_w),
            "--height",
            str(png_h),
            "--output",
            str(png_path),
            str(svg_path),
        ]
    )
    print(f"wrote {png_path.relative_to(REPO_ROOT)} ({png_w}x{png_h})")

    data = png_to_rgba(png_path, png_w, png_h)
    write_inc(data, png_w, png_h, inc_path)
    print(f"wrote {inc_path.relative_to(REPO_ROOT)} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
