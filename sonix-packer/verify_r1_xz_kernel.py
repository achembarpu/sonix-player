#!/usr/bin/env python3
"""Check the experimental R1 kernel before pairing it with an XZ rootfs."""

import hashlib
import re
import struct
import sys
import zlib
from pathlib import Path


UIMAGE = struct.Struct(">7I4B32s")
KERNEL_MAX = 0x500000
LOAD_ADDRESS = 0x80F00000
VMLINUX_BASE = 0x80010000
# Device tree embedded in the current Sonix xImage-R1.
R1_DTB_SHA256 = "8e99b1a2a0b18c18ba4bfd7240689c570a629e665147249ac2d2095974b33751"


def kernel_payload(image):
    if not UIMAGE.size <= len(image) <= KERNEL_MAX:
        raise ValueError("uImage size falls outside the R1 kernel partition limit")
    magic, header_crc, _, size, load, entry, data_crc, os, arch, kind, comp, _ = UIMAGE.unpack_from(image)
    header = image[:4] + bytes(4) + image[8:UIMAGE.size]
    payload = image[UIMAGE.size:]
    if magic != 0x27051956 or (os, arch, kind, comp) != (5, 5, 2, 0):
        raise ValueError("expected a Linux MIPS kernel with the Sonix uImage boot wrapper")
    if (load, entry) != (LOAD_ADDRESS, LOAD_ADDRESS):
        raise ValueError("uImage load or entry address differs from the R1 kernel")
    if len(payload) != size or zlib.crc32(header) != header_crc or zlib.crc32(payload) != data_crc:
        raise ValueError("uImage size or CRC does not match the header")
    for marker in re.finditer(rb"\x1f\x8b\x08", payload):
        decoder = zlib.decompressobj(wbits=31)
        try:
            data = decoder.decompress(payload[marker.start():], 16 * 1024 * 1024)
        except zlib.error:
            continue
        if decoder.eof and b"Linux version 4.4.94-sonix " in data:
            return data
    raise ValueError("could not find the gzip-wrapped 4.4.94-sonix kernel")


def compiled_decoder(kernel, identifier, name):
    # Linux 4.4 squashfs_decompressor has four callbacks, then id, name and
    # supported. An unsupported descriptor still carries the id and name.
    for label in re.finditer(re.escape(name + b"\0"), kernel):
        fields = struct.pack("<3I", identifier, VMLINUX_BASE + label.start(), 1)
        for match in re.finditer(re.escape(fields), kernel):
            start = match.start() - 16
            if start < 0 or start % 4:
                continue
            init, _, free, decode = struct.unpack_from("<4I", kernel, start)
            if all(VMLINUX_BASE <= p < VMLINUX_BASE + len(kernel) and p % 4 == 0 for p in (init, free, decode)):
                return True
    return False


def check_kernel(image):
    kernel = kernel_payload(image)
    for marker in re.finditer(rb"\xd0\x0d\xfe\xed", kernel):
        start = marker.start()
        if start + 8 <= len(kernel):
            size, = struct.unpack_from(">I", kernel, start + 4)
            if 40 <= size <= 512 * 1024 and start + size <= len(kernel):
                if hashlib.sha256(kernel[start:start + size]).hexdigest() == R1_DTB_SHA256:
                    break
    else:
        raise ValueError("kernel does not contain the device tree from the current Sonix R1 xImage")

    _, marker, payload = kernel.partition(b"IKCFG_ST")
    if not marker:
        raise ValueError("kernel lacks an embedded config (CONFIG_IKCONFIG=y required)")
    config = zlib.decompressobj(wbits=31)
    lines = set(config.decompress(payload, 1024 * 1024).splitlines())
    if not config.eof or not config.unused_data.startswith(b"IKCFG_ED"):
        raise ValueError("kernel has an invalid embedded config")
    for option in ("SQUASHFS", "SQUASHFS_XZ", "SQUASHFS_LZO", "CPU_MIPS32_R2", "32BIT", "MODULES", "MODULE_UNLOAD", "PREEMPT"):
        if f"CONFIG_{option}=y".encode() not in lines:
            raise ValueError(f"kernel config must set CONFIG_{option}=y")
    for option in ("MODVERSIONS", "SMP"):
        if f"CONFIG_{option}=y".encode() in lines:
            raise ValueError(f"CONFIG_{option} changes the R1 module ABI")
    for identifier, name in ((3, b"lzo"), (4, b"xz")):
        if not compiled_decoder(kernel, identifier, name):
            raise ValueError(f"no enabled {name.decode()} SquashFS decoder found in the kernel")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: verify_r1_xz_kernel.py xImage-R1")
    try:
        image = Path(sys.argv[1])
        if image.stat().st_size > KERNEL_MAX:
            raise ValueError("uImage is larger than the R1 kernel partition")
        check_kernel(image.read_bytes())
    except (OSError, ValueError, zlib.error) as error:
        sys.exit(f"R1 XZ kernel check failed: {error}")
    print("R1 xImage passed the boot header, device tree and XZ/LZO config checks")
