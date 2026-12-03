#!/usr/bin/env python3
"""append-dtb.py — attach a DTB to a bare arm64 Image.

The bootloader requires a device tree in the image. For a gzipped kernel it
finds one after the gzip stream (PRP relies on this). MinKernel's stage0
payload is a bare Image, so the loader instead reads a 32-bit "appended DTB
offset" from byte 0x2C of the ARM64 Image header (the res3 field, which Linux
does not use) and scans from there.

This appends the DTB at an 8-byte boundary, writes its offset to 0x2C, and
leaves image_size alone: that field describes the Image, not the trailer.
"""

import argparse
import struct
import sys

ARM64_MAGIC = 0x644D5241
FDT_MAGIC = 0xD00DFEED
DTB_OFFSET_FIELD = 0x2C


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True, help="bare arm64 Image")
    ap.add_argument("--dtb", required=True, help="flattened device tree")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    image = bytearray(open(args.kernel, "rb").read())
    dtb = open(args.dtb, "rb").read()

    if len(image) < 0x40:
        print("append-dtb: kernel too small", file=sys.stderr)
        return 1
    magic = struct.unpack_from("<I", image, 0x38)[0]
    if magic != ARM64_MAGIC:
        print("append-dtb: kernel is not a bare arm64 Image (magic 0x%08x)" % magic,
              file=sys.stderr)
        return 1
    if len(dtb) < 8 or struct.unpack_from(">I", dtb, 0)[0] != FDT_MAGIC:
        print("append-dtb: dtb is not a flattened device tree", file=sys.stderr)
        return 1
    total = struct.unpack_from(">I", dtb, 4)[0]
    if total > len(dtb):
        print("append-dtb: truncated dtb (header says %u, file is %u)"
              % (total, len(dtb)), file=sys.stderr)
        return 1

    off = (len(image) + 7) & ~7
    struct.pack_into("<I", image, DTB_OFFSET_FIELD, off)
    image.extend(b"\0" * (off - len(image)))
    image.extend(dtb[:total])

    with open(args.out, "wb") as f:
        f.write(image)

    print("append-dtb: %s + %s -> %s (dtb at 0x%x, %u bytes)"
          % (args.kernel, args.dtb, args.out, off, total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
