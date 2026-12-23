// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — the event queue the client fills and scripts drain.
 *
 * The client's callbacks (OnIncomingChat, OnIncomingPluginScriptChat, OnZoned) push an
 * Event; a script drains them from mq.doevents() and DispatchEventsFor (mq_module.cpp)
 * calls the handlers registered with mq.register_event(). The queue has its own short
 * lock and never waits for a script thread, so pushing from a client callback is safe
 * while the client's lock is lent (see docs/plugins.md on lend_thread).
 */
#ifndef HSPYTHON_EVENT_H
#define HSPYTHON_EVENT_H

#include "PythonCommon.h"

#endif /* HSPYTHON_EVENT_H */
