#!/bin/bash
# native/compat/state/restore.sh - OPT-IN compatibility harness: POST /api/backup/restore of a
# Go library by the native daemon (okphotos-native --state; native/EXISTING.md "Restore",
# native/bk_restore_go.h), with okphotosd's own journal and staging, reopened by the real Go
# daemon and by the native daemon. Not part of `make native-check` (which never runs Go); from
# the repository root:
#
#   BIN=$PWD/build/okphotos-native HOOKS_BIN=$PWD/build/native/okphotos-native-hooks \
#     [OKPHOTOSD=$PWD/build/okphotosd] [OKPHOTOSD_OLD=/path/to/an/older/okphotosd | skip] \
#     sh native/compat/state/restore.sh
#
# Without OKPHOTOSD, build/okphotosd is used, built first with `make daemon` (GOPROXY=off
# GOTOOLCHAIN=local) when it is missing. HOOKS_BIN (APP_TEST_HOOKS: BK_CRASH_AT=N ends the
# process like a power cut) is needed for the crash cases. OKPHOTOSD_OLD is an okphotosd from
# before the newest catalog migration; without it the script builds one, offline, from this
# repository's own history (`git archive` of the parent of the commit that added the newest
# internal/catalog/migrations/*.sql, `make daemon` there) and keeps it under
# build/compat-state/okphotosd-old-<commit>/ for the next run. OKPHOTOSD_OLD=skip leaves the
# older-snapshot case out (it says so).
#
# Everything is synthetic and private: a fresh tree under build/compat-state/ (mode 700; KEEP=1
# keeps it), disposable HOME and TMPDIR inside it, small JPEGs made with Python/Pillow, daemons
# on 127.0.0.1 port 0 with an empty environment. Two libraries made by okphotosd: A (3 photos,
# snapshot S1, then 2 more photos and a new rating) and B (its own backup root). Checks:
#   - wrong library: B's backup root, A's working root, a missing and an unmarked folder named
#     as `root` (root_foreign, root_foreign, fs_not_found, marker_missing); B's snapshot copied
#     into A's backup root: the job fails snapshot_invalid, nothing staged, writes still served;
#   - the live restore: the job ends `done` with okphotosd's result (verify_job_id: the
#     reconcile verify), the SAME process (pid, endpoint) serves S1's catalog, the previous one
#     is kept as replaced-*, backups row, reconcile flag, config.json byte for byte
#     (keep_settings), last_restore, nothing pending; edits, settings and a backup made by that
#     process afterwards are in the restored catalog; okphotosd and the native daemon both
#     reopen it and see them;
#   - inside the install (hooks binary, hold point): okphotosd's journal (exact members, paths,
#     the native member), the staged copy at okphotosd's staging path in WAL mode, catalog
#     requests 503 while the job and its record stay served;
#   - keep_settings false: S1's settings back in config.json, in the catalog copy and in the
#     running daemon;
#   - power loss (hooks binary) while staging (before/after the journal) and while installing
#     (after the hard link, after the install, after the catalog rows, after config.json), each
#     restarted by native or by okphotosd (whose Recover undoes or completes it); a staged copy
#     tampered with before the swap is refused and the same process serves on; a malformed
#     journal stops the native start with nothing touched;
#   - a new install (a fresh --state with no catalog): the backup root is listed by path and
#     restored from, the library exists without a restart, okphotosd reopens it; a crash after
#     the journal leaves no library (undone at the next start, as okphotosd's Recover);
#   - a snapshot an OLDER okphotosd wrote (one catalog migration less), of a library the current
#     okphotosd has migrated and worked on since: the native daemon restores it live - the staged
#     copy migrated after its checks, the job `done`, the same pid and endpoint, no restart - and
#     the current okphotosd reopens the result with no conversion.
# Needs curl, jq, sqlite3, sha256sum, cmp, python3 with PIL.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
HOOKS=${HOOKS_BIN:-$PWD/build/native/okphotos-native-hooks}
case "$HOOKS" in /*) ;; *) HOOKS=$PWD/$HOOKS ;; esac
[ -x "$HOOKS" ] || { echo "restore.sh: $HOOKS (HOOKS_BIN) is not executable" >&2; exit 1; }
[ -d internal/catalog/migrations ] || { echo "restore.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum cmp python3; do
  command -v "$t" >/dev/null || { echo "restore.sh: $t not found" >&2; exit 1; }
done
python3 -I -c 'import PIL' 2>/dev/null || { echo "restore.sh: python3 PIL (Pillow) not found" >&2; exit 1; }
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "restore.sh: $GOD is not executable" >&2; exit 1; }
  echo "restore.sh: building build/okphotosd (offline)"
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly make daemon >/dev/null || exit 1
fi

mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/restore.XXXXXX") || exit 1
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
has() { if grep -q -- "$2" "$3"; then pass; else fail "$1: no [$2] in $3: $(tail -5 "$3")"; fi; }

ST="$W/state" CA="$W/cache" WK="$W/working" PK="$W/picked" BK="$W/backup" DB="$W/state/catalog/okphotos.db"
ST2="$W/state2" CA2="$W/cache2"
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK" "$W/src" "$W/src2" "$W/src3" "$W/b-working" "$W/b-picked" "$W/b-backup" "$W/empty"
python3 -I - "$W" <<'EOF'
import sys
from PIL import Image
w = sys.argv[1]
for d, n, base in (("src", 3, 64), ("src2", 2, 80), ("src3", 1, 96)):
    for i in range(n):
        Image.new("RGB", (base + i, 48), (40 * i, 120, 200 - 30 * i)).save(f"{w}/{d}/{d}-img{i}.jpg", quality=90)
EOF
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)
NATIVE=("$BIN" --state "$ST" --cache "$CA")
NHOOKS=("$HOOKS" --state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")

URL=
start() { # start KIND [ENV=V...] ARGS...: KIND go|native; sets URL, SERVER
  local kind=$1
  shift
  "${ENVV[@]}" "$@" --port 0 >"$W/d.out" 2>"$W/d.err" </dev/null &
  SERVER=$!
  URL=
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
stop() {
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "$1: stop exit status" "$?" 0
  SERVER=
}
once() { # once WANT LABEL [ENV=V...] ARGS...: a start that must exit with WANT before listening
  local want=$1 label=$2
  shift 2
  timeout 30 "${ENVV[@]}" "$@" --port 0 >"$W/o.out" 2>"$W/o.err" </dev/null
  eq "$label: exit status" "$?" "$want"
}
req() { # METHOD PATH [BODY]: sets ST_, $W/body
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
jobstate() { # ID: wait until the job ends; prints its state ($W/job: the job)
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    cp "$W/body" "$W/job"
    case "$(jq -r .job.state "$W/body")" in done | failed | cancelled) jq -r .job.state "$W/body"; return 0 ;; esac
    sleep 0.1
  done
  echo timeout
}
waitjob() { local s; s=$(jobstate "$1"); [ "$s" = done ] || fail "job $1: $s: $(cat "$W/job")"; }
# restoredjob ID: the restore job ends `done` with okphotosd's restoreResult ($W/job: the job).
restoredjob() {
  local s
  s=$(jobstate "$1")
  eq "restore: the job is a success" "$s/$(jq -r .job.kind "$W/job")/$(jq -r '.job.error // "none"' "$W/job")" done/restore/none
  eq "restore: result members" "$(jq -c '.job.result | keys' "$W/job")" '["assets","library_id","snapshot","verify_job_id"]'
}
# failedjob ID CODE: the job ends failed with CODE.
failedjob() {
  local s
  s=$(jobstate "$1")
  eq "restore: the job failed $2" "$s/$(jq -r .job.error.error "$W/job")/$(jq -c .job.result "$W/job")" "failed/$2/null"
}
# hold_wait N: the hooks daemon reached hold point N.
hold_wait() {
  for _ in $(seq 300); do grep -q "test hold point $1" "$W/d.err" && return 0; sleep 0.1; done
  fail "hold point $1 not reached: $(tail -3 "$W/d.err")"
  return 1
}
# idle: no job is queued or running (the reconcile verify of the last restore has ended).
idle() {
  for _ in $(seq 300); do
    req GET "/api/jobs?state=queued,running"
    [ "$(jq '.jobs | length' "$W/body" 2>/dev/null)" = 0 ] && return 0
    sleep 0.1
  done
  fail "jobs still running: $(cat "$W/body")"
}
has_text() { case "$3" in *"$2"*) pass ;; *) fail "$1: [$3] lacks [$2]" ;; esac; }
sql() { sqlite3 -bail "$DB" "$@"; }
import_src() { # DIR: scan + import, wait until stored in working
  req POST /api/import/scan "{\"source\":\"$1\",\"dest_folder\":\"Trip\"}"
  eq "go: scan $1" "$ST_" 202
  local scan
  scan=$(jq -r .scan_id "$W/body")
  waitjob "$(jq -r .job_id "$W/body")"
  req POST /api/import "{\"scan_id\":\"$scan\"}"
  eq "go: import $1" "$ST_" 202
  waitjob "$(jq -r .job_id "$W/body")"
}
stored() { # N: wait until N assets are stored on the working root (daemon running)
  for _ in $(seq 150); do
    [ "$(sql "SELECT count(*) FROM assets WHERE tier = 'working' AND stored_path IS NOT NULL")" = "$1" ] && return 0
    sleep 0.1
  done
  fail "not $1 stored assets: $(sql "SELECT count(*) FROM assets WHERE stored_path IS NOT NULL")"
}
state_of() { # the catalog content a restore is about: asset count and asset 1's rating
  echo "$(sql "SELECT count(*) FROM assets")/$(sql "SELECT rating FROM assets WHERE id = 1")"
}
journal() { echo "$ST/snapshots/restore.json"; }
staged_files() { (cd "$ST/snapshots" 2>/dev/null && ls -1 | grep '^restore-' || true) | tr '\n' ' '; }

# ---- library B (okphotosd): its own backup root with one snapshot ------------------------------------
start go "$GOD" --state "$ST2" --cache "$CA2"
req PUT /api/storage/roots "{\"working\":\"$W/b-working\",\"picked\":\"$W/b-picked\",\"backup\":\"$W/b-backup\",\"create_markers\":true}"
eq "go B: roots" "$ST_" 200
LIBB=$(jq -r .library_id "$W/body")
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
DB="$ST2/catalog/okphotos.db"
import_src "$W/src3"
stored 1
req POST /api/backup/run '{}'
waitjob "$(jq -r .job_id "$W/body")"
stop "go B"
SB=$(cd "$W/b-backup/catalog" && ls okphotos-*.db.gz | tail -1)
DB="$W/state/catalog/okphotos.db"

# ---- library A (okphotosd): 3 photos and a rating, snapshot S1; then 2 more photos and rating 5 --------
start go "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go A: roots" "$ST_" 200
LIB=$(jq -r .library_id "$W/body")
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
import_src "$W/src"
stored 3
req POST /api/assets/marks '{"ids":[1],"rating":2}'
eq "go A: rating 2" "$ST_" 200
req POST /api/backup/run '{}'
waitjob "$(jq -r .job_id "$W/body")"
S1=$(jq -r .job.result.snapshot.name "$W/job")
case "$S1" in okphotos-*.db.gz) pass ;; *) fail "no snapshot name: $(cat "$W/job")" ;; esac
sleep 1.1 # the next snapshot name (a second later) is not S1's
import_src "$W/src2"
stored 5
req POST /api/assets/marks '{"ids":[1],"rating":5}'
eq "go A: rating 5" "$ST_" 200
stop "go A"
[ "$LIB" != "$LIBB" ] && pass || fail "two libraries with one id"
eq "A before" "$(state_of)" 5/5
CFG0=$(sha256sum <"$ST/config.json")

# ---- wrong library and bad roots: refused before anything is staged ---------------------------------------
start native "${NATIVE[@]}"
grep -q "listening\|http" "$W/d.out" && pass
req POST /api/backup/restore "{\"root\":\"$W/b-backup\",\"replace\":true}"
eq "B's backup root" "$ST_/$(jq -r .error "$W/body")" 409/root_foreign
req POST /api/backup/restore "{\"root\":\"$WK\",\"replace\":true}"
eq "A's working root" "$ST_/$(jq -r .error "$W/body")" 409/root_foreign
req POST /api/backup/restore "{\"root\":\"$W/missing\",\"replace\":true}"
eq "a missing folder" "$ST_/$(jq -r .error "$W/body")" 404/fs_not_found
req POST /api/backup/restore "{\"root\":\"$W/empty\",\"replace\":true}"
eq "an unmarked folder" "$ST_/$(jq -r .error "$W/body")" 409/marker_missing
req POST /api/backup/restore '{"snapshot":"okphotos-x.db.gz","replace":true}'
eq "not a snapshot name" "$ST_/$(jq -r .error "$W/body")" 404/snapshot_not_found
req POST /api/backup/restore "{\"snapshot\":\"$S1\"}"
eq "no replace" "$ST_/$(jq -r .error "$W/body")" 409/library_exists
req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true,\"extra\":1}"
eq "unknown member" "$ST_" 400
FOREIGN=okphotos-20991231T235959Z.db.gz
cp "$W/b-backup/catalog/$SB" "$BK/catalog/$FOREIGN"
req POST /api/backup/restore "{\"snapshot\":\"$FOREIGN\",\"replace\":true}"
eq "B's snapshot in A's root: accepted" "$ST_" 202
eq "B's snapshot: job" "$(jobstate "$(jq -r .job_id "$W/body")")" failed
eq "B's snapshot: snapshot_invalid" "$(jq -r .job.error.error "$W/job")" snapshot_invalid
jq -r .job.error.message "$W/job" | grep -q "library_id $LIBB differs" && pass || fail "B's snapshot: $(jq -c .job.error "$W/job")"
[ -e "$(journal)" ] && fail "a journal after a refused restore" || pass
eq "nothing staged" "$(staged_files)" ""
req POST /api/assets/marks '{"ids":[2],"rating":1}'
eq "writes still served" "$ST_" 200
rm -f "$BK/catalog/$FOREIGN"

# ---- the live restore: same process, same endpoint ---------------------------------------------------------
PID0=$SERVER URL0=$URL
req GET /api/status
eq "before: the daemon serves the current catalog" "$(jq -r .library.assets "$W/body")" 5
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\",\"replace\":true}"
eq "restore S1: accepted" "$ST_" 202
RJOB=$(jq -r .job_id "$W/body")
restoredjob "$RJOB"
eq "result" "$(jq -c '.job.result | [.snapshot.name, .snapshot.state, .snapshot.assets, .library_id, .assets]' "$W/job")" \
  "[\"$S1\",\"ok\",3,\"$LIB\",3]"
eq "result: the snapshot file's hash" "$(jq -r .job.result.snapshot.sha256 "$W/job")" "$(sha256sum "$BK/catalog/$S1" | cut -c1-64)"
VJ=$(jq -r .job.result.verify_job_id "$W/job")
case "$VJ" in j_*) pass ;; *) fail "no reconcile verify job in the result: $(jq -c .job.result "$W/job")" ;; esac
kill -0 "$PID0" 2>/dev/null && [ "$SERVER" = "$PID0" ] && [ "$URL" = "$URL0" ] && pass || fail "the daemon did not stay (pid $PID0)"
has "native: installed" "the restore of $S1 was installed" "$W/d.err"
has "native: reconcile verify" "reconcile after a restore: quick verify of both tier roots started" "$W/d.err"
has "native: no restart" "the new catalog is served (same process, same endpoint)" "$W/d.err"
J=$(journal)
eq "installed: journal gone" "$( [ -e "$J" ] && echo yes || echo no)" no
eq "installed: staging gone" "$(staged_files)" ""
req GET /api/status
eq "same process: restored assets" "$(jq -r '[.library.assets, .library.library_id] | join(" ")' "$W/body")" "3 $LIB"
req GET "/api/assets?limit=10"
eq "same process: rating of 1 is S1's" "$(jq -r '.items[] | select(.id == 1) | .rating' "$W/body")" 2
req GET /api/backup
eq "last_restore, nothing pending" "$(jq -c '[.last_restore.state, .last_restore.snapshot, .restore_pending, .reconcile_needed.snapshot]' "$W/body")" \
  "[\"installed\",\"$S1\",null,\"$S1\"]"
req GET "/api/jobs/$RJOB"
eq "the restore job's record survived the swap" "$(jq -r '[.job.id, .job.state] | join(" ")' "$W/body")" "$RJOB done"
[ "$(jobstate "$VJ")" = done ] && pass || fail "reconcile verify: $(cat "$W/job")"
REPL=$(ls "$ST/catalog" | grep '^okphotos.db.replaced-' | head -1)
eq "previous catalog kept" "$(sqlite3 "$ST/catalog/$REPL" 'SELECT count(*) FROM assets')" 5
eq "previous catalog stands alone" "$(ls "$ST/catalog" | grep -c 'replaced-.*-\(wal\|shm\)$')" 0
eq "installed: S1's catalog" "$(state_of)" 3/2
eq "backups row" "$(sql "SELECT state || ':' || asset_count FROM backups WHERE name = '$S1'")" ok:3
eq "no local rows" "$(sql "SELECT count(*) FROM backups WHERE state = 'local'")" 0
eq "reconcile flag (Go's)" "$(sql "SELECT json_extract(value, '\$.snapshot') FROM settings WHERE key = 'restore.reconcile_needed'")" "$S1"
eq "config.json unchanged (keep_settings)" "$(sha256sum <"$ST/config.json")" "$CFG0"
eq "catalog copies of config.json" "$(sql "SELECT value FROM settings WHERE key = 'root.backup'")" "$BK"

# Edits by the same process after the restore: in the restored catalog, and seen by okphotosd.
req POST /api/assets/marks '{"ids":[3],"rating":1}'
eq "same process: an edit after the restore" "$ST_" 200
eq "... is in the restored catalog" "$(sql "SELECT rating FROM assets WHERE id = 3")" 1
req GET "/api/assets?limit=10"
eq "same process: the photos imported after S1 are gone" "$(jq -r '[.items[].id] | sort | join(",")' "$W/body")" "1,2,3"
SET0=$(jq -cS .settings "$ST/config.json")
req PUT /api/settings '{"transfers_per_root":3}'
eq "same process: settings after the restore" "$ST_" 200
eq "... in config.json and its catalog copy" "$(jq -r .settings.transfers_per_root "$ST/config.json")/$(sql "SELECT json_extract(value, '\$.transfers_per_root') FROM settings WHERE key = 'config'")" 3/3
req PUT /api/settings '{"transfers_per_root":2}'
eq "settings back" "$(jq -cS .settings "$ST/config.json")" "$SET0"
cp "$BK/catalog/$S1" "$W/S1.keep" # (retention keeps one snapshot a day: S1 is put back below)
sleep 1.1
req POST /api/backup/run '{}'
eq "same process: a backup after the restore" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
S2=$(jq -r .job.result.snapshot.name "$W/job")
eq "... recorded in the restored catalog" "$(sql "SELECT state FROM backups WHERE name = '$S2'")" ok
[ -e "$BK/catalog/$S1" ] || cp "$W/S1.keep" "$BK/catalog/$S1"
stop "native after the live restore"
eq "integrity" "$(sql 'PRAGMA integrity_check')" ok
eq "the previous catalog was not written after it was replaced" "$(sqlite3 "$ST/catalog/$REPL" "SELECT count(*) || '/' || (SELECT rating FROM assets WHERE id = 1) FROM assets")" 5/5

# ---- both daemons reopen the restored library ------------------------------------------------------------------
start go "${GO[@]}"
req GET /api/status
eq "go reopens: assets" "$(jq -r .library.assets "$W/body")" 3
eq "go reopens: library" "$(jq -r .library.library_id "$W/body")" "$LIB"
req GET "/api/assets?limit=10"
eq "go reopens: rating of 1" "$(jq -r '.items[] | select(.id == 1) | .rating' "$W/body")" 2
eq "go reopens: the edit the native process made after the restore" "$(jq -r '.items[] | select(.id == 3) | .rating' "$W/body")" 1
req GET /api/backup
eq "go reopens: the backup made after the restore" "$(jq -r '.last.name' "$W/body")" "$S2"
req POST /api/assets/marks '{"ids":[1],"rating":5}'
eq "go: rating 5 again" "$ST_" 200
stop "go reopen"
start native "${NATIVE[@]}"
req GET /api/status
eq "native reopens: assets" "$(jq -r .library.assets "$W/body")" 3
stop "native reopen"
eq "before the next cases" "$(state_of)" 3/5

# restore_live [EXTRA JSON MEMBERS]: restore S1 with the running daemon and wait for its success
# (a restore waits for no job: 409 job_running while the reconcile verify of the last one runs).
post_restore() {
  for _ in $(seq 300); do
    req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true${1:-}}"
    [ "$ST_/$(jq -r .error "$W/body" 2>/dev/null)" = 409/job_running ] || break
    sleep 0.1
  done
  eq "restore: accepted" "$ST_" 202
}
restore_live() { post_restore "${1:-}"; restoredjob "$(jq -r .job_id "$W/body")"; }

# ---- inside the install: okphotosd's journal and staging path (hooks binary, hold point 32) ------------------
: >"$W/hold"
start native BK_HOLD_AT=32 BK_HOLD_FILE="$W/hold" "${NHOOKS[@]}"
PIDH=$SERVER
post_restore
RJOB=$(jq -r .job_id "$W/body")
hold_wait 32
eq "journal members" "$(jq -c 'keys_unsorted' "$J")" '["staged","catalog","replaced","snapshot","library_id","keep_settings","native"]'
eq "journal snapshot members" "$(jq -c '.snapshot | keys_unsorted' "$J")" '["Name","At","Path","SHA256","Size","Schema","Assets","State"]'
REAL_ST=$(cd "$ST" && pwd -P)
eq "journal paths" "$(jq -r '[.staged, .catalog, (.replaced | sub("-[0-9]{8}T[0-9]{6}Z$"; "-STAMP"))] | join(" ")' "$J")" \
  "$REAL_ST/snapshots/restore-${S1%.gz} $REAL_ST/catalog/okphotos.db $REAL_ST/catalog/okphotos.db.replaced-STAMP"
eq "journal row" "$(jq -c '[.snapshot.Name, .snapshot.State, .snapshot.Assets, .library_id, .keep_settings, .native.format]' "$J")" \
  "[\"$S1\",\"ok\",3,\"$LIB\",true,\"okphotos-native-staged-restore\"]"
eq "journal row sha = the snapshot file's" "$(jq -r .snapshot.SHA256 "$J")" "$(sha256sum "$BK/catalog/$S1" | cut -c1-64)"
SG=$(jq -r .staged "$J")
eq "staged sha" "$(sha256sum "$SG" | cut -c1-64)" "$(jq -r .native.staged_sha256 "$J")"
eq "staged in WAL mode" "$(od -An -tu1 -j18 -N2 "$SG" | tr -s ' ')" " 2 2"
eq "journal mode" "$(stat -c %a "$J")" 600
eq "staged copy alone (no -wal/-shm)" "$(ls "$ST/snapshots" | grep -c -- '-wal$\|-shm$')" 0
req POST /api/assets/marks '{"ids":[1],"rating":3}'
eq "writes refused while the catalog is replaced" "$ST_/$(jq -r .error "$W/body")" 503/unavailable
has_text "... and say so" "restore in progress" "$(jq -r .message "$W/body")"
req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true}"
eq "a second restore (a write: refused)" "$ST_/$(jq -r .error "$W/body")" 503/unavailable
req GET /api/status
eq "catalog reads wait outside" "$ST_/$(jq -r .error "$W/body")" 503/unavailable
req GET "/api/assets?limit=10"
eq "asset list waits outside" "$ST_/$(jq -r .error "$W/body")" 503/unavailable
req GET "/api/jobs/$RJOB"
eq "the restore job is served meanwhile" "$ST_/$(jq -r .job.state "$W/body")" 200/running
eq "nothing swapped yet" "$(state_of)" 3/5
rm -f "$W/hold"
restoredjob "$RJOB"
kill -0 "$PIDH" 2>/dev/null && pass || fail "the hooks daemon did not stay"
req GET /api/status
eq "after the hold: restored assets, same process" "$(jq -r .library.assets "$W/body")" 3
req POST /api/assets/marks '{"ids":[2],"rating":1}'
eq "after the hold: writes served" "$ST_" 200
stop "native after the held restore"
eq "held restore: S1" "$(state_of)" 3/2

# ---- keep_settings false: S1's settings come back --------------------------------------------------------------
start native "${NATIVE[@]}"
req PUT /api/settings '{"verify":"size","backup":{"retention":{"daily":9}}}'
eq "settings changed" "$ST_" 200
[ "$(jq -cS .settings "$ST/config.json")" != "$SET0" ] && pass || fail "settings did not change"
restore_live ',"keep_settings":false'
eq "S1's settings in config.json" "$(jq -cS .settings "$ST/config.json")" "$SET0"
eq "S1's settings in the catalog" "$(sql "SELECT value FROM settings WHERE key = 'config'" | jq -cS .)" "$SET0"
req GET /api/settings
eq "S1's settings served by the same process" "$(jq -cS . "$W/body")" "$SET0"
stop "native (keep_settings false)"

# ---- power loss --------------------------------------------------------------------------------------------------
mark() { start native "${NATIVE[@]}"; idle; req POST /api/assets/marks '{"ids":[1],"rating":5}'; stop "native rating 5"; }
crash_at() { # N: the hooks binary dies at crash point N inside the restore job
  start native BK_CRASH_AT="$1" "${NHOOKS[@]}"
  for _ in $(seq 300); do
    req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true}"
    [ "$ST_/$(jq -r .error "$W/body" 2>/dev/null)" = 409/job_running ] || break
    sleep 0.1
  done
  wait "$SERVER"
  eq "crash $1: exit status" "$?" 77
  SERVER=
}
# 40: checked and staged, the library quiet, no journal yet. Restart: leftovers cleaned.
mark
crash_at 40
eq "crash 40: no journal" "$( [ -e "$J" ] && echo yes || echo no)" no
start native "${NATIVE[@]}"
req POST /api/assets/marks '{"ids":[2],"rating":2}'
eq "crash 40: writes served after the restart" "$ST_" 200
stop "native after crash 40"
eq "crash 40: staging cleaned" "$(staged_files)" ""
eq "crash 40: catalog unchanged" "$(state_of)" 3/5
# 41: the journal written, nothing swapped. okphotosd's Recover undoes it; a native restart
# installs it.
crash_at 41
[ -e "$J" ] && pass || fail "crash 41: no journal"
start go "${GO[@]}"
has "crash 41, go: undone" "was undone" "$W/d.err"
stop "go after crash 41"
[ -e "$J" ] && fail "crash 41, go: the journal is left" || pass
eq "crash 41, go: staged copy removed" "$(staged_files)" ""
eq "crash 41, go: catalog unchanged" "$(state_of)" 3/5
crash_at 41
start native "${NATIVE[@]}"
has "crash 41: installed" "the restore of $S1 was installed" "$W/d.err"
req GET /api/backup
eq "crash 41: last_restore" "$(jq -r .last_restore.state "$W/body")" installed
stop "native after crash 41"
eq "crash 41: S1" "$(state_of)" 3/2
crash_install() { # N: the hooks binary dies at install crash point N, inside the live install
  mark
  crash_at "$1"
  [ -e "$J" ] && pass || fail "crash $1: the journal is gone"
}
# 42: the previous catalog kept by a hard link, the staged copy not renamed over it yet.
crash_install 42
eq "crash 42: catalog linked as replaced" "$(stat -c %h "$DB")" 2
start go "${GO[@]}"
has "crash 42, go: undone" "was undone" "$W/d.err"
stop "go after crash 42"
eq "crash 42, go: previous catalog back" "$(state_of)" 3/5
start native "${NATIVE[@]}"
has "crash 42, go: the stray link removed by native" "a second name of the catalog itself" "$W/d.err"
stop "native after go undid crash 42"
eq "crash 42: one name for the catalog" "$(stat -c %h "$DB")" 1
crash_install 42
start native "${NATIVE[@]}"
has "crash 42, native: installed" "the restore of $S1 was installed" "$W/d.err"
stop "native after crash 42"
eq "crash 42, native: S1" "$(state_of)" 3/2
# 43: the staged copy renamed into place, rows not written: okphotosd completes it.
crash_install 43
start go "${GO[@]}"
has "crash 43, go: completed" "was completed" "$W/d.err"
stop "go after crash 43"
eq "crash 43, go: S1" "$(state_of)" 3/2
eq "crash 43, go: reconcile flag" "$(sql "SELECT json_extract(value, '\$.snapshot') FROM settings WHERE key = 'restore.reconcile_needed'")" "$S1"
start native "${NATIVE[@]}"
stop "native reopens after go completed"
# 44 (rows written, config.json not) and 45 (config.json written, journal not): native completes.
for n in 44 45; do
  crash_install $n
  start native "${NATIVE[@]}"
  has "crash $n, native: installed" "the restore of $S1 was installed" "$W/d.err"
  stop "native after crash $n"
  eq "crash $n: S1" "$(state_of)" 3/2
  eq "crash $n: config.json" "$(jq -cS .settings "$ST/config.json")" "$SET0"
done

# ---- a staged copy tampered with before the swap is never installed --------------------------------------------
mark
: >"$W/hold"
start native BK_HOLD_AT=32 BK_HOLD_FILE="$W/hold" "${NHOOKS[@]}"
PIDH=$SERVER
post_restore
RJOB=$(jq -r .job_id "$W/body")
hold_wait 32
SG=$(jq -r .staged "$J")
sqlite3 "$SG" "UPDATE assets SET rating = 0 WHERE id = 1" && pass || fail "tamper"
rm -f "$W/hold"
failedjob "$RJOB" snapshot_invalid
has "tampered: rejected" "was NOT installed" "$W/d.err"
kill -0 "$PIDH" 2>/dev/null && pass || fail "tampered: the daemon did not stay"
req GET /api/backup
eq "tampered: last_restore" "$(jq -c '[.last_restore.state, .restore_pending]' "$W/body")" '["rejected",null]'
req GET /api/status
eq "tampered: the same process serves the unchanged catalog" "$(jq -r .library.assets "$W/body")" 3
req POST /api/assets/marks '{"ids":[2],"rating":4}'
eq "tampered: writes served again" "$ST_" 200
stop "native after the tampered copy"
eq "tampered: catalog unchanged" "$(state_of)" 3/5
eq "tampered: staging gone" "$(staged_files)" ""
[ -e "$J" ] && fail "tampered: the journal is left" || pass

# ---- a journal that is not exactly okphotosd's shape: the native start refuses, nothing touched ---------------
printf '{"Staged":"%s/snapshots/restore-x.db","catalog":"%s","replaced":"","snapshot":{},"library_id":"%s"}\n' \
  "$ST" "$DB" "$LIB" >"$J"
SUM=$(sha256sum "$J" "$DB")
once 1 "malformed journal" "${NATIVE[@]}"
grep -q "start okphotosd to complete or undo" "$W/o.err" && pass || fail "malformed journal: $(cat "$W/o.err")"
eq "malformed journal: untouched" "$(sha256sum "$J" "$DB")" "$SUM"
rm -f "$J"
start native "${NATIVE[@]}"
stop "native after the journal is gone"

# ---- a new install: restore into a fresh --state (no catalog) ------------------------------------------------
ST3="$W/state3" CA3="$W/cache3" DB3="$W/state3/catalog/okphotos.db" J3="$W/state3/snapshots/restore.json"
N3=("$BIN" --state "$ST3" --cache "$CA3")
H3=("$HOOKS" --state "$ST3" --cache "$CA3")
start native "${N3[@]}"
PID3=$SERVER
req GET /api/status
eq "new install: no library" "$(jq -c .library "$W/body")" null
req GET /api/backup/snapshots
eq "new install: listing needs a root" "$ST_/$(jq -r .error "$W/body")" 409/no_library
req GET "/api/backup/snapshots?root=$W/missing"
eq "new install: listing a missing folder" "$ST_/$(jq -r .error "$W/body")" 404/fs_not_found
req GET "/api/backup/snapshots?root=$W/empty"
eq "new install: listing an unmarked folder" "$ST_/$(jq -r .error "$W/body")" 409/marker_missing
req GET "/api/backup/snapshots?root=$WK"
eq "new install: listing a working root" "$ST_/$(jq -r .error "$W/body")" 409/root_foreign
req GET "/api/backup/snapshots?root=$BK"
eq "new install: the backup root listed by path" "$ST_/$(jq -r '[.root, .library_id] | join(" ")' "$W/body")" "200/$BK $LIB"
[ "$(jq -r "[.snapshots[] | select(.name == \"$S1\")] | length" "$W/body")" = 1 ] && pass || fail "new install: S1 not listed: $(cat "$W/body")"
req POST /api/backup/restore '{}'
eq "new install: restore needs a root" "$ST_/$(jq -r '[.error, .param] | join(" ")' "$W/body")" "400/bad_request root"
req POST /api/backup/restore "{\"root\":\"$W/empty\"}"
eq "new install: restore from an unmarked folder" "$ST_/$(jq -r .error "$W/body")" 409/marker_missing
req POST /api/backup/restore "{\"root\":\"$WK\"}"
eq "new install: restore from a working root" "$ST_/$(jq -r .error "$W/body")" 409/root_foreign
[ -e "$DB3" ] && fail "new install: a catalog after refused restores" || pass
stop "native new install (refusals)"
# Power loss after the journal on a new install: no library at the next start (undone).
start native BK_CRASH_AT=41 "${H3[@]}"
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\"}"
wait "$SERVER"
eq "new install, crash 41: exit status" "$?" 77
SERVER=
eq "new install, crash 41: journal with no previous catalog" "$(jq -r .replaced "$J3")" ""
start native "${N3[@]}"
has "new install, crash 41: undone" "was undone" "$W/d.err"
req GET /api/status
eq "new install, crash 41: still no library" "$(jq -c .library "$W/body")" null
[ -e "$J3" ] || [ -e "$DB3" ] && fail "new install, crash 41: leftovers" || pass
# The restore: the library exists without a restart.
PID3=$SERVER
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\"}"
eq "new install: restore accepted" "$ST_" 202
RJOB=$(jq -r .job_id "$W/body")
restoredjob "$RJOB"
eq "new install: result" "$(jq -c '.job.result | [.snapshot.name, .library_id, .assets]' "$W/job")" "[\"$S1\",\"$LIB\",3]"
kill -0 "$PID3" 2>/dev/null && pass || fail "new install: the daemon did not stay"
req GET /api/status
eq "new install: the same process serves the library" "$(jq -r '[.library.library_id, .library.assets] | join(" ")' "$W/body")" "$LIB 3"
eq "new install: no previous catalog kept" "$(ls "$ST3/catalog" | grep -c replaced)" 0
eq "new install: journal and staging gone" "$( [ -e "$J3" ] && echo journal)$(ls "$ST3/snapshots" | grep -c '^restore-')" 0
eq "new install: config.json roots (the snapshot's, and the root restored from)" \
  "$(jq -r '[.roots.working, .roots.picked, .roots.backup] | join(" ")' "$ST3/config.json")" "$WK $PK $BK"
eq "new install: reconcile flag" "$(sqlite3 "$DB3" "SELECT json_extract(value, '\$.snapshot') FROM settings WHERE key = 'restore.reconcile_needed'")" "$S1"
idle
req POST /api/assets/marks '{"ids":[2],"rating":3}'
eq "new install: an edit by the same process" "$ST_" 200
eq "... is in the new catalog" "$(sqlite3 "$DB3" 'SELECT rating FROM assets WHERE id = 2')" 3
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\"}"
eq "new install: a second restore needs replace" "$ST_/$(jq -r .error "$W/body")" 409/library_exists
stop "native new install"
start go "$GOD" --state "$ST3" --cache "$CA3"
req GET /api/status
eq "go reopens the new install" "$(jq -r '[.library.library_id, .library.assets] | join(" ")' "$W/body")" "$LIB 3"
req GET "/api/assets?limit=10"
eq "go reopens the new install: the edit" "$(jq -r '.items[] | select(.id == 2) | .rating' "$W/body")" 3
stop "go on the new install"
# Power loss on a new install after the staged copy moved into place (43: rows not written):
# the catalog in place is the restore; the next start completes it (as okphotosd's Recover).
ST4="$W/state4" CA4="$W/cache4" DB4="$W/state4/catalog/okphotos.db" J4="$W/state4/snapshots/restore.json"
start native BK_CRASH_AT=43 "$HOOKS" --state "$ST4" --cache "$CA4"
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\"}"
wait "$SERVER"
eq "new install, crash 43: exit status" "$?" 77
SERVER=
[ -e "$J4" ] && [ -e "$DB4" ] && pass || fail "new install, crash 43: no journal or no catalog"
start native "$BIN" --state "$ST4" --cache "$CA4"
has "new install, crash 43: completed at the start" "the restore of $S1 was installed" "$W/d.err"
req GET /api/status
eq "new install, crash 43: the library" "$(jq -r '[.library.library_id, .library.assets] | join(" ")' "$W/body")" "$LIB 3"
stop "native after crash 43 on a new install"
eq "new install, crash 43: reconcile flag and backups row" \
  "$(sqlite3 "$DB4" "SELECT json_extract(value, '\$.snapshot') FROM settings WHERE key = 'restore.reconcile_needed'")/$(sqlite3 "$DB4" "SELECT state FROM backups WHERE name = '$S1'")" "$S1/ok"
eq "new install, crash 43: config.json roots from the snapshot" \
  "$(jq -r '[.roots.working, .roots.picked, .roots.backup] | join(" ")' "$ST4/config.json")" "$WK $PK $BK"
[ -e "$J4" ] && fail "new install, crash 43: the journal is left" || pass
start go "$GOD" --state "$ST4" --cache "$CA4"
req GET /api/status
eq "go reopens the completed new install" "$(jq -r '[.library.library_id, .library.assets] | join(" ")' "$W/body")" "$LIB 3"
stop "go on the completed new install"

# ---- a snapshot written by an older okphotosd (one catalog migration less) ----------------------------------
NMIG=$(ls internal/catalog/migrations/*.sql | wc -l)
OLD=${OKPHOTOSD_OLD:-}
if [ "$OLD" = skip ]; then
  echo "restore.sh: OKPHOTOSD_OLD=skip: the restore of an older okphotosd's snapshot is NOT tested" >&2
elif [ "$NMIG" -lt 2 ]; then
  echo "restore.sh: one catalog migration only: there is no older okphotosd to take a snapshot from" >&2
else
  if [ -z "$OLD" ]; then
    NEWEST=$(ls internal/catalog/migrations/*.sql | tail -1)
    ADDED=$(git log --diff-filter=A --format=%H -n 1 -- "$NEWEST" 2>/dev/null)
    PARENT=$(git rev-parse --verify -q "$ADDED^" 2>/dev/null)
    OLDDIR="$PWD/build/compat-state/okphotosd-old-$(printf '%s' "$PARENT" | cut -c1-12)"
    OLD="$OLDDIR/build/okphotosd"
    if [ -z "$PARENT" ]; then
      fail "no commit before $NEWEST in this repository's history: set OKPHOTOSD_OLD (or OKPHOTOSD_OLD=skip)"
      OLD=
    elif [ ! -x "$OLD" ]; then
      echo "restore.sh: building the okphotosd of $(printf '%s' "$PARENT" | cut -c1-12) (before $(basename "$NEWEST")) in $OLDDIR (offline)"
      rm -rf "$OLDDIR" && mkdir -p "$OLDDIR" && git archive "$PARENT" | tar -x -C "$OLDDIR" &&
        (cd "$OLDDIR" && GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly make daemon >"$W/old-build.log" 2>&1) ||
        { fail "cannot build the older okphotosd: $(tail -n 3 "$W/old-build.log" 2>/dev/null)"; OLD=; }
    fi
  fi
  if [ -n "$OLD" ] && [ ! -x "$OLD" ]; then fail "$OLD (OKPHOTOSD_OLD) is not executable"; OLD=; fi
fi
if [ -n "$OLD" ] && [ "$OLD" != skip ] && [ "$NMIG" -ge 2 ]; then
  STO="$W/stateO" CAO="$W/cacheO" BKO="$W/o-backup"
  mkdir -m 700 "$W/o-working" "$W/o-picked" "$BKO"
  DB="$STO/catalog/okphotos.db"
  start go "$OLD" --state "$STO" --cache "$CAO"
  req PUT /api/storage/roots "{\"working\":\"$W/o-working\",\"picked\":\"$W/o-picked\",\"backup\":\"$BKO\",\"create_markers\":true}"
  eq "old go: roots" "$ST_" 200
  LIBO=$(jq -r .library_id "$W/body")
  for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
  import_src "$W/src"
  stored 3
  req POST /api/assets/marks '{"ids":[1],"rating":2}'
  eq "old go: rating 2" "$ST_" 200
  req POST /api/backup/run '{}'
  waitjob "$(jq -r .job_id "$W/body")"
  SO=$(jq -r .job.result.snapshot.name "$W/job")
  stop "old go"
  case "$SO" in okphotos-*.db.gz) pass ;; *) fail "old go: no snapshot name: $(cat "$W/job")" ;; esac
  eq "old go: its catalog has one migration less" "$(sql 'SELECT count(*) FROM schema_migrations')/$(sql 'PRAGMA user_version')" "$((NMIG - 1))/$((NMIG - 1))"
  gzip -dc "$BKO/catalog/$SO" >"$W/so.db"
  eq "old go: the snapshot is of that schema" "$(sqlite3 "$W/so.db" 'PRAGMA user_version')/$(sqlite3 "$W/so.db" 'SELECT count(*) FROM assets')" "$((NMIG - 1))/3"
  cp "$BKO/catalog/$SO" "$W/SO.keep" # (retention keeps one snapshot a day)
  SOSHA=$(sha256sum <"$W/SO.keep" | cut -c1-64)
  sleep 1.1
  # the current okphotosd migrates the library and works on it
  start go "$GOD" --state "$STO" --cache "$CAO"
  import_src "$W/src2"
  stored 5
  req POST /api/assets/marks '{"ids":[1],"rating":5}'
  eq "go: rating 5 in the migrated library" "$ST_" 200
  stop "go on the migrated library"
  eq "go migrated the library" "$(sql 'SELECT count(*) FROM schema_migrations')/$(state_of)" "$NMIG/5/5"
  [ -e "$BKO/catalog/$SO" ] || cp "$W/SO.keep" "$BKO/catalog/$SO"
  # the native daemon restores the older snapshot, live
  start native "$BIN" --state "$STO" --cache "$CAO"
  PIDO=$SERVER URLO=$URL
  req GET /api/status
  eq "older snapshot: before, the migrated library is served" "$(jq -r .library.assets "$W/body")" 5
  for _ in $(seq 300); do
    req POST /api/backup/restore "{\"snapshot\":\"$SO\",\"replace\":true}"
    [ "$ST_/$(jq -r .error "$W/body" 2>/dev/null)" = 409/job_running ] || break
    sleep 0.1
  done
  eq "older snapshot: restore accepted" "$ST_" 202
  RJOB=$(jq -r .job_id "$W/body")
  restoredjob "$RJOB"
  eq "older snapshot: result" "$(jq -c '.job.result | [.snapshot.name, .snapshot.sha256, .library_id, .assets]' "$W/job")" "[\"$SO\",\"$SOSHA\",\"$LIBO\",3]"
  VJ=$(jq -r .job.result.verify_job_id "$W/job")
  kill -0 "$PIDO" 2>/dev/null && [ "$SERVER" = "$PIDO" ] && [ "$URL" = "$URLO" ] && pass || fail "older snapshot: the daemon did not stay (pid $PIDO)"
  eq "older snapshot: no restart (one start line)" "$(grep -c '^http://127.0.0.1:' "$W/d.out")" 1
  has "older snapshot: migrated on the staged copy" "the staged copy of $SO was migrated to this program's catalog schema" "$W/d.err"
  has "older snapshot: installed" "the restore of $SO was installed" "$W/d.err"
  has "older snapshot: no restart" "the new catalog is served (same process, same endpoint)" "$W/d.err"
  req GET /api/status
  eq "older snapshot: the same process serves it" "$ST_/$(jq -r '[.library.assets, .library.library_id] | join(" ")' "$W/body")" "200/3 $LIBO"
  req GET "/api/assets?limit=10"
  eq "older snapshot: its rating" "$(jq -r '.items[] | select(.id == 1) | .rating' "$W/body")" 2
  eq "older snapshot: exactly the shipped schema, sound" "$(sql 'SELECT count(*) FROM schema_migrations')/$(sql 'PRAGMA user_version')/$(sql 'PRAGMA integrity_check')/$(sql 'PRAGMA foreign_key_check' | wc -l)" "$NMIG/$NMIG/ok/0"
  eq "older snapshot: backups row (the file's own schema)" "$(sql "SELECT state || ':' || asset_count || ':' || schema_version || ':' || sha256 FROM backups WHERE name = '$SO'")" "ok:3:$((NMIG - 1)):$SOSHA"
  eq "older snapshot: the file on the backup root is untouched" "$(sha256sum <"$BKO/catalog/$SO" | cut -c1-64)" "$SOSHA"
  eq "older snapshot: no journal, no staging, no migration scratch" "$([ -e "$STO/snapshots/restore.json" ] && echo journal)$(ls -A "$STO/snapshots" | grep -c -e '^restore-' -e 'upgrade-')" 0
  REPLO=$(ls "$STO/catalog" | grep '^okphotos.db.replaced-' | head -1)
  eq "older snapshot: the previous (migrated) catalog kept" "$(sqlite3 "$STO/catalog/$REPLO" 'SELECT count(*) FROM assets')" 5
  [ "$(jobstate "$VJ")" = done ] && pass || fail "older snapshot: reconcile verify: $(cat "$W/job")"
  req POST /api/assets/marks '{"ids":[3],"rating":1}'
  eq "older snapshot: an edit by the same process" "$ST_/$(sql 'SELECT rating FROM assets WHERE id = 3')" 200/1
  kill -0 "$PIDO" 2>/dev/null && pass || fail "older snapshot: the daemon did not stay to the end"
  stop "native after the older snapshot"
  # the current okphotosd reopens it with no conversion
  MIG0=$(sql "SELECT group_concat(version || ':' || sha256, ',') FROM (SELECT version, sha256 FROM schema_migrations ORDER BY version)")
  start go "$GOD" --state "$STO" --cache "$CAO"
  req GET /api/status
  eq "go reopens the restored older snapshot" "$ST_/$(jq -r '[.library.assets, .library.library_id] | join(" ")' "$W/body")" "200/3 $LIBO"
  req GET "/api/assets?limit=10"
  eq "go reopens: the snapshot's rating and the edit made after the restore" "$(jq -r '[.items[] | select(.id == 1 or .id == 3)] | sort_by(.id) | map(.rating) | join(",")' "$W/body")" "2,1"
  req POST /api/assets/marks '{"ids":[2],"rating":4}'
  eq "go: writes it" "$ST_" 200
  stop "go on the restored older snapshot"
  eq "go: no conversion" "$(sql "SELECT group_concat(version || ':' || sha256, ',') FROM (SELECT version, sha256 FROM schema_migrations ORDER BY version)")" "$MIG0"
  start native "$BIN" --state "$STO" --cache "$CAO"
  req GET /api/status
  eq "native reopens after go" "$(jq -r .library.assets "$W/body")" 3
  stop "native reopen (older snapshot)"
  DB="$W/state/catalog/okphotos.db"
fi

echo "restore.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
