#!/usr/bin/env python3
"""Check packed fonts against the original R1 files and FreeType glyphs."""

import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
PLAYER = ROOT / "sonix-player"
RELATIVE_FONTS = Path("usr/resource/sonix/fonts")
FONTS = ROOT / "sonix-packer/assets/R1" / RELATIVE_FONTS


def build(binary):
    flags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", "freetype2"], text=True))
    subprocess.run([
        os.environ.get("CC", "cc"), "-DHOST_BUILD=1", "-I", str(PLAYER), "-Wall", "-Wextra", "-Werror", "-pthread",
        str(Path(__file__).with_name("packed_font_contract.c")),
        str(PLAYER / "src/system/font/packed_font.c"),
        str(PLAYER / "src/system/image/png_scaled.c"),
        str(PLAYER / "src/system/net/webcgi.c"), *flags, "-ldl", "-o", str(binary),
    ], check=True)


def check_response(response, path):
    headers, separator, body = response.partition(b"\r\n\r\n")
    assert separator and body == path.read_bytes(), path
    assert f"Content-Length: {len(body)}".encode() in headers.splitlines()


def check(binary, runner, work):
    staged = work / RELATIVE_FONTS
    shutil.copytree(FONTS, staged)
    codec = os.environ.get("SONIX_TEST_FONT_CODEC", "zopfli")
    subprocess.run([sys.executable, ROOT / "sonix-packer/pack_fonts.py", staged, codec], check=True)
    command = [*runner, str(binary)]
    originals = sorted(FONTS.rglob("*.?tf"))
    assert originals
    for path in originals:
        packed = staged / path.relative_to(FONTS)
        subprocess.run([*command, "render", path, packed], check=True)
        check_response(subprocess.check_output([*command, "dump", packed]), path)

    card = work / ".local/fonts/sonix"
    card.mkdir(parents=True)
    for name in ("japanese", "korean"):
        bold = FONTS / f"{name}-bold.otf"
        destination = shutil.copy(bold, card)
        subprocess.run([*command, "render", bold, destination], check=True)
        subprocess.run([*command, "coverage", bold, FONTS / f"{name}.otf", FONTS / "bold.otf"], check=True)

    source = (staged / "default.otf").read_bytes()
    assert source.startswith(b"SONIXFONT2" if codec == "brotli" else b"SONIXFONT1")
    page_data, = struct.unpack_from("<I", source, 14)
    malformed = {
        "truncated.otf": source[:-1],
        "bad-index.otf": source[:14] + b"\x00" * 4 + source[18:],
        "bad-page.otf": source[:page_data] + (b"\x03" if codec == "brotli" else b"\x00") + source[page_data + 1:],
    }
    for name, data in malformed.items():
        (work / name).write_bytes(data)
    subprocess.run([*command, "reject", *(work / name for name in malformed)], check=True)

    for name, font in (("sonix-font-regular", "default.otf"), ("sonix-font-bold", "bold.otf")):
        link = work / name
        link.symlink_to(binary)
        env = dict(os.environ, GATEWAY_INTERFACE="CGI/1.1")
        result = subprocess.check_output([*runner, str(link)], cwd=work, env=env)
        check_response(result, FONTS / font)
    print(f"Verified byte-identical reads and 128 rendered glyphs for each of {len(originals)} fonts, malformed fonts, and both CGI responses")

    if os.environ.get("SONIX_TEST_COMPACT_BOLD") == "1":
        resources = work / "compact"
        fonts = resources / "fonts"
        fonts.mkdir(parents=True)
        (resources / "language").symlink_to(FONTS.parent / "language", target_is_directory=True)
        original = FONTS / "bold.otf"
        compact = Path(shutil.copy(original, fonts))
        subprocess.run([sys.executable, ROOT / "sonix-packer/subset_bold_font.py", resources], check=True)
        unpacked = Path(shutil.copy(compact, resources / "bold.otf"))
        subprocess.run([sys.executable, ROOT / "sonix-packer/pack_fonts.py", fonts, codec], check=True)
        subprocess.run([*command, "compact-bold", original, compact, staged / "default.otf"], check=True)
        shutil.copyfile(compact, staged / "bold.otf")
        env = dict(os.environ, GATEWAY_INTERFACE="CGI/1.1")
        check_response(subprocess.check_output([*runner, str(work / "sonix-font-bold")], cwd=work, env=env), unpacked)
        print("Verified identical retained bold glyphs, complete fallback coverage, synthetic metrics, and the compact bold CGI")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        if len(sys.argv) > 1:
            check(Path(sys.argv[1]).resolve(), sys.argv[2:], work)
        else:
            binary = work / "font-contract"
            build(binary)
            check(binary, [], work)
