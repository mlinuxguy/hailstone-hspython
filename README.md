# HSPython for Hailstone

HSPython is a Hailstone plugin add-on that embeds CPython in the client so Python macros can run beside Lua scripts.
It exposes a `mq` module for chat, commands, parsing, delays, events, game state and Dear ImGui drawing, with scripts
kept in `scripts/python/`. A CPython audit hook limits scripts to the script folders, a fixed module/event allow list
and a process/network/extension-loading refusal set — a guardrail, not a security boundary.

The plugin is built against Hailstone's MIT-licensed `sdk/` and the client's Dear ImGui 1.93.0 sources, following the
other out-of-tree plugins such as `hailstone-nms` and `hailstone-gems`. Full usage and API notes are in
[docs/python-macros.md](docs/python-macros.md).

## Requirements

- A configured and built [hailstone-client](https://github.com/projecthailstone/hailstone-client) checkout beside this
  repository (or pass `-DHAILSTONE_CLIENT_DIR=...`). Its `sdk/` headers and `build/_deps/imgui-src` Dear ImGui sources
  are used.
- Python 3.10+ with development headers (`Development.Embed`) to build. The build is tested with Python 3.13 on
  Windows and Python 3.14 on Linux ARM64 (aarch64). Release packages carry their Python runtime in `python/` beside
  the plugin: Windows delay-loads `python3xy.dll` from there, and the Linux plugin finds the bundled
  `libpython3.x.so` through its `$ORIGIN/python/lib` RUNPATH, so players need no separate Python install. A
  from-source Linux build without a bundled runtime links the system `libpython3.x` and needs the matching runtime
  package installed.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DHAILSTONE_CLIENT_DIR=../hailstone-client \
  -DPython3_ROOT_DIR=/path/to/Python313
cmake --build build
cmake --install build --prefix ../hailstone-client/build/hailstone --component hspython
```

The output is `build/hspython/hspython.dll` (`.so`/`.dylib` on Linux/macOS). Install places it in
`plugins/hspython/` with the plugin licence and the SDK/ImGui/third-party notices. On Linux, install the plugin as
`plugins/hspython/hspython.so` beside the client, and put Python scripts under `scripts/python/` beside it
(`scripts/python/ClickyList.py`, etc.). `tools/release.sh <version>` builds the current platform, stages its
bundled Python runtime, packs the add-on with the client's `tools/make_addon.py`, and signs `hailstone-addon.txt`
with `~/hailstone-keys/author.key`. `tools/release.sh manifest <version> windows-x64=<stage-or-zip>
linux-arm64=<stage-or-zip>` combines packages built on different machines into one signed multi-platform release;
`tools/release.sh package <version>` builds and packs without signing on a host that does not hold the key.

Build the Linux package in Ubuntu 24.04 (the client's `tools/docker/linux.Dockerfile` image), on its own architecture:
`tools/build_runtime_linux.sh <dir>` builds its Python from pinned sources, without OpenSSL, and
`PYTHON_ROOT=<dir>/install tools/release.sh package <version>` packs it. `release.sh` refuses a package that needs a
newer glibc or libstdc++ than 24.04's, or that has OpenSSL or SQLite in it (`tools/check_package.py`).

## Test

`tests/host_test.cpp` loads the built plugin over a stand-in for the client and runs small scripts in it: the `mq` calls,
draw callbacks, the standard library, reloading, and unloading while a script still runs. It does not test what the
script restrictions refuse.

```sh
cmake -S . -B build -DHSPYTHON_TESTS=ON -DHAILSTONE_CLIENT_DIR=../hailstone-client
cmake --build build
ctest --test-dir build --output-on-failure
```

On Windows, stage the runtime beside the library first: `python tools/bundle_runtime.py <Python prefix> build/hspython/python`.

## Use

Start the plugin (it registers `/python`), then run a script:

```
/python run clue
```

Scripts come from `scripts/python/<name>.py` (or `scripts/python/<name>/__init__.py`). `/python list`,
`/python stop [name|all]`, `/python version` inspect and control running macros. A small example is
`examples/hello.py`. The client must allow the plugin's capabilities (`read,commands,target,actions,move,chat,events,ui`)
and the `ui` capability for Python ImGui windows.

## Status

- Ported from MacroQuest's MQ2Python, rewritten against Hailstone's plugin ABI 4.
- Built and tested on Linux ARM64 (aarch64) against the native ARM64 Hailstone client with hardware Vulkan:
  the plugin loaded and the `ClickyList.py` ImGui script ran successfully.
- Uses the client's `HAILSTONE_UI_ICON_ITEM` `ui_icon` kind for item icons, which is a small companion client change.
- Plugin packaging and releases are generated with the client's `tools/make_addon.py` and signed for the add-on index
  once a release key is configured.
