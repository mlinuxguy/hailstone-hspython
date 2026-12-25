#!/usr/bin/env bash
# Build a CPython runtime for the Linux HSPython package that
#   - runs on the client's oldest supported glibc (Ubuntu 24.04, glibc 2.39), and
#   - links no OpenSSL (its Apache-2.0 licence conflicts with this plugin's GPL-2.0-only; and HSPython
#     allows neither sockets nor network imports, so _ssl/_hashlib are not needed).
#
# python-build-standalone (astral) statically links OpenSSL into libpython and is built on a newer
# toolchain, so it fails both points; build from source instead, on the same host/arch as the plugin.
#
#   tools/build_runtime_linux.sh <python-version> <out-prefix>
#     e.g. tools/build_runtime_linux.sh 3.14.11 "$PWD/pyrt"
#
# Run it in the client's Linux build container for the target architecture (docs/ci.md), e.g. for arm64:
#   docker run --rm -v "$PWD:/w" -w /w hailstone-compose-linux:24.04-arm64 tools/build_runtime_linux.sh 3.14.11 /w/pyrt
# Then point the release at it:  PYTHON_ROOT=<out>/install PYTHON_RUNTIME=<out>/install tools/release.sh <ver>
set -euo pipefail
ver=${1:?usage: build_runtime_linux.sh <python-version> <out-prefix>}
out=${2:?usage: build_runtime_linux.sh <python-version> <out-prefix>}
mm=${ver%.*}                       # 3.14.11 -> 3.14
out=$(mkdir -p "$out" && cd "$out" && pwd)
src=$out/src; prefix=$out/install
rm -rf "$src" "$prefix"; mkdir -p "$src"

url="https://www.python.org/ftp/python/$ver/Python-$ver.tar.xz"
echo "build_runtime_linux: fetching $url"
curl -fsSL "$url" | tar -xJ -C "$src" --strip-components=1

cd "$src"
# Disable the OpenSSL-backed modules so no OpenSSL is linked. _hashlib and _ssl go; hashlib falls back to
# the built-in _md5/_sha1/_sha2/_sha3/_blake2 (all on the HSPython allow list). No _ssl, no _socket need.
cat > Modules/Setup.local <<'EOF'
*disabled*
_ssl
_hashlib
EOF
# --enable-shared for libpython<mm>.so.1.0 (the plugin's $ORIGIN/python/lib RUNPATH loads it);
# --with-openssl is deliberately omitted and the modules above are disabled.
./configure --prefix="$prefix" --enable-shared --without-static-libpython \
  --with-ensurepip=no LDFLAGS="-Wl,-rpath,\$ORIGIN"
make -j"$(nproc)"
make install

lib="$prefix/lib/libpython$mm.so.1.0"
[ -f "$lib" ] || { echo "build_runtime_linux: no $lib" >&2; exit 1; }
if strings -a "$lib" | grep -qE 'OpenSSL [0-9]+\.[0-9]+\.[0-9]+'; then
  echo "build_runtime_linux: OpenSSL is still linked into $lib -- check Modules/Setup.local" >&2
  exit 1
fi
need=$(objdump -T "$lib" 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sed 's/GLIBC_//' | sort -V | tail -1)
echo "build_runtime_linux: built $lib (no OpenSSL; max GLIBC_$need). Use PYTHON_ROOT=$prefix PYTHON_RUNTIME=$prefix"
