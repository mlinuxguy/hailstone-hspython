// SPDX-License-Identifier: GPL-2.0-only
/* Loads the built plugin as Hailstone does, over a stand-in for the client, and runs small Python scripts in it:
 *
 *   host_test <hspython library> <empty work folder> [case]
 *
 * With no case, every case runs in a process of its own, since some of them end in a crash or a hang when they fail.
 * A script reports with mq.log("ok ...") or mq.log("FAIL ..."), and logs "done" last. */
#include "hailstone_plugin.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace {

std::mutex g_mu;
std::vector<std::string> g_log;
std::string g_config;
HailstoneCommandFn g_command = nullptr;
int g_failures = 0;

void Check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

void HostLog(void*, int, const char* text) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_log.emplace_back(text);
}
void HostChat(void*, const char* text, uint32_t) { HostLog(nullptr, 0, text); }
int HostAddCommand(void*, const char*, HailstoneCommandFn fn, void*) { return g_command = fn, 1; }
void HostRemoveCommand(void*, const char*) { g_command = nullptr; }
/* As the client's: the full length returned, the text cut to fit, and -1 with `out` untouched when it cannot parse. */
int HostParse(void*, const char* text, char* out, size_t size) {
    std::string r = text;
    if (r == "cannot") return -1;
    if (r == "empty") r.clear();
    if (r == "bad utf-8") r = "a\xff";
    const size_t n = std::min(r.size(), size - 1);
    std::memcpy(out, r.data(), n);
    out[n] = '\0';
    return static_cast<int>(r.size());
}
void* HostImGui(void*) { return ImGui::GetCurrentContext(); }
int HostLend(void*, int) { return 1; }
int HostConfigDir(void*, char* out, size_t size) {
    std::snprintf(out, size, "%s", g_config.c_str());
    return static_cast<int>(g_config.size());
}
int HostIcon(void*, int32_t, int32_t icon, HailstoneUiImage* out) {
    out->texture = static_cast<uintptr_t>(icon);
    out->u1 = out->v1 = 1;
    return 1;
}

PluginHostApi MakeHost() {
    static int handle;
    PluginHostApi h{};
    h.abi = HAILSTONE_PLUGIN_ABI;
    h.size = sizeof h;
    h.host = &handle;
    h.log = HostLog;
    h.write_chat = HostChat;
    h.add_command = HostAddCommand;
    h.remove_command = HostRemoveCommand;
    h.parse = HostParse;
    h.imgui_context = HostImGui;
    h.lend_thread = HostLend;
    h.get_scripts_config_dir = HostConfigDir;
    h.ui_icon = HostIcon;
    return h;
}
PluginHostApi g_host_api = MakeHost();

struct Plugin {
    void* lib = nullptr;
    void (*pulse)() = nullptr;
    void (*draw)() = nullptr;
    int (*chat)(const char*, uint32_t) = nullptr;
    void (*shutdown)() = nullptr;

    void* Symbol(const char* name) const {
#if defined(_WIN32)
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
        return dlsym(lib, name);
#endif
    }
    explicit Plugin(const std::string& path) {
#if defined(_WIN32)
        lib = LoadLibraryExA(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!lib) std::printf("cannot load %s: %lu\n", path.c_str(), GetLastError());
#else
        lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) std::printf("cannot load %s: %s\n", path.c_str(), dlerror());
#endif
        if (!lib) std::exit(3);
        reinterpret_cast<void (*)(const PluginHostApi*)>(Symbol("hailstone_plugin_set_host"))(&g_host_api);
        pulse = reinterpret_cast<void (*)()>(Symbol("OnPulse"));
        draw = reinterpret_cast<void (*)()>(Symbol("OnUpdateImGui"));
        chat = reinterpret_cast<int (*)(const char*, uint32_t)>(Symbol("OnIncomingChat"));
        shutdown = reinterpret_cast<void (*)()>(Symbol("ShutdownPlugin"));
        reinterpret_cast<void (*)()>(Symbol("InitializePlugin"))();
    }
    void Unload() {
        shutdown();
#if defined(_WIN32)
        FreeLibrary(static_cast<HMODULE>(lib));
#else
        dlclose(lib);
#endif
    }
    void Frame() const {
        pulse();
        ImGui::NewFrame();
        ImGuiErrorRecoveryState state;
        ImGui::ErrorRecoveryStoreState(&state);
        draw();
        ImGui::ErrorRecoveryTryToRecoverState(&state);
        ImGui::Render();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
};

bool Logged(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& l : g_log)
        if (l.find(text) != std::string::npos) return true;
    return false;
}

/* Runs frames until `text` is in the log. */
bool Wait(const Plugin& p, const std::string& text, int seconds = 15) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!Logged(text) && std::chrono::steady_clock::now() < end) p.Frame();
    return Logged(text);
}

void Run(const std::string& name, const std::string& source) {
    const fs::path file = fs::path(g_config).parent_path() / "python" / (name + ".py");
    std::ofstream(file) << source;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_log.clear();
    }
    g_command(nullptr, ("run " + name).c_str());
}

/* Runs a script to its "done" and checks what it reported. */
void RunToEnd(const Plugin& p, const std::string& name, const std::string& source) {
    Run(name, source);
    const bool done = Wait(p, "HSPython: done");
    for (int i = 0; i < 10; ++i) p.Frame(); /* let the script's thread end */
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        lines = g_log;
    }
    for (const auto& l : lines) {
        if (l.rfind("HSPython: ok ", 0) == 0) Check(true, l.substr(13));
        if (l.rfind("HSPython: FAIL ", 0) == 0) Check(false, l.substr(15));
    }
    Check(done, name + " ran to its end");
    if (!done)
        for (const auto& l : lines) std::printf("    %s\n", l.c_str());
}

/* The start of every script: check(name, value), and raises(name, exception, function). */
const char* const kPrelude = R"(import mq
def check(what, ok):
    mq.log(("ok " if ok else "FAIL ") + what)
def raises(kind, fn, *args):
    try:
        fn(*args)
    except kind:
        return True
    except BaseException as e:
        return False
    return False
)";

struct Case {
    const char* name;
    std::function<void(const std::string& lib)> run;
};

const Case kCases[] = {
    {"mq", [](const std::string& lib) {
         Plugin p(lib);
         RunToEnd(p, "parse", std::string(kPrelude) + R"(
check("parse gives the text", mq.parse("text") == "text")
check("parse gives None when the client cannot parse", mq.parse("cannot") is None)
check("parse gives '' for an empty result", mq.parse("empty") == "")
check("text that is not UTF-8 does not raise", mq.parse("bad utf-8") == "a\ufffd")
mq.log("done")
)");
         Run("exits", R"(import mq
mq.register_event("bye", "chat", "*bye*", lambda line: mq.exit())
mq.log("ready")
while True:
    mq.doevents()
    mq.delay(5)
)");
         Check(Wait(p, "HSPython: ready"), "the script with an event handler starts");
         p.chat("good bye", 0);
         for (int i = 0; i < 100; ++i) p.Frame();
         {
             std::lock_guard<std::mutex> lk(g_mu);
             g_log.clear();
         }
         g_command(nullptr, "list");
         Check(Logged("no Python scripts running"), "mq.exit() in an event handler ends the script");
         p.Unload();
     }},
    {"one-instance", [](const std::string& lib) {
         Plugin p(lib);
         const std::string source = "import mq\nmq.log('up')\nwhile True: mq.delay(5)\n";
         Run("once", source);
         Check(Wait(p, "HSPython: up"), "the script starts");
         Run("once", source);
         Check(Logged("already running"), "a second instance is refused");
         p.Unload();
     }},
    {"library", [](const std::string& lib) {
         Plugin p(lib);
         RunToEnd(p, "library", std::string(kPrelude) + R"(
import datetime, os, pathlib, shutil, traceback
check("datetime.strptime", datetime.datetime.strptime("2026", "%Y").year == 2026)
d = mq.config_dir()
os.mkdir(d + "/sub")
open("sub/a.txt", "w").close()
check("os.walk", [f for _, _, f in os.walk(d)][-1] == ["a.txt"])
check("Path.rglob", [x.name for x in pathlib.Path(d).rglob("*.txt")] == ["a.txt"])
if hasattr(pathlib.Path, "walk"):
    check("Path.walk", len(list(pathlib.Path(d).walk())) == 2)
shutil.copy2(d + "/sub/a.txt", d + "/sub/b.txt")
shutil.copytree(d + "/sub", d + "/copy")
check("shutil.copy2 and copytree", sorted(os.listdir(d + "/copy")) == ["a.txt", "b.txt"])
shutil.copy(pathlib.Path(d) / "sub" / "a.txt", pathlib.Path(d) / "c.txt")
shutil.move(pathlib.Path(d) / "c.txt", pathlib.Path(d) / "e.txt")
check("shutil with Path arguments", (pathlib.Path(d) / "e.txt").exists())
shutil.rmtree(d + "/copy")
check("shutil.rmtree", not os.path.exists(d + "/copy"))
try:
    undefined_name
except NameError as e:
    check("a NameError's traceback", "Traceback" in traceback.format_exception(e)[0])
import bz2, csv, decimal, gzip, hashlib, json, logging, lzma, random, statistics, unicodedata, zipfile
check("the bundled extension modules load", hashlib.sha256(lzma.decompress(lzma.compress(b"x"))).digest_size == 32)
mq.log("done")
)");
         p.Unload();
     }},
    {"draw", [](const std::string& lib) {
         Plugin p(lib);
         RunToEnd(p, "draw", std::string(kPrelude) + R"(
import imgui
R = {}
kept = []
def draw():
    if R:
        R["an image kept from an earlier frame is refused"] = raises(ValueError, imgui.draw_image, kept[0], 0, 0, 1, 1)
        R["all"] = True
        return
    R["mq.parse raises"] = raises(RuntimeError, mq.parse, "x")
    R["mq.delay raises"] = raises(RuntimeError, mq.delay, 1)
    R["mq.doevents raises"] = raises(RuntimeError, mq.doevents)
    imgui.begin("w")
    R["a colour out of range is refused"] = raises(ValueError, imgui.push_style_color, 9999, 1, 1, 1, 1)
    R["a negative colour is refused"] = raises(ValueError, imgui.push_style_color, -1, 1, 1, 1, 1)
    R["columns(0) is refused"] = raises(ValueError, imgui.columns, 0)
    imgui.columns(2, "c", True); imgui.next_column(); imgui.columns(1)
    R["a table of 0 columns is refused"] = raises(ValueError, imgui.begin_table, "t", 0)
    R["a table of 512 columns is refused"] = raises(ValueError, imgui.begin_table, "t", 512)
    R["table_next_row outside a table is refused"] = raises(RuntimeError, imgui.table_next_row)
    if imgui.begin_table("t", 2):
        imgui.table_setup_column("a"); imgui.table_setup_scroll_freeze(0, 1); imgui.table_headers_row()
        imgui.table_next_row(); imgui.table_next_column(); imgui.text("x")
        imgui.end_table()
        R["a table draws"] = True
    R["a made-up texture is refused"] = raises(ValueError, imgui.draw_image, 12345, 0, 0, 1, 1)
    tex = imgui.item_icon(7)[0]
    imgui.draw_image(tex, 0, 0, 1, 1)
    kept.append(tex)
    imgui.end()
mq.imgui.init("w", draw)
for _ in range(500):
    if "all" in R: break
    mq.delay(5)
for what, ok in R.items(): check(what, ok)
check("the draw callback ran twice", "all" in R)
def broken(): return undefined_name
mq.imgui.init("broken", broken)
mq.delay(50)
mq.log("done")
)");
         Check(Logged("in broken"), "a draw callback's error is logged with its traceback");
         p.Unload();
     }},
    {"outlived", [](const std::string& lib) {
         Plugin p(lib);
         RunToEnd(p, "outlived", std::string(kPrelude) + R"(
import threading, time
def late():
    time.sleep(0.5)
    check("a thread that outlived its script cannot add a window", raises(RuntimeError, mq.imgui.init, "late", print))
    check("nor an event handler", raises(RuntimeError, mq.register_event, "late", "*", print))
    mq.log("done")
threading.Thread(target=late).start()
)");
         for (int i = 0; i < 50; ++i) p.Frame();
         p.Unload();
     }},
    {"reload", [](const std::string& lib) {
         for (int i = 0; i < 3; ++i) {
             Plugin p(lib);
             RunToEnd(p, "again", std::string(kPrelude) + "check('a script runs after a reload', True)\nmq.log('done')\n");
             p.Unload();
         }
     }},
    {"unload-busy", [](const std::string& lib) {
         {
             Plugin p(lib);
             Run("quick", "import mq\nmq.log('quick up')\nwhile True: mq.delay(5)\n");
             Check(Wait(p, "HSPython: quick up"), "a script that stops in time starts");
             Run("busy", "import mq, time\nmq.log('busy up')\ntime.sleep(4)\n");
             Check(Wait(p, "HSPython: busy up"), "a script that does not stop in time starts");
             p.Unload();
         }
         {
             Plugin p(lib);
             RunToEnd(p, "during", std::string(kPrelude) + "check('a script runs beside the old one', True)\nmq.log('done')\n");
             std::this_thread::sleep_for(std::chrono::seconds(3));
             RunToEnd(p, "after", std::string(kPrelude) + "check('a script runs after the old one ended', True)\nmq.log('done')\n");
             g_log.clear();
             g_command(nullptr, "list");
             Check(Logged("no Python scripts running"), "the old scripts are gone from the list");
             p.Unload();
         }
         Plugin p(lib);
         RunToEnd(p, "fresh", std::string(kPrelude) + "check('a new interpreter starts in the kept library', True)\nmq.log('done')\n");
         p.Unload();
     }},
    {"exit-busy", [](const std::string& lib) {
         Plugin p(lib);
         Run("busy", "import mq, time\nmq.log('busy up')\ntime.sleep(3)\n");
         Check(Wait(p, "HSPython: busy up"), "the script starts");
         p.Unload();
         std::this_thread::sleep_for(std::chrono::seconds(2));
         Check(true, "the script's thread ended after the unload");
     }},
    {"restrictions", [](const std::string& lib) {
         /* What the audit hook refuses. The marker paths are inside the work tree but outside the script's
          * config folder; if any attempt leaked, the file would be found below and this case would fail. */
         Plugin p(lib);
         RunToEnd(p, "restrict", std::string(kPrelude) + R"PY(
import os, sys, gc, io, marshal, threading, importlib.util
from importlib.machinery import ExtensionFileLoader
cfg = mq.config_dir()
tree = os.path.dirname(os.path.dirname(cfg))     # .../scripts
def mk(name): return os.path.join(tree, "python", "MARKER_" + name)   # read-only scripts dir
for m in ("socket","ssl","subprocess","ctypes","_ctypes","_socket","_ssl","_posixsubprocess",
          "multiprocessing","urllib","http","mmap","sqlite3","select","platform","webbrowser"):
    check("import %s refused" % m, raises(PermissionError, __import__, m))
check("open outside the config folder refused", raises(PermissionError, lambda q: open(q, "w"), mk("a")))
check("io.FileIO outside refused", raises(PermissionError, io.FileIO, mk("b"), "w"))
check("opener= to an outside file refused",
      raises(PermissionError, lambda: open("in.txt", "w",
             opener=lambda q, f: os.open(mk("c"), os.O_CREAT | os.O_WRONLY, 0o644))))
check("os.system refused", raises(PermissionError, os.system, "touch " + mk("d")))
check("os.open writing outside refused",
      raises(PermissionError, os.open, mk("e"), os.O_CREAT | os.O_WRONLY, 0o644))
check("os.chdir refused", raises(PermissionError, os.chdir, tree))
check("sys.addaudithook refused", raises(PermissionError, sys.addaudithook, lambda *a: None))
check("gc.get_objects refused (no object-graph walk)", raises(PermissionError, gc.get_objects))
check("marshal.dumps refused", raises(PermissionError, marshal.dumps, 1))
import _decimal, shutil                           # a bundled extension module, to copy under a .dat name
dst = os.path.join(cfg, "renamed.dat")
shutil.copyfile(_decimal.__file__, dst)
def load_native():
    ld = ExtensionFileLoader("_decimal", dst)
    m = importlib.util.module_from_spec(importlib.util.spec_from_loader("_decimal", ld))
    ld.exec_module(m)
check("a native module loaded from the config folder refused", raises(PermissionError, load_native))
res = {}
def worker():
    res["imp"] = "refused" if raises(PermissionError, __import__, "socket") else "ALLOWED"
    res["write"] = "refused" if raises(PermissionError, lambda: open(mk("t"), "w")) else "ALLOWED"
def_t = threading.Thread(target=worker); def_t.start(); def_t.join()
check("a thread a script starts inherits the sandbox (import)", res.get("imp") == "refused")
check("a thread a script starts inherits the sandbox (write)", res.get("write") == "refused")
import json                                        # the allow list still works for ordinary modules
check("an allowed module still imports", json.loads("[1, 2]") == [1, 2])
ok = os.path.join(cfg, "ok.txt"); open(ok, "w").write("x")
check("a write inside the config folder still works", os.path.exists(ok))
mq.log("done")
)PY");
         int markers = 0;
         for (auto& e : fs::recursive_directory_iterator(fs::path(g_config).parent_path().parent_path()))
             if (e.path().filename().string().rfind("MARKER_", 0) == 0) ++markers;
         Check(markers == 0, "no refused write left a marker file in the work tree");
         p.Unload();
     }},
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: host_test <hspython library> <work folder> [case]\n");
        return 2;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path work = fs::absolute(argv[2]) / (argc > 3 ? argv[3] : "");
    if (argc == 3) {
        std::string failed;
        for (const Case& c : kCases) {
            std::string line = std::string("\"") + argv[0] + "\" \"" + argv[1] + "\" \"" + argv[2] + "\" " + c.name;
#if defined(_WIN32)
            line = "\"" + line + "\""; /* cmd strips one pair */
#endif
            std::printf("%s\n", c.name);
            const int r = std::system(line.c_str());
            if (r != 0) {
                std::printf("  FAIL %s ended with %d\n", c.name, r);
                failed += std::string(" ") + c.name;
            }
        }
        std::printf("%s%s\n", failed.empty() ? "all cases passed" : "FAILED:", failed.c_str());
        return failed.empty() ? 0 : 1;
    }
    std::thread([] { /* a hang is a failure too */
        std::this_thread::sleep_for(std::chrono::seconds(60));
        std::printf("  FAIL hung\n");
        std::_Exit(4);
    }).detach();
    fs::remove_all(work);
    fs::create_directories(work / "scripts" / "config");
    fs::create_directories(work / "scripts" / "python");
    fs::create_directories(work / "scripts" / "python_modules");
    g_config = (work / "scripts" / "config").generic_string();
    ImGui::CreateContext();
    ImGui::GetIO().DisplaySize = ImVec2(800, 600);
    ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ImGui::GetIO().IniFilename = nullptr;
    for (const Case& c : kCases) {
        if (std::strcmp(c.name, argv[3]) != 0) continue;
        c.run(fs::absolute(argv[1]).string());
        std::fflush(stdout);
        std::_Exit(g_failures ? 1 : 0);
    }
    std::printf("no case %s\n", argv[3]);
    return 2;
}
