#!/usr/bin/env python3
"""Losslessly compress independent pages of staged Sonix font files."""

import shutil
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

from zopfli import zlib as zopfli_zlib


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
        zopfli = zopfli_zlib.compress(page, numiterations=15)
        pages.append(min((page, zlib.compress(page, 9), zopfli), key=len))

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
    paths = [
        path for path in sorted(fonts.rglob("*"))
        if path.suffix.lower() in (".otf", ".ttf") and not path.is_symlink() and path.is_file()
    ]
    with ProcessPoolExecutor(max_workers=4) as pool:
        gains = list(pool.map(pack_font, paths))
    print(f"    packed {sum(gain > 0 for gain in gains)} fonts, saving {sum(gains):,} bytes before SquashFS")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
