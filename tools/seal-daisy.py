"""Add an accidental-corruption check in the unused v0 header padding.

The signed distribution image covers the entire result. CRC is only a
transfer check for the bootloader, not authentication.
"""
from pathlib import Path
import struct
import sys
import zlib

path = Path(sys.argv[1])
image = bytearray(path.read_bytes())
marker = b"MKDSYv1:" + sys.argv[2].encode("ascii") + b"\0"
if (len(marker) > 24 or image[2112:2112+len(marker)] != marker
        or image[:8] != b"ANDROID!" or len(image) > 8 << 20
        or len(image) % 2048 or image[2044:2048] != bytes(4)
        or struct.unpack_from("<II", image, 36) != (2048, 0)):
    raise SystemExit("invalid daisy boot image or version")
struct.pack_into("<I", image, 2044, zlib.crc32(image))
path.write_bytes(image)
