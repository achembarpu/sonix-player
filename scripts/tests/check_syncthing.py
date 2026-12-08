#!/usr/bin/env python3
"""Verify the standalone Syncthing supervisor on Linux."""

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

assert "--gui-address=127.0.0.1:8384" in sys.argv
assert "--no-upgrade" in sys.argv
assert os.getenv("STMONITORED") == "1"
if os.getenv("ALL_PROXY"):
    assert os.getenv("ALL_PROXY_NO_FALLBACK") == "1"
path = Path(sys.argv[0]).parent
tmp = path / "running.tmp"
tmp.write_text(f"{os.getpid()} {os.getenv('ALL_PROXY') or 'direct'}")
tmp.rename(path / "running")
time.sleep(30)
"""


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-syncthing-") as directory:
        work = Path(directory)
        home, card = work / "state", work / "card"
        home.mkdir(mode=0o700)
        (card / "Syncthing Music").mkdir(parents=True)
        (home / "syncthing").write_text(FAKE)
        (home / "syncthing").chmod(0o700)
        (home / "config.xml").touch(mode=0o600)
        exe = work / "lifecycle"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DFIXTURE_HOME="{home}"', f'-DSYNCTHING_HOME="{home}"', f'-DFIXTURE_CARD="{card}"',
             "-I.", REPO / "scripts/tests/syncthing_lifecycle.c", "src/system/net/syncthing.c",
             "src/system/core/config.c", "-pthread", "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        subprocess.run([exe], check=True, timeout=15)
    print("PASS private installation, Wi-Fi restart, strict tailnet mode, card release and settings")


if __name__ == "__main__":
    main()
