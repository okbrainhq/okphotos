#!/bin/sh
# packaging/check-libs.sh BINARY... - the Linux counterpart of the macOS otool gate (WP-E4,
# PLAN 2.1 and 4): every shared library a binary loads, as resolved by ldd, must be part of
# glibc (libc, libm, libpthread, libdl, librt, libresolv, the loader, the vDSO) or the system
# SQLite (libsqlite3). Anything else, or a library that is not found, fails.
set -u
[ "$(uname -s)" = Linux ] || { echo "check-libs.sh: Linux only (macOS uses otool, see macos/bundle.sh)" >&2; exit 2; }
[ $# -gt 0 ] || { echo "usage: check-libs.sh BINARY..." >&2; exit 2; }
bad=0
for bin in "$@"; do
  out=$(ldd "$bin" 2>&1)
  case "$out" in
    *"not a dynamic executable"*|*"statically linked"*) echo "check-libs: $bin: static"; continue ;;
  esac
  libs=$(printf '%s\n' "$out" | awk 'NF { print $1 }')
  for lib in $libs; do
    case "$lib" in
      linux-vdso.so.*|linux-gate.so.*|/lib*/ld-linux*.so.*|/usr/lib*/ld-linux*.so.*|ld-linux*.so.*) ;;
      libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|libresolv.so.*) ;;
      libsqlite3.so.*) ;;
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
  echo "check-libs: FAILED: only glibc and the system SQLite may be linked (PLAN 4)" >&2
  exit 1
fi
