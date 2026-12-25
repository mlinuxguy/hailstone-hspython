// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — shared declarations.
 *
 * The Hailstone port of MacroQuest's MQ2Python (src/plugins/python in the MacroQuest
 * tree, branch mq2python). It is rebuilt on sdk/hailstone_plugin.h (plugin ABI 4): the
 * plugin embeds CPython and gives every Python macro its own thread and its own `mq`
 * module (see mq_module.cpp), so the Python-facing API matches MQ2Python's.
 *
 * Threads and ticks
 * -----------------
 * A Hailstone plugin's host calls are safe from the client's own thread, or from
 * another thread while the client has lent it its lock through host->lend_thread().
 * So the plugin lends the client's lock from OnPulse (the client's OnPulse blocks
 * while the tick is lent), and script threads may call host functions while inside
 * that lent tick. mq.doevents() takes a tick; mq.delay() gives it back and sleeps.
 */
#ifndef HSPYTHON_COMMON_H
#define HSPYTHON_COMMON_H

#include "hailstone_plugin.h"

#include <Python.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define HSPYTHON_VERSION "0.1.5"

/* The client's host API table, captured in InitializePlugin. */
extern const PluginHostApi* g_host;

namespace pyhost {

enum EventKind {
    EVENT_CHAT = 1,
    EVENT_PLUGIN_CHAT = 2,
    EVENT_ZONED = 3,
    EVENT_PULSE = 4,
};

struct Event {
    int kind = EVENT_CHAT;
    std::string text;
};

struct Script {
    std::string name;
    std::string path;
    std::string config_dir; /* this script's settings folder, scripts/config/<name>/ */
    std::string args;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    /* The script's own code has ended and its callbacks were dropped. A thread it left running may not register
     * new ones: nothing would remove them before the Script is freed. Set and read with the GIL held. */
    std::atomic<bool> main_done{false};
    /* Python threads started by this script (threading.Thread etc.) that still hold an owner
     * token. The Script is kept alive until they have all exited. */
    std::atomic<int> child_threads{0};
    std::deque<Event> events; /* this script's inbox, guarded by g_rt->mu */
};

/* One Python callback registered with mq.register_event(). */
struct EventHandler {
    std::string name;
    int kind = EVENT_CHAT;
    std::string pattern;
    PyObject* fn = nullptr;
    Script* owner = nullptr; /* the script that registered it */
};

struct Runtime {
    std::mutex mu;
    std::condition_variable cv_script;
    std::condition_variable cv_client;

    /* Tick lending, guarded by mu. */
    bool lending = false;
    uint64_t epoch = 0;
    int pending = 0; /* script threads waiting in EnterTick */
    int busy = 0;    /* script threads inside the current tick */

    std::deque<Event> events;         /* guarded by mu */
    std::vector<EventHandler> handlers; /* guarded by mu */
    std::vector<Script*> scripts;     /* guarded by mu; owned by the plugin */
};

extern Runtime* g_rt;
extern std::atomic<bool> g_stopping;

/* Tick lending, client side (called from OnPulse on the client's thread). */
void ClientLendBegin();
void ClientLendClosing(); /* call before host->lend_thread(host->host, 0): closes the tick to scripts */
void ClientLendEnd(); /* call after host->lend_thread(host->host, 0) */
bool WaitForLendIdle(); /* true once every script has left the lent tick (or timed out) */

/* Tick lending, script side. EnterTick() blocks until the client's next lent tick. */
bool EnterTick();
void LeaveTick();

extern thread_local bool tl_in_tick;
extern thread_local uint64_t tl_grant;
extern thread_local Script* tl_script;
/* tl_script was set by mq._thread_bind on a thread created from Python; cleared on exit. */
extern thread_local bool tl_thread_owned;
/* There is no trusted-scope bypass: the audit hook checks every call on a thread with a
 * script context and refuses every audited event on a thread without one. Plugin code
 * must therefore never run script callbacks while it is setting up or tearing down. */
extern std::atomic<uint64_t> g_lend_epoch;
/* This thread is the client's own, running Python code (a draw callback). It must never wait for a tick: only this
 * thread can lend one, so the client would hang. */
extern thread_local bool tl_on_client;

/* True while this thread holds a tick the client is actually lending. A script that
 * overran its tick (the client timed the lend out) sees InTick() false and its host
 * calls become safe no-ops. */
inline bool InTick() {
    return tl_in_tick && g_lend_epoch.load(std::memory_order_acquire) == tl_grant;
}

bool StopRequested();
/* PythonThread.cpp: thread-owner tokens carrying a script's sandbox context into the threads
 * it spawns (through threading.Thread/_thread, wrapped by the sandbox bootstrap). */
PyObject* ThreadOwnerToken(); /* new ref: capsule for tl_script, or Py_None */
bool BindThreadOwner(PyObject* token);
void UnbindThreadOwner();
void PushEvent(int kind, const char* text);
std::deque<Event> TakeEvents(Script* script);
void LogPythonError(const char* where);
/* The exception as text, with its traceback when the traceback module is usable (GIL held; the script's context set). */
std::string FormatException(PyObject* type, PyObject* value, PyObject* tb);
/* True for a script that may still register callbacks; otherwise sets RuntimeError. */
bool CanRegisterCallbacks();
/* Text from the client as a str. Bad or cut-off UTF-8 becomes U+FFFD instead of raising. */
PyObject* ClientText(const char* text);
int DispatchEventsFor(Script* s); /* mq_module.cpp */

/* ImguiModule.cpp: drop a finished script's draw callbacks (GIL held); drop all on shutdown (takes the GIL). */
void ImguiScriptEnd(Script* s);
void ImguiShutdown();

} // namespace pyhost

/* Defined in mq_module.cpp / ImguiModule.cpp; put in sys.modules by Interface::Start. */
PyObject* CreateMqModule();
PyObject* CreateImguiModule();
PyObject* CreateMqImguiNamespace();

#endif /* HSPYTHON_COMMON_H */
