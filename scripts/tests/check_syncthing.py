#!/usr/bin/env python3
"""Verify the standalone Syncthing installer, pairing and supervisor on Linux."""

from concurrent.futures import ThreadPoolExecutor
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
    with socket.create_server(("127.0.0.1", 0)) as proxy, socket.create_server(("127.0.0.1", 0)) as lan:
        proxy_port, lan_port = proxy.getsockname()[1], lan.getsockname()[1]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-I.", "-shared", "-fPIC", f'-DTAILSCALE_LOOPBACK_SOCKS_PORT="{proxy_port}"',
             "src/system/net/syncthingroute.c", "-o", library],
            cwd=REPO / "sonix-player", check=True,
        )
        probe = ctypes.CDLL(str(library)).syncthing_peer_route_ready
        probe.argtypes = [ctypes.POINTER(Peer), ctypes.c_bool]
        probe.restype = ctypes.c_bool
        assert probe(Peer(address=f"tcp://127.0.0.1:{lan_port}".encode()), False)
        with lan.accept()[0]:
            pass

        # A proxy refusal must not fall through to a reachable LAN address.
        cases = [
            (b"127.0.0.1", lan_port, b"\x01" + socket.inet_aton("127.0.0.1"), 4),
            (b"music.fixture.ts.net", 22000, b"\x03\x14music.fixture.ts.net", 0),
            (b"[fd7a::1]", 22000, b"\x04" + socket.inet_pton(socket.AF_INET6, "fd7a::1"), 0),
        ]
        proxy.settimeout(3)
        with ThreadPoolExecutor(max_workers=1) as threads:
            for host, port, address, reply in cases:
                def serve():
                    with proxy.accept()[0] as remote, remote.makefile("rb") as stream:
                        remote.settimeout(3)
                        assert stream.read(3) == b"\x05\x01\x00"
                        remote.sendall(b"\x05\x00")
                        expected = b"\x05\x01\x00" + address + port.to_bytes(2, "big")
                        assert stream.read(len(expected)) == expected
                        remote.sendall(bytes([5, reply, 0, 1, 0, 0, 0, 0, 0, 0]))

                exchange = threads.submit(serve)
                peer = Peer(address=b"tcp://" + host + b":" + str(port).encode())
                assert probe(peer, True) == (reply == 0)
                exchange.result()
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
