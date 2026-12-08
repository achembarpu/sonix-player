#!/usr/bin/env python3
"""Stage a verified official Syncthing archive for the R1 microSD installer."""

import argparse
import hashlib
from pathlib import Path
import re
import shutil
import stat
import tarfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="official Linux mipsle release archive")
    parser.add_argument("sha256", help="archive digest from the release's signed checksum file")
    parser.add_argument("card", type=Path, help="mount point of the microSD card")
    args = parser.parse_args()
    digest = args.sha256.lower()
    if not re.fullmatch(r"[a-f0-9]{64}", digest):
        parser.error("invalid SHA-256 digest")
    if not args.card.is_dir():
        parser.error("microSD mount point does not exist")
    with args.archive.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != digest:
            parser.error("release archive checksum mismatch")
        source.seek(0)
        with tarfile.open(fileobj=source, mode="r:gz") as archive:
            members = [entry for entry in archive if re.fullmatch(
                r"syncthing-linux-mipsle-v[^/]+/syncthing", entry.name) and entry.isfile()]
            if len(members) != 1 or not 0 < members[0].size <= 64 * 1024 * 1024:
                parser.error("expected a single Linux mipsle executable under 64 MiB")
            directory = args.card / "Syncthing Setup"
            directory.mkdir()
            try:
                binary = directory / "syncthing"
                with archive.extractfile(members[0]) as executable, binary.open("xb") as output:
                    header = executable.read(20)
                    if len(header) != 20 or header[:6] != b"\x7fELF\x01\x01" or header[18:20] != b"\x08\x00":
                        parser.error("unexpected executable architecture")
                    output.write(header)
                    shutil.copyfileobj(executable, output)
                binary.chmod(stat.S_IRUSR | stat.S_IWUSR)
                with binary.open("rb") as executable:
                    checksum = hashlib.file_digest(executable, "sha256").hexdigest()
                (directory / "syncthing.sha256").write_text(checksum + "\n", encoding="ascii")
            except BaseException:
                shutil.rmtree(directory)
                raise


if __name__ == "__main__":
    main()
