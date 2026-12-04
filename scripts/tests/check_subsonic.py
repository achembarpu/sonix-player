#!/usr/bin/env python3
"""Exercise the Sonix client against a loopback HTTPS fixture scoped to Aurral v3.1.0."""

from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import selectors
import socket
from socketserver import BaseRequestHandler, ThreadingUnixStreamServer
import ssl
import subprocess
import tempfile
import threading
from urllib.parse import parse_qs

REPO = Path(__file__).resolve().parents[2]
PLAYER = REPO / "sonix-player"
SONG = "song:name%3AArtist%20%26%20Title"
SECOND_SONG = "song:second"
USER = "fixture+listener"
PASSWORD = "fixture-secret"
TIME_MS = "1796000123000"


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send(self, body, mime="application/json", status=200, length=None):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.end_headers()
        self.wfile.write(body)

    def json(self, **payload):
        self.send(json.dumps({"subsonic-response": {
            "status": "ok", "version": "1.16.1", "type": "Aurral", "openSubsonic": True, **payload,
        }}).encode())

    def do_POST(self):
        form = {k: v[0] for k, v in parse_qs(
            self.rfile.read(int(self.headers["Content-Length"])).decode(), strict_parsing=True
        ).items()}
        assert self.headers["Content-Type"] == "application/x-www-form-urlencoded"
        assert "?" not in self.path and "p" not in form
        assert form["v"] == "1.16.1" and form["c"] == "Sonix" and form["f"] == "json"
        salt = form["s"]
        assert len(salt) == 32 and int(salt, 16)
        with self.server.state_lock:
            assert salt not in self.server.salts
            self.server.salts.add(salt)
        assert form["t"] == hashlib.md5((PASSWORD + salt).encode()).hexdigest()

        if self.path.startswith("/redirect/"):
            self.send_response(307)
            self.send_header("Location", "http://127.0.0.1:%d/leak" % self.server.server_port)
            self.end_headers()
            return
        assert self.path != "/leak"
        if form["u"] != USER:
            self.json(status="failed", error={"code": 41, "message": PASSWORD})
            return
        item = {"id": SONG, "title": "Café", "artist": "Fixture artist", "suffix": "flac", "duration": 120}
        if self.path.endswith("/ping.view"):
            self.json()
        elif self.path.endswith("/getAlbumList2.view"):
            assert form["offset"] == "30" and form["size"] == "30" and form["type"] == "alphabeticalByArtist"
            self.json(albumList2={"album": [{"id": "album:name%3A1", "name": "Café"}]})
        elif self.path.endswith("/getAlbum.view"):
            assert form["id"] == "album:name%3A1"
            self.json(album={"song": [item]})
        elif self.path.endswith("/getPlaylists.view"):
            self.json(playlists={"playlist": [{"id": "shared:one%3Atwo", "name": "Fixture playlist"}]})
        elif self.path.endswith("/getPlaylist.view"):
            assert form["id"] == "shared:one%3Atwo"
            self.json(playlist={"entry": [dict(item, id="flow-song:slow"), item, dict(item, id="shared-song:short")]})
        elif self.path.endswith("/stream.view"):
            assert form["format"] == "raw"
            if form["id"] == "flow-song:slow":
                self.server.release_slow.clear()
                self.send(b"a" * 600_000, "audio/flac", length=1_000_000)
                assert self.server.release_slow.wait(timeout=10)
            elif form["id"] == "shared-song:short":
                self.send(b"ab", "audio/flac", length=80)
            else:
                assert form["id"] == SONG
                self.server.release_slow.set()
                self.send(b"music", "audio/flac")
        elif self.path.endswith("/scrobble.view"):
            song = form["id"]
            item_retry = self.path.startswith("/item-retry/")
            assert song == SONG or (item_retry and song == SECOND_SONG)
            assert form["time"] == (TIME_MS if song == SONG else str(int(TIME_MS) + 1000))
            assert form["submission"] == "true"
            self.server.submissions.append(song)
            if item_retry and self.server.submissions == [SONG]:
                self.json(status="failed", error={"code": 50})
                return
            if self.path.startswith("/ambiguous/"):
                return  # The server may have inserted the event before the reply was lost.
            if self.path.startswith("/retry/") and len(self.server.submissions) == 1:
                self.send(b"", status=429)
                return
            self.json()
        else:
            raise AssertionError(self.path)


@contextmanager
def serve(cert, key, port=0):
    server = ThreadingHTTPServer(("127.0.0.1", port), Fixture)
    server.state_lock = threading.Lock()
    server.salts = set()
    server.submissions = []
    server.release_slow = threading.Event()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    server.sni = []
    context.set_servername_callback(lambda _, name, __: server.sni.append(name))
    server.socket = context.wrap_socket(server.socket, server_side=True)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server, f"https://localhost:{server.server_port}"
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


@contextmanager
def tailnet_bridge(path, hostname, backend_port, *, route=True, stall_first=None):
    gate = threading.Lock()

    class Tunnel(BaseRequestHandler):
        def handle(self):
            with self.request.makefile("rb", buffering=0) as request:
                assert request.readline() == b"POST /localapi/v0/sonix-dial HTTP/1.1\r\n"
                headers = {}
                while line := request.readline().strip():
                    key, value = line.split(b":", 1)
                    headers[key] = value.strip()
            assert headers[b"Dial-Host"] == hostname.encode()
            assert int(headers[b"Dial-Port"]) == backend_port
            with gate:
                stall = stall_first is not None and not stall_first.exists()
                if stall:
                    stall_first.touch()
            if stall:
                self.request.settimeout(4)
                assert self.request.recv(1) == b""
                return
            if not route:
                self.request.sendall(b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n")
                return
            with socket.create_connection(("127.0.0.1", backend_port), timeout=5) as origin:
                self.request.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: ts-dial\r\n\r\n")
                with selectors.DefaultSelector() as selector:
                    selector.register(self.request, selectors.EVENT_READ, origin)
                    selector.register(origin, selectors.EVENT_READ, self.request)
                    while events := selector.select(timeout=10):
                        for key, _ in events:
                            try:
                                data = key.fileobj.recv(65536)
                                if not data:
                                    return
                                key.data.sendall(data)
                            except (BrokenPipeError, ConnectionResetError):
                                return

    with ThreadingUnixStreamServer(str(path), Tunnel) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield
        finally:
            server.shutdown()
            thread.join()
    path.unlink()


def cert(work, name):
    key, cert_file = work / f"{name}.key", work / f"{name}.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                    "-subj", f"/CN={name}", "-addext", f"subjectAltName=DNS:{name}",
                    "-keyout", key, "-out", cert_file], check=True, stderr=subprocess.DEVNULL)
    return cert_file, key


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-subsonic-") as directory:
        work = Path(directory)
        exe = work / "contract"
        control = work / "tailscale.sock"
        sources = [
            "core/config", "core/json", "core/md5", "core/sha256", "net/http", "net/tls", "net/tailscale",
            "streaming/subsonic", "streaming/subsonicsession", "streaming/subsonicplay",
            "streaming/streamturn", "decode/growfile",
        ]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DTAILSCALE_SOCKET="{control}"', f'-DTAILSCALE_STATE_DIR="{work / "state"}"',
             f'-DTAILSCALE_DAEMON="{work / "missing-daemon"}"', "-D_FILE_OFFSET_BITS=64", "-DLV_CONF_INCLUDE_SIMPLE=1", "-I.", "-Ilvgl",
             REPO / "scripts/tests/subsonic_contract.c", *(f"src/system/{p}.c" for p in sources),
             "-pthread", "-ldl", "-o", exe], cwd=PLAYER, check=True,
        )
        right_cert, right_key = cert(work, "localhost")
        wrong_cert, wrong_key = cert(work, "wrong.invalid")
        settings = work / "device_config.ini"
        card = work / "card"
        card.mkdir()

        def run(mode, url, ca=right_cert, user=USER, tailnet=False):
            result = subprocess.run([exe, mode, url, ca, settings, card, user, str(int(tailnet))],
                                    capture_output=True, timeout=16, check=False)
            logs = result.stdout + result.stderr
            assert PASSWORD.encode() not in logs and b"&t=" not in logs and b"&s=" not in logs, logs
            if result.returncode:
                raise RuntimeError(f"{mode} exited {result.returncode}\n{logs.decode(errors='replace')}")

        with serve(right_cert, right_key) as (server, url):
            run("browse", url)
            run("auth-fail", url, user="other")
            run("redirect", url + "/redirect")
            run("tls-fail", url, ca=wrong_cert)
        with serve(wrong_cert, wrong_key) as (_, url):
            run("tls-fail", url, ca=wrong_cert)
        print("PASS TLS trust and hostname checks, form auth, redirects, library and playlists, raw transfer and cancellation")

        hostname = "fixture.sonix-test.ts.net"
        service_cert, service_key = cert(work, hostname)
        with serve(service_cert, service_key) as (server, _):
            port = server.server_port
            url = f"https://{hostname}:{port}"
            run("tailnet-offline", url, ca=service_cert, tailnet=True)
            with tailnet_bridge(control, hostname, port, route=False):
                run("tailnet-unrouted", url, ca=service_cert, tailnet=True)
            with tailnet_bridge(control, hostname, port, stall_first=Path(f"{settings}.stalled")):
                run("cancel-dial", url, ca=service_cert, tailnet=True)
            run("queue", url, ca=service_cert, tailnet=True)
            with tailnet_bridge(control, hostname, port):
                run("browse", url, ca=service_cert, tailnet=True)
                run("redirect", url + "/redirect", ca=service_cert, tailnet=True)
                run("tls-fail", url, ca=wrong_cert, tailnet=True)
                run("drain", url, ca=service_cert, tailnet=True)
                run("drain", url, ca=service_cert, tailnet=True)
                assert server.submissions == [SONG]
                assert server.sni and set(server.sni) == {hostname}
        with serve(wrong_cert, wrong_key) as (server, _):
            port = server.server_port
            with tailnet_bridge(control, hostname, port):
                run("tls-fail", f"https://{hostname}:{port}", ca=wrong_cert, tailnet=True)
        print("PASS tailnet-only routing, TLS and SNI, redirects, dial and stream cancellation, single listen after reconnect")
        Path(str(settings) + ".subsonic-listens").unlink(missing_ok=True)

        with socket.socket() as offline:
            offline.bind(("127.0.0.1", 0))
            port = offline.getsockname()[1]
            run("queue", f"https://localhost:{port}")
        with serve(right_cert, right_key, port) as (server, url):
            run("drain", url)
            assert server.submissions == [SONG]
            run("drain", url)
            assert server.submissions == [SONG]
        outbox = Path(str(settings) + ".subsonic-listens")
        assert outbox.stat().st_mode & 0o777 == 0o600
        assert PASSWORD.encode() not in outbox.read_bytes()
        outbox.unlink()

        with serve(right_cert, right_key) as (server, url):
            run("retry", url + "/retry")
            assert server.submissions == [SONG, SONG]
        outbox.unlink()

        with serve(right_cert, right_key) as (server, url):
            run("item-retry", url + "/item-retry")
            assert server.submissions == [SONG, SECOND_SONG, SONG], server.submissions
        outbox.unlink()

        with serve(right_cert, right_key) as (server, url):
            run("uncertain", url + "/ambiguous")
            run("uncertain-restart", url + "/ambiguous")
            assert server.submissions == [SONG]
        print("PASS durable offline delivery, server and per-listen retries, and no replay after an ambiguous reply")


if __name__ == "__main__":
    main()
