#!/usr/bin/env python3
"""Subset the optional compact R1 bold face while preserving its original outlines."""

import shutil
import sys
from pathlib import Path

from fontTools import subset
from fontTools.ttLib import TTFont


# Preserve the usual display text and common mixed-language metadata.
CORE_RANGES = ((0x20, 0x250), (0x300, 0x530), (0x1E00, 0x2070))


def main(resources):
    font_path = resources / "fonts/bold.otf"
    codepoints = {codepoint for first, last in CORE_RANGES for codepoint in range(first, last)}
    for language in (resources / "language").glob("*.ini"):
        for line in language.read_text(encoding="utf-8").splitlines():
            if not line.lstrip().startswith(("#", ";", "[")):
                codepoints.update(map(ord, line.partition("=")[2]))

    with TTFont(font_path, recalcTimestamp=False) as font:
        original = set(font.getBestCmap())
        options = subset.Options()
        options.layout_features = ["*"]
        options.name_IDs = ["*"]
        options.name_languages = ["*"]
        options.notdef_outline = True
        builder = subset.Subsetter(options=options)
        builder.populate(unicodes=codepoints)
        builder.subset(font)
        retained = set(font.getBestCmap())
        if retained != original & codepoints:
            raise ValueError("compact bold face lost requested glyphs")
        temp = font_path.with_name(font_path.name + ".packer.tmp")
        try:
            font.save(temp)
            before, after = font_path.stat().st_size, temp.stat().st_size
            if after >= before:
                raise ValueError("compact bold face did not reduce the font size")
            shutil.copystat(font_path, temp)
            temp.replace(font_path)
        finally:
            temp.unlink(missing_ok=True)
    (resources / "fonts/.bold-subset").touch()
    print(f"    bold face: {len(retained):,}/{len(original):,} characters, {before:,} to {after:,} bytes")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
