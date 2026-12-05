#!/usr/bin/env python3
"""Write compile_commands.json for spa clang-tidy (tester + demos).

Invoked by `make compile-commands` / `make tidy`. Reads env:
  COMPDB, COMPDB_DIR, CXX, CXXFLAGS, TESTER_EXTRA, TESTER_SRC, DEMO_SRCS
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
    tester = os.environ["TESTER_SRC"]
    tester_extra = shlex.split(os.environ.get("TESTER_EXTRA", ""))
    demos = shlex.split(os.environ.get("DEMO_SRCS", ""))

    entries: list[dict] = []

    def add(path: str, extra: list[str]) -> None:
        entries.append(
            {
                "directory": directory,
                "file": path,
                "arguments": [cxx] + base + extra + ["-c", path],
            }
        )

    add(tester, tester_extra)
    for path in demos:
        add(path, [])

    with open(out, "w", encoding="utf-8") as fh:
        json.dump(entries, fh, indent=2)
        fh.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
