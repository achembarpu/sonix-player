#!/usr/bin/env python3
"""Check thumbnail storage, migration, compatibility, and local cache cost."""

import os
from pathlib import Path
import subprocess
import tempfile


def main():
    repo = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="sonix-thumbcache-") as directory:
        work = Path(directory)
        probe = work / "thumbcache"
        subprocess.run(
            [
                os.environ.get("CC", "cc"), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-I.",
                repo / "scripts/tests/thumbcache_contract.c",
                "src/system/db/thumbcache.c", "src/system/db/sqlite3_impl.c", "-lpthread", "-ldl", "-lm",
                "-o", probe,
            ],
            cwd=repo / "sonix-player", check=True,
        )
        subprocess.run([probe, work / "old.sqlite", work / "compact.sqlite"], check=True, timeout=60)


if __name__ == "__main__":
    main()
