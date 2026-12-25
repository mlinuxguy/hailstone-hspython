#!/usr/bin/env python3
"""Stage a CPython 3.x runtime for the HSPython add-on package.

On Windows the plugin delay-loads python3XY.dll from python/ beside itself, so the release package carries:

    python/python3XY.dll, python3.dll, vcruntime140*.dll, LICENSE.txt
    python/python3XY.zip     the standard library (no tests, tkinter, idlelib, ensurepip, site-packages)
    python/DLLs/             extension modules (*.pyd) and the DLLs they need

On Linux the plugin looks for libpython through $ORIGIN/python/lib and uses an install layout under python/:

    python/lib/libpythonX.Y.so.1.0
    python/pythonXY.zip      the standard library (no tests, tkinter, idlelib, ensurepip, site-packages)
    python/lib/pythonX.Y/lib-dynload/  extension modules (no Tk/Tcl or curses modules)
    python/LICENSE.txt       the PSF licence

Usage: tools/bundle_runtime.py <installed-python-prefix> <out-dir> [--with-tests]

An installed CPython prefix (the one CMake built against) works: its python3XY.dll or libpythonX.Y.so.1.0 identifies
the version and the platform to stage for.
"""

import os
import re
import shutil
import sys
import zipfile

# Standard-library parts that a macro runtime never imports. Dropping them keeps the add-on small; the modules that
# matter for a macro (threading, json, re, datetime) all stay.
SKIP_LIB_DIRS = {
    "__pychache__", "__pycache__", "test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip", "venv",
    "lib2to3", "pydoc_data", "site-packages", "dist-packages", "unittest/test", "ctypes", "sqlite3",
    "concurrent", "asyncio", "http", "urllib", "xmlrpc", "ftplib", "smtplib", "imaplib", "poplib", "nntplib",
    "telnetlib", "webbrowser", "multiprocessing", "dbm", "wsgiref", "distutils", "email/test", "encodings/test",
}
# Extension modules that pull in Tk, Tcl or the test suite; they cost size and are never used by macros.
SKIP_PYD_PREFIXES = ("_tkinter", "_test", "_ctypes_test", "tcl", "tk", "_ssl", "_hashlib")
SKIP_DLL_PREFIXES = ("sqlite3", "libffi", "tcl", "tk", "python3", "python_lib", "vcruntime", "ucrtbase", "api-ms-",
                     "libcrypto", "libssl")
# Linux lib-dynload modules that pull in Tk/Tcl or ncurses, which the bundle does not carry.
SKIP_SO_PREFIXES = ("_tkinter", "_test", "_ctypes_test", "_curses", "tcl", "tk", "_ssl", "_hashlib")
# Python files/data a macro runtime may import from the standard library.
KEEP_SUFFIXES = (".py", ".txt", ".dat", ".json", ".cfg", ".pyi")


def allowed_modules():
    """The modules scripts may import (IsAllowedModule in src/PythonSandbox.cpp). An extension module outside it could
    only be dead weight in the package, and would need the notices of the libraries built into it."""
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src", "PythonSandbox.cpp")
    with open(path, encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"static bool IsAllowedModule\b.*?kAllowed\[\] = \{(.*?)\};", text, re.S)
    names = set(re.findall(r'"([^"]+)"', m.group(1))) if m else set()
    if not names:
        die("no module allow list in %s" % path)
    return names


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


def find_linux_runtime(prefix):
    lib = os.path.join(prefix, "lib")
    matches = []
    if os.path.isdir(lib):
        for name in os.listdir(lib):
            m = re.fullmatch(r"libpython(\d)\.(\d+)\.so\.1\.0", name.lower())
            if m:
                matches.append((int(m.group(1)), int(m.group(2)), name))
    if not matches:
        die("no lib/libpythonXY.so.1.0 in %s (give an installed Linux CPython prefix)" % prefix)
    matches.sort()
    major, minor, name = matches[-1]
    if major != 3 or minor < 10:
        die("%s is Python %d.%d; HSPython needs 3.10+" % (prefix, major, minor))
    return major, minor, name


def bundle_linux(prefix, out, with_tests):
    major, minor, soname = find_linux_runtime(prefix)
    tag = "%d.%d" % (major, minor)
    src_lib = os.path.join(prefix, "lib", "python" + tag)
    if not os.path.isdir(src_lib):
        die("%s has no lib/python%s/ (bundle from an installed prefix)" % (prefix, tag))
    if not os.path.isfile(os.path.join(src_lib, "os.py")):
        die("%s has no lib/python%s/os.py" % (prefix, tag))

    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(os.path.join(out, "lib"))

    copy(os.path.join(prefix, "lib", soname), os.path.join(out, "lib", soname))
    if not os.path.isfile(os.path.join(out, "lib", soname)):
        die("%s/lib/%s vanished" % (prefix, soname))

    # The standard library travels as pythonXY.zip beside lib/: the add-on package may hold libraries and data,
    # not loose .py programs (make_addon.py), and zipimport imports the stdlib without unpacking it.
    dst_dyn = os.path.join(out, "lib", "python" + tag, "lib-dynload")
    zpath = os.path.join(out, "python%d%d.zip" % (major, minor))
    skip = set(d.lower() for d in SKIP_LIB_DIRS) if not with_tests else {"__pycache__", "site-packages", "dist-packages"}
    skip.update({"__pycache__", "site-packages", "dist-packages", "lib-dynload"})
    count = 0
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for root, dirs, files in os.walk(src_lib):
            rel_root = os.path.relpath(root, src_lib).replace(os.sep, "/")
            rel_root = "" if rel_root == "." else rel_root
            dirs[:] = sorted(d for d in dirs
                             if d.lower() != "__pycache__"
                             and (rel_root + "/" + d if rel_root else d).lower() not in skip
                             and d.lower() not in skip
                             and not (rel_root == "" and d.lower().startswith("config-")))
            for f in sorted(files):
                low = f.lower()
                if low.endswith((".pyc", ".pyo")) or not low.endswith(KEEP_SUFFIXES):
                    continue
                src = os.path.join(root, f)
                arc = (rel_root + "/" + f) if rel_root else f
                z.write(src, arc)
                count += 1

    # Extension modules: skip Tk/Tcl and curses, whose shared libraries the bundle does not carry.
    src_dyn = os.path.join(src_lib, "lib-dynload")
    n_dyn = 0
    allowed = allowed_modules()
    if os.path.isdir(src_dyn):
        os.makedirs(dst_dyn, exist_ok=True)
        for name in sorted(os.listdir(src_dyn)):
            low = name.lower()
            if not low.endswith(".so") or low.startswith(SKIP_SO_PREFIXES):
                continue
            if name.split(".")[0] not in allowed and not with_tests:
                continue
            copy(os.path.join(src_dyn, name), os.path.join(dst_dyn, name))
            n_dyn += 1

    licence = os.path.join(src_lib, "LICENSE.txt")
    copy(licence, os.path.join(out, "LICENSE.txt"))
    if not os.path.isfile(os.path.join(out, "LICENSE.txt")):
        die("%s not found (PSF licence)" % licence)

    total = 0
    files = 0
    for root, _dirs, names in os.walk(out):
        for f in names:
            total += os.path.getsize(os.path.join(root, f))
            files += 1
    print("bundle_runtime: Python %s (linux) -> %s: %d stdlib files, %d extensions, %d files %.1f MiB"
          % (tag, out, count, n_dyn, files, total / 1048576.0))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    with_tests = "--with-tests" in sys.argv[1:]
    if len(args) != 2:
        die("usage: bundle_runtime.py <python-prefix> <out-dir> [--with-tests]")
    prefix, out = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not os.path.isdir(prefix):
        die("not a directory: %s" % prefix)
    if not any(re.fullmatch(r"python\d+\.dll", name.lower()) for name in os.listdir(prefix)):
        return bundle_linux(prefix, out, with_tests)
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
    allowed = allowed_modules()
    if os.path.isdir(src_dlls):
        for name in sorted(os.listdir(src_dlls)):
            low = name.lower()
            if low.endswith(".pyd"):
                if not with_tests and low.startswith(SKIP_PYD_PREFIXES):
                    continue
                if low.startswith("_tkinter") or low.startswith("_test"):
                    continue
                if name.split(".")[0] not in allowed and not with_tests:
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
