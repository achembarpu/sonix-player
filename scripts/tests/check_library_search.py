#!/usr/bin/env python3
"""Exercise folded library search, ordered results and reader cancellation."""

import os
from pathlib import Path
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]

with tempfile.TemporaryDirectory(prefix="sonix-library-search-") as temporary:
    work = Path(temporary)
    test = work / "library-search"
    subprocess.run(
        [os.environ.get("CC", "cc"), "-O2", "-std=gnu11", "-ffunction-sections",
         "-fdata-sections", "-I.", REPO / "scripts/tests/library_search_contract.c",
         "src/system/db/sqlite3_impl.c", "-Wl,--gc-sections", "-pthread", "-ldl", "-lm",
         "-o", test], cwd=REPO / "sonix-player", check=True,
    )
    subprocess.run([test, work / "fixture.db"], check=True, timeout=30)
    print("PASS library search results, ordering, literal wildcards and reader cancellation")
