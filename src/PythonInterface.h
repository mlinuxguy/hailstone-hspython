// SPDX-License-Identifier: GPL-2.0-only
// Ported from MacroQuest's MQ2Python (GPL-2.0-only), Copyright (C) 2002-present MacroQuest Authors.
/* HSPython for Hailstone — the embedded CPython interpreter (MQ2Python's PythonInterface).
 *
 * Unlike MacroQuest, Hailstone has no loader that hands a plugin its own copy of
 * Python: this plugin links the embedding library (Python3::Python, see CMakeLists.txt)
 * and starts one interpreter for the life of the plugin. The `mq` module is put
 * in sys.modules when it starts, so scripts can `import mq` without a file on disk.
 *
 * The main thread releases the GIL after starting the interpreter; every script thread
 * takes it with PyGILState_Ensure() and gives it back when it leaves (PythonThread.cpp).
 */
#ifndef HSPYTHON_INTERFACE_H
#define HSPYTHON_INTERFACE_H

#include "PythonCommon.h"

namespace pyhost {

class Interface {
public:
    static bool Start();
    static void Stop();
    static bool IsUp();
    /* Keep this library mapped until the process ends, for a script thread that outlives the plugin. */
    static bool Pin();
    static const char* Version();
};

} // namespace pyhost

#endif /* HSPYTHON_INTERFACE_H */
