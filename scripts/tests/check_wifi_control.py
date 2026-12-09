#!/usr/bin/env python3
"""Exercise the Wi-Fi worker with a disposable datagram supplicant."""

import argparse
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time


REPO = Path(__file__).resolve().parents[2]
STATUS = b"wpa_state=COMPLETED\nssid=Fixture\nip_address=192.0.2.11\n"
CLI = """#!/bin/sh
printf . >> "$SONIX_FIXTURE_CLI_COUNT"
case "$3" in
    status) printf 'wpa_state=COMPLETED\\nssid=Fixture\\nip_address=192.0.2.11\\n' ;;
    signal_poll) printf 'RSSI=-55\\n' ;;
    *) exit 98 ;;
esac
"""


def build(cc, output, path, cli):
    subprocess.run(
        [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
         "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
         f'-DWPA_CTRL_PATH="{path}"', f'-DWPA_CLI="{cli}"', "-I.",
         "../scripts/tests/wifi_control_contract.c", "src/system/net/wpa_control.c",
         "-pthread", "-o", output],
        cwd=REPO / "sonix-player", check=True,
    )


def serve(sock, path, mode, signal, stop, requests, errors):
    replacement = None
    monitors = set()
    announced = False
    try:
        while not stop.is_set():
            if signal.exists() and not announced:
                announced = True
                if mode == "restart":
                    sock.close()
                    path.unlink()
                    replacement = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                    sock = replacement
                    sock.bind(str(path))
                    sock.settimeout(0.01)
                    signal.unlink()
                for monitor in monitors:
                    sock.sendto(b"<3>CTRL-EVENT-CONNECTED - Connection to fixture", monitor)
            try:
                request, client = sock.recvfrom(1024)
            except TimeoutError:
                continue
            requests.append(request)
            if request == b"ATTACH":
                monitors.add(client)
                sock.sendto(b"OK\n", client)
            elif request == b"DETACH":
                monitors.discard(client)
            elif request == b"STATUS":
                sock.sendto(STATUS if announced else b"wpa_state=DISCONNECTED\n", client)
            elif request == b"SIGNAL_POLL":
                sock.sendto(b"RSSI=-55\n", client)
            elif request == b"ADD_NETWORK":
                # Supplicant received the mutation. Do not send a reply.
                continue
            elif request == b"SCAN":
                sock.sendto(b"OK\n", client)
                for monitor in monitors:
                    sock.sendto(b"<3>CTRL-EVENT-SCAN-RESULTS", monitor)
            elif request == b"SCAN_RESULTS":
                sock.sendto(b"02:00:00:00:00:01\t2412\t-55\t[WPA2-PSK-CCMP]\tFixture\n", client)
            elif request == b"LIST_NETWORKS":
                sock.sendto(b"1\tFixture\tany\t[CURRENT]\n", client)
            elif mode == "configure":
                sock.sendto(b"OK\n", client)
            else:
                raise RuntimeError(f"unexpected control request {request!r}")
    except BaseException as error:
        errors.append(error)
    finally:
        if replacement is not None:
            replacement.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("runner", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    runner = args.runner[1:] if args.runner[:1] == ["--"] else args.runner
    with tempfile.TemporaryDirectory(prefix="sonix-wpa-") as directory:
        work = Path(directory)
        path, signal, cli = (work / name for name in ("control", "connected", "legacy"))
        count = work / "cli-count"
        cli.write_text(CLI)
        cli.chmod(0o700)
        env = dict(os.environ, SONIX_FIXTURE_CLI_COUNT=str(count))
        executable = work / "contract"
        build(args.cc, executable, path, cli)

        def run(mode):
            result = subprocess.run([*runner, executable, mode, signal], env=env, check=True, timeout=8,
                                    capture_output=True, text=True)
            print(f"{mode}: {result.stdout.strip()}")

        run("benchmark")
        assert count.read_text() == "." * 100
        count.unlink()

        for mode in ("benchmark", "mutation", "configure", "restart", "events"):
            requests, errors = [], []
            stop = threading.Event()
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as control:
                control.bind(str(path))
                control.settimeout(0.01)
                thread = threading.Thread(target=serve, args=(control, path, mode, signal, stop, requests, errors))
                thread.start()
                try:
                    run(mode)
                finally:
                    stop.set()
                    thread.join()
            path.unlink()
            if errors:
                raise errors[0]
            assert not count.exists()
            if mode == "benchmark":
                assert requests == [b"STATUS", b"SIGNAL_POLL"] * 50
            elif mode == "mutation":
                assert requests == [b"ADD_NETWORK", b"STATUS"]
            elif mode == "configure":
                assert requests == [b"LIST_NETWORKS", rb'SET_NETWORK 1 psk "sample #\\\" secret"',
                                    b"SET_NETWORK 1 key_mgmt WPA-PSK", b"ENABLE_NETWORK 1",
                                    b"SELECT_NETWORK 1", b"SAVE_CONFIG"]
            elif mode == "restart":
                assert requests == [b"STATUS", b"STATUS"]
            else:
                assert requests.count(b"SCAN") == 1 and requests.count(b"ATTACH") == 1

    print("PASS 100 fallback subprocesses replaced by zero, ambiguous commands not replayed, quoting, reconnect, wake and scan events delivered")


if __name__ == "__main__":
    main()
