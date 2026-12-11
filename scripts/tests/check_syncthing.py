#!/usr/bin/env python3
"""Verify the standalone Syncthing installer, pairing and supervisor on Linux."""

import ctypes
import os
from pathlib import Path
import socket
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


def check_peer_route(work):
    class Peer(ctypes.Structure):
        _fields_ = [("id", ctypes.c_char * 64), ("address", ctypes.c_char * 272),
                    ("folder", ctypes.c_char * 65)]

    library = work / "route.so"
    with socket.create_server(("127.0.0.1", 0)) as lan:
        lan_port = lan.getsockname()[1]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-I.", "-shared", "-fPIC",
             "src/system/net/syncthingroute.c", "-o", library],
            cwd=REPO / "sonix-player", check=True,
        )
        probe = ctypes.CDLL(str(library)).syncthing_peer_route_ready
        probe.argtypes = [ctypes.POINTER(Peer), ctypes.c_bool]
        probe.restype = ctypes.c_bool
        assert probe(Peer(address=f"tcp://127.0.0.1:{lan_port}".encode()), False)
        with lan.accept()[0]:
            pass

        assert not probe(Peer(address=f"tcp://127.0.0.1:{lan_port}".encode()), True)
        lan.setblocking(False)
        try:
            fallback, _ = lan.accept()
        except BlockingIOError:
            pass
        else:
            fallback.close()
            raise AssertionError("Tailnet readiness fell back to the LAN")


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-syncthing-") as directory:
        work = Path(directory)
        check_peer_route(work)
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
             "-DSYNCTHING_MEMORY_SETTLE=1", "-DSYNCTHING_PROGRESS_GRACE=8",
             "-DSYNCTHING_STARTUP_GRACE=12",
             REPO / "scripts/tests/syncthing_lifecycle.c", "src/system/net/syncthing.c",
             "src/system/net/syncthingsetup.c", "src/system/core/sha256.c",
             "src/system/device/cardaddon.c",
             "src/system/core/config.c", "src/system/core/json.c", "-pthread", "-ldl", "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        subprocess.run([exe, fake, work / "settings.ini"], check=True, timeout=45)
    print("PASS pairing, peer readiness, wake memory priority, transfer grace, stalled receiver release, fresh receipt and library refresh")


if __name__ == "__main__":
    main()
