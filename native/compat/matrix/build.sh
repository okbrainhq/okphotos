#!/bin/bash
# native/compat/matrix/build.sh - OPTIONAL helper for run.sh: builds the Go and the C release
# binaries of OkPhotos and OkDisk from TRACKED sources only (`git archive`, nothing of a working
# tree), each app's two backends with its own `make build BACKEND=go|c` into one BUILD directory
# (as tests/backend/switch.sh does), offline. It writes OUT/bin.env for run.sh. run.sh never needs
# this script: any explicitly built binaries can be passed to it instead.
#
#   OKPHOTOS_REV=HEAD OKDISK_REPO=/abs/okdisk OKDISK_REV=main OKCORE_SDK=/abs/okcore-0.4.2 \
#     [OUT=build/compat-matrix/bin] [GO=/abs/go] bash native/compat/matrix/build.sh
#   . build/compat-matrix/bin/bin.env && bash native/compat/matrix/run.sh
#
# OKPHOTOS_REPO defaults to this checkout's repository, OKPHOTOS_REV to HEAD, OKDISK_REV to main
# (no revision is pinned here). OKCORE_SDK defaults to in-tree third_party/okcore/<os>-<arch>/
# when present (override with OKCORE_SDK=/abs/sdk). GOPROXY=off GOTOOLCHAIN=local,
# private HOME/TMPDIR/GOCACHE/GOPATH under OUT. OUT is replaced only when it holds a bin.env of
# an earlier run (or is empty).
set -u
umask 077
die() { echo "matrix-build: FAIL: $*" >&2; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd -P)
REPO=$(cd "$HERE/../../.." && pwd -P)
OKPHOTOS_REPO=${OKPHOTOS_REPO:-$REPO}
OKPHOTOS_REV=${OKPHOTOS_REV:-HEAD}
OKDISK_REPO=${OKDISK_REPO:?set OKDISK_REPO to the OkDisk git repository (read only)}
OKDISK_REV=${OKDISK_REV:-main}
SDK=$(sh "$REPO/third_party/okcore/resolve-sdk.sh" --path) || die "set OKCORE_SDK to an OkCore 0.4.2 SDK directory"
[ -f "$SDK/VERSION" ] || die "no SDK at $SDK (set OKCORE_SDK=/path/to/sdk)"
OUT=${OUT:-$REPO/build/compat-matrix/bin}
GO=${GO:-$(command -v go 2>/dev/null || true)}
[ -n "$GO" ] || { [ -x "$HOME/.local/go/bin/go" ] && GO=$HOME/.local/go/bin/go; }
[ -n "$GO" ] && [ -x "$GO" ] || die "Go not found (GO=/abs/go)"
case "$OUT" in /*) ;; *) OUT=$PWD/$OUT ;; esac
if [ -e "$OUT" ]; then
  [ -f "$OUT/bin.env" ] || [ -z "$(ls -A "$OUT")" ] || die "$OUT exists and is not an earlier build.sh output"
  chmod -R u+w "$OUT" && rm -rf "$OUT"
fi
mkdir -p "$OUT"/{src/okphotos,src/okdisk,home,tmp,logs} || die "mkdir $OUT"
PSHA=$(git -C "$OKPHOTOS_REPO" rev-parse --verify --quiet "$OKPHOTOS_REV^{commit}") || die "no OkPhotos revision $OKPHOTOS_REV"
DSHA=$(git -C "$OKDISK_REPO" rev-parse --verify --quiet "$OKDISK_REV^{commit}") || die "no OkDisk revision $OKDISK_REV"
git -C "$OKPHOTOS_REPO" archive --format=tar "$PSHA" | tar -x -C "$OUT/src/okphotos" || die "archive okphotos"
git -C "$OKDISK_REPO" archive --format=tar "$DSHA" | tar -x -C "$OUT/src/okdisk" || die "archive okdisk"
E=(env -i PATH="$(dirname "$GO"):/usr/bin:/bin" HOME="$OUT/home" TMPDIR="$OUT/tmp" LANG=C GOPROXY=off GOTOOLCHAIN=local
  GOENV=off GOWORK=off GOTELEMETRY=off GOSUMDB=off GOFLAGS=-mod=readonly GOCACHE="$OUT/gocache" GOPATH="$OUT/gopath")
for app in okphotos okdisk; do
  for be in go c; do
    "${E[@]}" make -C "$OUT/src/$app" -j8 build BUILD="$OUT/$app" BACKEND=$be OKCORE_SDK="$SDK" GO="$GO" \
      >"$OUT/logs/$app-$be.log" 2>&1 || die "$app BACKEND=$be: $(tail -5 "$OUT/logs/$app-$be.log")"
  done
done
for f in okphotos/okphotosd okphotos/okphotos-native okdisk/okdiskd okdisk/okdisk-native okdisk/okdiskctl; do
  [ -x "$OUT/$f" ] || die "missing $OUT/$f"
done
cat >"$OUT/bin.env" <<EOF
# build.sh: okphotos $PSHA, okdisk $DSHA, sdk $(cat "$SDK/VERSION")
export OKPHOTOS_GO=$OUT/okphotos/okphotosd OKPHOTOS_C=$OUT/okphotos/okphotos-native
export OKDISK_GO=$OUT/okdisk/okdiskd OKDISK_C=$OUT/okdisk/okdisk-native OKDISK_CLI=$OUT/okdisk/okdiskctl
export FIXTURE_SRC=$OUT/src/okphotos
EOF
echo "matrix-build: okphotos $PSHA + okdisk $DSHA -> $OUT/bin.env"
