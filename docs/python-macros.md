# Python macros

Hailstone can run macros written in Python through **HSPython**, the Hailstone port of MacroQuest's
MQ2Python plugin. Python macros sit beside Lua scripts: each runs on its own thread, in one
CPython interpreter the plugin embeds, and talks to the client through a built-in `mq` module. The `/python` commands
mirror MQ2Python's `/mqpython`.

HSPython is an add-on plugin built from its own repository against the client's `sdk/` and Dear ImGui
1.93.0 sources. The add-on manager installs it into `plugins/hspython/` (`hspython.dll`, `.so` or
`.dylib`). The build needs Python 3.10 or newer with development headers (`Development.Embed`). Release
packages carry their Python runtime in `python/` beside the plugin and need nothing beside `hailstone.exe`:
on Windows the package holds the Python 3.13 x64 runtime and the plugin delay-loads `python3xx.dll` from
there; on Linux arm64 the package holds an install layout (`lib/libpython3.14.so`, the zipped stdlib
`python314.zip`, and native extensions in `lib/python3.14/lib-dynload/`) and the plugin finds the runtime
through its `$ORIGIN/python/lib` RUNPATH. A `python/` folder beside `hailstone.exe` is
still used when the package does not carry one. See the repository `README.md` for the standalone CMake command.

## Running a macro

Put scripts in `scripts/python/` in the Hailstone folder beside `scripts/lua/`. `/python run` takes a bare name, which resolves to `<name>.py` or `<name>/__init__.py` there; paths are refused (see the script restrictions below).

| Command | What it does |
|---|---|
| `/python run <file\|name> [args]` | Start a Python script as a macro. `mq.script_args()` returns `[args]`. |
| `/python stop [name\|all]` | Ask a running script to stop. A script blocked in `mq.delay`/`mq.doevents` exits with `SystemExit`; scripts that never yield stop when they next call into `mq`. |
| `/python list` | Print running scripts. |
| `/python version` | Print the embedded interpreter's version. |

Only one instance of a script name runs at a time (`/python run` refuses a second one). All scripts share one
interpreter: an imported module, `sys.modules` and `sys.argv` are the same objects for each of them, and an edited
helper module is read again only after the plugin is reloaded. Use `mq.script_args()`, not `sys.argv`. The load banner is
`HSPython loaded: Python macros are supported (/python run <script>, scripts in scripts/python/)`.

## A macro

`examples/hello.py` is a complete example:

```python
import mq

print("hello from a Python macro", flush=True)
mq.echo("hello from a Python macro")
mq.echo("args: " + mq.script_args())

def on_chat(line):
    mq.echo("hello.py saw chat: " + line)

mq.register_event("hello_chat", "chat", "", on_chat)

for i in range(3):
    mq.echo("tick %d, gamestate=%d" % (i, mq.gamestate()))
    mq.cmd("/echo mq.cmd works")
    mq.delay(100)
    mq.doevents()

mq.echo("bye from Python")
```

## Threads and ticks

A macro owns a thread, but the client's API may only be called while the client has lent it the tick.
The client lends the tick to the plugin during its pulse and blocks until the plugin gives it back, so
the rules are the same as MQ2Python's:

- `mq.doevents()` takes a tick and runs registered event handlers, then returns how many events ran.
- `mq.delay(ms)` gives the tick back, sleeps up to `ms` milliseconds in short slices, and takes a tick
  again. While stopping it raises `SystemExit`. With `condition`, it returns `True` when the condition
  was met during the wait and `False` otherwise.
- Any other `mq` call made while the script does not hold a tick (for example at top level before the
  first `mq.delay` or from `import mq`) waits for the tick, performs the call and gives the tick back.
- While a script holds the tick (from `mq.doevents()` or `mq.delay()` until its next `mq.delay()`), the client waits
  for it, for at most 250 ms a frame. Do long calculations and `time.sleep()` elsewhere, or the game stutters.
- A callback from the client only queues work or starts/stops scripts; it never waits on a script thread
  while the client thread is lent.

Use `mq.stopping()` in long loops, or let `mq.delay` raise `SystemExit`, so `/python stop` ends a macro.

## The `mq` module

| Function | Returns | Notes |
|---|---|---|
| `echo(text, color=0)` / `write(text, color=0)` | `None` | Write a line to the client's chat. |
| `log(text)` | `None` | Write a line to the client's log, prefixed `HSPython: `. |
| `cmd(text)` | `None` | Run one client command, without the leading `/` or with it. |
| `parse(text)` | `str` or `None` | Expand `${...}` through the client's parser; `None` when it cannot parse now. |
| `gamestate()` | `int` | The client's `GAMESTATE_*` value. |
| `get_player()` | `dict` or `None` | The player's fields (`HailstonePlayer` from `sdk/hailstone_plugin.h`). |
| `get_spawn(id)` | `dict` or `None` | One spawn's fields (`HailstoneSpawn`). |
| `spawns()` | `list[dict]` | Every spawn in the zone. |
| `delay(ms=10, condition=None)` | `bool` | Yield the tick and sleep; see above. |
| `doevents()` | `int` | Take a tick and run event handlers. `mq.exit()` in a handler ends the script. |
| `register_event(name, kind, pattern, callback)` | `None` | Call `callback(text)` for queued events of `kind` whose text matches the glob `pattern`. Raises `RuntimeError` in a thread that outlived its script. `kind` is `"chat"`, `"plugin_chat"` or `"zoned"` (alias `"zone"`). `pattern` `""` matches everything; `*` and `?` are globs. |
| `unregister_event(name)` | `bool` | Remove a handler; `True` if one was removed. |
| `events()` | `list[str]` | Registered event names. |
| `config_dir()` | `str` | This script's own settings folder, `scripts/config/<script name>/`. The only folder a script may write to. |
| `script_name()` | `str` | The running script's name. |
| `script_args()` | `str` | The arguments after the script on `/python run`. |
| `get_args()` | `list[str]` | `script_args()` split at whitespace. |
| `exit(code=None)` | never | End the script (raises `SystemExit`). |
| `parse_tlo(text)`, `do_events()` | | Aliases of `parse` and `doevents`. |
| `stopping()` | `bool` | `True` once `/python stop` was asked for or the macro is shutting down. |

Events are queued by the client's chat and zone callbacks (`OnIncomingChat`, `OnIncomingPluginScriptChat`,
`OnZoned`) and drained only by `mq.doevents()`, so a macro never runs its handlers inside a client
callback.

## Debugging a macro

An uncaught exception is written to the client log (and stderr) as `HSPython: error in <where>:` followed
by the full Python traceback, one `HSPython:   ` line per line, so a failure in an event handler or a
callback names the script file, line and failing call. An audit-hook refusal appears the same way as a
`PermissionError` with the refused path or action. `mq.log(text)` writes a `HSPython: <text>` line to the
client's log (the run's `logs/<start>-<pid>_<character>_<server>.log`), and `print(...)` goes to stderr;
both are useful for tracing which condition a macro reached.

## How it differs from MacroQuest's MQ2Python

- Hailstone has no NuGet loader for Python or pybind11: the plugin links CPython's embedding library and
  builds `mq` as a plain C extension module with the CPython C API.
- Scripts are read as bytes and compiled with `Py_CompileString`, then evaluated in a fresh globals dict
  with `__builtins__`, `__name__ = "__main__"` and `__file__` set.
- Hailstone's plugin SDK exposes chat, commands, parsing, player/spawn and zone events; MacroQuest TLO
  bindings with no Hailstone equivalent are not present.
- Files: `src/PythonPlugin.cpp` (plugin entry and `/python`), `PythonThread.cpp` (threads,
  tick lending, events), `PythonInterface.cpp` (interpreter), `mq_module.cpp` (the `mq` module),
  `ImguiModule.cpp` (the `imgui` module and `mq.imgui`), `PythonSandbox.cpp` (the audit hook).

## Script folders and audit hook

Python scripts follow the same rules as Lua scripts:

- `/python run` takes a bare script name, never a path: `<name>.py` or `<name>/__init__.py` inside
  `scripts/python/`. Names are checked like Lua's: no separators, drive letters, `..`, leading/trailing
  dots, or Windows device names.
- Shared helper modules import from `scripts/python_modules/` (read-only), beside `scripts/lua_modules/`.
- Each script can read and write only its own settings folder `scripts/config/<script name>/`, reached
  with `mq.config_dir()`. Relative paths passed to `open()` or `pathlib` resolve there, as `mq.configDir`
  does for Lua. Opening a file for writing is refused when it is already over 8 MiB, or when a new file would
  join 1000 files or 64 MiB in the folder; what is then written is not measured.
- The plugin installs a CPython audit hook for the life of the interpreter. It is an **allow list**: only
  listed audit events (file operations inside the folders above, imports, threads, `shutil` copies and a few interpreter bookkeeping events) and listed top-level modules are permitted;
  everything else is refused with `PermissionError`, including paths reached through links or other
  spellings, writes outside the script's folder, process starts, network access, `ctypes`, `msvcrt`,
  `_winapi`, `_posixsubprocess`, extension loading and adding audit hooks. `sqlite3` is not available: SQL such
  as `ATTACH DATABASE` opens files the hook cannot see.
  The standard library, extension modules (`DLLs` on Windows, `lib-dynload` on Linux), `site-packages`
  and stdlib zip files from `sys.path` are readable so ordinary modules like `re`, `json` and
  `configparser` work; the rest of the game folder is not. Native extension modules are loaded only from
  those runtime folders: any file-backed import outside them is refused regardless of the file name, so a
  script cannot load a native module it wrote to `mq.config_dir()` (even under an innocent name like
  `.dat`) or anywhere else it can reach. Threads a script starts inherit its audit context, and `atexit`
  handlers and `__del__` finalisers stay subject to the hook at shutdown. There is no trusted-scope bypass:
  a thread without a live script context is refused outright.
- The modules a script may import, besides `mq`, `imgui` and its own in `scripts/python_modules/`:
  `abc`, `annotationlib`, `array`, `ast`, `atexit`, `base64`, `binascii`, `bisect`, `builtins`, `bz2`,
  `calendar`, `cmath`, `codeop`, `collections`, `colorsys`, `compression`, `configparser`, `contextlib`, `copy`,
  `copyreg`, `csv`, `dataclasses`, `datetime`, `decimal`, `difflib`, `dis`, `encodings`, `enum`, `errno`,
  `fcntl`, `fnmatch`, `fractions`, `functools`, `gc`, `getopt`, `gettext`, `glob`, `grp`, `gzip`, `hashlib`,
  `heapq`, `hmac`, `html`, `importlib`, `inspect`, `io`, `itertools`, `json`, `keyword`, `linecache`, `locale`,
  `logging`, `lzma`, `math`, `ntpath`, `numbers`, `operator`, `os`, `pathlib`, `pickle`, `posix`, `posixpath`,
  `pprint`, `pwd`, `queue`, `random`, `re`, `reprlib`, `shlex`, `shutil`, `stat`, `statistics`, `string`,
  `struct`, `sys`, `textwrap`, `threading`, `time`, `token`, `tokenize`, `traceback`, `types`, `typing`,
  `unicodedata`, `warnings`, `weakref`, `zipfile`, `zipimport`, `zlib`.
  A module on the list still fails where it needs one that is not, and `pickle` loads plain data only, not classes.
- This is a guardrail, not a security boundary. The audit hook runs inside the same process, and native
  code, memory corruption or CPython C-API access can bypass it. Do not run untrusted Python macros.

## Drawing with Dear ImGui

HSPython binds Hailstone's own Dear ImGui (the client's `imgui.dll`, the same widgets Lua's `ImGui`
table wraps) for Python scripts.  A script registers one or more draw callbacks with
`mq.imgui.init(name, fn)`; the plugin's `OnUpdateImGui` calls each callback once per UI refresh, inside
the client's ImGui frame, on the client's thread.  Import the widgets with `import imgui`.

A draw callback only draws.  It runs between the script thread's ticks while the plugin holds the GIL,
so it cannot call `mq.parse`, `mq.cmd`, `mq.delay` or other `mq` calls that need the script thread's
tick: they raise `RuntimeError`.  Publish a snapshot from the script thread instead (assigning a new list or
tuple is atomic under the GIL) and let the callback draw it; have the callback set plain module
variables (`rescan = True`, `inspect = (item_id, augs)`) and act on them in the script's own loop
after `mq.delay`.  Widget calls outside a draw callback raise `RuntimeError` and are not allowed to
touch ImGui.

```python
import imgui
import mq

open_state = [True]
rows = []            # the snapshot: [{"name": ..., "icon": ..., "item_id": ...}, ...]
want_inspect = None  # the callback -> loop

def draw():
    global want_inspect
    still_open, visible = imgui.begin("My Window###mywindow", open_state)
    open_state[0] = still_open
    if visible:
        if imgui.begin_table("t", 2, imgui.TableFlags.Borders | imgui.TableFlags.RowBg):
            imgui.table_setup_column("Item", imgui.TableColumnFlags.WidthStretch, 200.0)
            imgui.table_setup_column("ID", imgui.TableColumnFlags.WidthFixed, 60.0)
            imgui.table_headers_row()
            for row in rows:
                imgui.table_next_row()
                imgui.table_next_column()
                pos = imgui.get_cursor_screen_pos()
                icon = imgui.item_icon(row["icon"])        # (tex, u0, v0, u1, v1) or None
                if icon is not None:
                    tex, u0, v0, u1, v1 = icon
                    imgui.draw_image(tex, pos[0], pos[1], pos[0] + 16, pos[1] + 16, u0, v0, u1, v1)
                imgui.set_cursor_pos_x(imgui.get_cursor_pos_x() + 20)
                _sel, clicked = imgui.selectable(row["name"])
                if clicked:
                    want_inspect = row["item_id"]
                imgui.table_next_column()
                imgui.text(str(row["item_id"]))
            imgui.end_table()
    imgui.end()

mq.imgui.init("mywindow", draw)
while open_state[0]:
    if want_inspect is not None:
        mq.inspect_item(want_inspect)
        want_inspect = None
    mq.delay(100)
mq.imgui.destroy("mywindow")
```

`mq.imgui`:

| Method | What it does |
|---|---|
| `init(name, fn)` | Register `fn()` as the draw callback for window `name` (unique across running scripts). It runs every UI refresh until the script ends, `destroy` is called or `fn` raises (the callback is then removed and the error logged, once). |
| `destroy(name)` | Stop drawing this script's window. |
| `exists(name)` | `True` when this script has a window `name` registered. |

The `imgui` module.  `imgui.Col`, `imgui.Cond`, `imgui.TableFlags`, `imgui.TableColumnFlags`,
`imgui.SortDirection` and `imgui.SelectableFlags` carry the Dear ImGui enum values (`imgui.Col.Text`,
`imgui.TableFlags.Sortable`, ...).  Colours are `(r, g, b, a)` floats 0..1.

| Function | What it does |
|---|---|
| `begin(name, open_state=None)` | Start the window; returns `(still_open, visible)`.  Pass `[True]` as `open_state`: the list's item becomes `False` when the window's close button is clicked.  Always call `end()`. |
| `end()` | Close the window opened by `begin`. |
| `set_next_window_size(w, h, cond=0)` | `imgui.Cond.FirstUseEver` etc. |
| `set_next_window_size_constraints(min_w, min_h, max_w, max_h)` | Size limits for the next window. |
| `text(s)` / `text_colored(r, g, b, a, s)` / `text_disabled(s)` | One line of text (no printf formatting; use f-strings / `%`). |
| `separator()` / `same_line(offset=0, spacing=-1)` | Layout. |
| `selectable(label, selected=False, flags=0, width=0, height=0)` | Returns `(selected, pressed)`. |
| `checkbox(label, value)` | Returns `(value, changed)`. |
| `button(label) -> bool`, `is_item_hovered() -> bool` | Simple widgets and the last widget's hover state. |
| `begin_tooltip() -> bool` / `end_tooltip()` | Tooltip for the last item; call `end_tooltip()` only when `begin_tooltip()` returned `True`. |
| `push_id(s)` / `pop_id()` | Scope ids (labels used more than once in a frame need unique ids). |
| `push_style_color(col, r, g, b, a)` / `pop_style_color(n=1)` | Text/header colours (`imgui.Col.Button` etc). |
| `columns(n, id=None, border=False)` / `next_column()` | Legacy ImGui columns, `n` from 1 to 511 (as Lua's `ImGui.Columns` / `NextColumn`). |
| `combo(label, current_index, items) -> new_index` | Drop-down: `current_index` is 0-based and `items` is a list of strings (or one `"\0"`-separated string). |
| `push_item_width(w)` / `pop_item_width()` | Width of the next item/control. |
| `get_window_size() -> (w, h)` | Current window size. |
| `get_cursor_screen_pos() -> (x, y)` / `get_cursor_pos_x() -> float` / `set_cursor_pos_x(x)` | Cursor placement, in screen pixels for the draw calls below. |
| `get_content_region_avail() -> (w, h)` | Width/height left in the current window content region, for right-aligned layouts. |
| `calc_text_size(text) -> (w, h)` / `get_frame_height() -> float` | Measure a label and a standard widget height with the current font. |
| `get_style_var(name) -> float \| (x, y)` | Read a style value (`WindowPadding`, `ItemSpacing`, `ItemInnerSpacing`, `FramePadding`, `CellPadding`, `IndentSpacing`, `ScrollbarSize`, `FrameBorderSize`, `WindowBorderSize`). |
| `begin_table(name, columns, flags=0) -> bool` / `end_table()` | Sortable, resizable table. |
| `table_setup_column(label, flags=0, width=0.0)` | Set up one column: its label, flags and width. |
| `table_setup_scroll_freeze(cols, rows)` / `table_headers_row()` | Freeze header rows; draw the header row. |
| `table_next_row()` / `table_next_column() -> bool` | Advance the table. The `table_setup_*`, `table_headers_row` and `table_next_row` calls raise `RuntimeError` outside a table. |
| `table_get_sort_specs()` | `None`, or `(column_index, ascending)` when the user changed the sort; the changed flag is cleared. |
| `table_sort_specs()` | `None`, or `(dirty, [{"column", "user_id", "order", "direction"}, ...])` without clearing. |
| `table_set_sort_specs_dirty(dirty)` | Set the sort-changed flag (to clear a change after reading `table_sort_specs()`). |
| `item_icon(icon)` | `None`, or `(tex, u0, v0, u1, v1)` for an item's `Icon` value (the client's `A_DragItem` art: dragitemN.dds).  The texture is valid for the current draw callback only: ask again every frame. |
| `spell_icon(icon)` | The same for a spell's `SpellIcon` (spellsNN.tga / A_SpellIcons). |
| `draw_image(tex, x0, y0, x1, y1 [, u0, v0, u1, v1 [, r, g, b, a]])` | Draw a texture (from `item_icon` / `spell_icon` in the same callback; any other number raises `ValueError`) on the window's draw list at screen coordinates; `u0..v1` default to the whole texture, colour to white. |

`mq.inspect_item(item_id[, augments]) -> bool` opens the item display for an item, as clicking its
link does (`augments`: up to six augment item ids); use it from the script thread, not from a draw
callback.
