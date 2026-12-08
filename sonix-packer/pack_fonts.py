#!/usr/bin/env python3
"""Losslessly compress independent pages of staged Sonix font files."""

import shutil
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

# Matches packed_font.c. Little-endian original size, then one absolute file
# offset per page plus the end offset, followed by the page payloads.
MAGIC = {"zopfli": b"SONIXFONT1", "brotli": b"SONIXFONT2"}
PAGE_SIZE = 64 * 1024
MAX_FONT_SIZE = 64 * 1024 * 1024


def zopfli_page(page):
    from zopfli import zlib as zopfli_zlib

    return min((zlib.compress(page, 9), zopfli_zlib.compress(page, numiterations=15)), key=len)


def brotli_page(page):
    import brotli

    return brotli.compress(page, quality=10, lgwin=16)


def pack_font(item):
    path, codec = item
    compress = brotli_page if codec == "brotli" else zopfli_page
    magic = MAGIC[codec]
    original = path.read_bytes()
    if not original or len(original) > MAX_FONT_SIZE:
        return 0

    pages = []
    for pos in range(0, len(original), PAGE_SIZE):
        page = original[pos : pos + PAGE_SIZE]
        pages.append(min((page, compress(page)), key=len))

    offsets = [len(magic) + 4 + 4 * (len(pages) + 1)]
    for page in pages:
        offsets.append(offsets[-1] + len(page))
    if offsets[-1] >= len(original):
        return 0

    temp = path.with_name(path.name + ".packer.tmp")
    with temp.open("wb") as out:
        out.write(magic)
        out.write(struct.pack("<I", len(original)))
        out.write(struct.pack(f"<{len(offsets)}I", *offsets))
        out.writelines(pages)
    shutil.copystat(path, temp)
    temp.replace(path)
    return len(original) - offsets[-1]


def main(fonts, codec):
    paths = [
        path for path in sorted(fonts.rglob("*"))
        if path.suffix.lower() in (".otf", ".ttf") and not path.is_symlink() and path.is_file()
    ]
    with ProcessPoolExecutor(max_workers=4) as pool:
        gains = list(pool.map(pack_font, ((path, codec) for path in paths)))
    print(f"    packed {sum(gain > 0 for gain in gains)} fonts, saving {sum(gains):,} bytes before SquashFS")


if __name__ == "__main__":
    main(Path(sys.argv[1]), sys.argv[2] if len(sys.argv) > 2 else "zopfli")
