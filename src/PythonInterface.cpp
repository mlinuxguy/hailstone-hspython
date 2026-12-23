// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — interpreter lifecycle (port of MacroQuest's
 * src/plugins/hspython/PythonInterface.cpp).
 *
 * Differences from MQ2Python, both forced by the host:
 *   - MacroQuest loads its own python312.dll and pybind11 ext from NuGet; Hailstone
 *     plugins are plain shared libraries built by the client's CMake, so this plugin
 *     links the system embedding library (FindPython3 Development.Embed) and expects
 *     the matching python3xx runtime beside hailstone (CMake copies it there).
 *   - The `mq` module is a plain C extension module (mq_module.cpp), registered as a
 *     built-in, instead of a pybind11 module on disk.
 */
#include "PythonInterface.h"

#include <cstdio>
#include <cstring>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace pyhost {

static bool g_up = false;
static PyThreadState* g_main = nullptr;

static std::string ExeDir() {
    char buf[2048];
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return std::string();
#else
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return std::string();
    buf[n] = 0;
#endif
    std::string p(buf);
    size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
}

/* The plugin's own folder (plugins/hspython/): an add-on's bundled Python runtime lives there as python/. */
static std::string PluginDir(const void* addr) {
    char buf[2048];
#if defined(_WIN32)
    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(addr), &mod))
        return std::string();
    DWORD n = GetModuleFileNameA(mod, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return std::string();
#else
    Dl_info info;
    if (!dladdr(addr, &info) || !info.dli_fname) return std::string();
    const size_t len = std::strlen(info.dli_fname);
    if (len >= sizeof(buf)) return std::string();
    std::memcpy(buf, info.dli_fname, len + 1);
#endif
    std::string p(buf);
    size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
}

static bool HasFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

bool Interface::Start() {
    if (g_up) return true;
    if (!Py_IsInitialized()) {
        if (PyImport_AppendInittab("mq", CreateMqModule) != 0) {
            std::fprintf(stderr, "HSPython: PyImport_AppendInittab(mq) failed\n");
            return false;
        }
        if (PyImport_AppendInittab("imgui", CreateImguiModule) != 0) {
            std::fprintf(stderr, "HSPython: PyImport_AppendInittab(imgui) failed\n");
            return false;
        }
        PyConfig config;
        PyConfig_InitPythonConfig(&config);
        config.parse_argv = 0;
        config.install_signal_handlers = 0;
        config.write_bytecode = 0;
        config.pathconfig_warnings = 0; /* no "Could not find platform independent libraries" when the runtime is beside the exe */

        /* A bundled Python runtime wins: python/ beside the plugin (the add-on's own runtime), then
         * python/ beside hailstone.exe on Windows (an installation with its Python runtime there); otherwise
         * the interpreter's own default search (the installed Python) is used. */
        char zipname[32];
        std::snprintf(zipname, sizeof(zipname), "python%d%d.zip", PY_MAJOR_VERSION, PY_MINOR_VERSION);
        std::string home;
        const std::string plugin = PluginDir(reinterpret_cast<const void*>(&Interface::Start));
        if (!plugin.empty()) {
            const std::string candidate = plugin + "python";
            if (HasFile(candidate + "/" + zipname) || HasFile(candidate + "/Lib/os.py")) home = candidate;
        }
        if (home.empty()) {
            const std::string exe = ExeDir();
            if (!exe.empty()) {
                const std::string candidate = exe + "python";
                if (HasFile(candidate + "/" + zipname) || HasFile(candidate + "/Lib/os.py")) home = candidate;
            }
        }
        if (!home.empty()) PyConfig_SetBytesString(&config, &config.home, home.c_str());
        wchar_t* argv0[2] = {(wchar_t*)L"hailstone", nullptr};
        PyStatus st = PyConfig_SetArgv(&config, 1, argv0);
        if (!PyStatus_Exception(st)) st = Py_InitializeFromConfig(&config);
        PyConfig_Clear(&config);
        if (PyStatus_Exception(st)) {
            std::fprintf(stderr, "HSPython: cannot start Python: %s\n",
                         st.err_msg ? st.err_msg : "unknown error");
            return false;
        }
    }
    g_main = PyEval_SaveThread(); /* scripts run on their own threads, GIL released here */
    g_up = true;
    return true;
}

void Interface::Stop() {
    if (!g_up) return;
    g_up = false;
    if (g_main) {
        PyEval_RestoreThread(g_main);
        g_main = nullptr;
    }
    if (Py_IsInitialized()) Py_FinalizeEx();
}

bool Interface::IsUp() { return g_up; }

const char* Interface::Version() { return Py_GetVersion(); }

} // namespace pyhost
