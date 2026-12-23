# HSPython for Hailstone

HSPython is a Hailstone plugin add-on that embeds CPython in the client so Python macros can run beside Lua scripts.
It exposes a `mq` module for chat, commands, parsing, delays, events, game state and Dear ImGui drawing, with scripts
kept in `scripts/python/` and a default-deny sandbox mirroring the Lua host's limits.

The plugin is built against Hailstone's MIT-licensed `sdk/` and the client's Dear ImGui 1.93.0 sources, following the
other out-of-tree plugins such as `hailstone-nms` and `hailstone-gems`. Full usage and API notes are in
[docs/python-macros.md](docs/python-macros.md).

## Requirements

- A configured and built [hailstone-client](https://github.com/projecthailstone/hailstone-client) checkout beside this
  repository (or pass `-DHAILSTONE_CLIENT_DIR=...`). Its `sdk/` headers and `build/_deps/imgui-src` Dear ImGui sources
  are used.
- Python 3.10+ with development headers (`Development.Embed`). The build was developed with Python 3.13 on Windows.
- On Windows the matching `python3xx.dll` must be beside `hailstone.exe` (the plugin's folder also works). The
  release package carries the plugin only, so a player without Python 3.13 installed needs that runtime placed there.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DHAILSTONE_CLIENT_DIR=../hailstone-client \
  -DPython3_ROOT_DIR=/path/to/Python313
cmake --build build
cmake --install build --prefix ../hailstone-client/build/hailstone --component hspython
```

The output is `build/hspython/hspython.dll` (`.so`/`.dylib` on Linux/macOS). Install places it in
`plugins/hspython/` with the SDK and ImGui licence notices. `tools/release.sh <version>` builds the current platform,
packs the add-on with the client's `tools/make_addon.py`, and signs `hailstone-addon.txt` with
`~/hailstone-keys/author.key`.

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
- Uses the client's `HAILSTONE_UI_ICON_ITEM` `ui_icon` kind for item icons, which is a small companion client change.
- Plugin packaging and releases are generated with the client's `tools/make_addon.py` and signed for the add-on index
  once a release key is configured.
