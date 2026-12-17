#!/bin/sh
# packaging/check-libs.sh BINARY... - the Linux counterpart of the macOS otool gate:
# every shared library a binary loads, as resolved by ldd, must be part of glibc
# (libc, libm, libpthread, libdl, librt, libresolv, the loader, the vDSO) or the system
# SQLite (libsqlite3), zlib (libz), or libcurl (libcurl). Anything else, or a library
# that is not found, fails. Also verifies no Go runtime is linked.
set -u
[ "$(uname -s)" = Linux ] || { echo "check-libs.sh: Linux only (macOS uses otool, see macos/bundle.sh)" >&2; exit 2; }
[ $# -gt 0 ] || { echo "usage: check-libs.sh BINARY..." >&2; exit 2; }
bad=0
for bin in "$@"; do
  if command -v readelf >/dev/null 2>&1; then
    if LC_ALL=C readelf -n "$bin" 2>/dev/null | grep -q 'Go BuildID' || LC_ALL=C grep -aq 'runtime.goexit' "$bin" 2>/dev/null; then
      echo "check-libs: $bin: contains a Go runtime" >&2
      bad=1
    fi
  fi
  out=$(ldd "$bin" 2>&1)
  case "$out" in
    *"not a dynamic executable"*|*"statically linked"*) echo "check-libs: $bin: static"; continue ;;
  esac
  libs=$(printf '%s\n' "$out" | awk 'NF { print $1 }')
  for lib in $libs; do
    case "$lib" in
      linux-vdso.so.*|linux-gate.so.*|/lib*/ld-linux*.so.*|/usr/lib*/ld-linux*.so.*|ld-linux*.so.*) ;;
      libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|libresolv.so.*) ;;
      libsqlite3.so.*|libz.so.*|libcurl.so.*) ;;
      *) echo "check-libs: $bin: not allowed: $lib" >&2; bad=1 ;;
    esac
  done
  if printf '%s\n' "$out" | grep -q 'not found'; then
    echo "check-libs: $bin: missing library:" >&2
    printf '%s\n' "$out" | grep 'not found' >&2
    bad=1
  fi
  echo "check-libs: $bin: $(printf '%s ' $libs)"
done
if [ "$bad" != 0 ]; then
  echo "check-libs: FAILED: only glibc and system SQLite/zlib/libcurl may be linked" >&2
  exit 1
fi
