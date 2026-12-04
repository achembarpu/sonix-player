#!/usr/bin/env python3
"""Losslessly compress independent pages of staged Sonix font files."""

import shutil
import struct
import sys
import zlib
from pathlib import Path


# Matches packed_font.c. Little-endian original size, then one absolute file
# offset per page plus the end offset, followed by the page payloads.
MAGIC = b"SONIXFONT1"
PAGE_SIZE = 64 * 1024
MAX_FONT_SIZE = 64 * 1024 * 1024


def pack_font(path):
    original = path.read_bytes()
    if not original or len(original) > MAX_FONT_SIZE:
        return 0

    pages = []
    for pos in range(0, len(original), PAGE_SIZE):
        page = original[pos : pos + PAGE_SIZE]
        compressed = zlib.compress(page, 9)
        pages.append(compressed if len(compressed) < len(page) else page)

    offsets = [len(MAGIC) + 4 + 4 * (len(pages) + 1)]
    for page in pages:
        offsets.append(offsets[-1] + len(page))
    if offsets[-1] >= len(original):
        return 0

    temp = path.with_name(path.name + ".packer.tmp")
    with temp.open("wb") as out:
        out.write(MAGIC)
        out.write(struct.pack("<I", len(original)))
        out.write(struct.pack(f"<{len(offsets)}I", *offsets))
        out.writelines(pages)
    shutil.copystat(path, temp)
    temp.replace(path)
    return len(original) - offsets[-1]


def main(fonts):
    count = saved = 0
    for path in sorted(fonts.rglob("*")):
        if path.suffix.lower() not in (".otf", ".ttf") or path.is_symlink() or not path.is_file():
            continue
        gain = pack_font(path)
        if gain:
            count += 1
            saved += gain
    print(f"    packed {count} fonts, saving {saved:,} bytes before SquashFS")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
