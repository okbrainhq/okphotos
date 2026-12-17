#!/bin/sh
# native/compat/wire/run.sh - wire compatibility of okphotos-native (C) against okphotosd (Go).
# See README.md beside this file. From the repository root:
#
#   sh native/compat/wire/run.sh [REF]          (REF defaults to main)
#   OKCORE_VERSION=0.4.0 sh native/compat/wire/run.sh HEAD    (another OkCore SDK; default 0.4.2)
#
# Everything generated lives below build/compat-wire/ (mode 700): two fresh source trees of REF
# (git archive; the Go reference and the native candidate are built apart, so Go's cgo checks
# never see native objects), an isolated HOME and TMPDIR, the Go build cache, two fresh runtime
# trees and the report. Offline: GOPROXY=off GOTOOLCHAIN=local, no network but numeric
# 127.0.0.1; the only read outside the repository is the OkCore SDK fetch below (when
# build/okcore-$OKCORE_VERSION is missing). Go is the test reference only: the native binary is built
# without it. Exit: 0 every case matched and no route is missing, 3 drift or gaps (report
# written), 1 setup failure, 2 usage.
set -eu
umask 077

die() { echo "wire: $*" >&2; exit 1; }
[ $# -le 1 ] || { echo "usage: sh native/compat/wire/run.sh [REF]" >&2; exit 2; }
[ -f native/compat/wire/wire.py ] && [ -d .git ] || [ -f .git ] || die "run from the repository root"
[ -f native/compat/wire/wire.py ] || die "run from the repository root"

REPO=$(pwd -P)
REF=${1:-main}
COMMIT=$(git rev-parse --verify "$REF^{commit}") || die "unknown ref $REF"
W=$REPO/build/compat-wire
if [ -z "${OKCORE_VERSION:-}" ] && [ -n "${NATIVE_SDK:-${OKCORE_SDK:-}}" ] && [ -f "${NATIVE_SDK:-$OKCORE_SDK}/VERSION" ]; then
  OKCORE_VERSION=$(cat "${NATIVE_SDK:-$OKCORE_SDK}/VERSION")
fi
OKCORE_VERSION=${OKCORE_VERSION:-0.4.2}
case "$OKCORE_VERSION" in *[!0-9.]*|'') die "OKCORE_VERSION must look like 0.4.0";; esac
SDK_SOURCE=override
if [ -z "${NATIVE_SDK:-}" ] && [ -z "${OKCORE_SDK:-}" ]; then
  SDK_SOURCE=vendored
fi
SDK=$(sh "$REPO/third_party/okcore/resolve-sdk.sh" --path) || die "cannot resolve OkCore SDK"
HERE=$REPO/native/compat/wire

# Tools, found with the caller's environment before it is isolated.
GO_BIN=${GO:-$(command -v go 2>/dev/null || true)}
for p in "$HOME/.local/go/bin/go" "$HOME/.local/bin/go" /usr/local/go/bin/go; do
  [ -n "$GO_BIN" ] && break; [ -x "$p" ] && GO_BIN=$p
done
[ -n "$GO_BIN" ] || die "no Go toolchain for the reference daemon (GO=/path/to/go)"
for t in python3 cc make git tar curl; do command -v $t >/dev/null || die "$t not found"; done

[ -f "$SDK/VERSION" ] || die "no OkCore SDK at $SDK (set NATIVE_SDK=... or OKCORE_SDK=...)"
SDK_PIN=$(sh "$REPO/third_party/okcore/resolve-sdk.sh" --pin)
PLAT=$(sh "$REPO/third_party/okcore/resolve-sdk.sh" --platform 2>/dev/null || true)
sh "$REPO/third_party/okcore/verify-sdk.sh" \
  --sdk "$SDK" --sha256 "$SDK_PIN" --min-version 0.4.0 \
  --platform "$PLAT" --source "$SDK_SOURCE" --label wire \
  --require-file include/ok/jobs.h --require-file web/live.js --require-file web/live.css || die "$SDK failed SDK verification"
[ "$(cat "$SDK/VERSION")" = "$OKCORE_VERSION" ] || die "$SDK is OkCore $(cat "$SDK/VERSION"), not $OKCORE_VERSION"
SDKPIN=${SDK_PIN:+NATIVE_SDK_SHA256=$SDK_PIN}

mkdir -p "$W" && chmod 700 "$W"
RUN=$W/run
for d in src-go src-native run home tmp; do
  [ -e "$W/$d" ] && { chmod -R u+rwx "$W/$d" 2>/dev/null || true; rm -rf "$W/$d"; }
done
mkdir -p "$W/home" "$W/tmp" "$RUN" "$W/out"

# Isolation for everything below (the builds, the daemons, the runner).
export HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local GOFLAGS= GONOSUMDB= GOPRIVATE= \
       GOCACHE="$W/gocache" GOPATH="$W/home/go" GOENV=off LC_ALL=C TZ=UTC
unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY all_proxy ALL_PROXY no_proxy NO_PROXY \
      OKPHOTOS_STATE_DIR OKPHOTOS_CACHE_DIR OKPHOTOS_TEMP_DIR OKPHOTOS_CTL 2>/dev/null || true

echo "wire: ref $REF = $COMMIT, OkCore SDK $OKCORE_VERSION ($SDK)" >&2
for t in go native; do
  mkdir -p "$W/src-$t" && git -C "$REPO" archive "$COMMIT" | tar -x -C "$W/src-$t"
done
echo "wire: building the Go reference (log $W/build-go.log)" >&2
(cd "$W/src-go" && make -j"$(nproc)" GO="$GO_BIN" VERSION=wire-compat daemon core) > "$W/build-go.log" 2>&1 ||
  { tail -20 "$W/build-go.log" >&2; die "Go reference build failed"; }
echo "wire: building the native candidate (log $W/build-native.log)" >&2
(cd "$W/src-native" && PATH="$W/nogo:$PATH" && mkdir -p "$W/nogo" &&
  printf '#!/bin/sh\necho "wire: the native build called go" >&2\nexit 97\n' > "$W/nogo/go" && chmod 700 "$W/nogo/go" &&
  make -j"$(nproc)" GO="$W/nogo/go" VERSION=wire-compat NATIVE_SDK="$SDK" $SDKPIN native core) > "$W/build-native.log" 2>&1 ||
  { tail -20 "$W/build-native.log" >&2; die "native build failed"; }
GOD=$W/src-go/build/okphotosd
NAT=$W/src-native/build/okphotos-native
CTL=$W/src-native/build/okphotoctl

# The fixture: generated images only (no user data). Three synthetic DNGs with embedded previews
# (native/tests/mkdng.c) and one synthetic JPEG, identical bytes in both trees.
FX=$RUN/fixture
mkdir -p "$FX/gen"
cc -std=c11 -O1 -I"$W/src-native/core/tests" -o "$RUN/mkdng" "$W/src-native/native/tests/mkdng.c" || die "mkdng"
dng() {
  "$RUN/mkdng" "$1" "$2" "$3" "$FX/gen/raw.dng" &&
  "$CTL" export "$FX/gen/raw.dng" --out "$FX/gen/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
  "$RUN/mkdng" "$1" "$2" "$3" "$FX/$4" "$FX/gen/prev.jpg" || die "fixture $4"
}
dng 1200 800 1 L1000001.DNG
dng 900 600 2 L1000002.DNG
dng 640 480 3 L1000003.DNG
"$CTL" export synthetic:800x600 --out "$FX/DSCF0004.JPG" --quality 85 --metadata none >/dev/null || die "fixture JPEG"
rm -rf "$FX/gen"

# Two fresh trees with one layout: state/ cache/ temp/ originals/{working,picked}/ backup/
# export/ inbox/shoot/. The Go daemon gets them as --state/--cache/--temp, the native one is
# initialised by its own `init`.
GT=$RUN/go
CT=$RUN/native
mkdir -p "$GT/state" "$GT/cache" "$GT/temp" "$GT/backup" "$GT/export"
"$NAT" init --root "$CT" >/dev/null || die "native init"
for t in "$GT" "$CT"; do
  mkdir -p "$t/originals/working" "$t/originals/picked" "$t/inbox/shoot" "$t/export"
  cp -p "$FX"/* "$t/inbox/shoot/"
  chmod -R go-rwx "$t"
done

GPID= CPID=
stop_all() {
  for p in $GPID $CPID; do kill -TERM "$p" 2>/dev/null || true; done
}
trap 'stop_all' EXIT
trap 'exit 130' INT TERM HUP
wait_url() { # FILE PID NAME
  i=0
  while ! grep -q 'http://127\.0\.0\.1:[0-9]*/' "$1" 2>/dev/null; do
    i=$((i + 1)); [ $i -gt 600 ] && die "$3 printed no URL"
    kill -0 "$2" 2>/dev/null || die "$3 exited: $(tail -5 "$1.err" 2>/dev/null)"
    sleep 0.05
  done
  grep -o 'http://127\.0\.0\.1:[0-9]*/' "$1" | head -1
}
OKPHOTOS_CTL="$W/src-go/build/okphotoctl" "$GOD" --state "$GT/state" --cache "$GT/cache" --temp "$GT/temp" --port 0 \
  > "$RUN/go.out" 2> "$RUN/go.out.err" &
GPID=$!
"$NAT" --root "$CT" --port 0 > "$RUN/native.out" 2> "$RUN/native.out.err" &
CPID=$!
GURL=$(wait_url "$RUN/go.out" "$GPID" "okphotosd")
CURL=$(wait_url "$RUN/native.out" "$CPID" "okphotos-native")
echo "wire: go $GURL (pid $GPID), native $CURL (pid $CPID)" >&2

rc=0
python3 -I -B "$HERE/wire.py" --go-src "$W/src-go" --cases "$HERE/cases.py" --ref "$COMMIT" --out "$W/out" \
  --go "$GURL,$GPID,$GT" --c "$CURL,$CPID,$CT" || rc=$?

# Shutdown is part of the contract: SIGTERM, then the exit statuses (0 for both).
kill -TERM "$GPID" "$CPID" 2>/dev/null || true
gst=0 cst=0
wait "$GPID" || gst=$?
wait "$CPID" || cst=$?
GPID= CPID=
[ -f "$W/out/report.json" ] && python3 -I - "$W/out/report.json" "$gst" "$cst" <<'EOF'
import json, sys
p, g, c = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
r = json.load(open(p))
r["shutdown"] = {"go_exit": g, "c_exit": c, "verdict": "match" if g == c else "drift"}
json.dump(r, open(p, "w"), ensure_ascii=False, indent=1)
EOF
echo "wire: SIGTERM exit statuses go $gst, native $cst; report $W/out/report.json" >&2
[ "$rc" -le 3 ] || exit 1
[ "$gst" -eq "$cst" ] || rc=3
exit "$rc"
