#!/usr/bin/env python3
"""Write compile_commands.json for spa clang-tidy (demo_tidy_surface TU).

Invoked by `make compile-commands` / `make tidy`. Reads env:
  COMPDB, COMPDB_DIR, CXX, CXXFLAGS, TIDY_EXTRA, TIDY_SRC
"""
from __future__ import annotations

import json
import os
import shlex
import sys


def main() -> int:
    out = os.environ["COMPDB"]
    directory = os.environ["COMPDB_DIR"]
    cxx = os.environ["CXX"]
    base = shlex.split(os.environ["CXXFLAGS"])
    tidy_src = os.environ["TIDY_SRC"]
    tidy_extra = shlex.split(os.environ.get("TIDY_EXTRA", ""))

    cmd = [cxx] + base + tidy_extra + ["-c", tidy_src]
    entries = [
        {
            "directory": directory,
            "file": tidy_src,
            "arguments": cmd,
        }
    ]

    with open(out, "w", encoding="utf-8") as fh:
        json.dump(entries, fh, indent=2)
        fh.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
