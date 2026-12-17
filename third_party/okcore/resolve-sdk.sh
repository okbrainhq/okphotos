#!/bin/sh
# third_party/okcore/resolve-sdk.sh - resolve host OkCore platform or SDK directory for shell scripts.
#
# Always prefers the in-tree vendored SDK at third_party/okcore/<os>-<arch>/ unless an explicit
# OKCORE_SDK or NATIVE_SDK override is provided (never falls back to ../okcore/build/sdk or
# build/okcore-*).
#
#   sh third_party/okcore/resolve-sdk.sh --platform     # print <os>-<arch> or fail with helpful error
#   sh third_party/okcore/resolve-sdk.sh --path         # print resolved SDK path (override or in-tree)
#   sh third_party/okcore/resolve-sdk.sh --pin          # print pinned SHA256SUMS digest from sdk.mk
set -eu

repo=$(cd "$(dirname "$0")/../.." && pwd -P)
host_os=${OKCORE_HOST_OS:-$(uname -s)}
host_arch=${OKCORE_HOST_ARCH:-$(uname -m)}

platform=""
case "$host_os:$host_arch" in
  Darwin:arm64)   platform="darwin-arm64" ;;
  Darwin:x86_64)  platform="darwin-x86_64" ;;
  Linux:x86_64)   platform="linux-x86_64" ;;
  Linux:aarch64|Linux:arm64) platform="linux-aarch64" ;;
esac

mode=${1:---path}
case "$mode" in
  --platform)
    if [ -z "$platform" ]; then
      echo "okcore: unsupported host platform '$host_os $host_arch' (supported: darwin-arm64, darwin-x86_64, linux-x86_64, linux-aarch64)" >&2
      exit 1
    fi
    printf '%s\n' "$platform"
    ;;
  --path)
    if [ -n "${OKCORE_SDK:-}" ] && [ -n "${NATIVE_SDK:-}" ]; then
      a=$(cd "$(dirname "$OKCORE_SDK")" 2>/dev/null && printf '%s/%s' "$(pwd -P)" "$(basename "$OKCORE_SDK")" || printf '%s' "$OKCORE_SDK")
      b=$(cd "$(dirname "$NATIVE_SDK")" 2>/dev/null && printf '%s/%s' "$(pwd -P)" "$(basename "$NATIVE_SDK")" || printf '%s' "$NATIVE_SDK")
      if [ "$a" != "$b" ]; then
        echo "okcore: OKCORE_SDK=$OKCORE_SDK and NATIVE_SDK=$NATIVE_SDK differ; give one of them" >&2
        exit 1
      fi
      printf '%s\n' "$OKCORE_SDK"
    elif [ -n "${OKCORE_SDK:-}" ]; then
      printf '%s\n' "$OKCORE_SDK"
    elif [ -n "${NATIVE_SDK:-}" ]; then
      printf '%s\n' "$NATIVE_SDK"
    elif [ -n "$platform" ]; then
      printf '%s\n' "$repo/third_party/okcore/$platform"
    else
      echo "okcore: unsupported host platform '$host_os $host_arch' (set OKCORE_SDK=/path/to/sdk or NATIVE_SDK=/path/to/sdk)" >&2
      exit 1
    fi
    ;;
  --pin)
    if [ -n "${NATIVE_SDK_SHA256:-}" ]; then
      printf '%s\n' "$NATIVE_SDK_SHA256"
    elif [ -n "${OKCORE_SDK_SHA256:-}" ]; then
      printf '%s\n' "$OKCORE_SDK_SHA256"
    elif [ -n "$platform" ]; then
      sed -n "s/^OKCORE_SDK_SHA256_${platform}[[:space:]]*:=[[:space:]]*//p" "$repo/third_party/okcore/sdk.mk" | head -n 1
    else
      printf '\n'
    fi
    ;;
  *)
    echo "usage: resolve-sdk.sh [--path|--platform|--pin]" >&2
    exit 2
    ;;
esac
