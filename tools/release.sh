#!/usr/bin/env bash
# Builds HSPython for the current platform, stages an optional bundled Python runtime, packs the Hailstone add-on
# (the client's tools/make_addon.py) and signs hailstone-addon.txt with ~/hailstone-keys/author.key.
#
#   tools/release.sh 0.1.0
#
# Environment:
#   HAILSTONE_CLIENT  client checkout (default ../hailstone-client)
#   PYTHON_ROOT  Python 3.13 x64 prefix for CMake FindPython3 (optional; otherwise CMake's default search)
#   PYTHON_RUNTIME  installed Python 3.13 x64 prefix whose runtime is bundled in a Windows package (default PYTHON_ROOT)
#   CMAKE  cmake executable (default: cmake on PATH)
#   HAILSTONE_SIGN  hailstone_sign executable (default: client build folder)
#   ADDON_KEY  signing key (default ~/hailstone-keys/author.key; create once with: hailstone_sign keygen)
set -euo pipefail

version=${1:?usage: tools/release.sh <version>}
version=${version#v}
here=$(cd "$(dirname "$0")/.." && pwd)
client=$(cd "${HAILSTONE_CLIENT:-$here/../hailstone-client}" && pwd)
cmake=${CMAKE:-cmake}
out=$here/release/v$version
build=$here/build-release
# Native Windows tools (cmake, python3, hailstone_sign) need Windows paths when run from Git Bash; cygpath exists there.
native() { if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"; else printf '%s\n' "$1"; fi; }

sign=${HAILSTONE_SIGN:-}
if [ -z "$sign" ]; then
  for candidate in \
    "$client/build/RelWithDebInfo/hailstone_sign.exe" \
    "$client/build/Release/hailstone_sign.exe" \
    "$client/build/hailstone_sign" \
    "$client/build/RelWithDebInfo/hailstone_sign" \
    "$client/build/Release/hailstone_sign"; do
    if [ -x "$candidate" ]; then sign=$candidate; break; fi
  done
fi
[ -n "$sign" ] && [ -x "$sign" ] || { echo "no hailstone_sign: build hailstone_sign or set HAILSTONE_SIGN" >&2; exit 1; }
key=${ADDON_KEY:-$HOME/hailstone-keys/author.key}
[ -f "$key" ] || { echo "no signing key at $key: run '$sign keygen $key' once" >&2; exit 1; }
[ -f "$client/sdk/hailstone_plugin.h" ] || { echo "no hailstone-client at $client (set HAILSTONE_CLIENT)" >&2; exit 1; }

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) platform=windows-x64; lib=hspython.dll ;;
  Darwin*) platform=macos-arm64; lib=hspython.dylib ;;
  *) platform=linux-x64; lib=hspython.so ;;
esac
echo "Building HSPython $version for $platform"

rm -rf "$build"
configure=(-S "$(native "$here")" -B "$(native "$build")" -DCMAKE_BUILD_TYPE=Release
           -DHAILSTONE_CLIENT_DIR="$(native "$client")")
if [ -n "${PYTHON_ROOT:-}" ]; then
  configure+=(-DPython3_ROOT_DIR="$PYTHON_ROOT" -DPython3_FIND_STRATEGY=LOCATION)
fi
"$cmake" "${configure[@]}"
"$cmake" --build "$(native "$build")" --config Release

stage=$build/stage/hspython
rm -rf "$stage" "$out"
mkdir -p "$stage" "$out"
libpath=$build/hspython/$lib
if [ ! -f "$libpath" ]; then
  echo "plugin library not found at $libpath" >&2
  exit 1
fi
cp "$libpath" "$stage/"
# Windows packages carry their Python runtime in python/ beside the plugin: the plugin delay-loads python3XY.dll from
# there, so a player needs nothing beside hailstone.exe. The runtime comes from an installed CPython 3.13 x64 prefix
# of the same version the plugin was built against (PYTHON_RUNTIME, defaulting to PYTHON_ROOT).
bundles=()
if [ "$platform" = windows-x64 ]; then
  runtime=${PYTHON_RUNTIME:-${PYTHON_ROOT:-}}
  if [ -z "$runtime" ]; then
    echo "set PYTHON_RUNTIME (or PYTHON_ROOT) to an installed Python 3.13 x64 prefix to bundle the runtime" >&2
    exit 1
  fi
  python3 "$(native "$here")/tools/bundle_runtime.py" "$(native "$runtime")" "$(native "$stage")/python"
  bundles=(--bundles "python=native")
fi

python3 "$(native "$client")/tools/make_addon.py" \
  --name hspython --kind plugin --version "$version" \
  --caps "read,commands,target,actions,move,chat,events,ui" \
  --required-tlos none --suggested-tlos none \
  --platform "$platform=$(native "$stage")" \
  ${bundles[@]+"${bundles[@]}"} \
  --author "mlinuxguy" \
  --description "Run Python macros in Hailstone: embedded CPython with mq and imgui modules beside Lua scripts. Windows x64 only for now." \
  --min-client "0.7.8-beta" \
  --out "$(native "$out")"

key_native=$(native "$key")
"$sign" sign "$key_native" "$(native "$out")/hailstone-addon.txt"
pubkey=$("$sign" public "$key_native")
"$sign" verify "$pubkey" "$(native "$out")/hailstone-addon.txt"
echo "Release in $out"
ls -la "$out"
