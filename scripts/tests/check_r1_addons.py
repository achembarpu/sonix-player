#!/usr/bin/env python3
"""Exercise the host and player verification of an R1 add-on replacement."""

import os
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]
TOOL = REPO / "scripts/r1/prepare-r1-card"
SOURCE = """
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "src/system/device/cardaddon.h"
bool storage_sd_ready(void) { return true; }
const char *storage_sd_root(void) { return TEST_CARD; }
int __real_fstatvfs(int fd, struct statvfs *space);
int __wrap_fstatvfs(int fd, struct statvfs *space) {
    static unsigned calls;
    const char *limit = getenv("SONIX_TEST_SPACE");
    if (limit && ++calls >= strtoul(limit, NULL, 10)) {
        *space = (struct statvfs){.f_frsize = 4096, .f_bavail = 2};
        return 0;
    }
    return __real_fstatvfs(fd, space);
}
ssize_t __real_write(int fd, const void *data, size_t count);
ssize_t __wrap_write(int fd, const void *data, size_t count) {
    static bool partial;
    if (getenv("SONIX_TEST_PARTIAL_WRITE")) {
        if (partial) {
            errno = ENOSPC;
            return -1;
        }
        partial = true;
        if (count > 8) {
            count = 8;
        }
    }
    return __real_write(fd, data, count);
}
static bool prepare(void *context) {
    unsigned *calls = context;
    ++*calls;
    return true;
}
int main(void) {
    unsigned calls = 0;
    cardaddon_result_t result = cardaddon_install(CARDADDON_SYNCTHING, 0, prepare, &calls);
    assert(calls == (result == CARDADDON_OK ? 1u : 0u));
    return result == CARDADDON_OK ? 0 : result == CARDADDON_NO_SPACE ? 2 : 1;
}
"""


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def main():
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        card, addons, home = (root / name for name in ("card", "addons", "home"))
        for directory in (card, addons, home):
            directory.mkdir(mode=0o700)
        key, pub, bundle, image = (root / name for name in ("private.pem", "release.pem", "bundle", "image"))
        run("openssl", "genpkey", "-algorithm", "ED25519", "-out", key)
        run("openssl", "pkey", "-in", key, "-pubout", "-out", pub)
        image.write_bytes(b"hsqs" + b"\0" * 508)
        ota = root / "firmware"
        ota.write_bytes(b"disposable test OTA")
        fonts = root / "fonts"
        fonts.mkdir()
        for name in ("japanese-bold.otf", "korean-bold.otf", "Bookerly-Regular.ttf", "Bookerly-Italic.ttf",
                     "Bookerly-Bold.ttf", "Bookerly-BoldItalic.ttf"):
            (fonts / name).write_bytes(name.encode())
        run(TOOL, "seal", bundle, "--key", key, "--firmware", ota, "--syncthing", image, "--fonts", fonts)
        stage = (TOOL, "stage", bundle, card, "--key", pub, "--device", "r1-broadcom")
        run(*stage)
        assert (card / "r1.upt").read_bytes() == ota.read_bytes()
        for face in fonts.iterdir():
            assert (card / ".local/fonts/sonix" / face.name).read_bytes() == face.read_bytes()

        fixture, exe = root / "fixture.c", root / "fixture"
        fixture.write_text(SOURCE)
        run(os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I.",
            f'-DCARDADDON_KEY="{pub}"', f'-DCARDADDON_STATE="{addons}"', f'-DTEST_CARD="{card}"',
            f'-DSYNCTHING_HOME="{home}"', fixture, "src/system/device/cardaddon.c",
            "src/system/core/sha256.c", "-Wl,--wrap=fstatvfs,--wrap=write", "-ldl", "-o", exe, cwd=REPO / "sonix-player")

        legacy, identity = home / "syncthing", home / "key.pem"
        legacy.write_bytes(b"installed executable")
        identity.write_bytes(b"fixture device credential")
        staged = card / "Syncthing Setup/syncthing.squashfs"
        staged.write_bytes(b"hsqs" + b"\1" * 508)
        assert subprocess.run([exe]).returncode == 1
        assert legacy.read_bytes() == b"installed executable"

        signed = bundle / "syncthing.squashfs.sig"
        signature = signed.read_bytes()
        signed.write_bytes(bytes([signature[0] ^ 1]) + signature[1:])
        assert subprocess.run(stage, capture_output=True).returncode == 1
        assert staged.read_bytes() != image.read_bytes()

        signed.write_bytes(signature)
        run(*stage, "--only", "syncthing")
        installed = addons / "syncthing.squashfs"
        installed.write_bytes(b"hsqs previous installed image")
        installed.chmod(0o600)
        # Reject both an initial shortfall and a later space decrease before
        # publishing, without touching either form of the existing executable.
        conditions = ({"SONIX_TEST_SPACE": "1"}, {"SONIX_TEST_SPACE": "2"}, {"SONIX_TEST_PARTIAL_WRITE": "1"})
        for condition in conditions:
            env = dict(os.environ, **condition)
            assert subprocess.run([exe], env=env).returncode == 2
            assert installed.read_bytes() == b"hsqs previous installed image"
            assert legacy.read_bytes() == b"installed executable"
            assert not (addons / ".syncthing.squashfs.new").exists()
        run(exe)
        run(exe)
        assert (addons / "syncthing.squashfs").read_bytes() == image.read_bytes()
        assert (addons / "syncthing.squashfs").stat().st_mode & 0o777 == 0o600
        assert not legacy.exists()
        assert identity.read_bytes() == b"fixture device credential"

    print("PASS signed staging, low-space and corruption rejection, replacement and preserved identity")


if __name__ == "__main__":
    main()
