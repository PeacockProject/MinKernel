#!/usr/bin/env python3
"""Regenerate stage0/common/peacock_logo_asset.h from the site SVG.

The boot logo is a solid white silhouette on a transparent field, so the
runtime asset is a one-bit mask rather than an indexed palette: 1 means "paint
white", 0 means "leave the black background alone".  That keeps the header
small and lets the renderer skip every dark pixel instead of writing the whole
logo rectangle.

ImageMagick is used only here, at generation time; the bootloader build has no
tooling dependency on it.  On Debian/Ubuntu it is the ``imagemagick`` package
(ImageMagick 7 provides the ``magick`` command).
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SVG = ROOT / "site" / "assets" / "peacock-full.svg"
DEFAULT_OUT = ROOT / "MinKernel" / "stage0" / "common" / "peacock_logo_asset.h"
DEFAULT_WIDTH = 720


def render_gray(svg: Path, width: int) -> bytes:
    with tempfile.NamedTemporaryFile(suffix=".gray", delete=False) as tmp:
        raw_path = Path(tmp.name)
    try:
        subprocess.run(
            [
                "magick",
                "-background",
                "black",
                str(svg),
                "-resize",
                f"{width}x",
                "-alpha",
                "remove",
                "-alpha",
                "off",
                "-colorspace",
                "Gray",
                "-depth",
                "8",
                f"gray:{raw_path}",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        return raw_path.read_bytes()
    finally:
        raw_path.unlink(missing_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--svg", type=Path, default=DEFAULT_SVG)
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--width", type=int, default=DEFAULT_WIDTH)
    args = parser.parse_args()

    if not args.svg.is_file():
        parser.error(f"SVG not found: {args.svg}")
    if args.width < 8:
        parser.error("--width must be at least 8")

    gray = render_gray(args.svg, args.width)
    if len(gray) % args.width != 0:
        parser.error(f"renderer returned {len(gray)} bytes, not a whole image")
    height = len(gray) // args.width
    row_bytes = (args.width + 7) // 8

    lines = []
    for y in range(height):
        row = gray[y * args.width : (y + 1) * args.width]
        packed = bytearray(row_bytes)
        for x, value in enumerate(row):
            if value >= 128:
                packed[x >> 3] |= 0x80 >> (x & 7)
        lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in packed) + ",")

    header = f"""\
#ifndef MK_STAGE0_PEACOCK_LOGO_ASSET_H
#define MK_STAGE0_PEACOCK_LOGO_ASSET_H

/* Generated from site/assets/peacock-full.svg by tools/gen-peacock-logo.py.
 * One bit per pixel, MSB is the leftmost pixel; 1 = paint white, 0 = leave
 * the background alone.  Regenerate with:
 *
 *     python3 tools/gen-peacock-logo.py
 */
#define MK_STAGE0_PEACOCK_LOGO_WIDTH {args.width}U
#define MK_STAGE0_PEACOCK_LOGO_HEIGHT {height}U
#define MK_STAGE0_PEACOCK_LOGO_ROW_BYTES {row_bytes}U

static const unsigned char
g_peacock_logo_mask[MK_STAGE0_PEACOCK_LOGO_HEIGHT *
                    MK_STAGE0_PEACOCK_LOGO_ROW_BYTES] = {{
{chr(10).join(lines)}
}};

#endif /* MK_STAGE0_PEACOCK_LOGO_ASSET_H */
"""
    args.out.write_text(header)
    print(f"wrote {args.out} ({args.width}x{height}, {len(header)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
