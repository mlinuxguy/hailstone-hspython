// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — the compiled plugin entry (the role MacroQuest's
 * src/plugins/python/MQ2Python.cpp plays in MQ2Python).
 *
 * Exports InitializePlugin/ShutdownPlugin and the client callbacks Hailstone looks for
 * (sdk/hailstone_plugin.h, ABI 4). Commands, in MacroQuest's /mqpython style:
 *   /python run <file|name> [args]   start a Python script as a macro
 *   /python stop [name|all]          ask a running script to stop
 *   /python list                     running scripts
 *   /python version                  interpreter version
 * Scripts live in `scripts/python/` in Hailstone's folder, beside `scripts/lua/`;
 * a bare name resolves to `<name>.py` there. See docs/python-macros.md.
 *
 * Threads: each macro runs on its own thread (PythonThread.cpp). OnPulse lends the
 * client's thread with host->lend_thread(host->host, 1) while it waits for the scripts'
 * current tick, then takes it back with lend_thread(host->host, 0). Our callbacks only
 * queue work or start/stop scripts (never wait on a script thread while the client's
 * thread is lent), as the SDK's Threads section requires.
 */
#include "PythonCommon.h"
#include "PythonSandbox.h"
#include "PythonInterface.h"
#include "PythonThread.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

HAILSTONE_PLUGIN

using namespace pyhost;

static std::atomic<int> g_running{0};

/* <Hailstone folder>/scripts/python, from the scripts' settings folder the client gives
 * us (scripts/config/); falls back to scripts/python under the working directory. */
static std::string ScriptsDir() {
    if (!g_host || !g_host->host) return "scripts/python";
    if (HAILSTONE_HOST_HAS(g_host, get_scripts_config_dir) && g_host->get_scripts_config_dir) {
        char buf[1024];
        buf[0] = 0;
        if (g_host->get_scripts_config_dir(g_host->host, buf, sizeof(buf)) > 0) {
            std::string cfg(buf);
            while (!cfg.empty() && (cfg.back() == '/' || cfg.back() == '\\')) cfg.pop_back();
            size_t slash = cfg.find_last_of("/\\");
            std::string base = slash == std::string::npos ? std::string() : cfg.substr(0, slash + 1);
            return base + "python";
        }
    }
    return "scripts/python";
}

static bool HasPyExt(const std::string& p) {
    return p.size() > 3 && p.compare(p.size() - 3, 3, ".py") == 0;
}

static bool FileExists(const std::string& p) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (f) std::fclose(f);
    return f != nullptr;
}

/* Scripts live in scripts/python only: /python run takes a bare script name, never a
 * path (the same rule the Lua loader enforces). A name runs <name>.py or
 * <name>/__init__.py, inside the folder. */
static std::string NormalizeScriptArg(const std::string& arg) {
    if (!HasPyExt(arg)) return arg;
    return arg.substr(0, arg.size() - 3);
}

static std::string ResolveScript(const std::string& arg) {
    std::string name = NormalizeScriptArg(arg);
    if (!IsValidScriptName(name)) return std::string();
    std::string dir = ScriptsDir();
    std::string c = dir + "/" + name + ".py";
    if (FileExists(c)) return c;
    c = dir + "/" + name + "/__init__.py";
    if (FileExists(c)) return c;
    return std::string();
}

/* Join scripts that have finished. Called on the client's thread (command handler or
 * OnPulse); threads are only ever joined there. */
static void ReapFinished() {
    if (!g_rt) return;
    std::vector<Script*> done;
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        for (auto it = g_rt->scripts.begin(); it != g_rt->scripts.end();) {
            if ((*it)->finished.load() && (*it)->child_threads.load() == 0) {
                done.push_back(*it);
                it = g_rt->scripts.erase(it);
            } else {
                ++it;
            }
        }
        g_running.store((int)g_rt->scripts.size());
    }
    for (Script* s : done) {
        if (s->thread.joinable()) s->thread.join();
        delete s;
    }
}

/* Install the script restrictions once, after the interpreter starts. Scripts get
 * scripts/python and scripts/python_modules read-only plus their own
 * scripts/config/<name>/ folder; an in-process CPython audit hook allows only listed
 * modules/events/paths. It is a guardrail, not a security boundary. */
enum class SandboxState { None, Installed, Failed };
static SandboxState g_sandbox = SandboxState::None; /* of the running interpreter: None again once that stops */

/* False when the restrictions could not be installed. No script may run then; a second try cannot succeed, since the
 * first has already changed the modules it starts from. */
static bool EnsureSandbox() {
    if (g_sandbox != SandboxState::None) return g_sandbox == SandboxState::Installed;
    std::string dir = ScriptsDir();
    std::string modules;
    size_t slash = dir.find_last_of("/\\");
    if (slash != std::string::npos) modules = dir.substr(0, slash + 1) + "python_modules";
    PyGILState_STATE gil = PyGILState_Ensure();
    g_sandbox = SandboxInstall(dir, modules) ? SandboxState::Installed : SandboxState::Failed;
    PyGILState_Release(gil);
    return g_sandbox == SandboxState::Installed;
}

static bool StartScript(const std::string& arg, const std::string& args) {
    if (!g_rt) return false;
    ReapFinished();
    std::string path = ResolveScript(arg);
    if (path.empty()) {
        WriteChatf("HSPython: no such script: %s (looked in %s)", arg.c_str(), ScriptsDir().c_str());
        return false;
    }
    const std::string folder = ScriptFolderName(NormalizeScriptArg(arg));
    bool running = false;
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        for (const Script* s : g_rt->scripts) running = running || ScriptFolderName(s->name) == folder;
    }
    if (running) { /* written with mu released, as in /python list */
        WriteChatf("HSPython: %s is already running (/python stop %s)", arg.c_str(), arg.c_str());
        return false;
    }
    if (!Interface::IsUp() && !Interface::Start()) {
        WriteChatf("HSPython: Python is not available");
        return false;
    }
    if (!EnsureSandbox()) {
        WriteChatf("HSPython: the script restrictions could not be installed, so no script is started");
        return false;
    }
    Script* s = new Script();
    s->path = path;
    s->args = args;
    s->name = NormalizeScriptArg(arg);
    if (!PrepareScript(s)) {
        WriteChatf("HSPython: cannot create the config folder for %s", s->name.c_str());
        delete s;
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        g_rt->scripts.push_back(s);
        g_running.store((int)g_rt->scripts.size());
    }
    s->thread = std::thread([](Script* self) {
        RunScriptThread(self);
        self->finished.store(true);
    }, s);
    WriteChatf("HSPython: started %s", path.c_str());
    return true;
}

static void RequestStop(const std::string& who) {
    if (!g_rt) return;
    bool all = who.empty() || who == "all";
    std::lock_guard<std::mutex> lk(g_rt->mu);
    for (Script* s : g_rt->scripts) {
        if (all || s->name == who) s->stop.store(true);
    }
    g_rt->cv_script.notify_all();
}

static void PythonCommand(void*, const char* args) {
    std::string text = args ? args : "";
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(text.begin());
    size_t sp = text.find_first_of(" \t");
    std::string verb = text.substr(0, sp == std::string::npos ? text.size() : sp);
    std::string rest = sp == std::string::npos ? std::string() : text.substr(sp + 1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.erase(rest.begin());

    if (verb == "run" || verb == "load") {
        if (rest.empty()) {
            WriteChatf("Usage: /python run <file|name> [args]");
            return;
        }
        size_t a = rest.find_first_of(" \t");
        std::string file = rest.substr(0, a == std::string::npos ? rest.size() : a);
        std::string sargs = a == std::string::npos ? std::string() : rest.substr(a + 1);
        StartScript(file, sargs);
    } else if (verb == "stop" || verb == "end") {
        ReapFinished();
        RequestStop(rest);
        WriteChatf("HSPython: stop requested");
    } else if (verb == "list") {
        ReapFinished();
        if (!g_rt) return;
        /* Copy what to print under the lock, then print with it released: WriteChatf reaches the
         * client's chat hooks, which call our own OnIncomingPluginScriptChat -> PushEvent -> mu.
         * Writing while holding mu re-enters it on this thread (and hangs or crashes the client). */
        std::vector<std::pair<std::string, std::string>> out;
        {
            std::lock_guard<std::mutex> lk(g_rt->mu);
            for (Script* s : g_rt->scripts) out.emplace_back(s->name, s->path);
        }
        if (out.empty()) {
            WriteChatf("HSPython: no Python scripts running");
        } else {
            for (const auto& [name, path] : out) WriteChatf("HSPython: %s (%s)", name.c_str(), path.c_str());
        }
    } else if (verb == "version") {
        WriteChatf("HSPython: Python %s", Interface::IsUp() ? Interface::Version() : "(not started)");
    } else {
        WriteChatf("HSPython for Hailstone: /python run <file|name> [args] | stop [name|all] | list | version");
    }
}

extern "C" {

HAILSTONE_EXPORT void InitializePlugin(void) {
    g_host = host;
    if (!g_rt) g_rt = new Runtime();
    g_stopping.store(false);
    AddCommand("/python", PythonCommand, nullptr);
    WriteChatf("HSPython loaded: Python macros are supported (/python run <script>, scripts in scripts/python/)");
}

HAILSTONE_EXPORT void ShutdownPlugin(void) {
    RemoveCommand("/python");
    g_stopping.store(true);
    std::vector<Script*> list;
    if (g_rt) {
        {
            std::lock_guard<std::mutex> lk(g_rt->mu);
            g_rt->lending = false;
            g_rt->epoch++;
            g_lend_epoch.store(g_rt->epoch, std::memory_order_release);
            g_rt->cv_script.notify_all();
            g_rt->cv_client.notify_all();
            for (Script* s : g_rt->scripts) s->stop.store(true);
            list = g_rt->scripts;
        }
        /* Give scripts that are between ticks a moment to leave; one stuck inside a host
         * call cannot finish while the client's thread is here. */
        for (Script* s : list) {
            for (int i = 0; i < 200 && !s->finished.load(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::vector<Script*> left;
        for (Script* s : list) {
            if (s->finished.load() && s->child_threads.load() == 0) {
                if (s->thread.joinable()) s->thread.join();
                delete s;
            } else {
                left.push_back(s);
            }
        }
        if (!left.empty()) {
            /* Still running (or Python threads it started are still alive): leave the Script and the interpreter
             * reachable. The client unloads this library next, so keep it mapped for those threads. If the plugin
             * is loaded again, ReapFinished frees these scripts once they end. */
            if (!Interface::Pin()) std::fprintf(stderr, "HSPython: cannot keep the plugin loaded for a running script\n");
            for (Script* s : left)
                if (s->thread.joinable()) s->thread.detach();
            std::lock_guard<std::mutex> lk(g_rt->mu);
            g_rt->scripts = std::move(left);
        } else {
            {
                std::lock_guard<std::mutex> lk(g_rt->mu);
                g_rt->scripts.clear();
                g_rt->handlers.clear(); /* the interpreter goes away below; no DECREFs */
            }
            /* Only finalise CPython when no script thread is left running. */
            ImguiShutdown(); /* drop the draw callbacks while the interpreter is still up */
            if (Interface::IsUp()) Interface::Stop();
            g_sandbox = SandboxState::None; /* the next interpreter needs its own */
            delete g_rt;
            g_rt = nullptr;
        }
        g_running.store(0);
    }
}

HAILSTONE_EXPORT void OnPulse(void) {
    try {
        if (!g_rt || g_stopping.load()) return;
        if (!g_host || !g_host->host || !g_host->lend_thread) return;
        ReapFinished();
        if (g_running.load() == 0) return;
        int r = g_host->lend_thread(g_host->host, 1);
        if (r == 0) return; /* not allowed now (nested callback, or another plugin lends) */
        bool outer = (r == 1);
        if (outer) {
            ClientLendBegin();
            WaitForLendIdle();
            /* Close the tick to scripts first, then hand the lock back. Closing bumps the
             * epoch so a script that overran sees InTick() false and its host calls no-op. */
            ClientLendClosing();
            g_host->lend_thread(g_host->host, 0);
            ClientLendEnd();
        }
    } catch (...) {
        /* A C++ exception must not unwind through the plugin's C ABI (SDK rule); letting one out makes
         * the client report the failure by writing chat, which re-enters the chat callbacks. */
    }
}

HAILSTONE_EXPORT int OnIncomingChat(const char* line, uint32_t) {
    try {
        PushEvent(EVENT_CHAT, line);
    } catch (...) {
    }
    return 0;
}

HAILSTONE_EXPORT int OnIncomingPluginScriptChat(const char* line, uint32_t) {
    try {
        PushEvent(EVENT_PLUGIN_CHAT, line);
    } catch (...) {
    }
    return 0;
}

HAILSTONE_EXPORT void OnZoned(void) {
    try {
        PushEvent(EVENT_ZONED, "");
    } catch (...) {
    }
}

} /* extern "C" */
