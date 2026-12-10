#!/usr/bin/env python3
"""Verify the standalone Syncthing installer, pairing and supervisor on Linux."""

import os
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]
FAKE = """#!/usr/bin/python3
import os
from pathlib import Path
import signal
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
if (path / "ignore-term").exists():
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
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
        card.mkdir()
        fake = work / "fake"
        fake.write_text(FAKE)
        fake.chmod(0o700)
        exe = work / "lifecycle"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DFIXTURE_HOME="{home}"', f'-DSYNCTHING_HOME="{home}"',
             f'-DFIXTURE_CARD="{card}"', f'-DCARDADDON_STATE="{work / "addons"}"',
             f'-DSYNCTHING_MEMINFO="{work / "meminfo"}"', "-I.",
             REPO / "scripts/tests/syncthing_lifecycle.c", "src/system/net/syncthing.c",
             "src/system/net/syncthingsetup.c", "src/system/core/sha256.c",
             "src/system/device/cardaddon.c",
             "src/system/core/config.c", "src/system/core/json.c", "-pthread", "-ldl", "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        subprocess.run([exe, fake, work / "settings.ini"], check=True, timeout=32)
    print("PASS pairing, reconnect, wake memory priority and receiver resume, fresh receipt and library refresh, and card release")


if __name__ == "__main__":
    main()
