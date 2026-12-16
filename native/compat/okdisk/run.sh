#!/bin/sh
# native/compat/okdisk/run.sh - opt-in end-to-end compatibility test: the real native OKDisk v1
# client (native/od_*.c) against a real OKDisk server on a fresh, private, synthetic fixture.
#
#   sh native/compat/okdisk/run.sh                       # Go okdisk-dav built from OKDisk main
#   OKDISK_SERVER=c OKDISK_C_BIN=/abs/okdisk-native OKDISK_C_CLI=/abs/okdiskctl \
#     sh native/compat/okdisk/run.sh                     # the same checks on the integrated C daemon
#   KEEP=1 ...                                           # keep build/okdisk-compat.XXXXXX/
#
# Inputs (read only, never modified):
#   OKDISK_REPO     OKDisk git repository (default: ../okdisk next to this checkout's main repo).
#                   Only TRACKED sources are used, via `git archive` of OKDISK_REV (default main)
#                   into the scratch directory; its working tree and untracked data are ignored.
#   OD_CLIENT_REV   where native/od_*.c come from: `worktree` (default) = this checkout's current
#                   native/od_*.c; or an OKPhotos revision (e.g. to compare an older client).
#   OKDISK_SERVER   go (default): build okdiskctl + okdisk-dav from the archive (needs Go and the
#                   C toolchain, GOPROXY=off GOTOOLCHAIN=local, fresh caches in scratch).
#                   c: run a prebuilt native daemon `$OKDISK_C_BIN --fixture ROOT --cli CLI
#                   --port 0` (absolute OKDISK_C_BIN and OKDISK_C_CLI); no Go is used.
#
# Everything is created under a new build/okdisk-compat.XXXXXX with its own HOME and TMPDIR: the
# archive, the client build, the pilot fixture (pilot/fixture.sh from the same archive: synthetic
# bytes, real okdiskctl calls) and the driver's scratch. The daemon binds 127.0.0.1 on an
# ephemeral port (--port 0) only; proxy variables point at a dead port so any proxied request
# fails; curl uses --noproxy. Only the daemon this script started is ever signalled.
set -eu
umask 077

die() { echo "okdisk-compat: FAIL: $*" >&2; exit 1; }
say() { echo "okdisk-compat: $*"; }
pass=0 fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "not ok - $*" >&2; }

[ -f native/compat/okdisk/driver.c ] || die "run from the repository root"
REPO=$(pwd -P)
SERVER=${OKDISK_SERVER:-go}
OD_CLIENT_REV=${OD_CLIENT_REV:-worktree}
OKDISK_REV=${OKDISK_REV:-main}
if [ -z "${OKDISK_REPO:-}" ]; then
  common=$(git rev-parse --path-format=absolute --git-common-dir)
  OKDISK_REPO=$(dirname "$(dirname "$common")")/okdisk
fi
case $SERVER in
  go) ;;
  c)
    for v in "${OKDISK_C_BIN:-}" "${OKDISK_C_CLI:-}"; do
      case $v in /*) [ -x "$v" ] || die "not executable: $v" ;; *) die "OKDISK_SERVER=c needs absolute OKDISK_C_BIN and OKDISK_C_CLI" ;; esac
    done ;;
  *) die "OKDISK_SERVER must be go or c" ;;
esac
command -v curl > /dev/null || die "curl is required"
pkg-config --exists libcurl || die "libcurl development files are required"

mkdir -p build
T=$(mktemp -d "$REPO/build/okdisk-compat.XXXXXX")
T=$(cd "$T" && pwd -P)
mkdir "$T/home" "$T/tmp" "$T/src" "$T/client" "$T/out" "$T/drv"
PID=
cleanup() {
  st=$?
  if [ -n "$PID" ]; then kill -TERM "$PID" 2> /dev/null || true; wait "$PID" 2> /dev/null || true; fi
  if [ "$st" = 0 ] && [ -z "${KEEP:-}" ]; then chmod -R u+w "$T" 2> /dev/null || true; rm -rf "$T"
  else echo "okdisk-compat: kept $T" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# Disposable environment for everything below (the Go binary path is resolved first).
GO=
if [ "$SERVER" = go ]; then
  GO=${GO:-$(command -v go 2> /dev/null || true)}
  for p in "$HOME/.local/go/bin/go" /usr/local/go/bin/go; do [ -n "$GO" ] || { [ -x "$p" ] && GO=$p; } || true; done
  [ -n "$GO" ] || die "Go not found (set GO=/abs/go); or use OKDISK_SERVER=c"
fi
export HOME="$T/home" TMPDIR="$T/tmp" LC_ALL=C
export GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=mod GOENV=off GOWORK=off GOTELEMETRY=off \
  GOCACHE="$T/gocache" GOPATH="$T/gopath" GONOSUMDB= GOSUMDB=off
dead=http://127.0.0.1:9
export http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead all_proxy=$dead
unset no_proxy NO_PROXY

# ---------------------------------------------------------------- sources (read only)
git -C "$OKDISK_REPO" rev-parse --git-dir > /dev/null 2>&1 || die "no OKDisk repository at $OKDISK_REPO"
OKDISK_SHA=$(git -C "$OKDISK_REPO" rev-parse --verify --quiet "$OKDISK_REV^{commit}") || die "no OKDisk revision $OKDISK_REV"
git -C "$OKDISK_REPO" archive --format=tar "$OKDISK_SHA" -- pilot/fixture.sh linux/core.mk linux/core \
  linux/include linux/dav linux/pool linux/cmd/okdisk-dav linux/go.mod | tar -x -C "$T/src"
say "OKDisk $OKDISK_SHA (tracked sources via git archive), server=$SERVER"

for f in od_client.h od_internal.h od_util.c od_http.c od_ops.c od_batch.c; do
  if [ "$OD_CLIENT_REV" = worktree ]; then cp "native/$f" "$T/client/$f"
  else git show "$OD_CLIENT_REV:native/$f" > "$T/client/$f" || die "client source $f at $OD_CLIENT_REV"; fi
done
CLIENT_SHA=$OD_CLIENT_REV
[ "$OD_CLIENT_REV" = worktree ] || CLIENT_SHA=$(git rev-parse --verify "$OD_CLIENT_REV^{commit}")
say "client native/od_* from $CLIENT_SHA"

CC=${CC:-cc}
SAN=${OKDISK_COMPAT_SAN--fsanitize=address,undefined}
echo 'int main(void){return 0;}' > "$T/drv/probe.c"
$CC $SAN "$T/drv/probe.c" -o "$T/drv/probe" 2> /dev/null || SAN=
# shellcheck disable=SC2046
$CC -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror $SAN -pthread -I"$T/client" \
  $(pkg-config --cflags libcurl) native/compat/okdisk/driver.c "$T"/client/od_*.c \
  $(pkg-config --libs libcurl) -o "$T/drv/driver" || die "client/driver build"
say "driver built${SAN:+ with $SAN}"

# ---------------------------------------------------------------- server binaries
if [ "$SERVER" = go ]; then
  (cd "$T/src" && make -s -f linux/core.mk core BUILD="$T/out" > "$T/out/core.log" 2>&1) || die "okdiskctl build: $(tail -5 "$T/out/core.log")"
  CLI=$T/out/okdiskctl
  cks=$(cksum < "$T/out/libokdisk.a" | cut -d' ' -f1)
  CGO_ENABLED=1 CGO_CPPFLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$T/src/linux/core -I$T/src/linux/include -DOKD_CORE_CKSUM=$cks" \
    CGO_LDFLAGS="$T/out/libokdisk.a -lsqlite3" "$GO" build -C "$T/src/linux" -o "$T/out/okdisk-dav" ./cmd/okdisk-dav \
    > "$T/out/go.log" 2>&1 || die "okdisk-dav build: $(tail -5 "$T/out/go.log")"
  BIN=$T/out/okdisk-dav DAVP=
  say "built okdiskctl + okdisk-dav ($("$GO" version | cut -d' ' -f3))"
  # Verify the daemon's CLI before relying on it: usage must list every flag used here.
  "$BIN" --help > "$T/usage" 2>&1 && die "okdisk-dav --help should exit 2" || true
  for flag in --state --ctl --host --port --writable; do
    grep -q -- "$flag" "$T/usage" || die "okdisk-dav usage lacks $flag: $(cat "$T/usage")"; ok
  done
else
  BIN=$OKDISK_C_BIN CLI=$OKDISK_C_CLI DAVP=/dav
  "$BIN" --help > "$T/usage" 2>&1 || true
  for flag in --fixture --cli --port; do
    grep -q -- "$flag" "$T/usage" || die "$BIN usage lacks $flag: $(cat "$T/usage")"; ok
  done
fi
"$CLI" > "$T/usage.ctl" 2>&1 || true
grep -q 'okdiskctl --state STATE COMMAND' "$T/usage.ctl" || die "okdiskctl usage: $(cat "$T/usage.ctl")"; ok

# ---------------------------------------------------------------- fixture (synthetic, private)
ROOT=$T/fx
sh "$T/src/pilot/fixture.sh" "$ROOT" "$CLI" > /dev/null || die "fixture"
ctl() { "$CLI" --state "$ROOT/state" "$@"; }
SHARE=empty
SID=$(ctl status | tr '{' '\n' | sed -n "s/.*\"id\":\"\([0-9a-f]\{32\}\)\",\"name\":\"$SHARE\".*/\1/p" | head -1)
[ -n "$SID" ] || die "fixture share id"
for d in working previews fresh; do ctl folder-create "$SID" "okphotos/$d" > /dev/null || die "folder-create $d"; done
LIB=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
[ ${#LIB} = 32 ] || die "library id"

start() { # start rw|ro
  : > "$T/server.out"; : > "$T/server.err"
  if [ "$SERVER" = go ]; then
    w=; [ "$1" = rw ] && w=--writable
    "$BIN" --state "$ROOT/state" --ctl "$CLI" --host 127.0.0.1 --port 0 $w > "$T/server.out" 2> "$T/server.err" &
  else
    if [ "$1" = rw ]; then printf 'okdisk-dav-writable-fixture 1\n' > "$ROOT/.okdisk-dav-writable"; else rm -f "$ROOT/.okdisk-dav-writable"; fi
    "$BIN" --fixture "$ROOT" --cli "$CLI" --port 0 > "$T/server.out" 2> "$T/server.err" &
  fi
  PID=$!
  i=0 PORT=
  while [ "$i" -lt 200 ]; do
    if [ "$SERVER" = go ]; then PORT=$(sed -n 's/^DAV listening on 127\.0\.0\.1:\([1-9][0-9]*\)$/\1/p' "$T/server.err" | head -1)
    else PORT=$(head -n 1 "$T/server.out" | sed -n 's#^http://127\.0\.0\.1:\([1-9][0-9]*\)/$#\1#p'); fi
    [ -n "$PORT" ] && break
    [ "$(ps -o stat= -p "$PID" 2> /dev/null | cut -c1)" = Z ] || kill -0 "$PID" 2> /dev/null || die "server exited: $(cat "$T/server.err")"
    i=$((i + 1)); sleep 0.05
  done
  [ -n "$PORT" ] || die "no listening line: $(cat "$T/server.err")"
  BASE=okdisk://127.0.0.1:$PORT/$SHARE/okphotos
  say "server ($1) pid $PID on 127.0.0.1:$PORT"
}
stop() {
  kill -TERM "$PID"
  wait "$PID" || true
  PID=
  if grep -qi 'panic\|data race\|AddressSanitizer' "$T/server.err"; then bad "server log: $(head -c 400 "$T/server.err")"; else ok; fi
}
drive() { # drive PHASE
  if "$T/drv/driver" "$1" "$BASE" "$LIB" "$T/tmp" > "$T/drv/$1.log" 2>&1; then :; fi
  n=$(grep -c '^ok - ' "$T/drv/$1.log" || true); f=$(grep -c '^not ok - ' "$T/drv/$1.log" || true)
  pass=$((pass + n)); fail=$((fail + f))
  grep '^not ok - ' "$T/drv/$1.log" >&2 || true
  tail -n 1 "$T/drv/$1.log" | grep -q "^# phase $1: " || bad "driver $1 did not finish: $(tail -n 3 "$T/drv/$1.log")"
  say "phase $1: $n ok, $f failed"
}
pct() { # percent-encode every byte except '/'
  printf '%s' "$1" | od -An -v -tx1 | tr -s ' \n' '\n\n' | grep . | while read -r b; do
    if [ "$b" = 2f ]; then printf /; else printf '%%%s' "$b"; fi
  done
}
dav_get() { # dav_get REL OUT: a plain DAV GET of the root's file (not the client)
  curl -s --noproxy '*' --globoff -m 20 -o "$2" -w '%{http_code}' \
    "http://127.0.0.1:$PORT$DAVP/$SHARE/okphotos/working/$(pct "$1")"
}

# ---------------------------------------------------------------- run
start rw
drive rw
# Independent server-side view: every file the client wrote, read back over plain DAV.
while read -r want size rel; do
  code=$(dav_get "$rel" "$T/tmp/dav.body") || code=000
  got=$(sha256sum "$T/tmp/dav.body" | cut -d' ' -f1)
  if [ "$code" = 200 ] && [ "$got" = "$want" ] && [ "$(wc -c < "$T/tmp/dav.body")" -eq "$size" ]; then ok
  else bad "DAV GET $rel: $code sha=$got"; fi
done < "$T/tmp/dav.list"
code=$(dav_get .okphotos/root.json "$T/tmp/marker.json") || code=000
if [ "$code" = 200 ] && grep -q "\"library_id\":\"$LIB\"" "$T/tmp/marker.json" && grep -q '"format":"okphotos-root"' "$T/tmp/marker.json" \
  && grep -q '"role":"working"' "$T/tmp/marker.json"; then ok; else bad "marker over DAV: $code $(head -c 300 "$T/tmp/marker.json")"; fi
if find "$ROOT/stores" -name '*.part-*' | grep -q .; then bad "temp files left in stores"; else ok; fi
stop
start ro
drive ro
stop
drive down

say "server=$SERVER okdisk=$OKDISK_SHA client=$CLIENT_SHA: $pass passed, $fail failed"
[ "$fail" = 0 ] || exit 1
