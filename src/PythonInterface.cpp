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
 *   - The `mq` module is a plain C extension module (mq_module.cpp), put in sys.modules
 *     when the interpreter starts, instead of a pybind11 module on disk.
 */
#include "PythonInterface.h"

#include <cstdio>
#include <cstring>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <delayimp.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace pyhost {

static bool g_up = false;
static bool g_start_failed = false; /* CPython ends the process when a failed start is tried again */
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

/* Puts the plugin's own modules in sys.modules, where `import mq` finds them. PyImport_AppendInittab is not used: the
 * Python library outlives an unloaded plugin and would keep pointers into it, which crash the next start. */
static bool AddModule(const char* name, PyObject* (*create)()) {
    PyObject* m = create();
    const bool ok = m && PyDict_SetItemString(PyImport_GetModuleDict(), name, m) == 0;
    Py_XDECREF(m);
    if (!ok) {
        PyErr_Clear();
        std::fprintf(stderr, "HSPython: cannot create the module %s\n", name);
    }
    return ok;
}

static bool HasFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

/* Is candidate a bundled runtime home? Windows packages carry pythonXY.zip (or Lib/os.py); POSIX packages carry an
 * install layout, lib/pythonX.Y/os.py. */
static bool IsBundledHome(const std::string& candidate, const char* zipname) {
    if (HasFile(candidate + "/" + zipname) || HasFile(candidate + "/Lib/os.py")) return true;
#if !defined(_WIN32)
    char path[64];
    std::snprintf(path, sizeof(path), "lib/python%d.%d/os.py", PY_MAJOR_VERSION, PY_MINOR_VERSION);
    return HasFile(candidate + "/" + path);
#else
    return false;
#endif
}

bool Interface::Start() {
    if (g_up) return true;
    if (g_start_failed) return false;
    if (Py_IsInitialized()) {
        /* Not ours: another build of the plugin was unloaded while a script of its own still ran, and left its
         * interpreter up. That one cannot be shared or restarted. */
        std::fprintf(stderr, "HSPython: an earlier copy of the plugin still has a script running; restart Hailstone\n");
        return false;
    }
    {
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
            if (IsBundledHome(candidate, zipname)) home = candidate;
        }
        if (home.empty()) {
            const std::string exe = ExeDir();
            if (!exe.empty()) {
                const std::string candidate = exe + "python";
                if (IsBundledHome(candidate, zipname)) home = candidate;
            }
        }
#if defined(__linux__)
        /* The client loads plugins RTLD_LOCAL, so the libpython this plugin links through NEEDED stays out of the
         * global symbol scope; extension modules in lib-dynload/ resolve Python symbols from the global scope.
         * Promote the library before the interpreter starts (a second dlopen of the loaded object): the bundled one
         * by its path, an installed Python's by its name. */
        {
            char libname[64];
            std::snprintf(libname, sizeof(libname), "libpython%d.%d.so.1.0", PY_MAJOR_VERSION, PY_MINOR_VERSION);
            const std::string libpath = home.empty() ? std::string(libname) : home + "/lib/" + libname;
            void* promoted = dlopen(libpath.c_str(), RTLD_NOW | RTLD_GLOBAL);
            if (!promoted) std::fprintf(stderr, "HSPython: cannot promote %s: %s\n", libpath.c_str(), dlerror());
        }
#endif
        if (!home.empty()) {
            PyConfig_SetBytesString(&config, &config.home, home.c_str());
            /* Explicit search path: the add-on's runtime is not adjacent to the executable the way a normal install
             * is. Windows: a zipped stdlib plus DLLs/ beside python3xx.dll. POSIX: an install layout, lib/pythonX.Y
             * and its lib-dynload/ beside the bundled libpython (found through the plugin's $ORIGIN/python/lib
             * RUNPATH). */
            config.module_search_paths_set = 1;
#if defined(_WIN32)
            const char* subdirs[] = {zipname, "Lib", "DLLs"};
#else
            char stdlib[32], dynload[64];
            std::snprintf(stdlib, sizeof(stdlib), "lib/python%d.%d", PY_MAJOR_VERSION, PY_MINOR_VERSION);
            std::snprintf(dynload, sizeof(dynload), "%s/lib-dynload", stdlib);
            const char* subdirs[] = {zipname, stdlib, dynload};
#endif
            for (const char* sub : subdirs) {
                std::string entry = home + "/" + sub;
                wchar_t* wide = Py_DecodeLocale(entry.c_str(), nullptr);
                if (!wide) continue;
                if (PyStatus_Exception(PyWideStringList_Append(&config.module_search_paths, wide))) {
                    PyMem_RawFree(wide);
                    PyConfig_Clear(&config);
                    std::fprintf(stderr, "HSPython: cannot configure sys.path for %s\n", home.c_str());
                    return false;
                }
                PyMem_RawFree(wide);
            }
        }
        wchar_t* argv0[2] = {(wchar_t*)L"hailstone", nullptr};
        PyStatus st = PyConfig_SetArgv(&config, 1, argv0);
        if (!PyStatus_Exception(st)) st = Py_InitializeFromConfig(&config);
        PyConfig_Clear(&config);
        if (PyStatus_Exception(st)) {
            g_start_failed = true;
            Pin(); /* so a reloaded plugin still knows */
            std::fprintf(stderr, "HSPython: cannot start Python: %s\n",
                         st.err_msg ? st.err_msg : "unknown error");
            return false;
        }
    }
    if (!AddModule("mq", CreateMqModule) || !AddModule("imgui", CreateImguiModule)) {
        Py_FinalizeEx();
        return false;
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
    if (Py_IsInitialized()) {
        /* Run atexit handlers and __del__ finalisers inside Py_FinalizeEx through the
         * normal fail-closed audit hook. There is no trusted bypass: they belong to scripts,
         * so any audited operation (os.system, writing files, loading a library) is refused. */
        Py_FinalizeEx();
    }
}

bool Interface::IsUp() { return g_up; }

bool Interface::Pin() {
    const void* self = reinterpret_cast<const void*>(&Interface::Pin);
#if defined(_WIN32)
    HMODULE mod = nullptr;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCSTR>(self), &mod) != 0;
#else
    Dl_info info;
    return dladdr(self, &info) && info.dli_fname && dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
#endif
}

const char* Interface::Version() { return Py_GetVersion(); }

} // namespace pyhost

#if defined(_WIN32)
/* The add-on carries its Python runtime inside its own folder (python/ beside the plugin), and the client's loader
 * does not add that folder to the DLL search path. The Python DLL is delay-loaded so the plugin can start without it
 * beside hailstone.exe; on the first Python call, serve it from python/ beside the plugin. Returning nullptr leaves
 * the default loader search alone, which keeps a copy beside hailstone.exe working for local installs. */
static FARPROC WINAPI HspythonDelayLoad(unsigned notify, PDelayLoadInfo info) {
    if (notify != dliNotePreLoadLibrary || !info || !info->szDll) return nullptr;
    HMODULE self = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(&HspythonDelayLoad), &self))
        return nullptr;
    char buf[2048];
    DWORD n = GetModuleFileNameA(self, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return nullptr;
    std::string path(buf);
    size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return nullptr;
    path.resize(slash + 1);
    path += "python/";
    path += info->szDll;
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    HMODULE dll = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    return reinterpret_cast<FARPROC>(dll);
}
extern "C" const PfnDliHook __pfnDliNotifyHook2 = HspythonDelayLoad;

/* Data-symbol accessors (see PyDataShim.h). Touching a delay-loaded function first makes the delay-load hook
 * resolve pythonXY.dll from python/ beside the plugin; the symbols are then read straight out of that module. */
static HMODULE HspythonPythonModule() {
    static HMODULE mod = []() -> HMODULE {
        (void)Py_IsInitialized(); /* delay-load trigger */
        return GetModuleHandleA(HSPYTHON_PY_DLL);
    }();
    return mod;
}
static PyObject* HspythonPyDataStruct(const char* name) {
    HMODULE mod = HspythonPythonModule();
    return mod ? reinterpret_cast<PyObject*>(GetProcAddress(mod, name)) : nullptr;
}
static PyObject* HspythonPyDataPointer(const char* name) {
    HMODULE mod = HspythonPythonModule();
    if (!mod) return nullptr;
    PyObject** p = reinterpret_cast<PyObject**>(GetProcAddress(mod, name));
    return p ? *p : nullptr;
}
extern "C" PyObject* HspythonPyNone(void) { static PyObject* p = HspythonPyDataStruct("_Py_NoneStruct"); return p; }
extern "C" PyObject* HspythonPyTrue(void) { static PyObject* p = HspythonPyDataStruct("_Py_TrueStruct"); return p; }
extern "C" PyObject* HspythonPyFalse(void) { static PyObject* p = HspythonPyDataStruct("_Py_FalseStruct"); return p; }
extern "C" PyObject* HspythonPyExcKeyError(void) { static PyObject* p = HspythonPyDataPointer("PyExc_KeyError"); return p; }
extern "C" PyObject* HspythonPyExcPermissionError(void) { static PyObject* p = HspythonPyDataPointer("PyExc_PermissionError"); return p; }
extern "C" PyObject* HspythonPyExcRuntimeError(void) { static PyObject* p = HspythonPyDataPointer("PyExc_RuntimeError"); return p; }
extern "C" PyObject* HspythonPyExcSystemExit(void) { static PyObject* p = HspythonPyDataPointer("PyExc_SystemExit"); return p; }
extern "C" PyObject* HspythonPyExcTypeError(void) { static PyObject* p = HspythonPyDataPointer("PyExc_TypeError"); return p; }
extern "C" PyObject* HspythonPyExcValueError(void) { static PyObject* p = HspythonPyDataPointer("PyExc_ValueError"); return p; }
#endif
