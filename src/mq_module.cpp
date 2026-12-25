// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* The `mq` built-in module of HSPython for Hailstone: what a Python macro imports to talk to the client.
 *
 * Ported from MQ2Python's bindings (src/plugins/python/bindings/python_Bindings.cpp), which exposed MacroQuest's
 * API as `mq` through pybind11. Hailstone's plugin SDK is a plain C function-pointer table, so this module is a
 * plain CPython extension module: no pybind11, no MacroQuest headers, only the C API of the Python it runs on.
 *
 * Every function here runs on a script's thread with the GIL held. Host calls are only made while that thread is
 * inside a lent tick (the client's OnPulse is blocked waiting for it); outside one Hailstone's host calls are safe
 * no-ops. The one exception is mq.parse(), which the client answers without the game's lock.
 */
#include "PythonCommon.h"

#include <chrono>
#include <cstring>
#include <cstdio>

using namespace pyhost;

const PluginHostApi* g_host = nullptr;


/* ---------------------------------------------------------------------------------------------------- helpers */

/* Host calls are only made inside a lent tick; outside one they are safe no-ops. */
static bool HailstonePluginHost(const PluginHostApi* h) { return h && h->host && InTick(); }

/* Python on the client's own thread (a draw callback) cannot wait for a tick. */
static bool RefuseOnClientThread() {
    if (!tl_on_client) return false;
    PyErr_SetString(PyExc_RuntimeError,
                    "this mq call is not allowed in a draw callback; make it in the script's own loop");
    return true;
}

/* Host calls are only valid while this thread holds a tick (the client has lent its lock to
 * this plugin). A script's top-level statements run outside a tick until it yields with
 * mq.delay/mq.doevents, so each binding that reaches the host waits for a lend the same way
 * mq.doevents does and gives the tick back when the call is done. */
class HostCall {
    bool entered_ = false;
    bool failed_ = false;

public:
    HostCall() {
        if (RefuseOnClientThread()) {
            failed_ = true;
            return;
        }
        if (InTick()) return;
        PyThreadState* save = PyEval_SaveThread();
        bool ok = EnterTick();
        PyEval_RestoreThread(save);
        if (ok) {
            entered_ = true;
        } else {
            failed_ = true;
            PyErr_SetNone(PyExc_SystemExit);
        }
    }
    ~HostCall() {
        if (entered_ && InTick()) LeaveTick();
    }
    HostCall(const HostCall&) = delete;
    HostCall& operator=(const HostCall&) = delete;
    bool ok() const { return !failed_ && g_host && g_host->host; }
};

/* A simple '*' and '?' glob matcher (the pattern syntax MQ2Python's register_event uses). */
static bool GlobMatch(const char* pat, const char* str) {
    const char* star = nullptr;
    const char* mark = nullptr;
    while (*str) {
        if (*pat == '*') {
            star = pat++;
            mark = str;
        } else if (*pat == '?' || *pat == *str) {
            pat++;
            str++;
        } else if (star) {
            pat = star + 1;
            str = ++mark;
        } else {
            return false;
        }
    }
    while (*pat == '*') pat++;
    return *pat == '\0';
}

static void DictSetStr(PyObject* d, const char* k, const char* v) {
    PyObject* o = ClientText(v);
    if (!o) return;
    PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
}
static void DictSetU32(PyObject* d, const char* k, uint32_t v) {
    PyObject* o = PyLong_FromUnsignedLong(v);
    if (!o) return;
    PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
}
static void DictSetI32(PyObject* d, const char* k, int32_t v) {
    PyObject* o = PyLong_FromLong(v);
    if (!o) return;
    PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
}
static void DictSetI64(PyObject* d, const char* k, int64_t v) {
    PyObject* o = PyLong_FromLongLong(v);
    if (!o) return;
    PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
}
static void DictSetFlt(PyObject* d, const char* k, float v) {
    PyObject* o = PyFloat_FromDouble((double)v);
    if (!o) return;
    PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
}

static PyObject* PlayerToDict(const HailstonePlayer& p) {
    PyObject* d = PyDict_New();
    if (!d) return nullptr;
    DictSetU32(d, "spawn_id", p.spawn_id);
    DictSetStr(d, "name", p.name);
    DictSetU32(d, "level", p.level);
    DictSetU32(d, "race", p.race);
    DictSetU32(d, "class_id", p.class_id);
    DictSetU32(d, "visible_class", p.visible_class);
    DictSetU32(d, "class_mask", p.class_mask);
    DictSetI64(d, "cur_hp", p.cur_hp);
    DictSetI64(d, "max_hp", p.max_hp);
    DictSetU32(d, "cur_mana", p.cur_mana);
    DictSetU32(d, "max_mana", p.max_mana);
    DictSetU32(d, "cur_endurance", p.cur_endurance);
    DictSetU32(d, "max_endurance", p.max_endurance);
    DictSetU32(d, "target_id", p.target_id);
    DictSetU32(d, "zone_id", p.zone_id);
    DictSetI32(d, "game_state", p.game_state);
    DictSetI32(d, "in_group", p.in_group);
    DictSetI32(d, "in_raid", p.in_raid);
    DictSetI32(d, "spell_book_open", p.spell_book_open);
    DictSetU32(d, "buff_slots", p.buff_slots);
    DictSetU32(d, "xtarget_slots", p.xtarget_slots);
    DictSetU32(d, "casting_spell_id", p.casting_spell_id);
    DictSetU32(d, "scribing_spell_id", p.scribing_spell_id);
    DictSetU32(d, "stand_state", p.stand_state);
    DictSetU32(d, "pet_id", p.pet_id);
    DictSetI32(d, "filter_pc_spells", p.filter_pc_spells);
    DictSetI32(d, "in_zone", p.in_zone);
    DictSetU32(d, "zone_instance", p.zone_instance);
    DictSetU32(d, "observation_flags", p.observation_flags);
    return d;
}

static PyObject* SpawnToDict(const HailstoneSpawn& s) {
    PyObject* d = PyDict_New();
    if (!d) return nullptr;
    DictSetU32(d, "id", s.id);
    DictSetStr(d, "name", s.name);
    DictSetU32(d, "level", s.level);
    DictSetU32(d, "class_id", s.class_id);
    DictSetU32(d, "race", s.race);
    DictSetU32(d, "owner_id", s.owner_id);
    DictSetU32(d, "guild_id", s.guild_id);
    DictSetI32(d, "is_npc", s.is_npc);
    DictSetI32(d, "is_corpse", s.is_corpse);
    /* The SDK says these are the zone's coordinates; MacroQuest's Y/X order is the caller's business, so these are
     * left as the client stores them: x is East/West, y is North/South. */
    DictSetFlt(d, "x", s.x);
    DictSetFlt(d, "y", s.y);
    DictSetFlt(d, "z", s.z);
    DictSetFlt(d, "heading", s.heading);
    DictSetU32(d, "hp_percent", s.hp_percent);
    DictSetU32(d, "rider_id", s.rider_id);
    DictSetI32(d, "is_mercenary", s.is_mercenary);
    DictSetI32(d, "is_gm", s.is_gm);
    DictSetI32(d, "in_group", s.in_group);
    DictSetU32(d, "con_color", s.con_color);
    DictSetU32(d, "incarnation", static_cast<uint32_t>(s.incarnation));
    DictSetU32(d, "observation_flags", s.observation_flags);
    DictSetU32(d, "mana_percent", s.mana_percent);
    DictSetU32(d, "endurance_percent", s.endurance_percent);
    DictSetU32(d, "social_flags", s.social_flags);
    DictSetU32(d, "anon", s.anon);
    DictSetStr(d, "last_name", s.last_name);
    DictSetStr(d, "guild_name", s.guild_name);
    DictSetStr(d, "display_name", s.display_name);
    DictSetU32(d, "body_type", s.body_type_count > 0 ? s.body_types[0] : 0);
    return d;
}

/* --------------------------------------------------------------------------------------------------- the API */

/* mq.echo(text[, color]) / mq.write(...): write a line to the client's chat. */
static PyObject* mq_echo(PyObject*, PyObject* args, PyObject* kwds) {
    static const char* kwlist[] = {"text", "color", nullptr};
    const char* text = nullptr;
    int color = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s|i", const_cast<char**>(kwlist), &text, &color)) return nullptr;
    HostCall tick;
    if (!tick.ok()) return nullptr;
    if (HailstonePluginHost(g_host) && g_host->write_chat) g_host->write_chat(g_host->host, text, (uint32_t)color);
    Py_RETURN_NONE;
}

/* mq.cmd(text): run a client command (as if typed at the chat bar). Returns None (the host call returns nothing). */
static PyObject* mq_cmd(PyObject*, PyObject* args) {
    const char* text = nullptr;
    if (!PyArg_ParseTuple(args, "s", &text)) return nullptr;
    HostCall tick;
    if (!tick.ok()) return nullptr;
    if (HailstonePluginHost(g_host) && g_host->do_command) g_host->do_command(g_host->host, text);
    Py_RETURN_NONE;
}

/* mq.parse(text): expand ${...} in text with the client's parser. Returns the expanded string or None. */
static PyObject* mq_parse(PyObject*, PyObject* args) {
    const char* text = nullptr;
    if (!PyArg_ParseTuple(args, "s", &text)) return nullptr;
    HostCall tick;
    if (!tick.ok()) return nullptr;
    if (!HailstonePluginHost(g_host) || !g_host->parse) Py_RETURN_NONE;
    /* The host returns the text's length, or -1 with `out` untouched when it cannot parse now. */
    char out[8192];
    out[0] = '\0';
    if (g_host->parse(g_host->host, text, out, sizeof(out)) < 0) Py_RETURN_NONE;
    return ClientText(out);
}

/* mq.inspect_item(item_id[, augments]): open the item display for an item as clicking its link does
 * (Hailstone's host inspect_item; augments: up to six augment ids). True when opened. */
static PyObject* mq_inspect_item(PyObject*, PyObject* args) {
    unsigned long id = 0;
    PyObject* augs = Py_None;
    if (!PyArg_ParseTuple(args, "k|O", &id, &augs)) return nullptr;
    uint32_t augment_ids[6] = {0, 0, 0, 0, 0, 0};
    bool has_augs = false;
    if (augs != Py_None) {
        if (!PySequence_Check(augs) || PySequence_Size(augs) > 6) {
            PyErr_SetString(PyExc_TypeError, "augments must be a sequence of at most six item ids");
            return nullptr;
        }
        has_augs = true;
        for (Py_ssize_t i = 0; i < PySequence_Size(augs); ++i) {
            PyObject* o = PySequence_GetItem(augs, i);
            if (!o) return nullptr;
            long v = PyLong_AsLong(o);
            Py_DECREF(o);
            if (v == -1 && PyErr_Occurred()) return nullptr;
            augment_ids[i] = static_cast<uint32_t>(v);
        }
    }
    HostCall tick;
    if (!tick.ok()) return nullptr;
    int opened = 0;
    if (HailstonePluginHost(g_host) && g_host->inspect_item)
        opened = g_host->inspect_item(g_host->host, static_cast<uint32_t>(id), has_augs ? augment_ids : nullptr);
    return PyBool_FromLong(opened != 0);
}

/* mq.gamestate(): the client's game state (GAMESTATE_*, 0 before the first). */
static PyObject* mq_gamestate(PyObject*, PyObject*) {
    HostCall tick;
    if (!tick.ok()) return nullptr;
    HailstonePlayer p{};
    p.size = sizeof(p);
    if (!HailstonePluginHost(g_host) || !g_host->get_player || !g_host->get_player(g_host->host, &p))
        return PyLong_FromLong(0);
    return PyLong_FromLong(p.game_state);
}

/* mq.get_player(): a dict of the player's HailstonePlayer fields, or None. */
static PyObject* mq_get_player(PyObject*, PyObject*) {
    HostCall tick;
    if (!tick.ok()) return nullptr;
    HailstonePlayer p{};
    p.size = sizeof(p);
    if (!HailstonePluginHost(g_host) || !g_host->get_player || !g_host->get_player(g_host->host, &p)) Py_RETURN_NONE;
    return PlayerToDict(p);
}

/* mq.get_spawn(id): a dict of one spawn's fields, or None. */
static PyObject* mq_get_spawn(PyObject*, PyObject* args) {
    unsigned long id = 0;
    if (!PyArg_ParseTuple(args, "k", &id)) return nullptr;
    HostCall tick;
    if (!tick.ok()) return nullptr;
    HailstoneSpawn s{};
    s.size = sizeof(s);
    if (!HailstonePluginHost(g_host) || !g_host->get_spawn || !g_host->get_spawn(g_host->host, (uint32_t)id, &s))
        Py_RETURN_NONE;
    return SpawnToDict(s);
}

/* mq.spawns(): a list of dicts, one per spawn in the zone, in the client's spawn order. */
static PyObject* mq_spawns(PyObject*, PyObject*) {
    HostCall tick;
    if (!tick.ok()) return nullptr;
    PyObject* list = PyList_New(0);
    if (!list) return nullptr;
    if (!HailstonePluginHost(g_host) || !g_host->next_spawn) return list;
    uint32_t after = 0;
    for (int guard = 0; guard < 16384; ++guard) {
        HailstoneSpawn s{};
        s.size = sizeof(s);
        if (!g_host->next_spawn(g_host->host, after, &s)) break;
        if (s.id == after) break; /* never spin on a stuck cursor */
        after = s.id;
        PyObject* d = SpawnToDict(s);
        if (!d) {
            Py_DECREF(list);
            return nullptr;
        }
        PyList_Append(list, d);
        Py_DECREF(d);
    }
    return list;
}

/* mq.delay(ms[, condition]): yield the tick, sleep ms milliseconds (5 ms slices so /python stop is seen), calling
 * condition() each slice if given and stopping early when it is true, then wait for the next tick. Raises SystemExit
 * when the plugin or the script is being stopped. Returns True when the delay elapsed, or the condition was met,
 * False when a condition was given and the time ran out first.
 *
 * The tick is given back BEFORE each sleep: holding it across the sleep makes the client's OnPulse wait out its
 * lend timeout every frame (the game stutters at a few frames a second and ignores input). With a condition the
 * script takes a fresh tick for each check, then drops it again before the next 5 ms slice. */
static PyObject* mq_delay(PyObject*, PyObject* args, PyObject* kwds) {
    static const char* kwlist[] = {"ms", "condition", nullptr};
    double ms = 10.0;
    PyObject* cond = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "d|O", const_cast<char**>(kwlist), &ms, &cond)) return nullptr;
    if (RefuseOnClientThread()) return nullptr;
    if (ms < 0) ms = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)ms);
    const bool has_cond = (cond != Py_None);
    bool stop = false;
    bool cond_met = !has_cond;
    bool in_tick = InTick();

    auto enter = [&]() -> bool {
        if (in_tick) return true;
        bool ok;
        Py_BEGIN_ALLOW_THREADS
        ok = EnterTick();
        Py_END_ALLOW_THREADS
        if (!ok) return false;
        in_tick = true;
        return true;
    };
    auto leave = [&]() {
        if (in_tick) {
            if (InTick()) LeaveTick();
            else tl_in_tick = false; /* stale grant: EnterTick had marked it */
            in_tick = false;
        }
    };

    for (;;) {
        if (has_cond && !cond_met) {
            /* The condition may call the host (mq.parse and friends), so it runs inside a tick. */
            if (!enter()) {
                PyErr_SetNone(PyExc_SystemExit);
                return nullptr;
            }
            PyObject* r = PyObject_CallNoArgs(cond);
            if (!r) {
                leave();
                return nullptr;
            }
            int t = PyObject_IsTrue(r);
            Py_DECREF(r);
            if (t < 0) {
                leave();
                return nullptr;
            }
            if (t) cond_met = true;
        }
        if (has_cond && cond_met) break;
        if (StopRequested()) {
            stop = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        auto slice = deadline - now;
        if (slice > std::chrono::milliseconds(5)) slice = std::chrono::milliseconds(5);
        leave(); /* the client gets the lock while we sleep */
        Py_BEGIN_ALLOW_THREADS
        std::this_thread::sleep_for(slice);
        Py_END_ALLOW_THREADS
    }
    if (stop) {
        leave();
        PyErr_SetNone(PyExc_SystemExit);
        return nullptr;
    }
    if (!enter()) {
        PyErr_SetNone(PyExc_SystemExit);
        return nullptr;
    }
    return PyBool_FromLong(cond_met ? 1 : 0);
}

/* mq.doevents(): start this script's tick (waiting for the client to lend it) and run the handlers registered with
 * mq.register_event for the chat lines and zone changes queued since the last call. Returns how many events were
 * dispatched. Raises SystemExit when the plugin or the script is being stopped, or a handler calls mq.exit(). */
static PyObject* mq_doevents(PyObject*, PyObject*) {
    if (RefuseOnClientThread()) return nullptr;
    if (!InTick()) {
        bool ok;
        Py_BEGIN_ALLOW_THREADS
        ok = EnterTick();
        Py_END_ALLOW_THREADS
        if (!ok) {
            PyErr_SetNone(PyExc_SystemExit);
            return nullptr;
        }
    }
    int n = DispatchEventsFor(tl_script);
    if (n < 0) return nullptr;
    return PyLong_FromLong(n);
}

static int KindFromString(const char* s) {
    if (!strcmp(s, "chat")) return EVENT_CHAT;
    if (!strcmp(s, "plugin_chat")) return EVENT_PLUGIN_CHAT;
    if (!strcmp(s, "zoned") || !strcmp(s, "zone")) return EVENT_ZONED;
    return 0;
}

/* mq.register_event(name, kind, pattern, callback): call callback(text) for each queued event of `kind` ("chat",
 * "plugin_chat" or "zoned") whose text matches pattern ("*" and "?" wildcards; "" or "*" matches all; for "zoned"
 * the text is "zoned"). Re-registering a name replaces it. */
static PyObject* mq_register_event(PyObject*, PyObject* args) {
    const char *name = nullptr, *kind = "chat", *pattern = nullptr;
    PyObject* fn = nullptr;
    /* Accepted forms, matching the .macpy ports and MQ2Python's usual style:
     *   register_event(pattern, callback)                  chat event, pattern is its name
     *   register_event(name, pattern, callback)            named chat event
     *   register_event(name, kind, pattern, callback)      explicit kind
     */
    Py_ssize_t n = PyTuple_GET_SIZE(args);
    if (n == 2) {
        if (!PyArg_ParseTuple(args, "sO", &pattern, &fn)) return nullptr;
        name = pattern;
    } else if (n == 3) {
        if (!PyArg_ParseTuple(args, "ssO", &name, &pattern, &fn)) return nullptr;
    } else if (n == 4) {
        if (!PyArg_ParseTuple(args, "sssO", &name, &kind, &pattern, &fn)) return nullptr;
    } else {
        PyErr_SetString(PyExc_TypeError, "register_event(name, kind, pattern, callback)");
        return nullptr;
    }
    if (!PyCallable_Check(fn)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return nullptr;
    }
    const int k = KindFromString(kind);
    if (!k) {
        PyErr_Format(PyExc_ValueError, "unknown event kind '%s' (use 'chat', 'plugin_chat' or 'zoned')", kind);
        return nullptr;
    }
    if (!name[0]) {
        PyErr_SetString(PyExc_ValueError, "an event name is required");
        return nullptr;
    }
    if (!g_rt) {
        PyErr_SetString(PyExc_RuntimeError, "the plugin runtime is not up");
        return nullptr;
    }
    if (!CanRegisterCallbacks()) return nullptr;
    Py_INCREF(fn);
    /* The old callback is dropped after the lock is released: its finaliser may call back into mq. */
    PyObject* old = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        bool replaced = false;
        for (auto& h : g_rt->handlers) {
            if (h.name == name && h.owner == tl_script) {
                old = h.fn;
                h.kind = k;
                h.pattern = pattern;
                h.fn = fn;
                replaced = true;
                break;
            }
        }
        if (!replaced) g_rt->handlers.push_back(EventHandler{name, k, pattern, fn, tl_script});
    }
    Py_XDECREF(old);
    Py_RETURN_NONE;
}

/* mq.unregister_event(name): remove a handler; True when one was removed. */
static PyObject* mq_unregister_event(PyObject*, PyObject* args) {
    const char* name = nullptr;
    if (!PyArg_ParseTuple(args, "s", &name)) return nullptr;
    if (!g_rt) Py_RETURN_FALSE;
    PyObject* old = nullptr; /* dropped after the lock is released, as in register_event */
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        for (auto it = g_rt->handlers.begin(); it != g_rt->handlers.end(); ++it) {
            if (it->name == name && it->owner == tl_script) {
                old = it->fn;
                g_rt->handlers.erase(it);
                break;
            }
        }
    }
    if (!old) Py_RETURN_FALSE;
    Py_DECREF(old);
    Py_RETURN_TRUE;
}

/* mq.events(): the names of the registered event handlers. */
static PyObject* mq_events(PyObject*, PyObject*) {
    PyObject* list = PyList_New(0);
    if (!list) return nullptr;
    if (g_rt) {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        for (const auto& h : g_rt->handlers) {
            if (h.owner != tl_script) continue;
            PyObject* s = PyUnicode_FromString(h.name.c_str());
            if (!s) continue;
            PyList_Append(list, s);
            Py_DECREF(s);
        }
    }
    return list;
}

/* mq.config_dir(): the running script's own settings folder, scripts/config/<name>/.
 * Scripts may read and write only there (and read scripts/python, python_modules). */
static PyObject* mq_config_dir(PyObject*, PyObject*) {
    return PyUnicode_FromString(tl_script ? tl_script->config_dir.c_str() : "");
}

/* mq.script_name(): the running script's file stem. */
static PyObject* mq_script_name(PyObject*, PyObject*) {
    return PyUnicode_FromString(tl_script ? tl_script->name.c_str() : "");
}

/* mq.script_args(): the text passed after the script name on /python run. */
static PyObject* mq_script_args(PyObject*, PyObject*) {
    return PyUnicode_FromString(tl_script ? tl_script->args.c_str() : "");
}

/* mq.stopping(): True while the plugin or this script is stopping; loops can exit on it. */
static PyObject* mq_stopping(PyObject*, PyObject*) {
    return PyBool_FromLong(StopRequested() || (tl_script && tl_script->stop.load()) ? 1 : 0);
}

/* Aliases used by the .macpy ports: parse_tlo, do_events, get_args and exit. */
static PyObject* mq_parse_tlo(PyObject* self, PyObject* args) { return mq_parse(self, args); }
static PyObject* mq_do_events(PyObject* self, PyObject* args) { return mq_doevents(self, args); }

/* mq.exit([code]): end this script by raising SystemExit, like MQ2Python's mq.exit(). */
static PyObject* mq_exit(PyObject*, PyObject* args) {
    PyObject* code = Py_None;
    if (!PyArg_ParseTuple(args, "|O", &code)) return nullptr;
    Py_INCREF(code);
    PyErr_SetObject(PyExc_SystemExit, code);
    Py_DECREF(code);
    return nullptr;
}

/* mq.get_args(): the arguments after the script name, split on whitespace. */
static PyObject* mq_get_args(PyObject*, PyObject*) {
    PyObject* s = PyUnicode_FromString(tl_script ? tl_script->args.c_str() : "");
    if (!s) return nullptr;
    PyObject* list = PyUnicode_Split(s, nullptr, -1);
    Py_DECREF(s);
    return list;
}

/* mq.log(text): write a line to the client's log at level 2 (warnings). */
static PyObject* mq_log(PyObject*, PyObject* args) {
    const char* text = nullptr;
    if (!PyArg_ParseTuple(args, "s", &text)) return nullptr;
    HostCall tick;
    if (!tick.ok()) return nullptr;
    if (HailstonePluginHost(g_host) && g_host->log) { std::string line = std::string("HSPython: ") + text; g_host->log(g_host->host, 2, line.c_str()); }
    Py_RETURN_NONE;
}

static PyObject* mq_thread_owner_token(PyObject*, PyObject*) { return ThreadOwnerToken(); }

static PyObject* mq_thread_bind(PyObject*, PyObject* arg) {
    if (!BindThreadOwner(arg)) return nullptr;
    Py_RETURN_NONE;
}

static PyObject* mq_thread_unbind(PyObject*, PyObject*) {
    UnbindThreadOwner();
    Py_RETURN_NONE;
}

static PyMethodDef mq_methods[] = {
    {"echo", (PyCFunction)(void (*)(void))mq_echo, METH_VARARGS | METH_KEYWORDS,
     "echo(text, color=0)\n-- write a line to the client's chat"},
    {"write", (PyCFunction)(void (*)(void))mq_echo, METH_VARARGS | METH_KEYWORDS,
     "write(text, color=0)\n-- same as echo"},
    {"cmd", (PyCFunction)mq_cmd, METH_VARARGS, "cmd(text) -> None\n-- run a client command"},
    {"parse", (PyCFunction)mq_parse, METH_VARARGS,
     "parse(text) -> str | None\n-- expand ${...} with the client's parser"},
    {"parse_tlo", (PyCFunction)mq_parse_tlo, METH_VARARGS,
     "parse_tlo(text) -> str | None\n-- alias of parse()"},
    {"gamestate", (PyCFunction)mq_gamestate, METH_NOARGS, "gamestate() -> int\n-- the client's GAMESTATE_* value"},
    {"inspect_item", (PyCFunction)mq_inspect_item, METH_VARARGS,
     "inspect_item(item_id[, augments]) -> bool\n-- open the item display as clicking the item's link does"},
    {"get_player", (PyCFunction)mq_get_player, METH_NOARGS,
     "get_player() -> dict | None\n-- the player's fields (see HailstonePlayer)"},
    {"get_spawn", (PyCFunction)mq_get_spawn, METH_VARARGS,
     "get_spawn(id) -> dict | None\n-- one spawn's fields (see HailstoneSpawn)"},
    {"spawns", (PyCFunction)mq_spawns, METH_NOARGS, "spawns() -> list[dict]\n-- every spawn in the zone"},
    {"delay", (PyCFunction)(void (*)(void))mq_delay, METH_VARARGS | METH_KEYWORDS,
     "delay(ms=10, condition=None) -> bool\n-- yield the tick and sleep; raises SystemExit when stopping"},
    {"doevents", (PyCFunction)mq_doevents, METH_NOARGS,
     "doevents() -> int\n-- take a tick and run the registered event handlers"},
    {"do_events", (PyCFunction)mq_do_events, METH_NOARGS,
     "do_events() -> int\n-- alias of doevents()"},
    {"register_event", (PyCFunction)mq_register_event, METH_VARARGS,
     "register_event(name, kind, pattern, callback)\n-- kind: 'chat', 'plugin_chat' or 'zoned'"},
    {"unregister_event", (PyCFunction)mq_unregister_event, METH_VARARGS,
     "unregister_event(name) -> bool"},
    {"events", (PyCFunction)mq_events, METH_NOARGS, "events() -> list[str]\n-- registered event names"},
    {"config_dir", (PyCFunction)mq_config_dir, METH_NOARGS,
     "config_dir() -> str\n-- this script's settings folder (scripts/config/<name>/)"},
    {"script_name", (PyCFunction)mq_script_name, METH_NOARGS, "script_name() -> str"},
    {"script_args", (PyCFunction)mq_script_args, METH_NOARGS, "script_args() -> str"},
    {"get_args", (PyCFunction)mq_get_args, METH_NOARGS, "get_args() -> list[str]"},
    {"exit", (PyCFunction)mq_exit, METH_VARARGS, "exit(code=None) -> raises SystemExit"},
    {"stopping", (PyCFunction)mq_stopping, METH_NOARGS, "stopping() -> bool"},
    {"log", (PyCFunction)mq_log, METH_VARARGS, "log(text)\n-- write a line to the client's log"},
    {"_thread_owner_token", (PyCFunction)mq_thread_owner_token, METH_NOARGS,
     "internal: sandbox owner token for this thread's script (used by the threading wrapper)"},
    {"_thread_bind", (PyCFunction)mq_thread_bind, METH_O,
     "internal: bind this thread to a script's sandbox context"},
    {"_thread_unbind", (PyCFunction)mq_thread_unbind, METH_NOARGS,
     "internal: clear a child thread's sandbox context"},
    {nullptr, nullptr, 0, nullptr},
};

static struct PyModuleDef mq_module_def = {
    PyModuleDef_HEAD_INIT,
    "mq", /* name */
    "HSPython for Hailstone: the client API for Python macros.\n"
    "\n"
    "A macro runs on its own thread. Its loop calls mq.doevents() to take a tick from the client's\n"
    "pulse (the client's OnPulse blocks while the tick is lent), does its work with the client's\n"
    "API, and calls mq.delay(ms) to give the tick back and sleep. See docs/python-macros.md.",
    -1,
    mq_methods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

PyObject* CreateMqModule() {
    PyObject* m = PyModule_Create(&mq_module_def);
    if (!m) return nullptr;
    PyModule_AddStringConstant(m, "__version__", HSPYTHON_VERSION);
    if (PyObject* ns = CreateMqImguiNamespace()) {
        if (PyModule_AddObject(m, "imgui", ns) != 0) Py_DECREF(ns);
    }
    return m;
}

/* ------------------------------------------------------------------------------------------ event dispatch */

namespace pyhost {
int DispatchEventsFor(Script* script) {
    if (!g_rt) return 0;
    std::deque<Event> evs = TakeEvents(script);
    if (evs.empty()) return 0;

    /* Snapshot the handlers: a callback may register or unregister handlers while we dispatch. */
    struct Snap {
        PyObject* fn;
        int kind;
        std::string pattern;
        Script* owner;
    };
    std::vector<Snap> snaps;
    {
        std::lock_guard<std::mutex> lk(g_rt->mu);
        snaps.reserve(g_rt->handlers.size());
        for (const auto& h : g_rt->handlers) {
            if (h.owner != script) continue;
            Py_INCREF(h.fn);
            snaps.push_back(Snap{h.fn, h.kind, h.pattern, h.owner});
        }
    }

    int dispatched = 0;
    bool exiting = false;
    for (const auto& e : evs) {
        if (exiting) break;
        for (const auto& s : snaps) {
            if (s.kind != e.kind) continue;
            if (!(s.pattern.empty() || s.pattern == "*" || GlobMatch(s.pattern.c_str(), e.text.c_str()))) continue;
            PyObject* text = ClientText(e.text.c_str());
            PyObject* r = text ? PyObject_CallFunctionObjArgs(s.fn, text, nullptr) : nullptr;
            Py_XDECREF(text);
            if (!r) {
                /* mq.exit(), or /python stop seen by an mq call in the handler: end the script. */
                if (PyErr_ExceptionMatches(PyExc_SystemExit)) {
                    exiting = true;
                    break;
                }
                LogPythonError("event handler");
                continue;
            }
            Py_DECREF(r);
            ++dispatched;
        }
    }
    PyObject *type = nullptr, *value = nullptr, *tb = nullptr;
    if (exiting) PyErr_Fetch(&type, &value, &tb); /* dropping a callback may run a finaliser */
    for (auto& s : snaps) Py_DECREF(s.fn);
    if (!exiting) return dispatched;
    PyErr_Restore(type, value, tb);
    return -1;
}

} // namespace pyhost
