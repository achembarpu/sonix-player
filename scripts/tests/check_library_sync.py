#!/usr/bin/env python3
"""Exercise the native downloader over TLS with an interrupted file and a seeded card."""

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
from pathlib import Path
import ssl
import subprocess
import tempfile
from threading import Thread

REPO = Path(__file__).resolve().parents[2]
HARNESS = r'''
#include "src/system/net/librarysync.h"
#include "src/system/net/wifi.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const char *card, *url, *cert;
const char *storage_sd_root(void) { return card; }
bool storage_sd_ready(void) { return true; }
bool storage_sd_writable(void) { return true; }
void wifi_get_status(wifi_status_t *out) {
    out->state = getenv("SONIX_FIXTURE_WIFI") ? WIFI_STATE_CONNECTED : WIFI_STATE_ON;
}
const char *tr(const char *text) { return text; }
const char *config_get(const char *section, const char *key, const char *fallback) {
    if (!strcmp(section, "network") && !strcmp(key, "ca_bundle")) return cert;
    if (!strcmp(section, "library_sync")) {
        return !strcmp(key, "url") ? url : "fixture-token-of-adequate-length";
    }
    return fallback;
}
bool library_refresh_after_sync(const char *root, const char *scope, void (*finished)(bool)) {
    assert(!strcmp(root, card));
    assert(scope && strstr(scope, "/Syncthing Music/Album"));
    assert(!finished);
    puts("indexed: Album");
    return true;
}
void gui_notify_popup(const char *text) { puts(text); }
int main(int argc, char **argv) {
    assert(argc == 4);
    card = argv[1]; url = argv[2]; cert = argv[3];
    library_sync_start();
    for (int i = 0; i < 500 && library_sync_active(); ++i) usleep(10000);
    return library_sync_active();
}
'''


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-library-sync-") as temp:
        work = Path(temp)
        card = work / "card"
        managed = card / "Syncthing Music"
        managed.mkdir(parents=True)
        kept = managed / "Keep.flac"
        kept.write_bytes(b"existing offline track")
        seed = f"A\tKeep.flac\t{digest(kept.read_bytes())}\t{kept.stat().st_size}\n".encode()
        receipt = managed / ".sonix-library-sync.tsv"
        receipt.write_bytes(seed)
        audio = bytes(range(256)) * 300
        alternate = b"#EXTM3U\n../Album/Track.flac\n"
        manifest = (f"A\tAlbum/Track.flac\t{digest(audio)}\t{len(audio)}\n".encode() + seed +
                    f"P\t_sonix_playlists/Latest.m3u\t{digest(alternate)}\t{len(alternate)}\n".encode())
        seen = []
        interrupted_manifest = False

        class Server(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                nonlocal interrupted_manifest
                assert self.headers["Authorization"] == "Bearer fixture-token-of-adequate-length"
                if self.path == "/manifest":
                    if self.headers.get("If-None-Match") == f'"{digest(manifest)}"':
                        self.send_response(304)
                        self.end_headers()
                        return
                    if seen and not interrupted_manifest:
                        interrupted_manifest = True
                        return
                    data = manifest
                elif self.path == "/file/" + digest(audio):
                    data = audio
                elif self.path == "/file/" + digest(alternate):
                    data = alternate
                else:
                    raise AssertionError("unchanged track requested")
                etag = f'"{digest(data)}"'
                requested = self.headers.get("Range")
                seen.append((self.path, requested))
                start = int(requested.removeprefix("bytes=").removesuffix("-")) if requested else 0
                if data == audio and start == 40960 and seen.count((self.path, requested)) == 1:
                    return  # Wi-Fi stays up, but this request loses its connection before the headers.
                self.send_response(206 if requested else 200)
                self.send_header("ETag", etag)
                self.send_header("Content-Length", str(len(data) - start))
                if requested:
                    assert self.headers.get("If-Range") == etag
                    self.send_header("Content-Range", f"bytes {start}-{len(data)-1}/{len(data)}")
                self.end_headers()
                if data == audio and not requested:
                    self.wfile.write(audio[:32768])
                    self.wfile.flush()
                    return
                if data == audio and start == 32768:
                    self.wfile.write(audio[start:start + 8192])
                    self.wfile.flush()
                    return
                if data == audio and start == 40960:
                    self.wfile.write(audio[start:start + 8192])
                    self.wfile.flush()
                    return
                self.wfile.write(data[start:])

        cert, key = work / "cert.pem", work / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                        "-keyout", key, "-out", cert], capture_output=True, check=True)
        (work / "client.c").write_text(HARNESS)
        client = work / "client"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I.",
                        work / "client.c", "src/system/net/librarysync.c", "src/system/net/http.c",
                        "src/system/net/tls.c", "src/system/core/sha256.c", "-pthread", "-ldl", "-o", client],
                       check=True, cwd=REPO / "sonix-player")
        with HTTPServer(("127.0.0.1", 0), Server) as server:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, key)
            server.socket = context.wrap_socket(server.socket, server_side=True)
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            args = [client, card, f"https://localhost:{server.server_port}", cert]
            try:
                def call(connected=True):
                    env = os.environ.copy()
                    env.pop("SONIX_FIXTURE_WIFI", None)
                    if connected:
                        env["SONIX_FIXTURE_WIFI"] = "1"
                    return subprocess.check_output(args, timeout=9, text=True, env=env)
                first = call(connected=False)
                assert "interrupted" in first and receipt.read_bytes() == seed
                assert not (managed / "_sonix_playlists/Latest.m3u").exists()
                assert (managed / ".sonix-library-sync.part").stat().st_size == 32768
                second = call()
                assert "complete" in second and "indexed: Album" in second
                assert (managed / "Album/Track.flac").read_bytes() == audio
                assert (managed / "_sonix_playlists/Latest.m3u").read_bytes() == alternate
                assert receipt.read_bytes() == manifest
                assert [offset for name, offset in seen if name == "/file/" + digest(audio)] == [
                    None, "bytes=32768-", "bytes=40960-", "bytes=40960-", "bytes=49152-",
                ]
                assert "up to date" in call()
                assert interrupted_manifest
            finally:
                server.shutdown()
                thread.join()
    print("PASS verified HTTPS, seeded track reuse, interrupted download resume, playlist publication and no-op")


if __name__ == "__main__":
    main()
