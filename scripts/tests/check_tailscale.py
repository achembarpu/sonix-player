#!/usr/bin/env python3
"""Exercise the Linux Sonix daemon supervisor without a real tailnet."""

from pathlib import Path
import base64
import os
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]
FAKE_DAEMON = """#!/usr/bin/python3
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from socketserver import ThreadingUnixStreamServer
import json
import os
import sys
import time

args = dict(arg[2:].split("=", 1) for arg in sys.argv[1:] if "=" in arg)
state = Path(args["state"]).parent
(state / "daemon.pid").write_text(str(os.getpid()))
control = Path(args["socket"])
control.unlink(missing_ok=True)
login_pending = False

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        assert self.path == "/localapi/v0/sonix-status-v2"
        with (state / "status-polls").open("a") as polls:
            polls.write("1")
        if (state / "status-unavailable").exists():
            with (state / "status-errors").open("a") as errors:
                errors.write("1")
            self.send_error(503)
            return
        fail_once = state / "fail-status-once"
        if fail_once.exists():
            fail_once.unlink()
            (state / "starting-once").touch()
            self.send_error(503)
            return
        if (state / "hold-status").exists():
            (state / "status-held").touch()
            until = time.monotonic() + 10
            while (state / "hold-status").exists() and time.monotonic() < until:
                time.sleep(0.01)
        authorized = (state / "approved").exists()
        starting_once = state / "starting-once"
        starting = starting_once.exists()
        starting_once.unlink(missing_ok=True)
        # The URL may arrive while the backend still reports Starting.
        body = json.dumps({
            "BackendState": "Running" if authorized else "Starting" if login_pending or starting else "NeedsLogin",
            "AuthURL": "https://login.tailscale.com/a/fixture-only" if login_pending and not authorized else "",
            "HasIdentity": authorized,
            "DNSName": "r1.fixture.ts.net." if authorized else "",
            "IPv4": "100.64.0.10" if authorized else "",
            "IPv6": "fd7a:115c:a1e0::10" if authorized else "",
        }).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        global login_pending
        if self.path == "/localapi/v0/sonix-dial":
            ready = (state / "dial-ready").exists()
            if not ready:
                (state / "dial-failed").touch()
            self.send_response(101 if ready else 503)
            if ready:
                self.send_header("Upgrade", "ts-dial")
            self.end_headers()
            return
        if self.path == "/localapi/v0/sonix-network-changed":
            assert self.headers["Content-Length"] == "0"
            with (state / "rebinds").open("a") as log:
                log.write("1")
            hold = state / "hold-rebind"
            if hold.exists():
                (state / "rebind-held").touch()
                deadline = time.monotonic() + 1.8
                while hold.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
            self.send_response(204)
            self.end_headers()
            return
        if self.path == "/localapi/v0/sonix-transfer":
            on = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["On"]
            if on:
                (state / "transfer-live").touch()
            else:
                (state / "transfer-live").unlink(missing_ok=True)
            lost = state / "transfer-lost-response"
            body = json.dumps({"URL": "https://r1.fixture.ts.net" if on else ""}).encode()
            self.send_response(200)
            if lost.exists() and on:
                lost.unlink()
                self.end_headers()
                return
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/localapi/v0/start":
            assert json.loads(self.rfile.read(int(self.headers["Content-Length"]))) == {
                "UpdatePrefs": {"WantRunning": True, "ShieldsUp": True},
            }
            reply = 204
        else:
            assert self.path == "/localapi/v0/login-interactive"
            with (state / "login-attempts").open("a") as attempts:
                attempts.write("1")
            login_pending = (state / "allow-login").exists()
            reply = 204 if login_pending else 503
        self.send_response(reply)
        self.end_headers()

with ThreadingUnixStreamServer(str(control), Handler) as server:
    server.serve_forever()
"""


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-tailscale-") as directory:
        work = Path(directory)
        state, run, daemon = work / "state", work / "run", work / "daemon"
        daemon.write_text(FAKE_DAEMON)
        daemon.chmod(0o700)
        exe = work / "lifecycle"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DFIXTURE_STATE="{state}"', f'-DTAILSCALE_STATE_DIR="{state}"',
             f'-DTAILSCALE_RUN_DIR="{run}"', f'-DTAILSCALE_DAEMON="{daemon}"',
             f'-DCARDADDON_STATE="{work / "addons"}"', f'-DCARDADDON_KEY="{work / "release.pem"}"', "-I.",
             REPO / "scripts/tests/tailscale_lifecycle.c", "src/system/net/tailscale.c",
             "src/system/device/cardaddon.c", "src/system/core/sha256.c",
             "src/system/core/config.c", "src/system/core/json.c", "-pthread", "-ldl", "-o", exe],
            cwd=REPO / "sonix-player", check=True,
        )
        state.mkdir(mode=0o700)
        store = state / "tailscaled.state"
        keys = base64.b64encode(b'{"beef":{"ID":"beef"}}').decode()
        store.write_text('{"_profiles":"' + keys + '"}')
        store.chmod(0o600)
        subprocess.run([exe, "disabled-saved", work / "settings-disabled.ini"], check=True, timeout=5)
        store.unlink()
        state.rmdir()
        for mode in ("lifecycle", "interrupted-forget", "rollback"):
            if mode != "rollback":
                (state / "tka-profiles" / "fixture").mkdir(parents=True, mode=0o700)
                (state / "certs").mkdir(mode=0o700)
                state.chmod(0o700)
                for name in ("tailscaled.state", "tailscaled.state.tmp42", "unrelated", "certs/fixture.key",
                             "tka-profiles/fixture/chain"):
                    (state / name).write_text("fixture, contains no credentials\n")
                    (state / name).chmod(0o600)
            if mode == "interrupted-forget":
                (state / "daemon.pid").unlink()
                (state / "forget-pending").touch()
            if mode == "rollback":
                daemon.unlink()
            result = subprocess.run([exe, mode, work / f"settings-{mode}.ini"], timeout=40)
            if result.returncode:
                raise RuntimeError(f"Tailscale lifecycle check failed in {mode}")
        print("PASS listener isolation, enrollment retry, rapid toggle, Wi-Fi wake, cancellable tunnel retry, "
              "status-poll failure without replacing an established daemon, "
              "transfer rollback and card release, identity removal with a settings write failure, "
              "interrupted removal, shutdown and rollback")


if __name__ == "__main__":
    main()
