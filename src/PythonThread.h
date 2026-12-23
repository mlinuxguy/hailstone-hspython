// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — script threads and tick lending.
 *
 * Each Python macro runs on its own thread (MQ2Python's PythonThread), but the host
 * calls it makes are only safe while the client has lent its lock to the plugin during
 * OnPulse. EnterTick()/LeaveTick() below implement that handshake; the client side
 * (ClientLendBegin/ClientLendEnd) is driven from OnPulse in PythonPlugin.cpp.
 */
#ifndef HSPYTHON_THREAD_H
#define HSPYTHON_THREAD_H

#include "PythonCommon.h"

namespace pyhost {

/* The script thread's main function: runs path with args in a fresh __main__ namespace
 * and its own thread state, returning when the script finishes or is told to stop. */
void RunScriptThread(Script* s);

} // namespace pyhost

#endif /* HSPYTHON_THREAD_H */
