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
#                     Windows uses a Python 3.13 x64 install, Linux uses an aarch64 CPython 3.14 install
#   CMAKE             cmake executable (default: cmake on PATH)
#   HAILSTONE_SIGN    hailstone_sign executable (default: client build folder)
#   ADDON_KEY         signing key (default ~/hailstone-keys/author.key; create once with: hailstone_sign keygen)
set -euo pipefail

usage() {
  echo "usage: tools/release.sh [package|manifest] <version> [platform=dir-or-zip ...]" >&2
  exit 2
}
die() { echo "release: $*" >&2; exit 1; }

# The client's Linux releases are built on Ubuntu 24.04 (glibc 2.39), so an add-on built on a newer
# toolchain (a plugin .so needing GLIBC_2.40+) will not load there. MAX_GLIBC is the highest symbol
# version a bundled ELF may require. Override it only to match the oldest client build host.
MAX_GLIBC=${MAX_GLIBC:-2.39}

ver_le() { [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | head -1)" = "$1" ]; }

max_glibc() { objdump -T "$1" 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sed 's/GLIBC_//' | sort -V | tail -1; }

# Refuse an ELF (plugin or bundled runtime library) that needs a glibc newer than MAX_GLIBC. objdump
# reads ELF of any architecture, so this holds when combining cross-built stages in manifest mode too.
check_glibc_file() {
  local f=$1 need
  objdump -f "$f" 2>/dev/null | grep -q 'file format elf' || return 0
  need=$(max_glibc "$f")
  [ -n "$need" ] || return 0
  if ! ver_le "$need" "$MAX_GLIBC"; then
    die "$f requires GLIBC_$need (> $MAX_GLIBC); build it on the client's build host (Ubuntu 24.04) or an older one"
  fi
}

# OpenSSL (Apache-2.0) is incompatible with this plugin's GPL-2.0-only licence and must not ship in the
# package. python-build-standalone statically links OpenSSL into libpython; use an OpenSSL-free runtime
# (tools/build_runtime_linux.sh, or a build with _ssl/_hashlib disabled). THIRD_PARTY_NOTICES.txt states
# OpenSSL is not bundled, so this keeps that notice honest.
check_no_openssl() {
  local dir=$1 hit
  [ -d "$dir" ] || return 0
  hit=$(grep -rlIE 'OpenSSL [0-9]+\.[0-9]+\.[0-9]+' "$dir" 2>/dev/null || true)
  # grep -I skips binaries; scan binaries explicitly with strings.
  local f
  while IFS= read -r f; do
    if strings -a "$f" 2>/dev/null | grep -qE 'OpenSSL [0-9]+\.[0-9]+\.[0-9]+'; then hit="$hit $f"; fi
  done < <(find "$dir" -type f \( -name '*.so' -o -name '*.so.*' -o -name '*.dll' -o -name '*.pyd' -o -name '*.dylib' \))
  if [ -n "${hit// /}" ]; then
    die "OpenSSL is bundled in: $hit -- use an OpenSSL-free Python runtime (tools/build_runtime_linux.sh); it is Apache-2.0 and conflicts with GPL-2.0-only"
  fi
}

# Run every package-content check on a staged platform folder (the plugin lib and its bundled python/).
verify_stage() {
  local platform=$1 dir=$2 f
  echo "release: checking $platform package in $dir (MAX_GLIBC=$MAX_GLIBC)"
  while IFS= read -r f; do check_glibc_file "$f"; done < <(find "$dir" -type f \( -name '*.so' -o -name '*.so.*' \))
  check_no_openssl "$dir"
}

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
    verify_stage "$p" "$src"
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
  verify_stage "$platform" "$stage"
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
