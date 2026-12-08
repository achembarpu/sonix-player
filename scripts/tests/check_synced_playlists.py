#!/usr/bin/env python3
"""Check that synced playlists cannot read outside the managed music tree."""

import os
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-synced-playlists-") as directory:
        card = Path(directory)
        managed = card / "Syncthing Music"
        artist = managed / "Artist"
        artist.mkdir(parents=True)
        for name in ("One.flac", "Two.flac"):
            (artist / name).touch()

        outside = card / "Outside.flac"
        outside.touch()
        (artist / "Alias.flac").symlink_to(outside)
        (artist / "Directory.flac").mkdir()
        playlists = managed / "_sonix_playlists"
        playlists.mkdir()
        (playlists / "Linked.m3u").symlink_to(card / "External.m3u")
        (card / "External.m3u").write_text(f"#EXTM3U\n{outside}\n", encoding="utf-8")
        (playlists / "Queue.m3u").write_text(
            "#EXTM3U\n"
            f"{outside}\n"
            "../../Outside.flac\n"
            "../Artist/Alias.flac\n"
            "../Artist/Directory.flac\n"
            "../Artist/Missing.flac\n"
            "../Artist/One.flac\x00extra\n"
            "#EXTINF:123,Track two\n"
            "../Artist/Two.flac\n"
            "../Artist/One.flac\n"
            "#EXTINF:123,Two again\n"
            "../Artist/Two.flac\n",
            encoding="utf-8",
        )
        exe = card / "contract"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-ffunction-sections", "-Wl,--gc-sections", "-I.",
             REPO / "scripts/tests/synced_playlist_contract.c", "src/system/library/playlists.c",
             "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        subprocess.run([exe, card], check=True, timeout=5)
    print("PASS synced playlist path confinement, missing-file handling, and ordered repeats")


if __name__ == "__main__":
    main()
