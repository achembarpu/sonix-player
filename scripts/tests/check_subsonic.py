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
import struct
import subprocess
import tempfile
import threading
import time
from urllib.parse import parse_qs

REPO = Path(__file__).resolve().parents[2]
PLAYER = REPO / "sonix-player"
SONG = "song:name%3AArtist%20%26%20Title"
SECOND_SONG = "song:second"
USER = "fixture+listener"
PASSWORD = "fixture-secret"
TIME_MS = "1796000123000"


def mp4_fixture(front, resume=False):
    """Build a sample-table fixture with known packets and a long media box."""
    def box(kind, data):
        return struct.pack(">I4s", 8 + len(data), kind) + data

    def words(*values):
        return struct.pack(f">{len(values)}I", *values)

    count = 24 if resume else 1
    stride = 128_000

    def index(offset):
        sample = box(b"alac", bytes(28) + box(b"alac", bytes(28)))
        tables = (box(b"stsd", words(0, 1) + sample) + box(b"stts", words(0, 1, count, 4096))
                  + box(b"stsz", words(0, 4, count)) + box(b"stsc", words(0, 1, 1, 1, 1))
                  + box(b"stco", words(0, count, *(offset + stride * i for i in range(count)))))
        media = (box(b"mdhd", words(0, 0, 0, 4096, count * 4096, 0))
                 + box(b"hdlr", bytes(8) + b"soun") + box(b"minf", box(b"stbl", tables)))
        return box(b"moov", box(b"trak", box(b"mdia", media)))

    head = box(b"ftyp", b"M4A ")
    audio = bytearray(b"song" + bytes(3_200_000))
    for i in range(1, count):
        audio[stride * i:stride * i + 4] = f"t{i:03d}".encode()
    body = box(b"mdat", audio)
    if front:
        return head + index(len(head) + len(index(0)) + 8) + body
    return head + body + index(len(head) + 8)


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

    def do_GET(self):
        assert self.path == "/network-fixture"
        body = b"network fixture"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def serve_mp4(self, mode):
        resume = mode.startswith("mp4-resume")
        data = mp4_fixture(front=mode == "mp4-front", resume=resume)
        start = 12 + 8 + 4 + 3_200_000
        stamp = "Wed, 01 Jan 2020 00:00:00 GMT"
        suffix = self.headers.get("Range")
        if suffix:
            resume_start = 12 + 8 + 6 * 128_000
            seeking = resume and suffix == f"bytes={resume_start}-"
            if seeking:
                start = resume_start
            elif mode == "mp4-resume-recover" and suffix == "bytes=96000-":
                start = 96_000
            assert mode != "mp4-front" and suffix == f"bytes={start}-"
            assert self.headers["If-Range"] == stamp
            self.send_response(206)
            first = start + (mode == "mp4-invalid-range" or (seeking and mode == "mp4-resume-reject"))
            self.send_header("Content-Range", f"bytes {first}-{len(data) - 1}/{len(data)}")
            data = data[start:]
        else:
            self.send_response(200)
        self.send_header("Content-Type", "audio/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Last-Modified", stamp)
        self.send_header("ETag", 'W/"synthetic-fixture"')
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if suffix:
            try:
                self.wfile.write(data)
            except (OSError, ssl.SSLError):
                pass  # The client closes ignored ranges and completed prefixes.
            return
        try:
            self.wfile.write(data[:96_000])
            if mode == "mp4-resume-recover":
                time.sleep(0.25)
                return
            time.sleep(2.5)  # Distinguish playable prefix from full download.
            self.wfile.write(data[96_000:])
        except (OSError, ssl.SSLError):
            pass

    def do_POST(self):
        form = {k: v[0] for k, v in parse_qs(
            self.rfile.read(int(self.headers["Content-Length"])).decode(), strict_parsing=True
        ).items()}
        assert self.headers["Content-Type"] == "application/x-www-form-urlencoded"
        assert "?" not in self.path and "p" not in form
        assert form["v"] == "1.16.1" and form["c"] == "Sonix" and form["f"] == "json"
        if self.path.startswith("/drip/"):
            parts = (b"HTTP/1.0 ", b"200 OK\r\n", b"Content-", b"Length: 2", b"\r\n", b"\r", b"\n", b"{}")
            try:
                for part in parts:
                    self.wfile.write(part)
                    threading.Event().wait(timeout=0.4)
            except (OSError, ssl.SSLError):
                pass
            return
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
            if self.path.startswith("/slow-headers/"):
                assert self.server.waiting_for_headers.wait(timeout=10)
            self.json()
        elif self.path.endswith("/getAlbumList2.view"):
            assert form["offset"] == "30" and form["size"] == "30" and form["type"] == "alphabeticalByArtist"
            self.json(albumList2={"album": [{"id": "album:name%3A1", "name": "Café"}]})
        elif self.path.endswith("/getAlbum.view"):
            assert form["id"] == "album:name%3A1"
            if self.path.startswith("/invalid-id/"):
                self.json(album={"song": [dict(item, id=SONG + chr(0) + "other")]})
            else:
                self.json(album={"song": [item]})
        elif self.path.endswith("/getPlaylists.view"):
            self.json(playlists={"playlist": [{"id": "shared:one%3Atwo", "name": "Fixture playlist"}]})
        elif self.path.endswith("/getPlaylist.view"):
            assert form["id"] == "shared:one%3Atwo"
            self.json(playlist={"entry": [dict(item, id="flow-song:slow"), item, dict(item, id="shared-song:short")]})
        elif self.path.endswith("/stream.view"):
            assert form["format"] == "raw"
            if self.path.startswith("/mp4-"):
                assert form["id"] == SONG
                self.serve_mp4(self.path.split("/")[1])
                return
            if form["id"] == "flow-song:slow":
                self.server.release_slow.clear()
                if self.path.startswith("/slow-headers/"):
                    self.server.waiting_for_headers.set()
                    assert self.server.release_slow.wait(timeout=10)
                    return
                self.send(b"a" * 600_000, "audio/flac", length=1_000_000)
                assert self.server.release_slow.wait(timeout=10)
            elif form["id"] == "shared-song:short":
                self.server.short_attempts += 1
                if self.server.short_attempts == 1:
                    self.send(b"ab", "audio/flac", length=80)
                else:
                    self.send(b"music", "audio/flac")
            else:
                assert form["id"] == SONG
                self.server.release_slow.set()
                if self.path.startswith(("/proxy-track/", "/proxy-track-short/", "/proxy-track-recover/")):
                    assert self.request_version == "HTTP/1.1"
                    self.protocol_version = "HTTP/1.1"
                    self.send_response(200)
                    self.send_header("Content-Type", "audio/mp4")
                    self.send_header("Transfer-Encoding", "chunked")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    with self.server.state_lock:
                        path = self.path.split("/")[1]
                        attempts = self.server.proxy_attempts.get(path, 0)
                        self.server.proxy_attempts[path] = attempts + 1
                    if path == "proxy-track-recover" and attempts == 0:
                        self.wfile.write(b"3\r\nold\r\n")
                        return
                    self.wfile.write(b"2\r\nmu\r\n3;fixture=1\r\nsic\r\n")
                    if path != "proxy-track-short":
                        self.wfile.write(b"0\r\nX-Fixture-Trailer: ok\r\n\r\n")
                else:
                    mime = "application/octet-stream; charset=binary" if self.path.startswith("/generic-mime/") else "audio/flac"
                    self.send(b"music", mime)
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
            ok = b'{"subsonic-response":{"status":"ok"}}'
            if self.path.startswith("/short-length/"):
                # Put the headers and body in one TLS write so the entire body
                # is already buffered even though Content-Length promises less.
                self.wfile.write(b"HTTP/1.0 200 OK\r\nContent-Length: 1\r\n\r\n" + ok)
                return
            if self.path.startswith(("/unfinished-chunked/", "/chunked/")):
                wire = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                wire += f"{len(ok):x}\r\n".encode() + ok + b"\r\n"
                if self.path.startswith("/chunked/"):
                    wire += b"0\r\n\r\n"
                self.wfile.write(wire)
                return
            if self.path.startswith("/invalid-trailer/"):
                wire = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                self.wfile.write(wire + f"{len(ok):x}\r\n".encode() + ok + b"\r\n0\r\n\x00not-a-trailer\r\n")
                return
            if self.path.startswith("/invalid-status/"):
                self.wfile.write(b"HTTP/1.0 200invalid\r\nContent-Length: " + str(len(ok)).encode() + b"\r\n\r\n" + ok)
                return
            if self.path.startswith("/fake-ok/"):
                self.send(b'{"subsonic-response":{"status":"ok\\u0000failed"}}')
                return
            if self.path.startswith("/conflicting-code/"):
                self.send(b'{"subsonic-response":{"status":"failed","error":{"code":50,"\\u0063ode":0}}}')
                return
            if self.path.startswith("/conflicting-status/"):
                self.send(b'{"subsonic-response":{"status":"ok","status":"failed"}}')
                return
            if self.path.startswith("/conflicting-envelope/"):
                self.send(b'{"subsonic-response":{"status":"ok"},"subsonic-response":{"status":"failed"}}')
                return
            if self.path.startswith("/kill-in-flight/"):
                self.server.submitted.set()
                assert self.server.release_slow.wait(timeout=10)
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
    server.short_attempts = 0
    server.proxy_attempts = {}
    server.submitted = threading.Event()
    server.release_slow = threading.Event()
    server.waiting_for_headers = threading.Event()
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
def tailnet_bridge(path, hostname, backend_port, *, route=True, stall_first=None, stall_tls=None, reply=None):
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
            with gate:
                stall = stall_tls is not None and not stall_tls.is_set()
                if stall:
                    stall_tls.set()
            if stall:
                self.request.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: ts-dial\r\n\r\n")
                self.request.settimeout(14)
                assert self.request.recv(4096).startswith(b"\x16\x03")  # TLS ClientHello, no POST.
                while self.request.recv(4096):
                    pass
                return
            if reply:
                try:
                    for part in reply:
                        self.request.sendall(part)
                        if len(reply) > 1:
                            threading.Event().wait(timeout=0.25)
                except (BrokenPipeError, ConnectionResetError):
                    pass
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
            "streaming/streamturn", "decode/growfile", "decode/mp4", "device/cardaddon",
        ]
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f'-DTAILSCALE_SOCKET="{control}"', f'-DTAILSCALE_STATE_DIR="{work / "state"}"',
             f'-DTAILSCALE_DAEMON="{work / "missing-daemon"}"', "-D_FILE_OFFSET_BITS=64", "-DLV_CONF_INCLUDE_SIMPLE=1", "-I.", "-Ilvgl",
             f'-DSUBSONIC_DATA_ROOT="{work}"', f'-DCARDADDON_STATE="{work / "addons"}"',
             f'-DCARDADDON_KEY="{work / "release.pem"}"',
             REPO / "scripts/tests/subsonic_contract.c", *(f"src/system/{p}.c" for p in sources),
             "-pthread", "-ldl", "-o", exe], cwd=PLAYER, check=True,
        )
        playcount = work / "playcount"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-DLV_CONF_INCLUDE_SIMPLE=1", "-I.", "-Ilvgl",
             "-Dclock_gettime=fixture_clock_gettime", "-Dtime=fixture_time",
             REPO / "scripts/tests/subsonic_playcount.c", "src/system/library/playcount.c",
             "-pthread", "-o", playcount], cwd=PLAYER, check=True,
        )
        subprocess.run([playcount], check=True, timeout=4)
        print("PASS Subsonic history counts playback progress and leaves direct ListenBrainz to other tracks")
        right_cert, right_key = cert(work, "localhost")
        wrong_cert, wrong_key = cert(work, "wrong.invalid")
        settings = work / "device_config.ini"
        def client_command(mode, url, ca=right_cert, user=USER, tailnet=False, card_path=None):
            if card_path is None:
                card_path = tempfile.mkdtemp(dir=work, prefix="card-")
            return [exe, mode, url, ca, settings, card_path, user, str(int(tailnet))]

        def run(mode, url, **options):
            command = client_command(mode, url, **options)
            result = subprocess.run(command,
                                    capture_output=True, timeout=16, check=False)
            logs = result.stdout + result.stderr
            assert PASSWORD.encode() not in logs and b"&t=" not in logs and b"&s=" not in logs, logs
            if result.returncode:
                raise RuntimeError(f"{mode} exited {result.returncode}\n{logs.decode(errors='replace')}")
            if mode.startswith("mp4-"):
                cached = list((Path(command[5]) / ".local/subsonic-stream").glob("*.m4a"))
                assert len(cached) == 1 and cached[0].read_bytes() == mp4_fixture(
                    mode == "mp4-front", mode.startswith("mp4-resume"))
                cached[0].unlink()
                print(result.stdout.decode().strip())

        def remember(mode):
            run(f"remember-{mode}", "https://music.fixture.invalid")

        credentials = work / "sonix-subsonic" / settings.name
        remember("absent")
        for action in ("sign-out", "reset", "opt-out"):
            remember("save")
            assert credentials.parent.stat().st_mode & 0o777 == 0o700
            assert credentials.stat().st_mode & 0o777 == 0o600
            remember("restore")
            remember(action)
            assert not credentials.exists()
            remember("absent")
        remember("save")
        credentials.chmod(0o644)
        remember("absent")
        credentials.chmod(0o600)
        moved = work / "saved-fixture"
        credentials.rename(moved)
        credentials.symlink_to(moved)
        remember("absent")
        credentials.unlink()
        moved.unlink()
        print("PASS opt-in Subsonic sign-in restores in a new process and clears on sign-out, reset or opt-out")

        with serve(right_cert, right_key) as (server, url):
            run("browse", url)
            run("http", url + "/network-fixture", tailnet=True)
            run("invalid-id", url + "/invalid-id")
            run("generic-mime", url + "/generic-mime")
            run("proxy-track", url + "/proxy-track")
            run("proxy-track-short", url + "/proxy-track-short")
            run("proxy-track-recover", url + "/proxy-track-recover")
            assert server.proxy_attempts == {"proxy-track": 1, "proxy-track-short": 2, "proxy-track-recover": 2}
            for mode in ("mp4-front", "mp4-tail", "mp4-invalid-range", "mp4-resume",
                         "mp4-resume-reject", "mp4-resume-recover"):
                run(mode, f"{url}/{mode}")
            run("drip", url + "/drip")
            run("cancel-before-headers", url + "/slow-headers")
            run("auth-fail", url, user="other")
            run("redirect", url + "/redirect")
            run("tls-fail", url, ca=wrong_cert)
            other = work / "outside-card"
            other_cache = other / "subsonic-stream"
            other_cache.mkdir(parents=True)
            outside_file = other_cache / "00000001-000.flac"
            outside_file.write_bytes(b"keep")
            for component in (".local", "subsonic-stream"):
                fake = work / f"card-{component}"
                fake.mkdir()
                if component == ".local":
                    (fake / ".local").symlink_to(other, target_is_directory=True)
                else:
                    (fake / ".local").mkdir()
                    (fake / ".local/subsonic-stream").symlink_to(other_cache, target_is_directory=True)
                run("bad-cache", url, card_path=fake)
                assert outside_file.read_bytes() == b"keep"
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
            upgrade = b"Upgrade: ts-dial\r\n\r\n"
            with tailnet_bridge(control, hostname, port, reply=[b"HTTP/1.1 101broken\r\n" + upgrade]):
                run("tailnet-offline", url, ca=service_cert, tailnet=True)
            drip = [b"HTTP/1.1 ", b"101 Switching ", b"Protocols\r\n",
                    b"X-Test: ", b"delayed\r\n", upgrade]
            with tailnet_bridge(control, hostname, port, reply=drip):
                run("tailnet-drip", url, ca=service_cert, tailnet=True)
            with tailnet_bridge(control, hostname, port, stall_first=Path(f"{settings}.stalled")):
                run("cancel-dial", url, ca=service_cert, tailnet=True)
            state_dir = work / "state"
            state_dir.mkdir(exist_ok=True)
            saved_identity = state_dir / "tailscaled.state"
            saved_identity.write_text('{"_profiles": "eyJ4Ijp7fX0="}')
            saved_identity.chmod(0o600)
            tls_stalled = threading.Event()
            with tailnet_bridge(control, hostname, port, stall_tls=tls_stalled):
                run("wake-tls", url, ca=service_cert, tailnet=True)
            assert tls_stalled.is_set()
            saved_identity.unlink()
            run("queue", url, ca=service_cert, tailnet=True)
            with tailnet_bridge(control, hostname, port):
                run("browse", url, ca=service_cert, tailnet=True)
                run("proxy-track", url + "/proxy-track", ca=service_cert, tailnet=True)
                run("proxy-track-short", url + "/proxy-track-short", ca=service_cert, tailnet=True)
                run("mp4-tail", url + "/mp4-tail", ca=service_cert, tailnet=True)
                run("http", url + "/network-fixture", ca=service_cert, tailnet=True)
                run("cancel-before-headers", url + "/slow-headers", ca=service_cert, tailnet=True)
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
        print("PASS tailnet-only routing, TLS and SNI, chunked audio, redirects, cancellation, single listen after reconnect")
        Path(str(settings) + ".subsonic-listens").unlink(missing_ok=True)

        with socket.socket() as offline:
            offline.bind(("127.0.0.1", 0))
            port = offline.getsockname()[1]
            run("queue", f"https://localhost:{port}")
        outbox = Path(str(settings) + ".subsonic-listens")
        with serve(right_cert, right_key, port) as (server, url):
            run("drain", url)
            assert server.submissions == [SONG]
            run("drain", url)
            assert server.submissions == [SONG]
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
        for prefix in ("short-length", "unfinished-chunked", "fake-ok", "invalid-trailer", "invalid-status",
                       "conflicting-code", "conflicting-status", "conflicting-envelope"):
            outbox.unlink()
            with serve(right_cert, right_key) as (server, url):
                run("uncertain", f"{url}/{prefix}")
                run("uncertain-restart", f"{url}/{prefix}")
                assert server.submissions == [SONG]

        outbox.unlink()
        with serve(right_cert, right_key) as (server, url):
            url += "/kill-in-flight"
            with subprocess.Popen(client_command("uncertain", url)) as client:
                try:
                    assert server.submitted.wait(timeout=5)
                finally:
                    client.kill()
                    server.release_slow.set()
            run("uncertain-restart", url)
            assert server.submissions == [SONG]

        outbox.unlink()
        with serve(right_cert, right_key) as (server, url):
            run("send", url + "/chunked")
            assert server.submissions == [SONG]
        with socket.socket() as offline:
            offline.bind(("127.0.0.1", 0))
            url = f"https://localhost:{offline.getsockname()[1]}"
            run("queue", url)
            stale = Path(str(outbox) + ".tmp")
            stale.write_bytes(b"discard")
            run("reset", url)
            assert not outbox.exists() and not stale.exists()
        print("PASS durable offline delivery, server and per-listen retries, and no replay after an ambiguous reply")


if __name__ == "__main__":
    main()
