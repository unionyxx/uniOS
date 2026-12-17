#!/usr/bin/env python3
"""List the command names of the native core utilities, one per line.

The names are read from the dispatch table in src/usr/coreutils/coreutils.c,
so the program and its staging always agree. The table must stay sorted.
"""

from __future__ import annotations

import re
import sys

TABLE = re.compile(r"\{\"([a-z0-9_\[\]-]+)\",\s*\"")


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: coreutils_commands.py <coreutils.c>", file=sys.stderr)
        return 2
    text = open(sys.argv[1], encoding="utf-8").read()
    try:
        start = text.index("static const Coreutil k_commands[]")
        end = text.index("};", start)
    except ValueError:
        print("coreutils_commands: dispatch table not found", file=sys.stderr)
        return 1
    names = TABLE.findall(text[start:end])
    if not names:
        print("coreutils_commands: no commands in the dispatch table", file=sys.stderr)
        return 1
    if names != sorted(names):
        print("coreutils_commands: the dispatch table is not sorted by name", file=sys.stderr)
        return 1
    print("\n".join(names))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
