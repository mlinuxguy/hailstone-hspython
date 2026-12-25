// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — script threads, tick lending, events (port of MacroQuest's
 * src/plugins/hspython/PythonThread.cpp and PythonEvent.cpp onto sdk/hailstone_plugin.h).
 *
 * The handshake, in one place:
 *   - OnPulse (client's thread) calls host->lend_thread(host->host, 1) and then
 *     ClientLendBegin(): the game lock is now lent to this plugin for the duration of
 *     that call. OnPulse must only wait; it waits on cv_client until pending == 0 and
 *     busy == 0, calls lend_thread(host->host, 0) and ClientLendEnd().
 *   - A script thread in EnterTick() registers as pending, wakes when the lend opens,
 *     becomes busy and runs with tl_in_tick set (and InTick() true).
 *   - LeaveTick() drops out of busy and wakes OnPulse so it can close the lend. That is
 *     what mq.delay() does before it sleeps, so other threads and the client get the
 *     lock back between ticks.
 *   - If a script overruns OnPulse's wait, ClientLendEnd() bumps the epoch; the stale
 *     script's InTick() is false, so its host calls become no-ops until it takes a new
 *     tick.
 */
#include "PythonThread.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <cstring>

namespace pyhost {

Runtime* g_rt = nullptr;
std::atomic<bool> g_stopping{false};
std::atomic<uint64_t> g_lend_epoch{0};

thread_local bool tl_in_tick = false;
thread_local uint64_t tl_grant = 0;
thread_local Script* tl_script = nullptr;
thread_local bool tl_thread_owned = false;
thread_local bool tl_on_client = false;

static const char* const kOwnerCapsule = "hspython.ScriptOwner";

static void OwnerTokenDestroy(PyObject* cap) {
    if (!PyCapsule_IsValid(cap, kOwnerCapsule)) return;
    Script* s = static_cast<Script*>(PyCapsule_GetPointer(cap, kOwnerCapsule));
    if (s) s->child_threads.fetch_sub(1, std::memory_order_acq_rel);
}

PyObject* ThreadOwnerToken() {
    if (!tl_script) Py_RETURN_NONE;
    tl_script->child_threads.fetch_add(1, std::memory_order_acq_rel);
    PyObject* cap = PyCapsule_New(tl_script, kOwnerCapsule, OwnerTokenDestroy);
    if (!cap) tl_script->child_threads.fetch_sub(1, std::memory_order_acq_rel);
    return cap;
}

bool BindThreadOwner(PyObject* token) {
    if (!token || token == Py_None) return true;
    if (!PyCapsule_IsValid(token, kOwnerCapsule)) {
        PyErr_SetString(PyExc_TypeError, "invalid script thread token");
        return false;
    }
    Script* s = static_cast<Script*>(PyCapsule_GetPointer(token, kOwnerCapsule));
    if (!s) return false;
    if (tl_script == s) return true;
    if (tl_script) {
        PyErr_SetString(PyExc_RuntimeError, "this thread already belongs to another script");
        return false;
    }
    tl_script = s;
    tl_thread_owned = true;
    return true;
}

void UnbindThreadOwner() {
    if (!tl_thread_owned) return;
    tl_script = nullptr;
    tl_thread_owned = false;
}

/* How long OnPulse waits for scripts to leave the tick before taking the lock back. */
static constexpr auto kLendTimeout = std::chrono::milliseconds(250);

bool StopRequested() {
    return g_stopping.load(std::memory_order_acquire) || (tl_script && tl_script->stop.load());
}

/* ---- events ---- */

void PushEvent(int kind, const char* text) {
    if (!g_rt) return;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    /* Every running script gets its own copy: a chat line is not consumed by whichever
     * script happens to call mq.doevents() first. */
    for (Script* s : g_rt->scripts) {
        if (s->events.size() < 4096) {
            Event e;
            e.kind = kind;
            e.text = text ? text : "";
            s->events.push_back(std::move(e));
        }
    }
}

std::deque<Event> TakeEvents(Script* script) {
    std::deque<Event> out;
    if (!g_rt || !script) return out;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    out.swap(script->events);
    return out;
}

/* ---- client side (OnPulse) ---- */

void ClientLendBegin() {
    if (!g_rt) return;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    g_rt->lending = true;
    g_rt->epoch++;
    g_lend_epoch.store(g_rt->epoch, std::memory_order_release);
    g_rt->cv_script.notify_all();
}

/* Called on the client's thread once the wait is over and the lock is being taken back, so
 * no script can enter a tick while lend_thread(host->host, 0) runs. Any script still inside
 * one keeps its old grant, which the epoch bump makes stale (InTick() false). */
void ClientLendClosing() {
    if (!g_rt) return;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    g_rt->lending = false;
    g_rt->epoch++;
    g_lend_epoch.store(g_rt->epoch, std::memory_order_release);
    g_rt->cv_script.notify_all();
}

void ClientLendEnd() {
    if (!g_rt) return;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    g_rt->lending = false;
    g_rt->busy = 0; /* a script that overran was cut off above */
    g_rt->cv_script.notify_all();
    g_rt->cv_client.notify_all();
}

/* Called on the client's thread (from OnPulse) with the lock lent; returns true when
 * the lend has closed. */
bool WaitForLendIdle() {
    if (!g_rt) return true;
    std::unique_lock<std::mutex> lk(g_rt->mu);
    return g_rt->cv_client.wait_for(lk, kLendTimeout, [] {
        return g_rt->pending == 0 && g_rt->busy == 0;
    });
}

/* ---- script side ---- */

bool EnterTick() {
    if (!g_rt || tl_on_client) return false;
    if (tl_script && tl_script->stop.load(std::memory_order_acquire)) return false;
    std::unique_lock<std::mutex> lk(g_rt->mu);
    if (g_stopping.load(std::memory_order_acquire)) return false;
    if (!g_rt->lending) {
        g_rt->pending++;
        g_rt->cv_client.notify_all();
        g_rt->cv_script.wait(lk, [] {
            return g_rt->lending || g_stopping.load(std::memory_order_acquire) ||
                   (tl_script && tl_script->stop.load(std::memory_order_acquire));
        });
        g_rt->pending--;
        g_rt->cv_client.notify_all();
        if (!g_rt->lending) return false; /* stopping */
        if (tl_script && tl_script->stop.load(std::memory_order_acquire)) return false;
    }
    g_rt->busy++;
    tl_in_tick = true;
    tl_grant = g_rt->epoch;
    g_rt->cv_client.notify_all();
    return true;
}

void LeaveTick() {
    if (!tl_in_tick) return;
    tl_in_tick = false;
    if (!g_rt) return;
    std::lock_guard<std::mutex> lk(g_rt->mu);
    if (tl_grant == g_rt->epoch && g_rt->busy > 0) g_rt->busy--;
    g_rt->cv_client.notify_all();
}

bool CanRegisterCallbacks() {
    if (tl_script && !tl_script->main_done.load(std::memory_order_acquire)) return true;
    PyErr_SetString(PyExc_RuntimeError, "callbacks can only be registered while the script itself is running");
    return false;
}

PyObject* ClientText(const char* text) {
    if (!text) text = "";
    return PyUnicode_DecodeUTF8(text, static_cast<Py_ssize_t>(std::strlen(text)), "replace");
}

/* ---- diagnostics ---- */

/* Format an exception with file/line context when the stdlib traceback module is usable;
 * fall back to the bare exception text when it is not. */
std::string FormatException(PyObject* type, PyObject* value, PyObject* tb) {
    std::string out;
    PyObject* mod = PyImport_ImportModule("traceback");
    if (mod) {
        PyObject* fn = PyObject_GetAttrString(mod, "format_exception");
        if (fn) {
            PyObject* res = PyObject_CallFunctionObjArgs(fn, type ? type : Py_None,
                value ? value : Py_None, tb ? tb : Py_None, nullptr);
            if (res && PyList_Check(res)) {
                Py_ssize_t n = PyList_GET_SIZE(res);
                for (Py_ssize_t i = 0; i < n; i++) {
                    PyObject* item = PyList_GET_ITEM(res, i);
                    const char* part = PyUnicode_Check(item) ? PyUnicode_AsUTF8(item) : nullptr;
                    if (part) out += part;
                }
            }
            Py_XDECREF(res);
            Py_DECREF(fn);
        }
        Py_DECREF(mod);
    }
    if (PyErr_Occurred()) PyErr_Clear();
    if (out.empty()) {
        PyObject* s = value ? PyObject_Str(value) : nullptr;
        const char* msg = s ? PyUnicode_AsUTF8(s) : "(error)";
        out = msg ? msg : "(error)";
        Py_XDECREF(s);
    }
    return out;
}

void LogPythonError(const char* where) {
    /* No trusted scope: formatting the exception can call a script's own __str__ and
     * helpers, and every audited operation they perform must go through the same hook as
     * the script itself. Callers on script threads already have tl_script set. */
    PyObject *type = nullptr, *value = nullptr, *tb = nullptr;
    PyErr_Fetch(&type, &value, &tb);
    PyErr_NormalizeException(&type, &value, &tb);
    std::string text = FormatException(type, value, tb);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();

    char header[512];
    std::snprintf(header, sizeof(header), "HSPython: error in %s:", where ? where : "script");
    std::fprintf(stderr, "%s\n%s\n", header, text.c_str());

    bool entered = false;
    if (!InTick()) {
        PyThreadState* save = PyEval_SaveThread();
        entered = EnterTick();
        PyEval_RestoreThread(save);
    }
    bool can_log = g_host && g_host->log && g_host->host && InTick();
    if (can_log) g_host->log(g_host->host, 3, header);
    size_t start = 0;
    int lines = 0;
    while (can_log && start <= text.size() && lines < 80) {
        size_t end = text.find('\n', start);
        std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        while (!line.empty() && line.back() == '\r') line.pop_back();
        std::string out = "HSPython:   " + line;
        g_host->log(g_host->host, 3, out.c_str());
        lines++;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (entered && InTick()) LeaveTick();
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(tb);
}

/* Drop every handler (and its Python reference) once a script has finished. */
static void ClearHandlers(Script* s) {
    if (!g_rt) return;
    std::vector<PyObject*> fns;
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        for (auto it = g_rt->handlers.begin(); it != g_rt->handlers.end();) {
            if (it->owner == s) {
                fns.push_back(it->fn);
                it = g_rt->handlers.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (PyObject* fn : fns) Py_XDECREF(fn);
}

/* ---- script entry ---- */

void RunScriptThread(Script* s) {
    PyGILState_STATE gil = PyGILState_Ensure();
    tl_script = s;
    tl_in_tick = false;

    PyObject* argv = PyList_New(0);
    if (argv) {
        PyObject* a0 = PyUnicode_FromString(s->name.c_str());
        if (a0) PyList_Append(argv, a0);
        Py_XDECREF(a0);
        /* s->args is split on whitespace; simple and good enough for macro arguments. */
        std::string cur;
        for (char c : s->args) {
            if (c == ' ' || c == '\t') {
                if (!cur.empty()) {
                    PyObject* a = PyUnicode_FromString(cur.c_str());
                    if (a) PyList_Append(argv, a);
                    Py_XDECREF(a);
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) {
            PyObject* a = PyUnicode_FromString(cur.c_str());
            if (a) PyList_Append(argv, a);
            Py_XDECREF(a);
        }
        PySys_SetObject("argv", argv);
        Py_DECREF(argv);
    }

    std::string source;
    {
        std::ifstream in(s->path, std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            source = ss.str();
        }
    }
    if (!source.empty() || std::ifstream(s->path)) {
        PyObject* dict = PyDict_New();
        if (dict) {
            /* PyEval_EvalCode needs __builtins__ in the globals mapping; the module
             * dicts of the built-in modules get it for free, a fresh dict does not. */
            PyDict_SetItemString(dict, "__builtins__", PyEval_GetBuiltins());
            { PyObject* nm = PyUnicode_FromString("__main__"); if (nm) { PyDict_SetItemString(dict, "__name__", nm); Py_DECREF(nm); } }
            PyObject* file = PyUnicode_FromString(s->path.c_str());
            PyDict_SetItemString(dict, "__file__", file);
            Py_XDECREF(file);
            /* Read the source ourselves and compile it, instead of PyRun_FileExFlags:
             * that passes a stdio FILE* into python3xx.dll, which is only safe when the
             * host and the Python runtime share one CRT build (MSVC here vs the release
             * build of python313.dll is not a given, and it faults on 3.13.1). */
            PyObject* code = Py_CompileString(source.c_str(), s->path.c_str(), Py_file_input);
            if (!code) {
                LogPythonError(s->name.c_str());
                PyErr_Clear();
            } else {
                PyObject* res = PyEval_EvalCode(code, dict, dict);
                Py_DECREF(code);
                if (!res) {
                    if (PyErr_ExceptionMatches(PyExc_SystemExit)) {
                        PyErr_Clear();
                    } else {
                        LogPythonError(s->name.c_str());
                        PyErr_Clear();
                    }
                } else {
                    Py_DECREF(res);
                }
            }
            Py_DECREF(dict);
        }
    } else {
        char line[512];
        std::snprintf(line, sizeof(line), "HSPython: cannot open %s", s->path.c_str());
        std::fprintf(stderr, "%s\n", line);
        if (g_host && g_host->log && g_host->host && InTick()) g_host->log(g_host->host, 2, line);
    }

    if (InTick()) LeaveTick();
    s->main_done.store(true, std::memory_order_release);
    ClearHandlers(s);
    ImguiScriptEnd(s);
    tl_script = nullptr;
    /* Release the GIL; anything the interpreter runs from here (pending calls, GC
     * finalisers from this thread state) just lost its script context and must fail closed. */
    PyGILState_Release(gil);
}

} // namespace pyhost
