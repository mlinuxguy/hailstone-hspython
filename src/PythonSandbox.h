// SPDX-License-Identifier: GPL-2.0-only
// HSPython for Hailstone — the script filesystem sandbox (the Lua plugin's rules).
/* Python scripts are sandboxed like Lua scripts (docs/plugins.md, "Scripts"): by default
 * they can read only the script and module folders (scripts/python/ and
 * scripts/python_modules/), the Python runtime's own files (stdlib and extension
 * modules from sys.path), and scripts/config/<script name>/ (read and write). Every other path is refused,
 * including via a link, another spelling of the folder, or a relative path that
 * would land outside it, as are network access, processes and native code of a
 * script's own. This is a guardrail, not a security boundary: enforcement is a
 * CPython audit hook (PEP 578) inside the same process, which a determined script
 * can get around. It is installed for the life of the interpreter; relative paths in open()/pathlib resolve to the script's config folder,
 * mirroring Lua's mq.configDir handling.
 */
#ifndef HSPYTHON_SANDBOX_H
#define HSPYTHON_SANDBOX_H

#include "PythonCommon.h"

namespace pyhost {

// Limits checked when a script opens a file for writing (not as it writes), matching Lua's config folder quotas (src/mq/lua_script.h).
inline constexpr std::size_t kMaxConfigFileBytes = 8u << 20;
inline constexpr std::size_t kMaxConfigFiles = 1000;
inline constexpr std::uintmax_t kMaxConfigBytes = 64u << 20;

// True when `name` is a bare script name (no path separators, drive, traversal or
// Windows device name): /python run only accepts names inside scripts/python/.
bool IsValidScriptName(std::string_view name);

// The script's own config folder name under scripts/config/ (lower-cased script stem).
std::string ScriptFolderName(std::string_view name);

// Resolves s->path's script stem into s->config_dir, creates it, and makes sure the
// interpreter's module folder is on sys.path. Returns false if the folder can't exist.
bool PrepareScript(Script* s);

// Installs the audit hook and path wrappers. Must be called with the GIL held, after
// Py_Initialize; `scripts_dir` is scripts/python/, `modules_dir` is scripts/python_modules/.
bool SandboxInstall(const std::string& scripts_dir, const std::string& modules_dir);

const std::string& ScriptsDirPath();
const std::string& ModulesDirPath();

} // namespace pyhost

#endif /* HSPYTHON_SANDBOX_H */
