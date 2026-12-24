#!/usr/bin/env python3
"""Stage a Windows Python 3.x runtime for the HSPython add-on package.

The plugin delay-loads python3XY.dll from python/ beside itself, so the release package carries:

    python/python3XY.dll, python3.dll, vcruntime140*.dll, LICENSE.txt
    python/python3XY.zip     the standard library (no tests, tkinter, idlelib, ensurepip, site-packages)
    python/DLLs/             extension modules (*.pyd) and the DLLs they need

Usage: tools/bundle_runtime.py <installed-python-prefix> <out-dir> [--with-tests]

An installed Windows CPython prefix (the one CMake built against) works: its python3XY.dll identifies the version.
"""

import os
import re
import shutil
import sys
import zipfile

# Standard-library parts that a macro runtime never imports. Dropping them keeps the add-on small; the modules that
# matters for a macro (threading, json, re, datetime, sqlite3 via DLLs, _socket is blocked by the sandbox anyway) all
# stay.
SKIP_LIB_DIRS = {
    "__pychache__", "__pycache__", "test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip", "venv",
    "lib2to3", "pydoc_data", "site-packages", "dist-packages", "unittest/test", "ctypes/test", "sqlite3/test",
    "concurrent", "asyncio", "http", "urllib", "xmlrpc", "ftplib", "smtplib", "imaplib", "poplib", "nntplib",
    "telnetlib", "webbrowser", "multiprocessing", "dbm", "wsgiref", "distutils", "email/test", "encodings/test",
}
# Extension modules that pull in Tk, Tcl or the test suite; they cost size and are never used by macros.
SKIP_PYD_PREFIXES = ("_tkinter", "_test", "_ctypes_test", "tcl", "tk")
SKIP_DLL_PREFIXES = ("tcl", "tk", "python3", "python_lib", "vcruntime", "ucrtbase", "api-ms-")


def die(msg):
    sys.stderr.write("bundle_runtime: %s\n" % msg)
    raise SystemExit(1)


def find_runtime_dll(prefix):
    matches = []
    for name in os.listdir(prefix):
        m = re.fullmatch(r"python(\d)(\d+)\.dll", name.lower())
        if m:
            matches.append((int(m.group(1)), int(m.group(2)), name))
    if not matches:
        die("no pythonXY.dll in %s (give an installed Windows CPython prefix)" % prefix)
    matches.sort()
    major, minor, name = matches[-1]
    if major != 3 or minor < 10:
        die("%s is Python %d.%d; HSPython needs 3.10+" % (prefix, major, minor))
    return major, minor, name


def copy(src, dst):
    if not os.path.isfile(src):
        return False
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    return True


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    with_tests = "--with-tests" in sys.argv[1:]
    if len(args) != 2:
        die("usage: bundle_runtime.py <python-prefix> <out-dir> [--with-tests]")
    prefix, out = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not os.path.isdir(prefix):
        die("not a directory: %s" % prefix)
    major, minor, dll = find_runtime_dll(prefix)
    tag = "%d%d" % (major, minor)
    if not os.path.isdir(os.path.join(prefix, "Lib")):
        die("%s has no Lib/ (an embeddable zip only has a zipped stdlib; bundle from an installed prefix)" % prefix)

    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)

    # The runtime DLL, the stable ABI forwarder, the VC runtime the DLL needs and the licence.
    for name in (dll, "python3.dll", "vcruntime140.dll", "vcruntime140_1.dll", "LICENSE.txt"):
        copy(os.path.join(prefix, name), os.path.join(out, name))
    if not os.path.isfile(os.path.join(out, dll)):
        die("%s vanished" % dll)

    # Stdlib as python3XY.zip. The plugin puts <home>/python3XY.zip on sys.path and sets sys.dont_write_bytecode.
    lib = os.path.join(prefix, "Lib")
    zpath = os.path.join(out, "python%s.zip" % tag)
    count = 0
    skip = set(d.lower() for d in SKIP_LIB_DIRS) if not with_tests else {"__pycache__", "site-packages", "dist-packages"}
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for root, dirs, files in os.walk(lib):
            rel_root = os.path.relpath(root, lib).replace(os.sep, "/")
            rel_root = "" if rel_root == "." else rel_root
            dirs[:] = sorted(d for d in dirs
                             if d.lower() != "__pycache__"
                             and (rel_root + "/" + d if rel_root else d).lower() not in skip
                             and d.lower() not in skip)
            for f in sorted(files):
                if not f.lower().endswith((".py", ".pyd", ".dll", ".txt", ".dat", ".json", ".cfg", ".pyi")):
                    continue
                src = os.path.join(root, f)
                arc = (rel_root + "/" + f) if rel_root else f
                z.write(src, arc)
                count += 1

    # Extension modules go in DLLs/ (the other entry on sys.path). Skip Tk/Tcl/test modules and their DLLs.
    src_dlls = os.path.join(prefix, "DLLs")
    out_dlls = os.path.join(out, "DLLs")
    os.makedirs(out_dlls)
    n_dlls = 0
    if os.path.isdir(src_dlls):
        for name in sorted(os.listdir(src_dlls)):
            low = name.lower()
            if low.endswith(".pyd"):
                if not with_tests and low.startswith(SKIP_PYD_PREFIXES):
                    continue
                if low.startswith("_tkinter") or low.startswith("_test"):
                    continue
                copy(os.path.join(src_dlls, name), os.path.join(out_dlls, name))
                n_dlls += 1
            elif low.endswith(".dll"):
                if low.startswith(SKIP_DLL_PREFIXES):
                    continue
                copy(os.path.join(src_dlls, name), os.path.join(out_dlls, name))
                n_dlls += 1

    total = 0
    files = 0
    for root, _dirs, names in os.walk(out):
        for f in names:
            total += os.path.getsize(os.path.join(root, f))
            files += 1
    print("bundle_runtime: Python %d.%d -> %s: %d zip entries, %d DLLs/pyds, %d files %.1f MiB"
          % (major, minor, out, count, n_dlls, files, total / 1048576.0))


if __name__ == "__main__":
    main()
