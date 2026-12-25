#!/usr/bin/env bash
# Builds the CPython that the Linux packages carry, from pinned sources:
#
#   tools/build_runtime_linux.sh <out-dir>       then: PYTHON_ROOT=<out-dir>/install tools/release.sh package <version>
#
# Run it in Ubuntu 24.04 (the client's tools/docker/linux.Dockerfile image has all it needs), on the package's own
# architecture; tools/release.sh must run there too, so both work on 24.04's glibc. python-build-standalone's builds do
# not fit: their libpython has OpenSSL (Apache-2.0, not compatible with GPL-2.0-only) and SQLite linked into it.
# zlib, bzip2, liblzma and Zstandard are linked statically, so the package needs none of them on a player's machine.
#   JOBS   parallel jobs (default: every core)
set -euo pipefail
out=${1:?usage: tools/build_runtime_linux.sh <out-dir>}
mkdir -p "$out"
out=$(cd "$out" && pwd)
jobs=${JOBS:-$(nproc)}
prefix=$out/install
deps=$out/deps
rm -rf "$prefix" "$deps" "$out/src"
mkdir -p "$out/src" "$out/download"

fetch() { # <url> <sha256> <folder>
  local file=$out/download/${1##*/}
  [ -f "$file" ] || python3 -c 'import sys, urllib.request; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])' "$1" "$file"
  echo "$2  $file" | sha256sum -c -
  mkdir "$out/src/$3"
  tar xf "$file" -C "$out/src/$3" --strip-components=1
}
fetch https://www.python.org/ftp/python/3.14.11/Python-3.14.11.tar.xz \
  700b6544c39dab58dcde2d9358e77a3408995aa1bf9fa6eb51105432fe4e6335 python
fetch https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.xz \
  4f11c512053d7bab8d9e9b89bde3575add3e4c50a383b42ef6cb837035fc5a7c zlib
fetch https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz \
  ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269 bzip2
fetch https://github.com/tukaani-project/xz/releases/download/v5.8.5/xz-5.8.5.tar.xz \
  753b33d20371fc0765e202763ef7771000b255fcb0b73951cf8c2baa86be47d2 xz
fetch https://github.com/facebook/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz \
  2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8 zstd

(cd "$out/src/zlib" && CFLAGS="-O2 -fPIC" ./configure --static --prefix="$deps" && make -j"$jobs" libz.a && make install)
(cd "$out/src/bzip2" && make -j"$jobs" CFLAGS="-O2 -fPIC -D_FILE_OFFSET_BITS=64" libbz2.a &&
  install -Dm644 libbz2.a "$deps/lib/libbz2.a" && install -Dm644 bzlib.h "$deps/include/bzlib.h")
(cd "$out/src/xz" && ./configure --prefix="$deps" --disable-shared --with-pic --disable-nls --disable-doc \
  --disable-xz --disable-xzdec --disable-lzmadec --disable-lzmainfo --disable-scripts && make -j"$jobs" install)
make -C "$out/src/zstd/lib" -j"$jobs" CFLAGS="-O2 -fPIC" PREFIX="$deps" install-static install-includes

cd "$out/src/python"
# Nothing a script may not import, whatever the build machine has headers for.
printf '%s\n' '*disabled*' _ssl _hashlib _sqlite3 _ctypes _curses _curses_panel _dbm _gdbm _tkinter _uuid readline \
  > Modules/Setup.local
d="-I$deps/include"
# --exclude-libs keeps the static libraries' symbols out of the client's process.
./configure --prefix="$prefix" --enable-shared --with-ensurepip=no --disable-test-modules --enable-optimizations \
  ZLIB_CFLAGS="$d" ZLIB_LIBS="$deps/lib/libz.a" BZIP2_CFLAGS="$d" BZIP2_LIBS="$deps/lib/libbz2.a" \
  LIBLZMA_CFLAGS="$d" LIBLZMA_LIBS="$deps/lib/liblzma.a" LIBZSTD_CFLAGS="$d" LIBZSTD_LIBS="$deps/lib/libzstd.a" \
  LDFLAGS="-Wl,--exclude-libs,ALL"
make -j"$jobs"
make install
find "$prefix/lib" -name '*.so*' -type f -exec sh -c 'chmod u+w "$1" && strip --strip-unneeded "$1"' _ {} \;
echo "Python runtime in $prefix"
