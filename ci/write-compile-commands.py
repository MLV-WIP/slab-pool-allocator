#!/usr/bin/env python3
"""Write compile_commands.json for spa clang-tidy (demo_tidy_surface TU).

Invoked by `make compile-commands` / `make tidy`.

Env:
  COMPDB, COMPDB_DIR, TIDY_SRC

Argv after `--`:
  The compile command, already shell-split the same way a normal
  `$(CXX) $(CXXFLAGS) ... -c $(TIDY_SRC)` recipe is. Do not pass flag
  strings through a second shlex.split — that drops escapes such as
  `-DAPP_NAME=\\"spa\\"`.
"""
from __future__ import annotations

import json
import os
import sys


def main() -> int:
    if "--" not in sys.argv:
        print(
            "usage: write-compile-commands.py -- <compiler> [flags...] -c <src>",
            file=sys.stderr,
        )
        return 2

    cmd = sys.argv[sys.argv.index("--") + 1 :]
    if len(cmd) < 2:
        print("compile command after -- is empty", file=sys.stderr)
        return 2

    out = os.environ["COMPDB"]
    directory = os.environ["COMPDB_DIR"]
    tidy_src = os.environ["TIDY_SRC"]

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
