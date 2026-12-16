#!/bin/bash
# native/compat/state/adopt.sh - OPT-IN compatibility harness: the adopt repair of a verify plan
# on a Go library served by the native daemon (okphotos-native --state; native/EXISTING.md
# "Storage", native/st_adopt.h no_insert), reopened by the real Go daemon. Not part of
# `make native-check` (which never runs Go); from the repository root:
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] sh native/compat/state/adopt.sh
#
# A library made by okphotosd (3 JPEGs stored on the working root), then with okphotosd stopped:
# one photo (and its sidecar, when there is one) moved to another folder, a new JPEG dropped
# in. The native daemon:
#   - a plan adopting an unknown file (a new photo) is refused whole: 503 owner okphotosd,
#     nothing applied (no adopt operation, no row);
#   - without it, the misplaced photo is re-pointed (same asset id, catalog only, the files
#     untouched); a file of another photo's name and size but other bytes is never re-pointed and
#     never catalogued as a new photo (operation failed not_implemented);
# okphotosd then reopens the library and its own quick verify finds nothing missing or
# misplaced; the native daemon reopens it too. Fresh private tree under build/compat-state/
# (KEEP=1 keeps it), 127.0.0.1 port 0, empty environment. Needs curl, jq, sqlite3, python3+PIL.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
[ -d internal/catalog/migrations ] || { echo "adopt.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "adopt.sh: $t not found" >&2; exit 1; }
done
python3 -I -c 'import PIL' 2>/dev/null || { echo "adopt.sh: python3 PIL (Pillow) not found" >&2; exit 1; }
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "adopt.sh: $GOD is not executable" >&2; exit 1; }
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly make daemon >/dev/null || exit 1
fi
mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/adopt.XXXXXX") || exit 1
chmod 700 "$W"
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

ST="$W/state" CA="$W/cache" WK="$W/working" PK="$W/picked" BK="$W/backup" DB="$W/state/catalog/okphotos.db"
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK" "$W/src" "$W/new"
python3 -I - "$W" <<'EOF'
import sys
from PIL import Image
w = sys.argv[1]
for i in range(3):
    Image.new("RGB", (64 + 8 * i, 48), (40 * i, 120, 200 - 30 * i)).save(f"{w}/src/img{i}.jpg", quality=90)
Image.new("RGB", (72, 40), (250, 10, 10)).save(f"{w}/new/new.jpg", quality=90)
EOF
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)
NATIVE=("$BIN" --state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")
URL=
start() {
  local kind=$1
  shift
  "${ENVV[@]}" "$@" --port 0 >"$W/d.out" 2>"$W/d.err" </dev/null &
  SERVER=$!
  for _ in $(seq 200); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$W/d.out" 2>/dev/null)
    else URL=$(head -n1 "$W/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $kind: no URL: $(cat "$W/d.err")"
  exit 1
}
stop() { kill -TERM "$SERVER" 2>/dev/null; wait "$SERVER"; eq "$1: stop exit status" "$?" 0; SERVER=; }
req() {
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
waitjob() { # ID: until done ($W/job)
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    cp "$W/body" "$W/job"
    case "$(jq -r .job.state "$W/body")" in done) return 0 ;; failed | cancelled) fail "job $1: $(cat "$W/body")"; return 1 ;; esac
    sleep 0.1
  done
  fail "job $1 did not finish"
}
sql() { sqlite3 -bail -cmd '.timeout 5000' "$DB" "$@"; }
ops_idle() {
  for _ in $(seq 300); do
    [ "$(sql "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')")" = 0 ] && return 0
    sleep 0.1
  done
  fail "ops still live"
}
verify() { # quick verify of both tier roots; $W/job its job
  req POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
  eq "verify accepted" "$ST_" 202
  waitjob "$(jq -r .job_id "$W/body")"
}
roots() { (cd "$WK" && find . -type f ! -path './.okphotos/*' -print0 | sort -z | xargs -0 sha256sum); }

# ---- okphotosd makes the library ---------------------------------------------------------------------
start go "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$ST_" 200
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
req POST /api/import/scan "{\"source\":\"$W/src\",\"dest_folder\":\"Trip\"}"
SCAN=$(jq -r .scan_id "$W/body")
waitjob "$(jq -r .job_id "$W/body")"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
waitjob "$(jq -r .job_id "$W/body")"
for _ in $(seq 150); do
  [ "$(sql "SELECT count(*) FROM assets WHERE stored_path IS NOT NULL")" = 3 ] && break
  sleep 0.1
done
ops_idle
stop go
eq "go: 3 stored" "$(sql "SELECT count(*) FROM assets WHERE tier = 'working' AND stored_path IS NOT NULL")" 3
P1=$(sql "SELECT stored_path FROM assets WHERE id = 1")
P2=$(sql "SELECT stored_path FROM assets WHERE id = 2")
[ -f "$WK/$P1" ] && pass || fail "no file at $P1: $(ls -R "$WK")"

# ---- moved and new files (okphotosd stopped) ---------------------------------------------------------------
mkdir -p "$WK/Moved"
mv "$WK/$P1" "$WK/Moved/${P1##*/}"
[ ! -e "$WK/$P1.okp" ] || mv "$WK/$P1.okp" "$WK/Moved/${P1##*/}.okp" # a sidecar goes with its photo
cp "$W/new/new.jpg" "$WK/Trip/new.jpg"
BEFORE=$(roots)
start native "${NATIVE[@]}"
verify
eq "findings" "$(jq -c '.job.result.findings | [.misplaced, .unknown]' "$W/job")" "[1,1]"
PLAN=$(jq -r .job.result.plan_id "$W/job")
req POST /api/storage/apply "{\"plan_id\":\"$PLAN\",\"kinds\":[\"adopt\"]}"
eq "a plan adopting a new photo: refused" "$ST_/$(jq -r .error "$W/body")/$(jq -r .owner "$W/body")" 503/unavailable/okphotosd
eq "refused: no adopt operation" "$(sql "SELECT count(*) FROM ops WHERE kind = 'adopt'")" 0
eq "refused: no row" "$(sql "SELECT count(*) FROM assets")" 3
rm "$WK/Trip/new.jpg"
BEFORE=$(roots)
verify
eq "findings without the new file" "$(jq -c '.job.result.findings | [.misplaced, (.unknown // 0)]' "$W/job")" "[1,0]"
PLAN=$(jq -r .job.result.plan_id "$W/job")
req POST /api/storage/apply "{\"plan_id\":\"$PLAN\",\"kinds\":[\"adopt\"]}"
eq "adopt the misplaced photo" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
ops_idle
eq "re-pointed: same asset" "$(sql "SELECT id || '|' || tier || '|' || stored_path FROM assets WHERE id = 1")" "1|working|Moved/${P1##*/}"
eq "adopt op done" "$(sql "SELECT state FROM ops WHERE kind = 'adopt' AND asset_id = 1")" done
eq "no new row" "$(sql "SELECT count(*) FROM assets")" 3
eq "files untouched" "$(roots)" "$BEFORE"
# other bytes with the name and size of a photo whose file is gone: never re-pointed, never a new photo
cp "$WK/$P2" "$W/p2.orig" && { [ ! -e "$WK/$P2.okp" ] || mv "$WK/$P2.okp" "$W/p2.okp"; }
SZ=$(stat -c %s "$WK/$P2")
rm "$WK/$P2"
mkdir -p "$WK/Other" && head -c "$SZ" /dev/zero | tr '\0' 'z' >"$WK/Other/${P2##*/}"
verify
eq "misplaced other bytes" "$(jq -r .job.result.findings.misplaced "$W/job")" 1
PLAN=$(jq -r .job.result.plan_id "$W/job")
req POST /api/storage/apply "{\"plan_id\":\"$PLAN\",\"kinds\":[\"adopt\"]}"
eq "apply (other bytes)" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
ops_idle
eq "other bytes: op failed not_implemented" \
  "$(sql "SELECT state || ':' || json_extract(last_error, '\$.error') FROM ops WHERE kind = 'adopt' AND asset_id = 2")" "failed:not_implemented"
eq "other bytes: the photo stays where it was" "$(sql "SELECT stored_path FROM assets WHERE id = 2")" "$P2"
eq "other bytes: no new row" "$(sql "SELECT count(*) FROM assets")" 3
stop native
rm "$WK/Other/${P2##*/}"
cp "$W/p2.orig" "$WK/$P2" && { [ ! -e "$W/p2.okp" ] || mv "$W/p2.okp" "$WK/$P2.okp"; }
eq "integrity" "$(sql 'PRAGMA integrity_check')" ok

# ---- okphotosd reopens: its own verify agrees ----------------------------------------------------------------
start go "${GO[@]}"
req GET /api/status
eq "go: assets" "$(jq -r .library.assets "$W/body")" 3
req POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
eq "go verify" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
eq "go verify: nothing missing or misplaced" "$(jq -c '.job.result.findings | [(.missing // 0), (.misplaced // 0), (.unknown // 0)]' "$W/job")" "[0,0,0]"
stop go
start native "${NATIVE[@]}"
req GET /api/status
eq "native reopens" "$(jq -r .library.assets "$W/body")" 3
stop native

echo "adopt.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
