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
static const char *card, *config;
const char *config_path(void) { return config; }
const char *storage_sd_root(void) { return card; }
bool storage_sd_ready(void) { return true; }
bool storage_sd_writable(void) { return true; }
void wifi_get_status(wifi_status_t *out) {
    out->state = getenv("SONIX_FIXTURE_WIFI") ? WIFI_STATE_CONNECTED : WIFI_STATE_ON;
}
const char *tr(const char *text) { return text; }
const char *config_get(const char *section, const char *key, const char *fallback) {
    (void)section;
    (void)key;
    return fallback;
}
bool library_refresh_after_sync(const char *root, const char *scope, void (*finished)(bool)) {
    assert(!strcmp(root, card));
    assert(scope && strstr(scope, "/Music/Album"));
    assert(!finished);
    puts("indexed: Album");
    return true;
}
static bool playlists_only, scope_saved;
bool config_get_bool(const char *section, const char *key, bool fallback) {
    assert(!strcmp(section, "library_sync"));
    if (!strcmp(key, "playlists_only")) return scope_saved ? playlists_only : fallback;
    return fallback;
}
void config_set_bool(const char *section, const char *key, bool value) {
    assert(!strcmp(section, "library_sync"));
    assert(!strcmp(key, "playlists_only"));
    playlists_only = value;
    scope_saved = true;
}
bool config_save(void) { return true; }
int main(int argc, char **argv) {
    assert(argc == 3);
    card = argv[1]; config = argv[2];
    char source[256];
    if (getenv("SONIX_FIXTURE_DISCONNECT")) {
        assert(library_sync_address(source, sizeof(source)));
        assert(library_sync_forget_source());
        assert(!library_sync_address(source, sizeof(source)));
        return 0;
    }
    assert(library_sync_address(source, sizeof(source)));
    assert(!library_sync_save_source("https://different.example", ""));
    assert(library_sync_save_source(source, ""));
    assert(!library_sync_playlists_only());
    library_sync_set_playlists_only(!getenv("SONIX_FIXTURE_FULL_LIBRARY"));
    library_sync_start();
    for (int i = 0; i < 500 && library_sync_active(); ++i) {
        const char *status = library_sync_status();
        if (getenv("SONIX_FIXTURE_STOP_PREPARING") && status && !strcmp(status, "Preparing library…")) {
            library_sync_cancel();
        }
        usleep(10000);
    }
    const char *status = library_sync_status();
    if (status) puts(status);
    return library_sync_active();
}
'''


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    with tempfile.TemporaryDirectory(prefix="sonix-library-sync-") as temp:
        work = Path(temp)
        card = work / "card"
        managed = card / "Music"
        managed.mkdir(parents=True)
        kept = managed / "Keep.flac"
        kept.write_bytes(b"existing offline track")
        seed = f"A\tKeep.flac\t{digest(kept.read_bytes())}\t{kept.stat().st_size}\n".encode()
        receipt = managed / ".sonix-library-sync.tsv"
        receipt.write_bytes(seed)
        audio = bytes(range(256)) * 300
        playlist = b"#EXTM3U\n../Album/Track.flac\n../Keep.flac\n"
        reordered = b"#EXTM3U\n../Keep.flac\n../Album/Track.flac\n"
        manifest_path = "/rest/getLibrarySync.view"
        playlists_path = manifest_path + "?scope=playlists"
        file_path = "/rest/getLibrarySyncFile.view?sha256="
        tracks = f"A\tAlbum/Track.flac\t{digest(audio)}\t{len(audio)}\n".encode() + seed

        def catalog(playlist_data):
            return tracks + f"P\t_sonix_playlists/Latest.m3u\t{digest(playlist_data)}\t{len(playlist_data)}\n".encode()

        manifest = catalog(playlist)
        seen = []
        interrupted_manifest = False
        catalog_error = None
        pending_catalog = 0

        class Server(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                nonlocal interrupted_manifest, pending_catalog
                assert self.headers["Authorization"] == "Bearer fixture-token-of-adequate-length"
                if self.path in (playlists_path, manifest_path):
                    if catalog_error:
                        self.send_response(catalog_error)
                        self.end_headers()
                        return
                    if pending_catalog:
                        pending_catalog -= 1
                        self.send_response(202)
                        self.send_header("Content-Length", "0")
                        self.send_header("Retry-After", "2")
                        self.end_headers()
                        return
                    if self.headers.get("If-None-Match") == f'"{digest(manifest)}"':
                        self.send_response(304)
                        self.end_headers()
                        return
                    if seen and not interrupted_manifest:
                        interrupted_manifest = True
                        return
                    data = manifest
                elif self.path == file_path + digest(audio):
                    data = audio
                elif self.path == file_path + digest(playlist):
                    data = playlist
                elif self.path == file_path + digest(reordered):
                    data = reordered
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
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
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
            config = work / "device_config.ini"
            profile = f"https://127.0.0.1:{server.server_port}\nfixture-token-of-adequate-length\n".encode() + cert.read_bytes()
            source = work / "device_config.ini.aurral-source"
            source.touch(mode=0o600)
            source.write_bytes(profile)
            args = [client, card, config]
            try:
                def call(connected=True, full_library=False, stop_preparing=False, disconnect=False):
                    env = os.environ.copy()
                    env.pop("SONIX_FIXTURE_WIFI", None)
                    env.pop("SONIX_FIXTURE_FULL_LIBRARY", None)
                    env.pop("SONIX_FIXTURE_STOP_PREPARING", None)
                    env.pop("SONIX_FIXTURE_DISCONNECT", None)
                    if connected:
                        env["SONIX_FIXTURE_WIFI"] = "1"
                    if full_library:
                        env["SONIX_FIXTURE_FULL_LIBRARY"] = "1"
                    if stop_preparing:
                        env["SONIX_FIXTURE_STOP_PREPARING"] = "1"
                    if disconnect:
                        env["SONIX_FIXTURE_DISCONNECT"] = "1"
                    return subprocess.check_output(args, timeout=9, text=True, env=env)
                first = call(connected=False)
                assert source.stat().st_mode & 0o777 == 0o600
                assert "interrupted" in first and receipt.read_bytes() == seed
                assert not (managed / "_sonix_playlists/Latest.m3u").exists()
                assert (managed / ".sonix-library-sync.part").stat().st_size == 32768
                pending_catalog = 1
                second = call()
                assert "complete" in second and "indexed: Album" in second
                assert pending_catalog == 0
                assert (managed / "Album/Track.flac").read_bytes() == audio
                assert (managed / "_sonix_playlists/Latest.m3u").read_bytes() == playlist
                assert receipt.read_bytes() == manifest
                assert [offset for name, offset in seen if name == file_path + digest(audio)] == [
                    None, "bytes=32768-", "bytes=40960-", "bytes=40960-", "bytes=49152-",
                ]
                assert "up to date" in call()
                assert interrupted_manifest
                pending_catalog = 2
                assert "Sync stopped" in call(stop_preparing=True)
                assert pending_catalog == 1 and receipt.read_bytes() == manifest
                pending_catalog = 0
                manifest = catalog(reordered)
                previous_requests = len(seen)
                assert "complete" in call()
                assert seen[previous_requests:] == [(playlists_path, None), (file_path + digest(reordered), None)]
                assert (managed / "_sonix_playlists/Latest.m3u").read_bytes() == reordered
                catalog_error = 401
                assert "Check the API key" in call()
                assert receipt.read_bytes() == manifest
                catalog_error = 404
                assert "The server does not support Library Sync" in call()
                assert receipt.read_bytes() == manifest
                catalog_error = None
                manifest = b""
                assert "complete" in call()
                assert "up to date" in call()
                assert (managed / "_sonix_playlists/Latest.m3u").read_bytes() == reordered
                assert kept.read_bytes() == b"existing offline track"
                manifest = catalog(reordered)
                previous_requests = len(seen)
                assert "complete" in call(full_library=True)
                assert seen[previous_requests:] == [(manifest_path, None)]
                receipt.unlink()
                previous_requests = len(seen)
                assert "complete" in call(full_library=True)
                assert seen[previous_requests:] == [(manifest_path, None)]
                assert receipt.read_bytes() == manifest
                call(disconnect=True)
                assert not source.exists()
                assert (managed / "Album/Track.flac").read_bytes() == audio
                assert (managed / "_sonix_playlists/Latest.m3u").read_bytes() == reordered
            finally:
                server.shutdown()
                thread.join()
    print("PASS verified HTTPS, seeded track reuse, interrupted download resume, playlist publication and no-op")


if __name__ == "__main__":
    main()
