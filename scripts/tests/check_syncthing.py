#!/usr/bin/env python3
"""Verify the standalone Syncthing installer, pairing and supervisor on Linux."""

import hashlib
import os
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]
FAKE = """#!/usr/bin/python3
import os
from pathlib import Path
import sys
import time

path = Path(sys.argv[0]).parent
if sys.argv[1] == "generate":
    for name in ["cert.pem", "key.pem"]:
        (path / name).write_text("disposable fixture")
    (path / "config.xml").write_text('<configuration version="52"/>')
    sys.exit(0)
if sys.argv[1] == "device-id":
    print("-".join(["AAAAAAA"] * 8))
    sys.exit(0)

assert "--gui-address=127.0.0.1:8384" in sys.argv
assert "--no-upgrade" in sys.argv
assert os.getenv("STMONITORED") == "1"
if os.getenv("ALL_PROXY"):
    assert os.getenv("ALL_PROXY_NO_FALLBACK") == "1"
tmp = path / "running.tmp"
tmp.write_text(f"{os.getpid()} {os.getenv('ALL_PROXY') or 'direct'}")
tmp.rename(path / "running")
time.sleep(30)
"""


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-syncthing-") as directory:
        work = Path(directory)
        home, card = work / "state", work / "card"
        package = card / "Syncthing Setup"
        package.mkdir(parents=True)
        elf = bytearray(b"\x7fELF\x01\x01" + bytes(12) + b"\x08\x00")
        (package / "syncthing").write_bytes(elf)
        (package / "syncthing.sha256").write_text("0" * 64 + "\n")
        expected = work / "expected"
        expected.write_text(hashlib.sha256(elf).hexdigest() + "\n")
        fake = work / "fake"
        fake.write_text(FAKE)
        fake.chmod(0o700)
        exe = work / "lifecycle"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DFIXTURE_HOME="{home}"', f'-DSYNCTHING_HOME="{home}"',
             f'-DFIXTURE_CARD="{card}"', "-I.",
             REPO / "scripts/tests/syncthing_lifecycle.c", "src/system/net/syncthing.c",
             "src/system/net/syncthingsetup.c", "src/system/core/sha256.c",
             "src/system/core/config.c", "src/system/core/json.c", "-pthread", "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        subprocess.run([exe, expected, fake, work / "settings.ini"], check=True, timeout=15)
    print("PASS pairing, reconnect, fresh receipt and library refresh, and card release")


if __name__ == "__main__":
    main()
