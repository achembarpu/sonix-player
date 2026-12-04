#!/usr/bin/env python3
"""Exercise the experimental kernel preflight using in-memory uImage fixtures."""

import gzip
import runpy
import struct
import zlib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
PACKER = ROOT / "sonix-packer"
check = runpy.run_path(str(PACKER / "verify_r1_xz_kernel.py"))
baseline = (PACKER / "kernel/xImage-R1").read_bytes()
kernel = check["kernel_payload"](baseline)
header = check["UIMAGE"]


def fixture(raw):
    fields = list(header.unpack_from(baseline))
    payload = gzip.compress(raw, compresslevel=1, mtime=0)
    fields[1], fields[3], fields[6] = 0, len(payload), zlib.crc32(payload)
    fields[1] = zlib.crc32(header.pack(*fields))
    return header.pack(*fields) + payload


def rejects(image, reason):
    try:
        check["check_kernel"](image)
    except ValueError as error:
        assert reason in str(error), error
    else:
        raise AssertionError(f"kernel accepted despite {reason}")


rejects(baseline, "lacks an embedded config")
rejects(baseline[:-1], "size or CRC")
assert check["compiled_decoder"](kernel, 3, b"lzo")
assert not check["compiled_decoder"](kernel, 4, b"xz")

options = ("SQUASHFS", "SQUASHFS_XZ", "SQUASHFS_LZO", "CPU_MIPS32_R2", "32BIT", "MODULES", "MODULE_UNLOAD", "PREEMPT")
config = b"".join(f"CONFIG_{option}=y\n".encode() for option in options)
embedded = b"IKCFG_ST" + gzip.compress(config) + b"IKCFG_ED"
rejects(fixture(kernel + embedded), "no enabled xz SquashFS decoder")

# Add a descriptor to exercise the success path. This in-memory fixture
# represents the verifier's input structure and cannot boot.
padded = kernel + bytes(-len(kernel) % 4)
base = check["VMLINUX_BASE"]
descriptor = struct.pack("<7I", base + 4, base + 8, base + 12, base + 16, 4, base + len(padded) + 28, 1)
check["check_kernel"](fixture(padded + descriptor + b"xz\0" + embedded))
print("R1 kernel preflight passed the header, config and compiled decoder checks")
