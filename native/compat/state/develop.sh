#!/bin/bash
# native/compat/state/develop.sh - OPT-IN interop harness: Develop, edits, presets and export of
# the native daemon on a library okphotosd made, reopened in okphotosd (native/EXISTING.md
# "Develop"). Not part of `make native-check` (which never runs Go); from the repository root:
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] bash native/compat/state/develop.sh
#
# Without OKPHOTOSD, build/okphotosd is used, built first when missing with
# `make daemon GO=/home/azero/.local/go/bin/go` (GOPROXY=off GOTOOLCHAIN=local, GOCACHE and
# GOPATH under build/; override GO=...).
#
# Everything is synthetic and private: a fresh tree under build/compat-state/ (mode 700; KEEP=1
# keeps it), HOME and TMPDIR inside it, DNGs of native/tests/mkdng.c (previews by okphotoctl), both daemons on 127.0.0.1
# port 0 with an empty environment and umask 022. Steps:
#   1. okphotosd makes the library (roots and markers), imports two generated DNGs (stored on the
#      working root); stop.
#   2. native: develops them from the working root (open, render), saves an edit (PUT, then
#      paste), a develop preset and an export preset, applies the sidecar plan (sidecar_put),
#      exports both photos outside the library (and refuses STATE/CACHE/roots); stop.
#   3. okphotosd reopens it: the same edits, history, presets and export presets; the sidecars
#      are current (no sidecar_put left); it develops and exports the edited photo; its export of
#      the same edit equals native's in size and format; integrity and foreign keys hold.
# Needs curl, jq, sqlite3, sha256sum, cc.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
[ -d internal/catalog/migrations ] || { echo "develop.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum; do
  command -v "$t" >/dev/null || { echo "develop.sh: $t not found" >&2; exit 1; }
done
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "develop.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "develop.sh: $GOD is not executable" >&2; exit 1; }
  echo "develop.sh: building build/okphotosd (offline)"
  mkdir -p build/gocache build/gopath
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly GOCACHE=$PWD/build/gocache GOPATH=$PWD/build/gopath \
    make daemon GO="${GO:-/home/azero/.local/go/bin/go}" >/dev/null || exit 1
fi

mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/dev.XXXXXX") || exit 1
chmod 700 "$W"
W=$(cd "$W" && pwd -P)
SERVER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $W"; else chmod -R u+rwx "$W" 2>/dev/null; rm -rf "$W"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }
ok() { if eval "$2"; then pass; else fail "$1"; fi; }

ST="$W/state" CA="$W/cache" WK="$W/working" PK="$W/picked" BK="$W/backup" DB="$W/state/catalog/okphotos.db"
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK"
mkdir -p "$W/src/d"
command -v cc >/dev/null || { echo "develop.sh: cc not found" >&2; exit 1; }
cc -std=c11 -O1 -Icore/tests -o "$W/mkdng" native/tests/mkdng.c || exit 1
dng() { # W H SEED OUT: a developable RAW (camera JPEGs are not developed) with its own preview
  "$W/mkdng" "$1" "$2" "$3" "$W/raw.dng" &&
    "$CTL" export "$W/raw.dng" --out "$W/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$W/mkdng" "$1" "$2" "$3" "$4" "$W/prev.jpg" || { echo "dng $4 failed" >&2; exit 1; }
}
dng 320 240 21 "$W/src/d/a.dng"
dng 300 200 22 "$W/src/d/b.dng"
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)

URL=
start() { # start go|native ARGS...: sets URL, SERVER
  local kind=$1
  shift
  (umask 022 && exec "${ENVV[@]}" "$@" --port 0 >"$W/d.out" 2>>"$W/d.err" </dev/null) &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$W/d.out" 2>/dev/null)
    else URL=$(head -n1 "$W/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $kind: no URL: $(tail -5 "$W/d.err")"
  exit 1
}
stop() {
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "$1: stop exit status" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]: sets ST_, $W/body
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
j() { jq -r "$@" "$W/body"; }
waitjob() { # ID [STATE]: $W/result
  local s=
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    s=$(j .job.state)
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  jq -c '.job.result // null' "$W/body" >"$W/result"
  eq "job $1" "$s" "${2:-done}"
}
sql() { sqlite3 -bail "$DB" "$@"; }
until_sql() { # DESC SQL WANT
  local got=
  for _ in $(seq 600); do
    got=$(sql "$2" 2>/dev/null)
    [ "$got" = "$3" ] && break
    sleep 0.1
  done
  eq "$1" "$got" "$3"
}
open_ready() { # ID: SID, OPENST
  OPENST=
  for _ in $(seq 300); do
    req POST /api/develop/open "{\"id\": $1}"
    SID=$(j '.session // empty')
    OPENST=$(j '.base.state // empty')
    [ "$ST_" != 200 ] && break
    [ "$OPENST" = ready ] || [ "$OPENST" = failed ] && break
    sleep 0.1
  done
}
render_jpeg() { # NAME SID
  req POST /api/develop/render "{\"session\": \"$2\", \"seq\": 1, \"fmt\": \"jpeg\", \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 80, \"out_h\": 60}}"
  eq "$1: render" "$ST_/$(od -An -N2 -tx1 "$W/body" | tr -d ' ')" 200/ffd8
}
sound() {
  eq "$1: integrity_check" "$(sql 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(sql 'PRAGMA foreign_key_check' | wc -l)" 0
}
NATIVE=("$BIN" --state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")

# ---- 1. okphotosd makes the library and imports ---------------------------------------------------
start go "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$ST_" 200
for jid in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$jid"; done
req POST /api/import/scan "{\"source\":\"$W/src\",\"dest_folder\":\"Trip\"}"
eq "go: scan" "$ST_" 202
SCAN=$(j .scan_id)
waitjob "$(j .job_id)"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "go: import" "$ST_" 202
waitjob "$(j .job_id)"
until_sql "go: stored on the working root" "SELECT count(*) FROM assets WHERE tier = 'working'" 2
until_sql "go: store operations done" "SELECT count(*) FROM ops WHERE state NOT IN ('done', 'skipped')" 0
A=$(sql "SELECT id FROM assets WHERE name = 'a.dng'")
B=$(sql "SELECT id FROM assets WHERE name = 'b.dng'")
stop go

# ---- 2. native: develop, edits, presets, sidecars, export ------------------------------------------
start native "${NATIVE[@]}"
open_ready "$A"
eq "native: open A (Go's working root)" "$ST_/$OPENST" 200/ready
render_jpeg "native A" "$SID"
req PUT "/api/assets/$A/edit" '{"params": {"v": 1, "exposure": 0.7, "contrast": 20}, "label": "Native look"}'
eq "native: put edit" "$ST_/$(j .edit_rev)" 200/1
req POST /api/edits/paste "{\"from\": $A, \"to\": [$B], \"groups\": [\"tone\"]}"
eq "native: paste" "$ST_/$(j -c '[.updated[].id]')" "200/[$B]"
req POST /api/presets '{"name": "Native warm", "groups": ["wb", "tone"], "params": {"v": 1, "wb": {"mode": "cloudy"}, "contrast": 30}}'
eq "native: preset" "$ST_" 200
req POST /api/export/presets "{\"name\": \"Native web\", \"dest\": \"$W/export/web\", \"long_edge\": 1024, \"quality\": 80}"
eq "native: export preset" "$ST_" 200
req GET /api/storage/plan
eq "native: sidecar plan (two edited photos)" "$(jq -c '[.groups[] | select(.kind == "sidecar_put") | .count]' "$W/body")" '[2]'
req POST /api/storage/apply "{\"plan_id\":\"$(j .plan_id)\",\"kinds\":[\"sidecar_put\"]}"
eq "native: apply sidecar_put" "$ST_" 202
waitjob "$(j .job_id)"
until_sql "native: sidecars current" "SELECT count(*) FROM assets WHERE meta_rev = sidecar_rev_stored AND meta_rev = 1" 2
req POST /api/export "{\"ids\": [$A, $B], \"dest\": \"$W/export/native\", \"long_edge\": 160}"
eq "native: export" "$ST_" 202
waitjob "$(j .job_id)"
eq "native: export result" "$(jq -c '[.exported, .files]' "$W/result")" '[2,["a.jpg","b.jpg"]]'
eq "native: exported file mode (umask 022)" "$(stat -c %a "$W/export/native/a.jpg")" 644
for d in "$ST/x" "$CA/x" "$WK/x" "$BK"; do
  req POST /api/export "{\"ids\": [$A], \"dest\": \"$d\"}"
  eq "native: export into $d refused" "$ST_/$(j .param)" 400/dest
done
stop native
sound "after native"

# ---- 3. okphotosd reopens the library ------------------------------------------------------------
start go "${GO[@]}"
req GET "/api/assets/$A/edit"
eq "go: A's edit" "$ST_/$(j .edit_rev)/$(j -c .params)" '200/1/{"v":1,"exposure":0.7,"contrast":20}'
req GET "/api/assets/$A/edit/history"
eq "go: A's history" "$(j -c '[.items[] | [.rev, .label]]')" '[[1,"Native look"]]'
req GET "/api/assets/$B/edit"
eq "go: B's pasted edit" "$(j .edit_rev)/$(j .params.contrast)" 1/20
req GET /api/presets
eq "go: native's preset" "$(j -c '[.presets[] | [.name, .groups]]')" '[["Native warm",["wb","tone"]]]'
req GET /api/export/presets
eq "go: native's export preset" "$(j -c '[.presets[] | [.name, .dest, .long_edge]]')" "[[\"Native web\",\"$W/export/web\",1024]]"
req GET /api/storage/plan
eq "go: no sidecar_put left ($(jq -c '[.groups[] | [.kind, .count]]' "$W/body"))" "$(jq -c '[.groups[] | select(.kind == "sidecar_put") | .count] | add // 0' "$W/body")" 0
eq "go: the catalog agrees (sidecars current)" "$(sql "SELECT count(*) FROM assets WHERE meta_rev <> sidecar_rev_stored")" 0
open_ready "$A"
eq "go: open the edited A" "$ST_/$OPENST/$(j .edit_rev)" 200/ready/1
render_jpeg "go A" "$SID"
req POST /api/export "{\"ids\": [$A], \"dest\": \"$W/export/go\", \"long_edge\": 160}"
eq "go: export" "$ST_" 202
waitjob "$(j .job_id)"
eq "go: export result" "$(jq -c '[.exported, .files]' "$W/result")" '[1,["a.jpg"]]'
ok "go: native's exported files untouched" "[ -f '$W/export/native/a.jpg' ] && [ -f '$W/export/native/b.jpg' ]"
eq "go and native exports: same JPEG geometry" \
  "$("$CTL" info "$W/export/go/a.jpg" 2>/dev/null | jq -c '[.width, .height]' 2>/dev/null)" \
  "$("$CTL" info "$W/export/native/a.jpg" 2>/dev/null | jq -c '[.width, .height]' 2>/dev/null)"
stop go
sound "after go"

echo "develop.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1
exit 0
