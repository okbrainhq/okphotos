#!/bin/bash
# native/compat/state/restore.sh - OPT-IN compatibility harness: POST /api/backup/restore of a
# Go library by the native daemon (okphotos-native --state; native/EXISTING.md "Restore",
# native/bk_restore_go.h), with okphotosd's own journal and staging, reopened by the real Go
# daemon and by the native daemon. Not part of `make native-check` (which never runs Go); from
# the repository root:
#
#   BIN=$PWD/build/okphotos-native HOOKS_BIN=$PWD/build/native/okphotos-native-hooks \
#     [OKPHOTOSD=$PWD/build/okphotosd] sh native/compat/state/restore.sh
#
# Without OKPHOTOSD, build/okphotosd is used, built first with `make daemon` (GOPROXY=off
# GOTOOLCHAIN=local) when it is missing. HOOKS_BIN (APP_TEST_HOOKS: BK_CRASH_AT=N ends the
# process like a power cut) is needed for the crash cases.
#
# Everything is synthetic and private: a fresh tree under build/compat-state/ (mode 700; KEEP=1
# keeps it), disposable HOME and TMPDIR inside it, small JPEGs made with Python/Pillow, daemons
# on 127.0.0.1 port 0 with an empty environment. Two libraries made by okphotosd: A (3 photos,
# snapshot S1, then 2 more photos and a new rating) and B (its own backup root). Checks:
#   - wrong library: B's backup root, A's working root, a missing and an unmarked folder named
#     as `root` (root_foreign, root_foreign, fs_not_found, marker_missing); B's snapshot copied
#     into A's backup root: the job fails snapshot_invalid, nothing staged, writes still served;
#   - staging: the job ends failed `restart_required` (never a success with a restart pending),
#     GET /api/backup restore_pending, okphotosd's journal (exact members, paths, the
#     native member), the staged copy at okphotosd's staging path in WAL mode, writes refused;
#   - okphotosd restarting on a staged restore undoes it (Recover): catalog unchanged;
#   - native restarting installs it: S1's catalog, the previous one kept as replaced-*,
#     backups row, reconcile flag, config.json byte for byte (keep_settings), last_restore,
#     the reconcile verify; okphotosd and the native daemon both reopen it;
#   - keep_settings false: S1's settings back in config.json and in the catalog copy;
#   - power loss (hooks binary) while staging (before/after the journal) and while installing
#     (after the move aside, after the install, after the catalog rows, after config.json), each
#     restarted by native or by okphotosd; a tampered staged copy is rejected; a malformed journal
#     stops the native start with nothing touched.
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
# stagedjob ID: a staged restore is never reported as a success: the job ends `failed` with
# `restart_required`, no result, and a message that names the restart and the backend.
stagedjob() {
  local s
  s=$(jobstate "$1")
  eq "staged: the job is not a success" "$s/$(jq -r .job.error.error "$W/job")/$(jq -c .job.result "$W/job")" failed/restart_required/null
  has_text "staged: the message asks for a restart of the C backend" "restart OkPhotos on the C backend" "$(jq -r .job.error.message "$W/job")"
  has_text "staged: the message says what the Go backend does" "starting the Go backend instead discards it" "$(jq -r .job.error.message "$W/job")"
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

# ---- staging: okphotosd's journal and staging path -----------------------------------------------------------
req POST /api/backup/restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\",\"replace\":true}"
eq "restore S1: accepted" "$ST_" 202
stagedjob "$(jq -r .job_id "$W/body")"
has_text "staged: the message names the snapshot" "$S1 is staged, NOT installed" "$(jq -r .job.error.message "$W/job")"
J=$(journal)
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
eq "writes refused while staged" "$ST_" 503
req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true}"
eq "a second restore (a write: refused)" "$ST_/$(jq -r .error "$W/body")" 503/unavailable
req GET /api/backup
eq "status: pending" "$(jq -c '.restore_pending | [.snapshot, .assets, .restart_required]' "$W/body")" "[\"$S1\",3,true]"
eq "status: nothing restored yet" "$(jq -c .last_restore "$W/body")" null
req GET /api/status
eq "status: still the current catalog" "$(jq -r .library.assets "$W/body")" 5
stop "native staged"
eq "staged: catalog untouched" "$(state_of)" 5/5

# ---- okphotosd restarting instead: its Recover undoes the staged restore -------------------------------------
start go "${GO[@]}"
has "go: undone" "was undone" "$W/d.err"
stop "go after a staged restore"
[ -e "$J" ] && fail "go left the journal" || pass
eq "go: staged copy removed" "$(staged_files)" ""
eq "go: catalog unchanged" "$(state_of)" 5/5

# ---- staged again; the native restart installs it ------------------------------------------------------------------
stage() { # [EXTRA JSON MEMBERS]: stage S1 with the running daemon
  # (a restore waits for no job: 409 job_running while the reconcile verify of the last install runs)
  for _ in $(seq 300); do
    req POST /api/backup/restore "{\"snapshot\":\"$S1\",\"replace\":true${1:-}}"
    [ "$ST_/$(jq -r .error "$W/body")" = 409/job_running ] || break
    sleep 0.1
  done
  eq "stage: accepted" "$ST_" 202
  stagedjob "$(jq -r .job_id "$W/body")"
}
start native "${NATIVE[@]}"
stage
stop "native staged again"
start native "${NATIVE[@]}"
has "native: installed" "the restore of $S1 was installed" "$W/d.err"
has "native: reconcile verify" "reconcile after a restore: quick verify of both tier roots started" "$W/d.err"
req GET /api/backup
eq "last_restore" "$(jq -r '.last_restore.state' "$W/body")" installed
req GET /api/status
eq "native: restored assets" "$(jq -r .library.assets "$W/body")" 3
req POST /api/assets/marks '{"ids":[3],"rating":1}'
eq "native: reconcile does not block library writes" "$ST_" 200
stop "native installed"
eq "installed: S1's catalog" "$(state_of)" 3/2
eq "installed: journal gone" "$( [ -e "$J" ] && echo yes || echo no)" no
eq "installed: staging gone" "$(staged_files)" ""
REPL=$(ls "$ST/catalog" | grep '^okphotos.db.replaced-' | head -1)
eq "previous catalog kept" "$(sqlite3 "$ST/catalog/$REPL" 'SELECT count(*) FROM assets')" 5
eq "backups row" "$(sql "SELECT state || ':' || asset_count FROM backups WHERE name = '$S1'")" ok:3
eq "no local rows" "$(sql "SELECT count(*) FROM backups WHERE state = 'local'")" 0
eq "reconcile flag (Go's)" "$(sql "SELECT json_extract(value, '\$.snapshot') FROM settings WHERE key = 'restore.reconcile_needed'")" "$S1"
eq "config.json unchanged (keep_settings)" "$(sha256sum <"$ST/config.json")" "$CFG0"
eq "catalog copies of config.json" "$(sql "SELECT value FROM settings WHERE key = 'root.backup'")" "$BK"
eq "integrity" "$(sql 'PRAGMA integrity_check')" ok

# ---- both daemons reopen the restored library ------------------------------------------------------------------
start go "${GO[@]}"
req GET /api/status
eq "go reopens: assets" "$(jq -r .library.assets "$W/body")" 3
eq "go reopens: library" "$(jq -r .library.library_id "$W/body")" "$LIB"
req GET "/api/assets?limit=10"
eq "go reopens: rating of 1" "$(jq -r '.items[] | select(.id == 1) | .rating' "$W/body")" 2
req POST /api/assets/marks '{"ids":[1],"rating":5}'
eq "go: rating 5 again" "$ST_" 200
stop "go reopen"
start native "${NATIVE[@]}"
req GET /api/status
eq "native reopens: assets" "$(jq -r .library.assets "$W/body")" 3
stop "native reopen"
eq "before the crash cases" "$(state_of)" 3/5

# ---- keep_settings false: S1's settings come back -------------------------------------------------------------
start native "${NATIVE[@]}"
SET0=$(jq -cS .settings "$ST/config.json")
req PUT /api/settings '{"verify":"size","backup":{"retention":{"daily":9}}}'
eq "settings changed" "$ST_" 200
[ "$(jq -cS .settings "$ST/config.json")" != "$SET0" ] && pass || fail "settings did not change"
stage ',"keep_settings":false'
eq "journal: keep_settings omitted when false" "$(jq -c 'has("keep_settings")' "$J")" false
stop "native staged (keep_settings false)"
start native "${NATIVE[@]}"
stop "native installed (keep_settings false)"
eq "S1's settings in config.json" "$(jq -cS .settings "$ST/config.json")" "$SET0"
eq "S1's settings in the catalog" "$(sql "SELECT value FROM settings WHERE key = 'config'" | jq -cS .)" "$SET0"

# ---- power loss --------------------------------------------------------------------------------------------------
mark() { start native "${NATIVE[@]}"; req POST /api/assets/marks '{"ids":[1],"rating":5}'; stop "native rating 5"; }
crash_staging() { # N: the hooks binary dies at crash point N inside the restore job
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
# 40: checked and staged, writer gate closed, no journal yet. Restart: leftovers cleaned.
mark
crash_staging 40
eq "crash 40: no journal" "$( [ -e "$J" ] && echo yes || echo no)" no
start native "${NATIVE[@]}"
req POST /api/assets/marks '{"ids":[2],"rating":2}'
eq "crash 40: writes served after the restart" "$ST_" 200
stop "native after crash 40"
eq "crash 40: staging cleaned" "$(staged_files)" ""
eq "crash 40: catalog unchanged" "$(state_of)" 3/5
# 41: the journal written. A native restart installs it.
crash_staging 41
[ -e "$J" ] && pass || fail "crash 41: no journal"
start native "${NATIVE[@]}"
has "crash 41: installed" "the restore of $S1 was installed" "$W/d.err"
stop "native after crash 41"
eq "crash 41: S1" "$(state_of)" 3/2
crash_install() { # N RESTARTER: stage, then the hooks binary dies at start-up crash point N
  mark
  start native "${NATIVE[@]}"
  stage
  stop "native staged for crash $1"
  once 77 "crash $1 at install" BK_CRASH_AT="$1" "${NHOOKS[@]}"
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

# ---- a tampered staged copy is never installed ----------------------------------------------------------------
mark
start native "${NATIVE[@]}"
stage
stop "native staged (to tamper)"
SG=$(jq -r .staged "$J")
sqlite3 "$SG" "UPDATE assets SET rating = 0 WHERE id = 1" && pass || fail "tamper"
start native "${NATIVE[@]}"
has "tampered: rejected" "was NOT installed" "$W/d.err"
req GET /api/backup
eq "tampered: last_restore" "$(jq -r .last_restore.state "$W/body")" rejected
stop "native after the tampered copy"
eq "tampered: catalog unchanged" "$(state_of)" 3/5
eq "tampered: staging gone" "$(staged_files)" ""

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

echo "restore.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
