#!/bin/bash
# tests/backend/launch.sh - opt-in: the one launch command for both daemons (Linux;
# `make test-backend-launch`). Every daemon here is started exactly as a user would start it:
#
#   make run BACKEND=go|c STATE=DIR CACHE=DIR PORT=N [OKDISK=...]
#
# on numeric 127.0.0.1 with disposable STATE/CACHE/roots under LAUNCH_WORK (default
# build/backend-launch; HOME is a private directory there too). It proves:
#   A. C first on a NEW state -> okphotosd -> C: the C daemon makes okphotosd's first-start layout,
#      creates the library (PUT /api/storage/roots), okphotosd serves the same library and
#      settings, the C daemon serves it again (strictly: no migration).
#   B. okphotosd first (its own first start and library) -> C -> okphotosd, with a setting the C
#      daemon changed seen by okphotosd.
#   C. okphotosd's config_only first start -> C creates the library -> okphotosd serves it.
# Every C launch runs with a trapped `go` shim first on PATH and as GO: running C needs no Go.
# OKDISK grants reach the C daemon only (`config` -> --okdisk-from-config); okphotosd prints a note.
# Offline: GOPROXY=off GOTOOLCHAIN=local. Needs Go (GO=..., found on PATH or ~/.local/go/bin) and
# the OkCore 0.4.2 SDK (in-tree third_party/okcore/<os>-<arch>/ by default, override OKCORE_SDK or NATIVE_SDK).
set -u
cd "$(dirname "$0")/../.." || exit 2
SDK_OVERRIDE=${OKCORE_SDK:-${NATIVE_SDK:-}}
unset MAKEFLAGS MFLAGS MAKELEVEL BACKEND NATIVE_SDK OKCORE_SDK OKDISK OKPHOTOS_STATE OKPHOTOS_CACHE OKPHOTOS_TEMP
case "$(uname -s)" in Linux|Darwin) ;; *) echo "launch: SKIPPED: Linux/macOS only"; exit 0;; esac
MAKE=${MAKE:-make}
B=${LAUNCH_BUILD:-build}
SDK=$(OKCORE_SDK="$SDK_OVERRIDE" sh third_party/okcore/resolve-sdk.sh --path) || exit 2
GOBIN=${GO:-$(command -v go || true)}
if [ -z "$GOBIN" ]; then
  for p in /opt/homebrew/bin/go /usr/local/go/bin/go "$HOME/.local/go/bin/go"; do
    [ -x "$p" ] && { GOBIN=$p; break; }
  done
fi
[ -x "$GOBIN" ] || { echo "launch: Go not found (GO=/path/to/go)" >&2; exit 2; }
[ -f "$SDK/VERSION" ] || { echo "launch: no OkCore SDK at $SDK (OKCORE_SDK=...)" >&2; exit 2; }
for t in curl jq python3; do command -v "$t" >/dev/null || { echo "launch: $t not found" >&2; exit 2; }; done
HAS_SETSID=0; command -v setsid >/dev/null 2>&1 && HAS_SETSID=1

W=${LAUNCH_WORK:-$PWD/build/backend-launch}
case "$W" in /*) ;; *) W=$PWD/$W ;; esac
rm -rf "$W" && mkdir -p "$W/shim" "$W/home" && chmod 700 "$W" || exit 2
# Go's caches stay where the caller keeps them (offline); everything the daemons touch is under W.
export GOCACHE="${GOCACHE:-$("$GOBIN" env GOCACHE)}" GOPATH="${GOPATH:-$("$GOBIN" env GOPATH)}"
export HOME="$W/home" XDG_DATA_HOME= XDG_CACHE_HOME= GOPROXY=off GOTOOLCHAIN=local
export no_proxy='*' NO_PROXY='*' http_proxy= HTTP_PROXY= all_proxy= ALL_PROXY=
cat >"$W/shim/go" <<SHIM
#!/bin/sh
echo "go \$*" >> "$W/go-calls.log"
exit 97
SHIM
chmod +x "$W/shim/go"

fails=0 passes=0
ok() { passes=$((passes + 1)); echo "  ok   $*"; }
bad() { fails=$((fails + 1)); echo "  FAIL $*"; }
eq() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1: got [$2] want [$3]"; fi; }

MK= DPID= URL= N=0
launch() { # BACKEND STATE CACHE [OKDISK]
  local be=$1 st=$2 ca=$3 od=${4-} port
  N=$((N + 1))
  port=$(python3 -I -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
  LOG="$W/run$N-$be.log"
  local -a cmd
  if [ "$be" = c ]; then
    cmd=(env PATH="$W/shim:$PATH" "$MAKE" run BUILD="$B" BACKEND=c GO="$W/shim/go"
      STATE="$st" CACHE="$ca" PORT="$port")
    [ -n "$SDK_OVERRIDE" ] && cmd+=(OKCORE_SDK="$SDK")
  else
    cmd=("$MAKE" run BUILD="$B" GO="$GOBIN" STATE="$st" CACHE="$ca" PORT="$port")
  fi
  [ -n "$od" ] && cmd+=(OKDISK="$od")
  if [ "$HAS_SETSID" = 1 ]; then
    setsid "${cmd[@]}" >"$LOG" 2>&1 </dev/null &
  else
    python3 -I -c 'import os,sys; os.setsid(); os.execvp(sys.argv[1], sys.argv[1:])' "${cmd[@]}" >"$LOG" 2>&1 </dev/null &
  fi
  MK=$!
  URL="http://127.0.0.1:$port"
  for _ in $(seq 1200); do
    DPID=$(curl -s "$URL/api/status" 2>/dev/null | jq -r '.pid // empty' 2>/dev/null)
    [ -n "$DPID" ] && { ok "run $N: make run BACKEND=$be serves $URL (pid $DPID)"; return 0; }
    kill -0 "$MK" 2>/dev/null || break
    sleep 0.25
  done
  bad "run $N: make run BACKEND=$be did not serve: $(tail -n 5 "$LOG")"
  return 1
}
halt() {
  [ -n "$DPID" ] && kill -TERM "$DPID" 2>/dev/null
  for _ in $(seq 200); do kill -0 "$MK" 2>/dev/null || break; sleep 0.1; done
  wait "$MK" 2>/dev/null
  eq "run $N: stopped cleanly (make exit status)" "$?" "0"
  DPID= MK=
}
cleanup() { [ -n "$DPID" ] && kill -KILL "$DPID" 2>/dev/null; [ -n "$MK" ] && kill -KILL "$MK" 2>/dev/null; }
trap cleanup EXIT
trap 'exit 1' INT TERM
put() { curl -s -o "$W/body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data-binary "$2" "$URL$1"; }
roots() { printf '{"working":"%s/w","picked":"%s/p","backup":"%s/b"%s}' "$1" "$1" "$1" "${2:-}"; }
lib() { curl -s "$URL/api/status" | jq -r '.library.library_id // "null"'; }
idle() { curl -s "$URL/api/settings" | jq -r .apply.idle_minutes; }
states() { curl -s "$URL/api/storage/roots" | jq -c '[.roots[0:3][].state]'; }
SCH=$(ls internal/catalog/migrations/*.sql | wc -l | tr -d ' ')

echo "launch: work $W, build $B, SDK $SDK, Go $GOBIN"
# ---- A. C first on a new STATE -> Go -> C ------------------------------------------------------
A="$W/a" && mkdir -p "$A/w" "$A/p" "$A/b"
launch c "$A/state" "$A/cache" config || exit 1
eq "A1 C first start: library null" "$(lib)" "null"
grep -q -- '--okdisk-from-config' "$LOG" && ok "A1 OKDISK=config reached the C daemon" || bad "A1 OKDISK=config not passed"
eq "A1 C creates the library" "$(put /api/storage/roots "$(roots "$A" ',"create_markers":true')")" "200"
LIBA=$(lib)
eq "A1 settings change" "$(put /api/settings '{"apply":{"idle_minutes":31}}')" "200"
halt
launch go "$A/state" "$A/cache" || exit 1
eq "A2 Go serves the C-made library" "$(lib)" "$LIBA"
eq "A2 Go schema" "$(curl -s "$URL/api/status" | jq .library.schema)" "$SCH"
eq "A2 Go sees the roots online" "$(states)" '["online","online","online"]'
eq "A2 Go sees the C setting" "$(idle)" "31"
eq "A2 Go: assets" "$(curl -s -o /dev/null -w '%{http_code}' "$URL/api/assets")" "200"
halt
launch c "$A/state" "$A/cache" || exit 1
eq "A3 C serves it again" "$(lib)" "$LIBA"
eq "A3 C sees the roots online" "$(states)" '["online","online","online"]'
halt

# ---- B. Go first -> C -> Go --------------------------------------------------------------------
Bd="$W/b" && mkdir -p "$Bd/w" "$Bd/p" "$Bd/b"
launch go "$Bd/state" "$Bd/cache" "okdisk://127.0.0.1:9/Share" || exit 1
grep -q 'OKDISK is for BACKEND=c' "$LOG" && ok "B1 Go run notes OKDISK" || bad "B1 no OKDISK note for Go"
eq "B1 Go first start: library null" "$(lib)" "null"
eq "B1 Go creates the library" "$(put /api/storage/roots "$(roots "$Bd" ',"create_markers":true')")" "200"
LIBB=$(lib)
sleep 1 # its probe jobs
halt
launch c "$Bd/state" "$Bd/cache" || exit 1
eq "B2 C serves the Go library" "$(lib)" "$LIBB"
eq "B2 C sees the roots online" "$(states)" '["online","online","online"]'
eq "B2 C changes a setting" "$(put /api/settings '{"apply":{"idle_minutes":42}}')" "200"
halt
launch go "$Bd/state" "$Bd/cache" || exit 1
eq "B3 Go serves it again" "$(lib)" "$LIBB"
eq "B3 Go sees the C setting" "$(idle)" "42"
halt

# ---- C. Go config_only -> C creates the library -> Go ----------------------------------------
Cd="$W/c" && mkdir -p "$Cd/w" "$Cd/p" "$Cd/b"
launch go "$Cd/state" "$Cd/cache" || exit 1
eq "C1 Go config_only" "$(put /api/storage/roots "$(roots "$Cd" ',"config_only":true')")" "200"
halt
launch c "$Cd/state" "$Cd/cache" || exit 1
eq "C2 C: no library yet" "$(lib)" "null"
eq "C2 C: the saved folders" "$(curl -s "$URL/api/storage/roots" | jq -r '.roots[0].path')" "$Cd/w"
eq "C2 C creates the library" "$(put /api/storage/roots "$(roots "$Cd" ',"create_markers":true')")" "200"
LIBC=$(lib)
halt
launch go "$Cd/state" "$Cd/cache" || exit 1
eq "C3 Go serves the C-made library" "$(lib)" "$LIBC"
halt

[ -s "$W/go-calls.log" ] && bad "a C launch ran Go: $(cat "$W/go-calls.log")" || ok "the C launches made 0 Go calls (trapped shim)"
echo "launch: $passes ok, $fails failed"
[ "$fails" = 0 ]
