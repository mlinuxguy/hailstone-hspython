#!/usr/bin/env python3
"""Refuse a staged HSPython package that a player's machine could not load, or that carries what its notices rule out.

    tools/check_package.py <stage-dir> [...]

Every library in the folder is read, whatever its platform, so a Linux package is checked on Windows too:
  - no ELF library may need a newer glibc or libstdc++ than Ubuntu 24.04 has, which the client's Linux builds run on;
  - none may contain OpenSSL (Apache-2.0, not compatible with GPL-2.0-only) or SQLite, which THIRD_PARTY_NOTICES.txt
    says are not in the package.
"""

import os
import re
import sys

NEWEST = {b"GLIBC": (2, 39), b"GLIBCXX": (3, 4, 33), b"CXXABI": (1, 3, 15)}  # Ubuntu 24.04
SYMBOL_VERSION = re.compile(rb"\b(GLIBC|GLIBCXX|CXXABI)_([0-9]+(?:\.[0-9]+)+)\0")
UNWANTED = (("OpenSSL", re.compile(rb"OpenSSL [0-9]+\.[0-9]+\.[0-9]+")), ("SQLite", re.compile(rb"SQLite format 3")))
LIBRARY = re.compile(r"\.(so(\.[0-9]+)*|dll|pyd|dylib)$", re.I)


def check(stage):
    problems, newest, count = [], {}, 0
    for root, _dirs, names in os.walk(stage):
        for name in sorted(names):
            if not LIBRARY.search(name):
                continue
            count += 1
            path = os.path.join(root, name)
            with open(path, "rb") as f:
                data = f.read()
            if data[:4] == b"\x7fELF":
                for kind, text in set(SYMBOL_VERSION.findall(data)):
                    version = tuple(int(n) for n in text.split(b"."))
                    newest[kind] = max(newest.get(kind, ()), version)
                    if version > NEWEST[kind]:
                        problems.append("%s needs %s_%s; Ubuntu 24.04 has %s" % (
                            path, kind.decode(), text.decode(), ".".join(map(str, NEWEST[kind]))))
            for what, pattern in UNWANTED:
                if pattern.search(data):
                    problems.append("%s contains %s" % (path, what))
    if not count:
        problems.append("%s holds no library" % stage)
    print("check_package: %s: %d libraries%s" % (stage, count, "".join(
        ", %s %s" % (k.decode(), ".".join(map(str, v))) for k, v in sorted(newest.items()))))
    return problems


def main():
    if len(sys.argv) < 2:
        sys.exit("usage: check_package.py <stage-dir> [...]")
    problems = [p for stage in sys.argv[1:] for p in check(stage)]
    for p in sorted(problems):
        print("check_package: " + p, file=sys.stderr)
    if problems:
        print("check_package: build Linux packages in Ubuntu 24.04, with tools/build_runtime_linux.sh's Python",
              file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
