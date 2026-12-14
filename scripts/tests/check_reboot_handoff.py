#!/usr/bin/env python3
"""Exercise the device update handoff on Linux with simulated NAND and init."""

import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory(prefix="sonix-reboot-") as temp:
    fixture = Path(temp)
    runner = fixture / "reboot_handoff"
    subprocess.run(
        [
            "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I.",
            str(root / "scripts/tests/reboot_handoff_contract.c"),
            "src/system/device/firmware.c", "src/system/device/restart.c",
            "-Wl,--wrap=fopen,--wrap=open,--wrap=system,--wrap=sync", "-o", str(runner),
        ],
        cwd=root / "sonix-player", check=True,
    )
    subprocess.run([runner, fixture], check=True)
