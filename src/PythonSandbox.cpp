// SPDX-License-Identifier: GPL-2.0-only
// HSPython for Hailstone — the script filesystem sandbox. See PythonSandbox.h.
#include "PythonSandbox.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#endif

namespace pyhost {

namespace fs = std::filesystem;

static std::string g_scripts_dir;
static std::string g_modules_dir;
// Python runtime read roots captured from sys.path at SandboxInstall: the stdlib,
// extension-module dirs, site-packages and any stdlib zip. Not the game folder.
static std::vector<std::string> g_runtime_roots;
static std::vector<std::string> g_runtime_ext_dirs;

const std::string& ScriptsDirPath() { return g_scripts_dir; }
const std::string& ModulesDirPath() { return g_modules_dir; }

/* Case-insensitive, '/'-separated key for comparing paths inside the sandbox. */
static std::string PathKey(const std::string& p) {
    std::string out;
    out.reserve(p.size());
    for (unsigned char c : p) {
        if (c == '\\') out += '/';
        else out += (char)std::tolower(c);
    }
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

static std::string Canonical(const fs::path& p) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    if (ec) c = p.lexically_normal();
    return PathKey(c.generic_string());
}

static bool SameOrInside(const std::string& root_key, const std::string& file_key) {
    if (root_key.empty()) return false;
    if (file_key == root_key) return true;
    return file_key.size() > root_key.size() && file_key.compare(0, root_key.size(), root_key) == 0 &&
           file_key[root_key.size()] == '/';
}

static bool EndsWithKey(const std::string& key, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return key.size() > n && key.compare(key.size() - n, n, suffix) == 0;
}

/* Extension-module suffixes (the modules importlib/ExtensionFileLoader can load). */
static bool IsExtensionSuffixKey(const std::string& key) {
    return EndsWithKey(key, ".pyd") || EndsWithKey(key, ".so");
}

static bool IsWindowsDeviceName(std::string_view name) {
    // CON, PRN, AUX, NUL, COM0-9, LPT0-9, optionally with an extension.
    size_t dot = name.find('.');
    std::string stem(name.substr(0, dot == std::string_view::npos ? name.size() : dot));
    std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return (char)std::toupper(c); });
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") return true;
    if (stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) &&
        std::isdigit((unsigned char)stem[3]))
        return true;
    return false;
}

bool IsValidScriptName(std::string_view name) {
    if (name.empty() || name.size() > 100) return false;
    if (name.front() == '.' || name.back() == '.' || name.back() == ' ') return false;
    for (char c : name) {
        const unsigned char u = (unsigned char)c;
        if (!(std::isalnum(u) || c == '_' || c == '-' || c == '.')) return false;
    }
    if (name.find("..") != std::string_view::npos) return false;
    if (IsWindowsDeviceName(name)) return false;
    return true;
}

std::string ScriptFolderName(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) out += (char)std::tolower((unsigned char)c);
    return out;
}

static fs::path ScriptsPath() { return fs::path(g_scripts_dir); }
static fs::path ModulesPath() { return g_modules_dir.empty() ? fs::path() : fs::path(g_modules_dir); }

/* Per-script config folder (scripts/config/<name>/). Guarded by the host's tick
 * lending rules? Only read from script threads (tl_script) or PrepareScript. */
bool PrepareScript(Script* s) {
    if (!s) return false;
    std::string folder = ScriptFolderName(s->name);
    if (folder.empty()) return false;
    // scripts/config is ScriptsDir's sibling: scripts/python -> scripts/config
    fs::path scripts_root = ScriptsPath().parent_path();
    fs::path cfg = scripts_root / "config" / folder;
    std::error_code ec;
    fs::create_directories(cfg, ec);
    if (ec) return false;
    s->config_dir = cfg.generic_string();
    return true;
}

/* ---- the audit hook ---- */

static bool PtToString(PyObject* o, std::string& out) {
    if (!o) return false;
    if (PyUnicode_Check(o)) {
        Py_ssize_t n = 0;
        const char* s = PyUnicode_AsUTF8AndSize(o, &n);
        if (!s) { PyErr_Clear(); return false; }
        out.assign(s, (size_t)n);
        return true;
    }
    if (PyBytes_Check(o)) {
        char* s = nullptr;
        Py_ssize_t n = 0;
        if (PyBytes_AsStringAndSize(o, &s, &n) != 0) { PyErr_Clear(); return false; }
        out.assign(s, (size_t)n);
        return true;
    }
    return false;
}

static bool ArgIsInt(PyObject* o) { return o && PyLong_Check(o); }

/* True when `given` is allowed for the current script, with `access` write or read.
 * Relative paths are refused here; builtins.open/io.open resolve them to mq.config_dir()
 * before the real open runs (see SandboxInstall). */
static bool CheckPath(const Script* s, std::string given, bool write, std::string& why) {
    if (given.empty()) { why = "empty path"; return false; }
    if (given.find('\0') != std::string::npos) { why = "bad path"; return false; }
    std::replace(given.begin(), given.end(), '\\', '/');
    fs::path p(given);
    if (p.is_relative()) {
        why = "relative paths are resolved by open()/pathlib; use mq.config_dir() for other APIs";
        return false;
    }
    // A path outside the folders' drive is refused before weakly_canonical touches it.
    std::string got_root = PathKey(p.root_name().generic_string());
    auto same_root = [&](const fs::path& d) {
        return !d.empty() && PathKey(d.root_name().generic_string()) == got_root;
    };
    const fs::path config = s && !s->config_dir.empty() ? fs::path(s->config_dir) : fs::path();
    bool root_ok = same_root(config) || same_root(ScriptsPath()) || same_root(ModulesPath());
    for (const auto& r : g_runtime_roots) {
        if (!root_ok && PathKey(fs::path(r).root_name().generic_string()) == got_root) root_ok = true;
    }
    for (const auto& r : g_runtime_ext_dirs) {
        if (!root_ok && PathKey(fs::path(r).root_name().generic_string()) == got_root) root_ok = true;
    }
    if (!root_ok) {
        why = "outside the script folders";
        return false;
    }
    const std::string key = Canonical(p);
    const std::string own_key = config.empty() ? std::string() : Canonical(config);
    if (!own_key.empty() && SameOrInside(own_key, key)) return true;
    if (write) {
        why = "scripts can only write in their own config folder (mq.config_dir())";
        return false;
    }
    if (SameOrInside(Canonical(ScriptsPath()), key)) return true;
    if (!ModulesPath().empty() && SameOrInside(Canonical(ModulesPath()), key)) return true;
    // The Python runtime's own files (importing a module reads them): stdlib, DLLs,
    // site-packages and stdlib zips, but not every file under the game folder.
    for (const auto& r : g_runtime_roots) {
        if (SameOrInside(r, key)) return true;
    }
    // In a flat embedded layout extension modules sit beside other runtime files;
    // permit only the *.pyd/*.so extension modules directly in such a sys.path directory.
    for (const auto& d : g_runtime_ext_dirs) {
        if (SameOrInside(d, key) && IsExtensionSuffixKey(key) && key.find('/', d.size() + 1) == std::string::npos) {
            return true;
        }
    }
    why = "outside the script folders and mq.config_dir()";
    return false;
}

/* True when the canonical path names a native module that belongs to the Python runtime.
 * Scripts may load the runtime's own extension modules, but never anything a script can
 * write (mq.config_dir()) or place on sys.path itself. */
static bool IsRuntimeNativePath(const std::string& key) {
    for (const auto& r : g_runtime_roots) {
        if (SameOrInside(r, key)) return true;
    }
    for (const auto& d : g_runtime_ext_dirs) {
        if (SameOrInside(d, key) && IsExtensionSuffixKey(key) && key.find('/', d.size() + 1) == std::string::npos) {
            return true;
        }
    }
    return false;
}

static void ConfigUsage(const fs::path& dir, size_t& files, uintmax_t& bytes) {
    files = 0;
    bytes = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && files <= kMaxConfigFiles; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        ++files;
        const auto size = it->file_size(fec);
        if (!fec) bytes += size;
    }
}

static bool Deny(const char* msg) {
    PyErr_SetString(PyExc_PermissionError, msg);
    return false;
}

static bool CheckWriteQuota(const Script* s, const std::string& path) {
    if (!s || s->config_dir.empty()) return Deny("no config folder for this script");
    fs::path p(path);
    std::error_code ec;
    const uintmax_t existing = fs::is_regular_file(p, ec) ? fs::file_size(p, ec) : 0;
    if (existing > kMaxConfigFileBytes) return Deny("script config file would be over 8 MiB");
    if (fs::exists(p, ec)) return true;
    size_t files = 0;
    uintmax_t bytes = 0;
    ConfigUsage(fs::path(s->config_dir), files, bytes);
    if (files + 1 > kMaxConfigFiles) return Deny("script config folder would hold over 1000 files");
    if (bytes + existing > kMaxConfigBytes) return Deny("script config folder would be over 64 MiB");
    return true;
}

static bool IsWriteMode(PyObject* mode, PyObject* flags) {
    std::string m;
    if (PtToString(mode, m)) {
        if (m.find_first_of("wax+") != std::string::npos) return true;
    } else if (mode && mode != Py_None) {
        PyErr_Clear();
    }
    if (ArgIsInt(flags)) {
        long f = PyLong_AsLong(flags);
        if (f >= 0) {
#if defined(_WIN32)
            const long wr = _O_WRONLY | _O_RDWR | _O_CREAT | _O_TRUNC | _O_APPEND;
#else
            const long wr = 1 | 2 | 64 | 512 | 1024;
#endif
            if (f & wr) return true;
        }
        PyErr_Clear();
    }
    return false;
}

static bool CheckEventPath(const char* event, PyObject* args) {
    const Script* s = tl_script;
    if (!s) return Deny("HSPython sandbox: no script context");
    const Py_ssize_t n = args ? PyTuple_GET_SIZE(args) : 0;
    auto path_arg = [&](Py_ssize_t i, std::string& out) -> bool {
        if (i >= n) return false;
        PyObject* o = PyTuple_GET_ITEM(args, i);
        if (ArgIsInt(o) || o == Py_None) return false;
        return PtToString(o, out);
    };

    auto check = [&](Py_ssize_t i, bool write) -> bool {
        if (i >= n) return true;
        PyObject* o = PyTuple_GET_ITEM(args, i);
        if (ArgIsInt(o) || o == Py_None) return true; // an fd
        std::string p;
        if (!PtToString(o, p)) {
            // shutil's own events carry what the script passed, a Path or os.DirEntry. The open and os.* events
            // under them carry the text really used, and are checked too, so nothing rests on this text alone.
            PyObject* text = std::strncmp(event, "shutil.", 7) == 0 ? PyOS_FSPath(o) : nullptr;
            const bool converted = text && PtToString(text, p);
            Py_XDECREF(text);
            if (!converted) return Deny("path must be a string");
        }
        std::string why;
        if (!CheckPath(s, p, write, why)) {
            std::string msg = std::string("HSPython sandbox: ") + event + " refused: " + why;
            PyErr_SetString(PyExc_PermissionError, msg.c_str());
            return false;
        }
        return true;
    };

    if (std::strcmp(event, "open") == 0) {
        if (n < 1) return true;
        PyObject* p = PyTuple_GET_ITEM(args, 0);
        if (ArgIsInt(p) || p == Py_None) return true;
        std::string path;
        if (!PtToString(p, path)) return Deny("HSPython sandbox: open refused: path must be a string");
        const bool write = IsWriteMode(n > 1 ? PyTuple_GET_ITEM(args, 1) : nullptr,
                                       n > 2 ? PyTuple_GET_ITEM(args, 2) : nullptr);
        std::string resolved;
        if (fs::path(std::string(path)).is_relative()) {
            // The wrappers resolve relative names; anything else should not get here.
            return Deny("HSPython sandbox: open refused: relative path");
        }
        std::string why;
        if (!CheckPath(s, path, write, why)) {
            std::string msg = std::string("HSPython sandbox: open refused: ") + why;
            PyErr_SetString(PyExc_PermissionError, msg.c_str());
            return false;
        }
        if (write) {
            // Look up the canonical form for the quota check.
            std::error_code ec;
            fs::path c = fs::weakly_canonical(fs::path(std::string(path)), ec);
            fs::path real = ec ? fs::path(std::string(path)) : c;
            if (!CheckWriteQuota(s, real.generic_string())) return false;
        }
        return true;
    }
    if (std::strcmp(event, "os.listdir") == 0 || std::strcmp(event, "os.scandir") == 0)
        return check(0, false);
    // glob's second path argument is root_dir (index 2 in both the public and internal event).
    if (std::strcmp(event, "glob.glob") == 0 || std::strcmp(event, "glob.glob/2") == 0)
        return check(0, false) && check(2, false);
    // These take a Path object, not a string (os.walk takes either). They always reach the filesystem through
    // os.scandir (checked above), so no extra check is needed here.
    if (std::strcmp(event, "pathlib.Path.glob") == 0 || std::strcmp(event, "pathlib.Path.rglob") == 0 ||
        std::strcmp(event, "pathlib.Path.walk") == 0)
        return true;
    // os.walk drops an error from os.scandir, so a refused folder would look empty: refuse a string here.
    if (std::strcmp(event, "os.walk") == 0)
        return n < 1 || !PyUnicode_Check(PyTuple_GET_ITEM(args, 0)) || check(0, false);
    // shutil.copy2/copystat/copytree carry extended attributes over on Linux.
    if (std::strcmp(event, "os.listxattr") == 0 || std::strcmp(event, "os.getxattr") == 0) return check(0, false);
    if (std::strcmp(event, "os.setxattr") == 0) return check(0, true);
    if (std::strcmp(event, "os.mkdir") == 0 || std::strcmp(event, "os.remove") == 0 ||
        std::strcmp(event, "os.rmdir") == 0 || std::strcmp(event, "os.truncate") == 0 ||
        std::strcmp(event, "os.chmod") == 0 || std::strcmp(event, "os.chown") == 0 ||
        std::strcmp(event, "os.utime") == 0)
        return check(0, true);
    if (std::strcmp(event, "os.rename") == 0 || std::strcmp(event, "os.link") == 0 ||
        std::strcmp(event, "os.symlink") == 0)
        return check(0, true) && check(1, true);
    if (std::strcmp(event, "shutil.copyfile") == 0 || std::strcmp(event, "shutil.copymode") == 0 ||
        std::strcmp(event, "shutil.copystat") == 0 || std::strcmp(event, "shutil.copytree") == 0 ||
        std::strcmp(event, "shutil.move") == 0)
        return check(0, false) && check(1, true);
    if (std::strcmp(event, "shutil.rmtree") == 0) return check(0, true);
    if (std::strcmp(event, "os.chdir") == 0) return Deny("HSPython sandbox: os.chdir is not allowed; use mq.config_dir()");
    (void)path_arg;
    return true;
}

/* Modules a script may import, by top-level package name. Anything not listed is refused:
 * this is an allow list, not a block list (so modules preloaded into sys.modules such as
 * _winapi, and platform-specific starters such as _posixsubprocess, are covered too).
 * tools/bundle_runtime.py reads this list to choose the extension modules a package carries. */
static bool IsAllowedModule(const char* name) {
    static const char* const kAllowed[] = {
        "__future__", "_abc", "_ast", "_bisect", "_blake2", "_bz2", "_codecs", "_collections",
        "_collections_abc", "_colorize", "_compat_pickle", "_compression", "_contextvars",
        "_csv", "_datetime", "_decimal", "_functools", "_hashlib", "_heapq", "_hmac", "_io",
        "_json", "_locale", "_lzma", "_md5", "_opcode", "_opcode_metadata", "_operator",
        "_pickle", "_py_warnings", "_queue", "_random", "_sha1", "_sha2", "_sha3", "_sre",
        "_statistics", "_string", "_strptime", "_struct", "_suggestions", "_thread",
        "_tokenize", "_typing", "_types", "_weakref", "_weakrefset", "_zstd", "abc",
        "annotationlib", "array", "ast", "atexit", "base64", "binascii", "bisect", "builtins",
        "bz2", "calendar", "cmath", "codeop", "collections", "colorsys", "compression",
        "configparser", "contextlib", "copy", "copyreg", "csv", "dataclasses", "datetime",
        "decimal", "difflib", "dis", "encodings", "enum", "errno", "fcntl", "fnmatch",
        "fractions", "functools", "gc", "genericpath", "getopt", "gettext", "glob", "grp",
        "gzip", "hashlib", "heapq", "hmac", "html", "imgui", "importlib", "inspect", "io",
        "itertools", "json", "keyword", "linecache", "locale", "logging", "lzma", "math", "mq",
        "nt", "ntpath", "numbers", "opcode", "operator", "os", "pathlib", "pickle", "pprint",
        "posix", "posixpath", "pwd", "queue", "random", "re", "reprlib", "shlex", "shutil",
        "sre_compile", "sre_constants", "sre_parse", "stat", "statistics", "string", "struct",
        "sys", "textwrap", "threading", "time", "token", "tokenize", "traceback", "types",
        "typing", "unicodedata", "warnings", "weakref", "zipfile", "zipimport", "zlib",
    };
    if (!name || !*name) return false;
    const char* dot = std::strchr(name, '.');
    const size_t len = dot ? (size_t)(dot - name) : std::strlen(name);
    for (const char* a : kAllowed) {
        if (std::strlen(a) == len && std::strncmp(name, a, len) == 0) return true;
    }
    return false;
}

/* Audit events a script may raise. Every other event (process starts, dlopen, network,
 * extension loading, adding audit hooks, ...) is refused. sqlite3 is left out on purpose: ATTACH
 * DATABASE and VACUUM INTO open files without raising an event the hook could check. */
static bool IsAllowedEvent(const char* event) {
    static const char* const kAllowed[] = {
        "_thread.start_new_thread", "_thread.start_joinable_thread", "builtins.id", "compile",
        "exec", "function.__new__", "glob.glob", "glob.glob/2", "import", "marshal.loads",
        "object.__getattr__", "object.__setattr__", "open", "os.chmod", "os.chown",
        "os.getxattr", "os.link", "os.listdir", "os.listxattr", "os.mkdir", "os.rename",
        "os.remove", "os.rmdir", "os.scandir", "os.setxattr", "os.symlink", "os.truncate",
        "os.utime", "os.walk", "pathlib.Path.glob", "pathlib.Path.rglob", "pathlib.Path.walk",
        "shutil.copymode", "shutil.copystat", "shutil.copyfile", "shutil.copytree",
        "shutil.move", "shutil.rmtree", "sys._getframe", "sys._getframemodulename",
        "sys.unraisablehook", "time.sleep",
    };
    for (const char* e : kAllowed)
        if (std::strcmp(event, e) == 0) return true;
    return false;
}

/* A script may import the shared helpers placed in scripts/python_modules/ by name, even
 * though arbitrary module names are not on the stdlib allow list. The check only accepts a
 * real .py source file (or package __init__.py) inside that folder; native modules are
 * still governed by the runtime-path check above. */
static bool IsSharedScriptModule(const std::string& name) {
    if (g_modules_dir.empty() || name.empty()) return false;
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(g_modules_dir), ec);
    if (ec || !fs::is_directory(root, ec)) return false;
    const std::string root_key = PathKey(root.generic_string());
    fs::path rel;
    size_t start = 0;
    while (true) {
        const size_t dot = name.find('.', start);
        const std::string part = name.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (part.empty() || part == "." || part == "..") return false;
        for (char c : part)
            if (!(std::isalnum((unsigned char)c) || c == '_')) return false;
        rel /= part;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    auto inside = [&](const fs::path& file) {
        std::error_code e;
        const fs::path c = fs::weakly_canonical(file, e);
        return !e && fs::is_regular_file(c, e) && SameOrInside(root_key, Canonical(c));
    };
    fs::path file = root / rel;
    file += ".py";
    if (inside(file)) return true;
    return inside(root / rel / "__init__.py");
}

static int AuditHook(const char* event, PyObject* args, void*) {
    if (!event) return 0;
    /* Fail closed and never exempt a trusted scope: only a thread carrying its script's
     * context (tl_script, inherited by threads a script starts) may raise a permitted event.
     * Anything else -- plugin teardown, an unbound raw thread, error formatting on an
     * unowned thread -- is refused outright. */
    if (!tl_script) {
        std::string msg = std::string("HSPython sandbox: ") + event +
                          " is not allowed: this thread has no script context";
        PyErr_SetString(PyExc_PermissionError, msg.c_str());
        return -1;
    }
    if (!IsAllowedEvent(event)) {
        std::string msg = std::string("HSPython sandbox: ") + event + " is not allowed for scripts";
        PyErr_SetString(PyExc_PermissionError, msg.c_str());
        return -1;
    }
    if (std::strcmp(event, "import") == 0 && args && PyTuple_GET_SIZE(args) > 0) {
        std::string mod;
        if (!PtToString(PyTuple_GET_ITEM(args, 0), mod) || mod.empty()) {
            std::string msg = "HSPython sandbox: import of an unnamed module is not allowed";
            PyErr_SetString(PyExc_PermissionError, msg.c_str());
            return -1;
        }
        if (!IsAllowedModule(mod.c_str()) && !IsSharedScriptModule(mod)) {
            std::string msg = "HSPython sandbox: import of '" + mod + "' is not allowed";
            PyErr_SetString(PyExc_PermissionError, msg.c_str());
            return -1;
        }
        /* A native extension emits a second `import` event carrying the resolved file path
         * (the first finder event has None). Refuse every file-backed import outside the
         * runtime, regardless of the file name: ExtensionFileLoader/LoadLibraryEx accept any
         * path, so a script can write a native module into mq.config_dir() under an innocent
         * name and load it with ExtensionFileLoader. Ordinary .py imports never carry a file
         * in this event. */
        if (PyTuple_GET_SIZE(args) > 1) {
            PyObject* path_obj = PyTuple_GET_ITEM(args, 1);
            std::string filename;
            if (path_obj && path_obj != Py_None && !ArgIsInt(path_obj) && PtToString(path_obj, filename) &&
                !filename.empty()) {
                const std::string key = Canonical(fs::path(filename));
                if (!IsRuntimeNativePath(key)) {
                    std::string msg = "HSPython sandbox: loading native module '" + mod +
                                      "' is not allowed (" + filename + ")";
                    PyErr_SetString(PyExc_PermissionError, msg.c_str());
                    return -1;
                }
            }
        }
        return 0;
    }
    if (!CheckEventPath(event, args)) return -1;
    return 0;
}

/* Installed via PyRun_SimpleString: wrappers so relative paths in open()/pathlib land in
 * mq.config_dir(), as Lua scripts expect, and the interpreter knows python_modules/.
 * The audit hook never lets a relative path reach the real open(), so these wrappers are
 * the only way a relative path is accepted. */
static const char* const kSandboxBootstrap =
    "import builtins, io, os, posixpath\n"
    "def _mq_resolve(file):\n"
    "    if isinstance(file, int):\n"
    "        return file\n"
    "    p = os.fspath(file)\n"
    "    if isinstance(p, bytes):\n"
    "        p = os.fsdecode(p)\n"
    "    if not os.path.isabs(p):\n"
    "        import mq\n"
    "        base = mq.config_dir()\n"
    "        if not base:\n"
    "            raise PermissionError('HSPython sandbox: no config folder for this script')\n"
    "        p = os.path.join(base, p)\n"
    "    return p\n"
    "_mq_orig_open = io.open\n"
    "def _mq_open(file, mode='r', *args, **kwargs):\n"
    "    return _mq_orig_open(_mq_resolve(file), mode, *args, **kwargs)\n"
    "builtins.open = _mq_open\n"
    "io.open = _mq_open\n"
    // Every Python thread a script starts inherits its sandbox context. threading.Thread,
    // threading.Timer and raw _thread calls all go through one of these starters; the wrapper
    // binds the parent script's owner token (clearing it on exit) and keeps the Script alive
    // until the child has finished.
    "import mq as _mq, threading as _mq_threading, _thread as _mq_thread\n"
    "_mq_token_fn = _mq._thread_owner_token\n"
    "_mq_bind_fn = _mq._thread_bind\n"
    "_mq_unbind_fn = _mq._thread_unbind\n"
    "for _mq_n in ('_thread_owner_token', '_thread_bind', '_thread_unbind'):\n"
    "    if hasattr(_mq, _mq_n):\n"
    "        delattr(_mq, _mq_n)\n"
    "del _mq_n\n"
    "def _mq_wrap_thread(starter, _token_fn=_mq_token_fn, _bind_fn=_mq_bind_fn, _unbind_fn=_mq_unbind_fn):\n"
    "    def _mq_thread_entry(fn, *args, **kwargs):\n"
    "        _token = _token_fn()\n"
    "        def _mq_run(*ra, **rk):\n"
    "            _bind_fn(_token)\n"
    "            try:\n"
    "                return fn(*ra, **rk)\n"
    "            finally:\n"
    "                _unbind_fn()\n"
    "        return starter(_mq_run, *args, **kwargs)\n"
    "    try:\n"
    "        _mq_thread_entry.__name__ = starter.__name__\n"
    "    except Exception:\n"
    "        pass\n"
    "    return _mq_thread_entry\n"
    "if hasattr(_mq_threading, '_start_new_thread'):\n"
    "    _mq_threading._start_new_thread = _mq_wrap_thread(_mq_threading._start_new_thread)\n"
    "if hasattr(_mq_threading, '_start_joinable_thread'):\n"
    "    _mq_threading._start_joinable_thread = _mq_wrap_thread(_mq_threading._start_joinable_thread)\n"
    "for _mq_n in ('start_new_thread', 'start_new', 'start_joinable_thread'):\n"
    "    if hasattr(_mq_thread, _mq_n):\n"
    "        setattr(_mq_thread, _mq_n, _mq_wrap_thread(getattr(_mq_thread, _mq_n)))\n"
    "del _mq_n, _mq_wrap_thread, _mq, _mq_threading, _mq_thread\n"
    "del _mq_token_fn, _mq_bind_fn, _mq_unbind_fn\n"
    "import sys as _mq_sys\n"
    "def _mq_refuse_addaudithook(*args, **kwargs):\n"
    "    raise PermissionError('HSPython sandbox: sys.addaudithook is not allowed')\n"
    "_mq_sys.addaudithook = _mq_refuse_addaudithook\n"
    "_mq_sys.modules.pop('_winapi', None)\n"
    "import shutil as _mq_shutil\n"
    // rmtree's faster form names files relative to an open folder, which the hook refuses; use its plain-path form.
    "_mq_shutil._use_fd_functions = False\n"                                 // read by 3.13 and older
    "if hasattr(_mq_shutil, '_rmtree_impl'):\n"                              // chosen on import by 3.14
    "    _mq_shutil._rmtree_impl = _mq_shutil._rmtree_unsafe\n"
    "_mq_wapi = _mq_sys.modules.get('_winapi')\n"
    "if _mq_wapi is not None:\n"
    "    for _mq_n in list(dir(_mq_wapi)):\n"
    "        if not _mq_n.isupper() and _mq_n not in ('NeedCurrentDirectoryForExePath', '__name__', '__doc__', '__spec__', '__loader__', '__package__'):\n"
    "            try: delattr(_mq_wapi, _mq_n)\n"
    "            except Exception: pass\n"
    "    _mq_sys.modules.pop('_winapi', None)\n"
    "import pathlib as _mq_pathlib\n"
    "del _mq_pathlib, _mq_shutil, _mq_wapi, _mq_sys, _mq_refuse_addaudithook\n";

static void CollectRuntimeRoots() {
    g_runtime_roots.clear();
    g_runtime_ext_dirs.clear();
    PyObject* path = PySys_GetObject("path"); // borrowed
    if (!path || !PyList_Check(path)) return;
    std::error_code ec;
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(path); ++i) {
        PyObject* item = PyList_GET_ITEM(path, i);
        if (!PyUnicode_Check(item)) continue;
        const char* utf8 = PyUnicode_AsUTF8(item);
        if (!utf8 || !*utf8) continue;
        const fs::path p(utf8);
        if (!p.is_absolute() || !fs::exists(p, ec)) continue;
        if (fs::is_regular_file(p, ec)) {
            const std::string ext = PathKey(p.extension().generic_string());
            if (ext == ".zip" || ext == ".egg") g_runtime_roots.push_back(Canonical(p));
            continue;
        }
        if (!fs::is_directory(p, ec)) continue;
        const std::string name = PathKey(p.filename().generic_string());
        const bool looks_lib = fs::is_regular_file(p / "os.py", ec);
        if (looks_lib || name == "dlls" || name == "lib-dynload" || name == "site-packages" ||
            name == "dist-packages") {
            g_runtime_roots.push_back(Canonical(p));
            if (looks_lib) {
                const fs::path dlls = p.parent_path() / "DLLs";
                if (fs::is_directory(dlls, ec)) g_runtime_roots.push_back(Canonical(dlls));
            }
        } else {
            // Flat embedded layout: extension modules (*.pyd/*.so) directly in this
            // sys.path directory; allow only those files, never sibling data.
            for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) &&
                    IsExtensionSuffixKey(PathKey(it->path().generic_string()))) {
                    g_runtime_ext_dirs.push_back(Canonical(p));
                    break;
                }
            }
        }
    }
}

bool SandboxInstall(const std::string& scripts_dir, const std::string& modules_dir) {
    g_scripts_dir = scripts_dir;
    g_modules_dir = modules_dir;
    if (!g_modules_dir.empty()) {
        PyObject* path = PySys_GetObject("path"); // borrowed
        if (path && PyList_Check(path)) {
            PyObject* item = PyUnicode_FromString(g_modules_dir.c_str());
            if (item) {
                PyList_Append(path, item);
                Py_DECREF(item);
            }
        }
    }
    CollectRuntimeRoots();
    /* Bootstrap first: it imports the stdlib modules and mq helpers it needs, and removes
     * the private thread helpers from mq (the wrappers keep private references). Install the
     * audit hook only afterwards so no script-visible operation runs unchecked. */
    if (PyRun_SimpleString(kSandboxBootstrap) != 0) {
        PyErr_Clear();
        return false;
    }
    // Drop pycache writing in the script folders: bytecode is never written by scripts
    // (the interpreter already has write_bytecode = 0), and sys.dont_write_bytecode
    // covers imports of scripts' own modules.
    if (PyRun_SimpleString("import sys; sys.dont_write_bytecode = True") != 0) {
        PyErr_Clear();
        return false;
    }
    if (PySys_AddAuditHook(AuditHook, nullptr) != 0) {
        PyErr_Clear();
        return false;
    }
    return true;
}

} // namespace pyhost
