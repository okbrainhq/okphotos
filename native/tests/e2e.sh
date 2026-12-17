#!/bin/sh
# native/tests/e2e.sh - the native daemon end to end on the real binary (no stand-ins):
#
#   init -> tier roots -> import (scan + import job) -> list -> view (thumbnail, preview)
#   -> develop (open, render) -> verify -> restart -> list, view, develop, verify again
#
# plus the start-up order (a missing catalog is refused unless a restore journal explains it, a
# foreign catalog is refused, a locked root exits 3) and SIGTERM during a running import.
#
#   BIN=/abs/build/okphotos-native sh native/tests/e2e.sh     (from the repository root;
#                                                              `make native-check` does this)
#
# Every root is new ("$BIN" init) under one scratch directory made with mktemp in $TMPDIR
# (native-check: below build/), removed at the end (KEEP=1 keeps it). The originals are synthetic
# DNGs from native/tests/mkdng.c and a JPEG of the core's synthetic chart (build/okphotoctl).
# Only the daemon's own 127.0.0.1 port is used. Needs cc, curl, jq, sqlite3, sha256sum.
set -u
. "$(dirname "$0")/lib/compat.sh"

die() { echo "e2e.sh: $*" >&2; exit 2; }
[ -n "${BIN:-}" ] || die "set BIN to the native daemon binary"
[ -x "$BIN" ] || die "$BIN is not executable"
for c in cc curl jq sqlite3 sha256sum; do command -v $c >/dev/null || die "$c not found"; done
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-e2e.XXXXXX") || die "mktemp failed"
S=$(cd "$S" && pwd -P)
PID=
cleanup() {
  if [ -n "$PID" ]; then kill -KILL "$PID" 2>/dev/null; wait "$PID" 2>/dev/null; fi
  if [ -n "${KEEP:-}" ]; then echo "e2e.sh: kept $S" >&2; else chmod -R u+rwx "$S" 2>/dev/null; rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

CHECKS=0 FAILS=0
ok() { CHECKS=$((CHECKS + 1)); }
bad() { CHECKS=$((CHECKS + 1)); FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
check() { # check DESC COMMAND...
  _d=$1; shift
  if "$@"; then ok; else bad "$_d"; fi
}

start() { # start ROOT [BINARY]: runs the daemon, sets URL and PID
  : > "$S/url"
  "${2:-$BIN}" --root "$1" --port 0 > "$S/url" 2>> "$S/server.log" &
  PID=$!
  _i=0
  while [ ! -s "$S/url" ]; do
    _i=$((_i + 1)); [ $_i -gt 300 ] && die "the daemon printed no URL (see $S/server.log)"
    kill -0 "$PID" 2>/dev/null || die "the daemon exited: $(tail -5 "$S/server.log")"
    sleep 0.05
  done
  URL=$(head -1 "$S/url"); URL=${URL%/}
}
stop() { # stop: SIGTERM, wait; sets STOPPED to the exit status
  STOPPED=
  [ -n "$PID" ] || return 0
  kill -TERM "$PID" 2>/dev/null
  wait "$PID"; STOPPED=$?
  PID=
}

req() { # req METHOD PATH [curl args]: ST = status, body in $S/body, headers in $S/hdr
  _m=$1 _p=$2; shift 2
  ST=$(curl -s -o "$S/body" -D "$S/hdr" -w '%{http_code}' -X "$_m" -H 'X-OKPhotos: 1' "$@" "$URL$_p") || ST=000
}
get() { req GET "$@"; }
post() { req POST "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
put() { req PUT "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
j() { jq -r "$1" "$S/body"; }
is() { [ "$ST" = "$1" ] || { echo "  got HTTP $ST: $(head -c 300 "$S/body")" >&2; return 1; }; }
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }
ctype() { grep -i '^content-type:' "$S/hdr" | tr -d '\r' | sed 's/^[^:]*: *//'; }

wait_job() { # wait_job ID: polls GET /api/jobs/ID until it ends; JSTATE, result JSON in $S/result
  _i=0
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(j '.job.state // empty')
    case $JSTATE in done|failed|cancelled) break;; esac
    _i=$((_i + 1)); [ $_i -gt 2400 ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  jq -c '.job.result' "$S/body" > "$S/result"
  [ "$JSTATE" = done ] || echo "  job $1: $JSTATE $(head -c 400 "$S/body")" >&2
}
r() { jq -r "$1" "$S/result"; }

ROOT=$S/root
DB=$ROOT/state/catalog/okphotos.db
q() { sqlite3 -batch "$DB" "$1"; }
sha() { sha256sum "$1" | cut -c1-64; }

cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || die "cannot build mkdng"
dng() { # dng W H SEED OUT: a synthetic DNG whose embedded preview is its own rendering, as a camera's
  "$S/mkdng" "$1" "$2" "$3" "$S/raw.dng" &&
    "$CTL" export "$S/raw.dng" --out "$S/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$S/mkdng" "$1" "$2" "$3" "$4" "$S/prev.jpg" || die "dng $4"
}

# ---- start-up order -------------------------------------------------------------------------
"$BIN" init --root "$ROOT" >/dev/null 2>> "$S/server.log" || die "init failed"
mv "$DB" "$S/okphotos.db.aside"
"$BIN" --root "$ROOT" --port 0 > /dev/null 2> "$S/err.txt"; rc=$?
check "a missing catalog without a restore journal is refused (1)" [ $rc -eq 1 ]
check "  and says why" grep -q 'okphotos.db' "$S/err.txt"
mv "$S/okphotos.db.aside" "$DB"
"$BIN" init --root "$S/other" >/dev/null 2>> "$S/server.log" || die "init other failed"
cp "$S/other/state/catalog/okphotos.db" "$S/foreign.db"
cp "$DB" "$S/own.db"
cp "$S/foreign.db" "$DB"
"$BIN" --root "$ROOT" --port 0 > /dev/null 2> "$S/err.txt"; rc=$?
check "a foreign catalog (other library_id) is refused (1)" [ $rc -eq 1 ]
check "  and says so" grep -q 'foreign catalog' "$S/err.txt"
cp "$S/own.db" "$DB"

# ---- the tier roots -------------------------------------------------------------------------
mkdir -p "$ROOT/originals/working" "$ROOT/originals/picked"
start "$ROOT"
"$BIN" --root "$ROOT" --port 0 > /dev/null 2>&1; rc=$?
check "a second daemon on the root exits 3" [ $rc -eq 3 ]
put /api/storage/roots "{\"working\":\"$ROOT/originals/working\",\"picked\":\"$ROOT/originals/picked\",\"backup\":\"$ROOT/backup\",\"create_markers\":true}"
check "PUT /api/storage/roots" is 200
get /api/status
check "status: a library" eq "$(j '.library.library_id | length')" 32

# ---- import ---------------------------------------------------------------------------------
SRC=$ROOT/inbox/shoot
mkdir -p "$SRC"
dng 1200 800 1 "$SRC/L1000001.DNG"; dng 900 600 2 "$SRC/L1000002.DNG"; dng 640 480 3 "$SRC/L1000003.DNG"
"$CTL" export synthetic:800x600 --out "$SRC/DSCF0004.JPG" --quality 85 --metadata none >/dev/null || die "okphotoctl export"
for f in "$SRC"/*; do printf '%s %s\n' "$(basename "$f")" "$(sha "$f")"; done > "$S/sums"
post /api/import/scan "{\"source\":\"$SRC\",\"dest_folder\":\"Trip\"}"
check "scan accepted" is 202
SCAN=$(j .scan_id)
wait_job "$(j .job_id)"
check "scan job done" eq "$JSTATE" done
post /api/import "{\"scan_id\":\"$SCAN\"}"
check "import accepted" is 202
wait_job "$(j .job_id)"
check "import job done" eq "$JSTATE" done
check "4 assets in the catalog" eq "$(q "SELECT count(*) FROM assets")" 4

# Every original is in the working tier root, where storage and develop look for it.
placed() {
  while read -r n h; do
    _p=$(q "SELECT stored_path FROM assets WHERE name = '$n' AND tier = 'working'")
    [ "$_p" = "Trip/$n" ] || { echo "  $n: stored_path [$_p]" >&2; return 1; }
    [ -f "$ROOT/originals/working/$_p" ] && [ "$(sha "$ROOT/originals/working/$_p")" = "$h" ] ||
      { echo "  $n: not at originals/working/$_p" >&2; return 1; }
  done < "$S/sums"
}
check "imported originals are at originals/working/Trip/<name>, bytes intact" placed

# ---- list, view, develop, verify (used before and after the restart) -----------------------------
browse() { # browse LABEL
  get "/api/folders"
  check "$1: folders list" is 200
  check "$1: folder Trip" eq "$(j '[.. | objects | select(.name? == "Trip")] | length > 0')" true
  get "/api/assets?limit=100"
  check "$1: assets list" is 200
  check "$1: 4 assets listed" eq "$(j '.items | length')" 4
  jq -r '.items[] | "\(.id) \(.sha) \(.edit_rev // 0) \(.name)"' "$S/body" > "$S/items"
  while read -r id sh rev name; do
    get "/api/assets/$id"
    check "$1: asset $name" is 200
    get "/img/thumb/$sh/$rev"
    check "$1: thumbnail of $name" is 200
    check "$1: thumbnail of $name is a JPEG" eq "$(ctype)" image/jpeg
    check "$1: thumbnail of $name has bytes" [ "$(wc -c < "$S/body")" -gt 500 ]
    get "/img/preview/$sh/$rev"
    check "$1: preview of $name" is 200
  done < "$S/items"
  A1=$(q "SELECT id FROM assets WHERE name = 'L1000001.DNG'")
  post /api/develop/open "{\"id\":$A1}"
  check "$1: develop open" is 200
  SID=$(j .session)
  _i=0
  while [ "$(j .base.state)" != ready ] && [ $_i -lt 400 ]; do
    sleep 0.05; _i=$((_i + 1)); post /api/develop/open "{\"id\":$A1}"
  done
  check "$1: develop base ready from the original" eq "$(j .base.state)" ready
  check "$1: develop size is the original's" eq "$(jq -c .full "$S/body")" '{"width":1200,"height":800}'
  post /api/develop/render "{\"session\":\"$SID\",\"seq\":1,\"view\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"out_w\":300,\"out_h\":200}}"
  check "$1: develop render" is 200
  check "$1: render bytes" [ "$(wc -c < "$S/body")" -gt 1000 ]
  post /api/develop/close "{\"session\":\"$SID\"}"
  post /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
  check "$1: verify accepted" is 202
  wait_job "$(j .job_id)"
  check "$1: verify done" eq "$JSTATE" done
  check "$1: verify complete" eq "$(r .complete)" true
  check "$1: verify checked the 4 originals" [ "$(r .checked)" -ge 4 ]
  check "$1: no finding in the result (nothing missing, unknown or mismatched)" eq "$(r '[.findings[]] | add // 0')" 0
  check "$1: no finding recorded" eq "$(q "SELECT count(*) FROM verify_findings")" 0
}
browse "first run"

# ---- restart ----------------------------------------------------------------------------------
stop
check "SIGTERM: exit 0" eq "$STOPPED" 0
start "$ROOT"
browse "after restart"
check "catalog integrity" eq "$(q 'PRAGMA integrity_check')" ok

# ---- SIGTERM while an import runs: the restart resumes it, nothing is lost or doubled ---------
SRC2=$ROOT/inbox/more
mkdir -p "$SRC2"
n=1
while [ $n -le 6 ]; do dng 2400 1600 $((n + 10)) "$SRC2/M00$n.DNG"; n=$((n + 1)); done
post /api/import/scan "{\"source\":\"$SRC2\",\"dest_folder\":\"More\"}"
SCAN=$(j .scan_id)
wait_job "$(j .job_id)"
post /api/import "{\"scan_id\":\"$SCAN\"}"
check "second import accepted" is 202
JOB=$(j .job_id)
sleep 0.2
stop
check "SIGTERM during an import: exit 0" eq "$STOPPED" 0
start "$ROOT"
i=0
while [ "$(q "SELECT count(*) FROM imports WHERE state = 'running'")" != 0 ] && [ $i -lt 600 ]; do sleep 0.05; i=$((i + 1)); done
check "the interrupted import finished after the restart" eq "$(q "SELECT count(*) FROM imports WHERE state = 'running'")" 0
check "10 assets, none doubled" eq "$(q "SELECT count(*) FROM assets")" 10
check "no part file left" eq "$(find "$ROOT/temp" "$ROOT/originals" -name '*.part' | wc -l | tr -d ' ')" 0
post /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
wait_job "$(j .job_id)"
check "verify after the resumed import: done" eq "$JSTATE" done
check "verify after the resumed import: no finding" eq "$(r '[.findings[]] | add // 0')" 0
check "verify after the resumed import: no finding recorded" eq "$(q "SELECT count(*) FROM verify_findings")" 0
check "the resumed import is done" eq "$(q "SELECT group_concat(state) FROM imports ORDER BY seq")" "done,done"
stop
check "final SIGTERM: exit 0" eq "$STOPPED" 0
: "$JOB"

echo "e2e.sh: $CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ]
