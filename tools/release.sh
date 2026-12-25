#!/usr/bin/env bash
# Builds HSPython for the current platform, stages the bundled Python runtime, packs the Hailstone add-on (the
# client's tools/make_addon.py) and signs hailstone-addon.txt with ~/hailstone-keys/author.key.
#
#   tools/release.sh <version>                  build, bundle runtime, package and sign for this machine's platform
#   tools/release.sh package <version>          same, but leave the manifest unsigned (for a build-only host)
#   tools/release.sh manifest <version> <platform>=<dir-or-zip> [...]   repack stages/zips from several platforms
#                                               into one signed multi-platform release (e.g. windows-x64=...,
#                                               linux-arm64=...)
#
# Environment:
#   HAILSTONE_CLIENT  client checkout (default ../hailstone-client)
#   IMGUI             Dear ImGui 1.93.0 sources (default <HAILSTONE_CLIENT>/build/_deps/imgui-src)
#   PYTHON_ROOT       Python prefix for CMake FindPython3 (optional; otherwise CMake's default search)
#   PYTHON_RUNTIME    installed CPython prefix whose runtime is bundled in the package (default PYTHON_ROOT);
#                     Windows uses a Python 3.13 x64 install, Linux one made by tools/build_runtime_linux.sh
#   CMAKE             cmake executable (default: cmake on PATH)
#   HAILSTONE_SIGN    hailstone_sign executable (default: client build folder)
#   ADDON_KEY         signing key (default ~/hailstone-keys/author.key; create once with: hailstone_sign keygen)
set -euo pipefail

usage() {
  echo "usage: tools/release.sh [package|manifest] <version> [platform=dir-or-zip ...]" >&2
  exit 2
}
die() { echo "release: $*" >&2; exit 1; }

mode=build
case "${1:-}" in
  package|manifest) mode=$1; shift ;;
esac
version=${1:-}
[ -n "$version" ] || usage
shift
version=${version#v}

here=$(cd "$(dirname "$0")/.." && pwd)
client=$(cd "${HAILSTONE_CLIENT:-$here/../hailstone-client}" && pwd)
cmake=${CMAKE:-cmake}
out=$here/release/v$version
build=$here/build-release
# Native Windows tools (cmake, python3, hailstone_sign) need Windows paths when run from Git Bash; cygpath exists there.
native() { if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"; else printf '%s\n' "$1"; fi; }
[ -f "$client/sdk/hailstone_plugin.h" ] || die "no hailstone-client at $client (set HAILSTONE_CLIENT)"
[ -f "$client/tools/make_addon.py" ] || die "no tools/make_addon.py in $client"

# Sign only real releases; 'package' is for hosts (the ARM board) that build and pack but do not hold the key.
sign=
key=
if [ "$mode" != package ]; then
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
  [ -n "$sign" ] && [ -x "$sign" ] || die "no hailstone_sign: build hailstone_sign or set HAILSTONE_SIGN"
  key=${ADDON_KEY:-$HOME/hailstone-keys/author.key}
  [ -f "$key" ] || die "no signing key at $key: run '$sign keygen $key' once"
fi

if [ "$mode" = manifest ]; then
  [ "$#" -ge 1 ] || usage
  bundles=(--bundles "python=native")
  stage_args=()
  for spec in "$@"; do
    case "$spec" in *=*) ;; *) die "expected platform=dir-or-zip, got: $spec" ;; esac
    p=${spec%%=*}
    src=${spec#*=}
    [ -e "$src" ] || die "missing package or stage for $p: $src"
    if [ -f "$src" ]; then
      case "$src" in
        *.zip) ;;
        *) die "manifest input must be a stage directory or a .zip, got: $src" ;;
      esac
      dest=$build/manifest-stage/$p
      rm -rf "$dest"
      mkdir -p "$dest"
      python3 - "$(native "$src")" "$(native "$dest")" <<'PY'
import os, sys, zipfile
src, dest = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(src) as z:
    for info in z.infolist():
        name = info.filename
        if name.startswith("/") or ".." in name.replace("\\", "/").split("/"):
            sys.exit("bad path in %s: %s" % (src, name))
    z.extractall(dest)
PY
      src=$dest
    fi
    [ -d "$src/python" ] || die "$p stage has no bundled python/ runtime: $src"
    python3 "$(native "$here")/tools/check_package.py" "$(native "$src")" || die "$p package refused"
    stage_args+=(--platform "$p=$(native "$src")")
  done
else
  case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
      case "$(uname -m)" in x86_64|amd64) platform=windows-x64 ;; *) platform=windows-arm64 ;; esac
      lib=hspython.dll ;;
    Linux*)
      case "$(uname -m)" in
        aarch64|arm64) platform=linux-arm64 ;;
        x86_64|amd64) platform=linux-x64 ;;
        *) die "unsupported Linux architecture: $(uname -m)" ;;
      esac
      lib=hspython.so ;;
    Darwin*)
      platform=macos-arm64; lib=hspython.dylib ;;
    *) die "unsupported system: $(uname -s)" ;;
  esac
  echo "Building HSPython $version for $platform"

  rm -rf "$build"
  configure=(-S "$(native "$here")" -B "$(native "$build")" -DCMAKE_BUILD_TYPE=Release
             -DHAILSTONE_CLIENT_DIR="$(native "$client")")
  if [ -n "${IMGUI:-}" ]; then
    configure+=(-DIMGUI="$(native "$IMGUI")")
  fi
  if [ -n "${PYTHON_ROOT:-}" ]; then
    configure+=(-DPython3_ROOT_DIR="$PYTHON_ROOT" -DPython3_FIND_STRATEGY=LOCATION)
    # Ubuntu 24.04's CMake (3.28) does not look for a Python as new as 3.14, so name its files.
    for pylib in "$PYTHON_ROOT"/lib/libpython3.*.so; do
      [ -f "$pylib" ] || continue
      pyver=${pylib##*/libpython}
      configure+=(-DPython3_LIBRARY="$pylib" -DPython3_INCLUDE_DIR="$PYTHON_ROOT/include/python${pyver%.so}")
    done
  fi
  "$cmake" "${configure[@]}"
  "$cmake" --build "$(native "$build")" --config Release

  stage=$build/stage/hspython
  rm -rf "$stage" "$out"
  mkdir -p "$stage" "$out"
  libpath=$build/hspython/$lib
  [ -f "$libpath" ] || die "plugin library not found at $libpath"
  cp "$libpath" "$stage/"
  # The package ships the plugin's own licence and notices for everything it bundles.
  imgui=${IMGUI:-$client/build/_deps/imgui-src}
  cp "$here/LICENSE" "$stage/LICENSE"
  cp "$here/THIRD_PARTY_NOTICES.txt" "$stage/THIRD_PARTY_NOTICES.txt"
  cp "$client/sdk/LICENSE" "$stage/SDK-license.txt"
  cp "$imgui/LICENSE.txt" "$stage/ImGui-license.txt"

  # Every package carries its Python runtime in python/ beside the plugin, so a player needs nothing beside
  # hailstone.exe. Windows: delay-loaded python3XY.dll and a zipped stdlib. Linux: an install layout with
  # libpython under python/lib, found through the plugin's $ORIGIN/python/lib RUNPATH.
  bundles=()
  case "$platform" in
    windows-x64|windows-arm64|linux-arm64|linux-x64)
      runtime=${PYTHON_RUNTIME:-${PYTHON_ROOT:-}}
      [ -n "$runtime" ] || die "set PYTHON_RUNTIME (or PYTHON_ROOT) to an installed CPython prefix to bundle the runtime"
      python3 "$(native "$here")/tools/bundle_runtime.py" "$(native "$runtime")" "$(native "$stage")/python"
      bundles=(--bundles "python=native")
      ;;
  esac
  python3 "$(native "$here")/tools/check_package.py" "$(native "$stage")" || die "$platform package refused"
  stage_args=(--platform "$platform=$(native "$stage")")
fi

rm -rf "$out"
mkdir -p "$out"
python3 "$(native "$client")/tools/make_addon.py" \
  --name hspython --kind plugin --version "$version" \
  --caps "read,commands,target,actions,move,chat,events,ui" \
  --required-tlos none --suggested-tlos none \
  "${stage_args[@]}" \
  ${bundles[@]+"${bundles[@]}"} \
  --author "mlinuxguy" \
  --description "Run Python macros in Hailstone: embedded CPython with mq and imgui modules beside Lua scripts." \
  --min-client "0.7.9-beta" \
  --out "$(native "$out")"

if [ -n "$sign" ]; then
  key_native=$(native "$key")
  "$sign" sign "$key_native" "$(native "$out")/hailstone-addon.txt"
  pubkey=$("$sign" public "$key_native")
  "$sign" verify "$pubkey" "$(native "$out")/hailstone-addon.txt"
else
  echo "release: manifest left unsigned (package mode)"
fi
echo "Release in $out"
ls -la "$out"
