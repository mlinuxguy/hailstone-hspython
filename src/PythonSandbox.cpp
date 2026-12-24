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

thread_local bool tl_trusted = false;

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

/* Any native library suffix: import/load events naming one of these are refused
 * unless the file is part of the Python runtime itself. */
static bool IsNativeSuffixKey(const std::string& key) {
    return IsExtensionSuffixKey(key) || EndsWithKey(key, ".dll");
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
    if (!s) return true; // interpreter/plugin internals, not a script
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
        if (!PtToString(o, p)) return Deny("path must be a string");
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
            std::string key = Canonical(fs::path(std::string(path)));
            fs::path real;
            // Look up the canonical form for the quota check.
            std::error_code ec;
            fs::path c = fs::weakly_canonical(fs::path(std::string(path)), ec);
            real = ec ? fs::path(std::string(path)) : c;
            if (!CheckWriteQuota(s, real.generic_string())) return false;
        }
        return true;
    }
    if (std::strcmp(event, "os.listdir") == 0 || std::strcmp(event, "os.scandir") == 0 ||
        std::strcmp(event, "glob.glob") == 0 || std::strcmp(event, "pathlib.Path.glob") == 0)
        return check(0, false);
    if (std::strcmp(event, "os.mkdir") == 0 || std::strcmp(event, "os.remove") == 0 ||
        std::strcmp(event, "os.rmdir") == 0 || std::strcmp(event, "os.truncate") == 0 ||
        std::strcmp(event, "os.chmod") == 0 || std::strcmp(event, "os.chown") == 0 ||
        std::strcmp(event, "os.utime") == 0)
        return check(0, true);
    if (std::strcmp(event, "os.rename") == 0 || std::strcmp(event, "os.link") == 0 ||
        std::strcmp(event, "os.symlink") == 0)
        return check(0, true) && check(1, true);
    if (std::strcmp(event, "os.chdir") == 0) return Deny("HSPython sandbox: os.chdir is not allowed; use mq.config_dir()");
    (void)path_arg;
    return true;
}

static bool IsBlockedModule(const char* name) {
    static const char* const kBlocked[] = {
        "subprocess", "socket", "_socket", "ssl", "_ssl", "ctypes", "_ctypes", "cffi",
        "multiprocessing", "_multiprocessing", "concurrent", "pty", "msvcrt", "_winapi",
        "winreg", "_winreg", "nt", "asyncio", "http", "urllib", "ftplib", "smtplib",
        "poplib", "imaplib", "nntplib", "telnetlib", "webbrowser", "xmlrpc", "pip",
    };
    for (const char* b : kBlocked) {
        if (std::strcmp(name, b) == 0) return true;
        const size_t bl = std::strlen(b);
        if (std::strncmp(name, b, bl) == 0 && name[bl] == '.') return true;
    }
    return false;
}

static bool IsBlockedEvent(const char* event) {
    static const char* const kExact[] = {
        "os.system", "os.exec", "os.spawn", "os.posix_spawn", "os.fork", "os.forkpty",
        "os.kill", "os.killpg", "os.startfile", "os.add_dll_directory",
        "subprocess.Popen", "pty.spawn", "sys.addaudithook", "sys.settrace",
        /* SQLite can dlopen arbitrary shared libraries through load_extension(). */
        "sqlite3.load_extension", "sqlite3.enable_load_extension",
    };
    for (const char* e : kExact)
        if (std::strcmp(event, e) == 0) return true;
    static const char* const kPrefix[] = {"socket.", "ctypes.", "urllib.", "http.", "ftplib.",
                                          "smtplib.", "webbrowser.", "winreg."};
    for (const char* p : kPrefix) {
        const size_t pl = std::strlen(p);
        if (std::strncmp(event, p, pl) == 0) return true;
    }
    // os.exec has suffixed variants on some builds.
    if (std::strncmp(event, "os.exec", 7) == 0 && (event[7] == 0 || event[7] == 'v' || event[7] == 'l' || event[7] == 'e'))
        return true;
    return false;
}

static int AuditHook(const char* event, PyObject* args, void*) {
    if (!event) return 0;
    /* Fail closed: only the plugin's own interpreter plumbing runs unowned. Any other thread
     * (a C thread, or one started before a script context was attached) is refused outright,
     * so no Python code can slip past the checks below by finding a thread with no tl_script. */
    if (!tl_script) {
        if (tl_trusted) return 0;
        std::string msg = std::string("HSPython sandbox: ") + event +
                          " is not allowed: this thread has no script context";
        PyErr_SetString(PyExc_PermissionError, msg.c_str());
        return -1;
    }
    if (IsBlockedEvent(event)) {
        std::string msg = std::string("HSPython sandbox: ") + event + " is not allowed for scripts";
        PyErr_SetString(PyExc_PermissionError, msg.c_str());
        return -1;
    }
    if (std::strcmp(event, "import") == 0 && args && PyTuple_GET_SIZE(args) > 0) {
        std::string mod;
        if (PtToString(PyTuple_GET_ITEM(args, 0), mod) && IsBlockedModule(mod.c_str())) {
            std::string msg = "HSPython sandbox: import of '" + mod + "' is not allowed";
            PyErr_SetString(PyExc_PermissionError, msg.c_str());
            return -1;
        }
        /* A native extension emits a second `import` event carrying the resolved file path
         * (the first finder event has None). Refuse real load events outside the runtime:
         * otherwise a script can write a .pyd into mq.config_dir(), put that folder on
         * sys.path and import it, running native code with no sandbox at all. */
        if (PyTuple_GET_SIZE(args) > 1) {
            PyObject* path_obj = PyTuple_GET_ITEM(args, 1);
            std::string filename;
            if (path_obj && path_obj != Py_None && !ArgIsInt(path_obj) && PtToString(path_obj, filename) &&
                !filename.empty()) {
                const std::string key = Canonical(fs::path(filename));
                if (IsNativeSuffixKey(key) && !IsRuntimeNativePath(key)) {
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
    "def _mq_wrap_thread(starter):\n"
    "    def _mq_thread_entry(fn, *args, **kwargs):\n"
    "        _token = _mq._thread_owner_token()\n"
    "        def _mq_run(*ra, **rk):\n"
    "            _mq._thread_bind(_token)\n"
    "            try:\n"
    "                return fn(*ra, **rk)\n"
    "            finally:\n"
    "                _mq._thread_unbind()\n"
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
    "del _mq_n, _mq_wrap_thread\n";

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
    if (PySys_AddAuditHook(AuditHook, nullptr) != 0) {
        PyErr_Clear();
        return false;
    }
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
    if (PyRun_SimpleString(kSandboxBootstrap) != 0) {
        PyErr_Clear();
        return false;
    }
    // Drop pycache writing in the script folders: bytecode is never written by scripts
    // (the interpreter already has write_bytecode = 0), and sys.dont_write_bytecode
    // covers imports of scripts' own modules.
    PyRun_SimpleString("import sys; sys.dont_write_bytecode = True");
    return true;
}

} // namespace pyhost
