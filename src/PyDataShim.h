/* Force-included on Windows ahead of every translation unit's own headers.
 *
 * The plugin delay-loads pythonXY.dll (see CMakeLists.txt and PythonInterface.cpp). MSVC's delay-loader supports
 * imported functions only, not imported data, and the Python C headers reference a handful of exported data symbols:
 * the None/True/False singletons and six exception class pointers. Include Python.h here first, then route those
 * symbols through accessors that resolve them from the loaded Python DLL at first use. Everything else (all API
 * functions) stays a normal delay-load import. */
#pragma once
#include <Python.h>

#if defined(_WIN32)
extern "C" {
PyObject* HspythonPyNone(void);
PyObject* HspythonPyTrue(void);
PyObject* HspythonPyFalse(void);
PyObject* HspythonPyExcKeyError(void);
PyObject* HspythonPyExcPermissionError(void);
PyObject* HspythonPyExcRuntimeError(void);
PyObject* HspythonPyExcSystemExit(void);
PyObject* HspythonPyExcTypeError(void);
PyObject* HspythonPyExcValueError(void);
}

#undef Py_None
#define Py_None HspythonPyNone()
#undef Py_True
#define Py_True HspythonPyTrue()
#undef Py_False
#define Py_False HspythonPyFalse()
#undef PyExc_KeyError
#define PyExc_KeyError HspythonPyExcKeyError()
#undef PyExc_PermissionError
#define PyExc_PermissionError HspythonPyExcPermissionError()
#undef PyExc_RuntimeError
#define PyExc_RuntimeError HspythonPyExcRuntimeError()
#undef PyExc_SystemExit
#define PyExc_SystemExit HspythonPyExcSystemExit()
#undef PyExc_TypeError
#define PyExc_TypeError HspythonPyExcTypeError()
#undef PyExc_ValueError
#define PyExc_ValueError HspythonPyExcValueError()
#endif
