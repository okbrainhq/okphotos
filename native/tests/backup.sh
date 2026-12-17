#!/bin/sh
# native/tests/backup.sh - backup, snapshots, settings, the live restore (and its install by the
# next start, and crash recovery: the real daemon over HTTP (no stand-in headers or hosts).
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/backup.sh                          (`make native-check` does this)
#
# BIN is required. HOOKS_BIN is the same program built with APP_TEST_HOOKS: it runs the crash
# points (BK_CRASH_AT=N); without it those checks are skipped, and said so. Every root is new
# ("$BIN" init --root) below one scratch directory made by mktemp -d in $TMPDIR (native-check
# puts it under build/), removed at the end unless KEEP=1. Synthetic data only; no network
# beyond the daemon's own 127.0.0.1 port. Needs curl, jq, sqlite3, sha256sum, gzip, od, timeout.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "backup.sh: $BIN is not executable" >&2; exit 2; }
HOOKS=${HOOKS_BIN:-}
[ -z "$HOOKS" ] || [ -x "$HOOKS" ] || { echo "backup.sh: $HOOKS is not executable" >&2; exit 2; }
for tool in curl jq sqlite3 sha256sum gzip od timeout; do
  command -v "$tool" >/dev/null || { echo "backup.sh: $tool not found" >&2; exit 2; }
done

MARK=.okphotos-native-backup-test
W=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-backup.XXXXXX") || exit 2
W=$(cd "$W" && pwd -P) || exit 2
: > "$W/$MARK" || exit 2
PID= USE=
stop() {
  [ -n "$PID" ] || return 0
  kill -TERM "$PID" 2>/dev/null
  wait "$PID" 2>/dev/null
  PID=
}
cleanup() {
  [ -n "$PID" ] && kill -KILL "$PID" 2>/dev/null && wait "$PID" 2>/dev/null
  if [ -f "$W/$MARK" ] && [ -z "${KEEP:-}" ]; then rm -rf "$W"; else echo "kept $W" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

FAILS=0 PASSES=0 SKIPS=0
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
pass() { PASSES=$((PASSES + 1)); }
skip() { SKIPS=$((SKIPS + 1)); echo "SKIP: $*" >&2; }
check() { # check DESC CMD...
  _d=$1; shift
  if "$@"; then pass; else fail "$_d"; fi
}
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }

# ---- the daemon -------------------------------------------------------------------------------

exited() { # exited PID: the child has ended (a zombie until waited for)
  case $(ps -o stat= -p "$1" 2>/dev/null) in ''|Z*) return 0;; esac
  return 1
}

# start ROOT [ENV=VALUE...]: serves ROOT with $USE (default BIN); sets URL. 1 when it never
# printed its URL (the daemon is reaped, RC set).
start() {
  _r=$1; shift
  : > "$W/out"
  env "$@" "${USE:-$BIN}" --root "$_r" --port 0 > "$W/out" 2>> "$W/log" &
  PID=$!
  _i=0
  while [ $_i -lt 400 ]; do
    URL=$(head -n 1 "$W/out" 2>/dev/null)
    case $URL in http://127.0.0.1:*/) URL=${URL%/}; return 0;; esac
    if exited "$PID"; then wait "$PID"; RC=$?; PID=; return 1; fi
    sleep 0.05; _i=$((_i + 1))
  done
  stop
  return 1
}

# wait_exit: waits (up to 30 s) for the daemon to end by itself; sets RC.
wait_exit() {
  _i=0
  while [ $_i -lt 600 ] && ! exited "$PID"; do sleep 0.05; _i=$((_i + 1)); done
  if exited "$PID"; then wait "$PID"; RC=$?; else kill -KILL "$PID"; wait "$PID"; RC=124; fi
  PID=
}

# run_fg ROOT BINARY [ENV=VALUE...]: a start expected to end by itself (refusal, crash point);
# sets RC (124 when it was still serving after 30 s).
run_fg() {
  _r=$1 _b=$2; shift 2
  env "$@" timeout 30 "$_b" --root "$_r" --port 0 > "$W/fg.out" 2>> "$W/log"
  RC=$?
}

# ---- HTTP -------------------------------------------------------------------------------------

# req METHOD PATH [curl args]: sets ST; the body is in $W/body.
req() {
  _m=$1 _p=$2; shift 2
  ST=$(curl -q --noproxy 127.0.0.1 -g -sS --max-time 30 -o "$W/body" -w '%{http_code}' -X "$_m" \
       -H 'X-OKPhotos: 1' "$@" "$URL$_p") || ST=000
}
get() { req GET "$@"; }
post() { req POST "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
put() { req PUT "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
jb() { jq -r "$1" "$W/body"; }
st_is() { [ "$ST" = "$1" ] || { echo "  got HTTP $ST: $(head -c 300 "$W/body")" >&2; return 1; }; }
err_is() { st_is "$1" && [ "$(jb .error)" = "$2" ] || { echo "  error: $(head -c 300 "$W/body")" >&2; return 1; }; }
param_is() { err_is 400 bad_request && eq "$(jb .param)" "$1"; }

# wait_job ID: polls GET /api/jobs/ID until it ends; sets JSTATE and JMSG: the result JSON when
# done, "code: message" when failed (the Job object of docs/API.md 2.3: .result, .error).
wait_job() {
  _i=0
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(jb '.job.state // empty' 2>/dev/null)
    case $JSTATE in done|failed|cancelled) break;; esac
    _i=$((_i + 1)); [ $_i -gt 1200 ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  JMSG=$(jb 'if .job.result != null then (.job.result | tojson)
             elif .job.error != null then "\(.job.error.error): \(.job.error.message)"
             else (.job.progress.message // .job.message // "") end')
}
jm() { printf '%s' "$JMSG" | jq -r "$1" 2>/dev/null; }

# job PATH BODY: POST, expect 202 and wait for the job.
job() {
  post "$1" "$2"
  if [ "$ST" = 202 ]; then wait_job "$(jb .job_id)"; else JSTATE="http-$ST" JMSG=$(head -c 300 "$W/body"); fi
}

# ---- roots and catalogs -----------------------------------------------------------------------

new_root() { "$BIN" init --root "$1" > /dev/null || { echo "backup.sh: init $1 failed" >&2; exit 1; }; }
cat_of() { printf '%s/state/catalog/okphotos.db' "$1"; }
sql() { sqlite3 -batch "$(cat_of "$1")" "$2"; }
lib_of() { sed -n 's/^library_id //p' "$1/OKPHOTOS-NATIVE-v1"; }
# seed ROOT N: N synthetic assets (the daemon of ROOT is stopped).
seed() {
  { echo "INSERT OR IGNORE INTO folders(id, name, name_fold, path, path_fold, created_at) VALUES(1, 'f', 'f', 'f', 'f', '2026-12-01T00:00:00Z');"
    _i=1
    while [ "$_i" -le "$2" ]; do
      printf "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, imported_at, want_path) VALUES(randomblob(32), %d, 'jpeg', 1, 'a%d.jpg', 'a%d.jpg', '2026-12-01T00:00:00Z', 'f/a%d.jpg');\n" "$_i" "$_i" "$_i" "$_i"
      _i=$((_i + 1))
    done
  } | sqlite3 -bail "$(cat_of "$1")" > /dev/null
}
manifest_snap() { sed -n 's/.*"snapshot": "\(okphotos-[0-9TZ]*\.db\.gz\)".*/\1/p' "$1/backup/catalog/latest.json" 2>/dev/null; }
journal() { printf '%s/state/snapshots/restore.json' "$1"; }
staged_of() { jq -r '.staged' "$(journal "$1")" 2>/dev/null; }
n_replaced() { ls "$1/state/catalog" | grep -c '^okphotos\.db\.replaced-[0-9TZ-]*$'; }
no_staging() { ! ls "$1"/state/snapshots/restore-* > /dev/null 2>&1; }
assets_are() { eq "$(sql "$1" 'SELECT count(*) FROM assets')" "$2"; }
integrity_ok() { eq "$(sql "$1" 'PRAGMA integrity_check')" ok; }
flip_byte() { # flip_byte FILE OFFSET: changes one byte in place
  _b=$(od -An -tu1 -j "$2" -N1 "$1" | tr -d ' ')
  printf "$(printf '\\%03o' $(( (_b + 1) % 256 )))" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}

# craft SRC.gz NAME SQL: a copy of snapshot SRC on the backup root of $R as NAME, changed by SQL
# (a snapshot taken while that work was in progress).
craft() {
  gzip -dc "$R/backup/catalog/$1" > "$W/craft.db" && sqlite3 -bail "$W/craft.db" "$3" > /dev/null &&
    gzip -c "$W/craft.db" > "$R/backup/catalog/$2" && rm -f "$W/craft.db"
}
NOW_SQL="'2026-12-01T00:00:00Z'"
LIVE_OP="INSERT INTO ops(kind, step, state, created_at, updated_at) VALUES('trash', 'trash', 'queued', $NOW_SQL, $NOW_SQL)"
# log_mark / log_wait PATTERN: waits (20 s) for PATTERN in the log lines written since log_mark.
log_mark() { LOGN=$(wc -l < "$W/log"); }
log_wait() {
  _i=0
  while [ $_i -lt 400 ]; do
    tail -n +"$((LOGN + 1))" "$W/log" | grep -q -- "$1" && return 0
    sleep 0.05; _i=$((_i + 1))
  done
  echo "  no [$1] in the log" >&2; return 1
}
reconcile_flag() { sql "$1" "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'"; }

R="$W/r1"
new_root "$R"
LIB=$(lib_of "$R")
seed "$R" 25
start "$R" || { echo "backup.sh: the daemon did not start: $(tail -5 "$W/log")" >&2; exit 1; }
check "daemon serves a fresh root" [ -n "$URL" ]

# ---- settings ---------------------------------------------------------------------------------
get /api/settings
check "GET settings: defaults" sh -c '[ "$1" = 200 ] && jq -e ".apply.policy == \"manual\" and .backup.schedule.interval_minutes == null and .backup.retention == {daily:7,weekly:4,monthly:12}" "$2" >/dev/null' _ "$ST" "$W/body"
put /api/settings '{"apply":{"policy":"idle"},"backup":{"retention":{"daily":3}}}'
check "PUT settings merges" sh -c '[ "$1" = 200 ] && jq -e ".apply.policy == \"idle\" and .apply.at == \"02:00\" and .backup.retention.daily == 3 and .backup.retention.weekly == 4" "$2" >/dev/null' _ "$ST" "$W/body"
check "PUT settings persisted" eq "$(sql "$R" "SELECT json_extract(value, '\$.backup.retention.daily') FROM settings WHERE key = 'config'")" 3
for pair in '{"nope":1}|nope' '{"apply":{"policy":"sometimes"}}|apply.policy' '{"apply":{"at":"24:00"}}|apply.at' \
    '{"apply":{"idle_minutes":0}}|apply.idle_minutes' '{"transfers_per_root":2.5}|transfers_per_root' \
    '{"verify":null}|verify' '{"verify":{}}|verify' '{"cache":{"inbox_min_free_bytes":1000}}|cache.inbox_min_free_bytes' \
    '{"backup":{"schedule":{"mode":"interval"}}}|backup.schedule.interval_minutes' \
    '{"backup":{"schedule":{"interval_minutes":10}}}|backup.schedule.interval_minutes' \
    '{"backup":{"retention":{"daily":0}}}|backup.retention.daily' '{"deep_verify":{"extra":1}}|deep_verify.extra'; do
  put /api/settings "${pair%|*}"
  check "PUT ${pair%|*}: 400 ${pair#*|}" param_is "${pair#*|}"
done
put /api/settings '[1]'
check "PUT an array: 400 invalid_json" err_is 400 invalid_json
put /api/settings '{"backup":{"schedule":{"mode":"interval","interval_minutes":60}}}'
check "PUT interval" sh -c '[ "$1" = 200 ] && jq -e ".backup.schedule.interval_minutes == 60" "$2" >/dev/null' _ "$ST" "$W/body"
put /api/settings '{"backup":{"schedule":{"mode":"daily","interval_minutes":null}}}'
check "PUT interval null" sh -c '[ "$1" = 200 ] && jq -e ".backup.schedule.interval_minutes == null and .backup.schedule.mode == \"daily\"" "$2" >/dev/null' _ "$ST" "$W/body"
check "refused PUTs changed nothing" eq "$(sql "$R" "SELECT json_extract(value, '\$.backup.retention.daily') FROM settings WHERE key = 'config'")" 3
req DELETE /api/settings
check "DELETE settings: 405" err_is 405 method_not_allowed

# ---- backup -----------------------------------------------------------------------------------
job /api/backup/run '{}'
check "backup job done ($JSTATE: $JMSG)" eq "$JSTATE" done
S1=$(manifest_snap "$R")
check "result names the manifest's snapshot" eq "$(jm .snapshot.name)" "$S1"
check "manifest names a snapshot" [ -n "$S1" ]
check "snapshot is on the root" [ -f "$R/backup/catalog/$S1" ]
SHA=$(sha256sum "$R/backup/catalog/$S1" | cut -c1-64)
check "manifest sha256 matches the file" grep -q "\"sha256\": \"$SHA\"" "$R/backup/catalog/latest.json"
check "manifest size matches the file" grep -q "\"size\": $(wc -c < "$R/backup/catalog/$S1" | tr -d ' ')," "$R/backup/catalog/latest.json"
check "gzip -t passes" gzip -t "$R/backup/catalog/$S1"
gzip -dc "$R/backup/catalog/$S1" > "$W/s1.db"
check "snapshot has 25 assets" eq "$(sqlite3 "$W/s1.db" 'SELECT count(*) FROM assets')" 25
check "snapshot integrity ok" eq "$(sqlite3 "$W/s1.db" 'PRAGMA integrity_check')" ok
check "snapshot carries the settings" eq "$(sqlite3 "$W/s1.db" "SELECT json_extract(value, '\$.backup.retention.daily') FROM settings WHERE key = 'config'")" 3
check "snapshot carries the library_id" eq "$(sqlite3 "$W/s1.db" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
check "catalog row ok" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE state = 'ok'")" 1
check "no staging left" eq "$(ls -A "$R/state/snapshots" 2>/dev/null)" ""
get /api/backup
check "GET /api/backup: idle, last, nothing pending" sh -c '[ "$1" = 200 ] && jq -e ".state == \"idle\" and .error == null and .root.state == \"online\" and .last.name == \"$3\" and .last.latest and .restore_pending == null and .last_restore == null" "$2" >/dev/null' _ "$ST" "$W/body" "$S1"
# Retention keeps the newest snapshot of each UTC day: the second run of the day prunes the first.
sleep 1.1
job /api/backup/run ''
S2=$(manifest_snap "$R")
check "second run (no body) done" eq "$JSTATE" done
check "second run named a new snapshot" sh -c '[ -n "$1" ] && [ "$1" != "$2" ]' _ "$S2" "$S1"
check "same-day snapshot pruned" eq "$(ls "$R/backup/catalog" | grep -c '^okphotos-.*\.db\.gz$')" 1
check "pruned row deleted" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name = '$S1'")" 0
post /api/backup/run '{"x":1}'
check "run with a body: 400" err_is 400 invalid_json
S=$S2

# ---- listing and validation -------------------------------------------------------------------
get /api/backup/snapshots
check "snapshots listing" sh -c '[ "$1" = 200 ] && jq -e ".snapshots[0].state == \"ok\" and .snapshots[0].latest and .library_id == \"$3\"" "$2" >/dev/null' _ "$ST" "$W/body" "$LIB"
get "/api/backup/snapshots?root=/etc"
check "snapshots ?root=/etc refused" param_is root
get "/api/backup/snapshots?root=$R/backup/../../"
check "snapshots ?root=.. refused" st_is 400
BAD=okphotos-29991231T235959Z.db.gz
head -c 300 "$R/backup/catalog/$S" > "$R/backup/catalog/$BAD"
get "/api/backup/snapshots?validate=1"
check "validate flags the damaged snapshot" sh -c 'jq -e ".snapshots[] | select(.name == \"$2\") | .state == \"unverified\" and .valid == false and .error.error == \"snapshot_invalid\"" "$1" >/dev/null' _ "$W/body" "$BAD"
check "validate passes the good one" sh -c 'jq -e ".snapshots[] | select(.name == \"$2\") | .valid" "$1" >/dev/null' _ "$W/body" "$S"
check "validate leaves no temp files" eq "$(ls "$R/temp" | grep -c '^validate-')" 0

# ---- restore: refusals ------------------------------------------------------------------------
post /api/backup/restore '{}'
check "restore without replace: 409 library_exists" err_is 409 library_exists
post /api/backup/restore '{"replace":true,"snapshot":"../x"}'
check "restore bad name: 400" param_is snapshot
post /api/backup/restore '{"replace":true,"snapshot":"okphotos-20200101T000000Z.db.gz"}'
check "restore unknown: 404" err_is 404 snapshot_not_found
post /api/backup/restore '{"replace":true,"root":"/tmp"}'
check "restore other root: 400" param_is root
post /api/backup/restore '{"replace":true,"bogus":1}'
check "restore unknown member: 400" param_is bogus
post /api/backup/restore '{"replace":"yes"}'
check "restore replace not boolean: 400" param_is replace
job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$BAD\"}"
check "restore damaged: job failed snapshot_invalid" sh -c '[ "$1" = failed ] && case "$2" in snapshot_invalid:*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
rm -f "$R/backup/catalog/$BAD"
check "catalog unchanged after refused restores" assets_are "$R" 25
check "no journal after refused restores" [ ! -e "$(journal "$R")" ]
check "no staging after refused restores" no_staging "$R"
get /api/backup
check "nothing pending after refused restores" eq "$(jb .restore_pending)" null

# A snapshot of another library (a second root's backup copied onto this backup root).
stop
R2="$W/r2"
new_root "$R2"
seed "$R2" 2
start "$R2" || fail "second root starts"
job /api/backup/run '{}'
check "second root's backup done" eq "$JSTATE" done
FOREIGN=okphotos-20261201T000000Z.db.gz
cp "$R2/backup/catalog/$(manifest_snap "$R2")" "$R/backup/catalog/$FOREIGN"
stop
start "$R" || fail "restart r1"
job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$FOREIGN\"}"
check "foreign library snapshot: job failed snapshot_invalid" sh -c '[ "$1" = failed ] && case "$2" in snapshot_invalid:*library*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
get "/api/backup/snapshots?validate=1"
check "validate refuses the foreign snapshot" sh -c 'jq -e ".snapshots[] | select(.name == \"$2\") | .valid == false" "$1" >/dev/null' _ "$W/body" "$FOREIGN"
rm -f "$R/backup/catalog/$FOREIGN"
check "catalog unchanged after the foreign snapshot" assets_are "$R" 25
check "no staging after the foreign snapshot" no_staging "$R"

# ---- restore: a snapshot that recorded work in progress is never restored ---------------------
# Its imports, storage operations or verify runs would be resumed against tier files that moved on
# since (app.h "restore reconcile"): refused before anything is staged, also by validate.
n=0
for case in "live op|$LIVE_OP" \
    "running import|INSERT INTO imports(seq, import_id, source, dest_folder, state, created_at) VALUES(1, 'i_00001', '/x', '', 'running', $NOW_SQL)" \
    "paused verify|INSERT INTO verify_runs(depth, roles, state, created_at, updated_at) VALUES('deep', 'picked,working', 'paused', $NOW_SQL, $NOW_SQL)" \
    "unstored import|UPDATE assets SET import_id = 'i_00001' WHERE id = 1" \
    "blocked op|$LIVE_OP; UPDATE ops SET state = 'blocked'"; do
  n=$((n + 1))
  name=okphotos-2026100${n}T000000Z.db.gz
  craft "$S" "$name" "${case#*|}" || fail "crafting ${case%%|*}"
  job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$name\"}"
  check "snapshot with a ${case%%|*}: refused ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && case "$2" in snapshot_invalid:*"work in progress"*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
  check "snapshot with a ${case%%|*}: nothing staged" sh -c '[ ! -e "$1" ] && ! ls "$2"/state/snapshots/restore-* >/dev/null 2>&1' _ "$(journal "$R")" "$R"
done
get "/api/backup/snapshots?validate=1"
check "validate flags a snapshot with work in progress" sh -c 'jq -e ".snapshots[] | select(.name == \"okphotos-20261001T000000Z.db.gz\") | .valid == false and (.error.message | test(\"work in progress\"))" "$1" >/dev/null' _ "$W/body"
rm -f "$R"/backup/catalog/okphotos-202610*.db.gz
get /api/backup
check "refused snapshots: nothing pending, catalog unchanged" sh -c '[ "$1" = null ] && [ "$2" = 25 ]' _ "$(jb .restore_pending)" "$(sql "$R" 'SELECT count(*) FROM assets')"
check "refused snapshots: writes still allowed" sh -c 'curl -q --noproxy 127.0.0.1 -sS -o /dev/null -w "%{http_code}" -X PUT -H "X-OKPhotos: 1" -H "Content-Type: application/json" --data-binary "{}" "$1/api/settings" | grep -qx 200' _ "$URL"

# ---- restore: installed live by the same process (no restart) -----------------------------------
# restore BODY: POST /api/backup/restore and wait for the job; a restore waits for no job, so a
# 409 job_running (the reconcile verify of the last install still ending) is tried again.
restore() {
  _n=0
  while :; do
    post /api/backup/restore "$1"
    [ "$ST" = 409 ] && [ "$(jb .error)" = job_running ] && [ $_n -lt 200 ] || break
    _n=$((_n + 1)); sleep 0.05
  done
  if [ "$ST" = 202 ]; then RJ=$(jb .job_id); wait_job "$RJ"; else JSTATE="http-$ST" JMSG=$(head -c 300 "$W/body"); fi
}
stop
sql "$R" "DELETE FROM assets WHERE id > 5; UPDATE settings SET value = json_set(value, '\$.verify', 'size') WHERE key = 'config'"
check "live catalog changed" assets_are "$R" 5
start "$R" || fail "restart before the restore"
DPID=$PID DURL=$URL
get /api/status
check "before the restore: the daemon serves 5 assets" eq "$(jb .library.assets)" 5
restore "{\"replace\":true,\"snapshot\":\"$S\"}"
check "restore job done ($JSTATE: $JMSG)" eq "$JSTATE" done
check "result: a success asks for no restart" eq "$(jm 'has("restart_required")')" false
check "result: library_id is the root's" eq "$(jm .library_id)" "$LIB"
check "result: snapshot and assets" sh -c '[ "$1" = "$2" ] && [ "$3" = 25 ]' _ "$(jm .snapshot.name)" "$S" "$(jm .assets)"
check "the same process serves on (same pid, same endpoint)" sh -c 'kill -0 "$1" && [ "$1" = "$2" ] && [ "$3" = "$4" ]' _ "$DPID" "$PID" "$DURL" "$URL"
check "the job is still the restore job after the swap" sh -c '[ "$1" = restore ]' _ "$(jb .job.kind)"
check "installed: 25 assets in the catalog file" assets_are "$R" 25
get /api/status
check "installed: the running daemon serves 25 assets" sh -c '[ "$1" = 200 ] && [ "$2" = 25 ]' _ "$ST" "$(jb .library.assets)"
check "installed: journal gone" [ ! -e "$(journal "$R")" ]
check "installed: no staging" no_staging "$R"
check "installed: previous catalog kept beside" eq "$(n_replaced "$R")" 1
check "installed: no -wal/-shm left beside the previous catalog" sh -c '! ls "$1"/state/catalog/okphotos.db.replaced-*-wal "$1"/state/catalog/okphotos.db.replaced-*-shm >/dev/null 2>&1' _ "$R"
check "installed: integrity ok" integrity_ok "$R"
check "installed: library_id is the root's" eq "$(sql "$R" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
check "installed: reconcile flag" eq "$(sql "$R" "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 1
check "installed: snapshot row ok" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name = '$S' AND state = 'ok'")" 1
check "installed: settings kept (keep_settings default)" eq "$(sql "$R" "SELECT json_extract(value, '\$.verify') FROM settings WHERE key = 'config'")" size
REPL=$(ls "$R/state/catalog" | grep '^okphotos\.db\.replaced-' | head -n 1)
check "the replaced catalog is the previous one" eq "$(sqlite3 "$R/state/catalog/$REPL" 'SELECT count(*) FROM assets')" 5
get /api/backup
check "GET /api/backup: last_restore installed, nothing pending" sh -c '[ "$1" = 200 ] && jq -e ".last_restore.state == \"installed\" and .last_restore.snapshot == \"$3\" and .restore_pending == null and .reconcile_needed.snapshot == \"$3\"" "$2" >/dev/null' _ "$ST" "$W/body" "$S"
get /api/settings
check "the running daemon reads the kept settings from the restored catalog" eq "$(jb .verify)" size
# Edits made by the same process after the restore land in the restored catalog.
post /api/assets/marks '{"ids":[25],"rating":4}'
check "after the restore: an edit of a restored asset is accepted" st_is 200
check "... and is in the restored catalog" eq "$(sql "$R" 'SELECT rating FROM assets WHERE id = 25')" 4
put /api/settings '{"transfers_per_root":3}'
check "after the restore: settings are written" st_is 200
check "... into the restored catalog" eq "$(sql "$R" "SELECT json_extract(value, '\$.transfers_per_root') FROM settings WHERE key = 'config'")" 3
stop
check "the previous catalog was not written after it was replaced" eq "$(sqlite3 "$R/state/catalog/$REPL" 'SELECT count(*) FROM assets')" 5
start "$R" || fail "a new process opens the restored catalog: $(tail -3 "$W/log")"
get /api/status
check "a new process: 25 assets and the edit" sh -c '[ "$1" = 25 ] && [ "$2" = 4 ]' _ "$(jb .library.assets)" "$(sql "$R" 'SELECT rating FROM assets WHERE id = 25')"

# keep_settings false: the snapshot's settings
restore "{\"replace\":true,\"snapshot\":\"$S\",\"keep_settings\":false}"
check "restore keep_settings=false done ($JSTATE: $JMSG)" eq "$JSTATE" done
check "snapshot settings taken" eq "$(sql "$R" "SELECT ifnull(json_extract(value, '\$.verify'), 'hash') FROM settings WHERE key = 'config'")" hash
get /api/settings
check "... and served by the running daemon" eq "$(jb .verify)" hash

# snapshot null: manifest gone, newest file damaged -> the newest valid one; then an older copy.
OLD=okphotos-20261101T000000Z.db.gz NEWEST=okphotos-29990101T000000Z.db.gz
cp "$R/backup/catalog/$S" "$R/backup/catalog/$OLD"
head -c 300 "$R/backup/catalog/$S" > "$R/backup/catalog/$NEWEST"
cp "$R/backup/catalog/latest.json" "$W/latest.json"
rm -f "$R/backup/catalog/latest.json"
restore '{"replace":true,"snapshot":null}'
check "restore null skips the damaged newest ($JSTATE: $JMSG)" sh -c '[ "$1" = done ] && [ "$2" = "$3" ]' _ "$JSTATE" "$(jm .snapshot.name)" "$S"
cp "$R/backup/catalog/$S" "$W/s.gz"
head -c 400 "$W/s.gz" > "$R/backup/catalog/$S"
restore '{"replace":true}'
check "restore null falls back to an older copy ($JSTATE: $JMSG)" sh -c '[ "$1" = done ] && [ "$2" = "$3" ]' _ "$JSTATE" "$(jm .snapshot.name)" "$OLD"
check "older copy installed" assets_are "$R" 25
get /api/status
check "older copy served" eq "$(jb .library.assets)" 25
cp "$W/s.gz" "$R/backup/catalog/$S"
cp "$W/latest.json" "$R/backup/catalog/latest.json"
rm -f "$R/backup/catalog/$NEWEST" "$R/backup/catalog/$OLD"
stop

# ---- a staged copy that fails its checks is never installed (HOOKS_BIN) ---------------------------
# The install checks the staged copy again right before it swaps (the checks a start runs on a
# journal a crash left). hold_restore ROOT: 7 assets in the catalog, then the hooks daemon holds
# the restore of $S at hold point 32: staged and journaled, the library quiet, nothing swapped.
# release: lets it go on and waits for the job; the daemon keeps running.
hold_restore() {
  sql "$1" "DELETE FROM assets WHERE id > 7"
  HOLD32="$W/hold32"; : > "$HOLD32"; log_mark
  USE=$HOOKS; start "$1" BK_HOLD_AT=32 BK_HOLD_FILE="$HOLD32" || { USE=; fail "start to hold a restore"; return 1; }; USE=
  _n=0
  while :; do
    post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
    [ "$ST" = 409 ] && [ $_n -lt 200 ] || break
    _n=$((_n + 1)); sleep 0.05
  done
  [ "$ST" = 202 ] || { fail "restore to hold: HTTP $ST"; return 1; }
  RJ=$(jb .job_id)
  log_wait "test hold point 32" && [ -f "$(journal "$1")" ]
}
release() { rm -f "$HOLD32"; wait_job "$RJ"; }
# refused WHAT PATTERN: the held restore was refused by the install's checks; the same process
# serves the catalog it served before, and writes.
refused() {
  check "$1: the job failed ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && case "$2" in snapshot_invalid:*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
  check "$1: not installed" assets_are "$R" 7
  check "$1: journal gone" [ ! -e "$(journal "$R")" ]
  check "$1: no staging left" no_staging "$R"
  check "$1: nothing moved aside" eq "$(n_replaced "$R")" "$before"
  get /api/backup
  check "$1: last_restore rejected" sh -c 'jq -e ".last_restore.state == \"rejected\" and (.last_restore.message | test(\"$2\")) and .restore_pending == null" "$1" >/dev/null' _ "$W/body" "$2"
  get /api/status
  check "$1: the same process serves the unchanged catalog" sh -c '[ "$1" = 200 ] && [ "$2" = 7 ]' _ "$ST" "$(jb .library.assets)"
  put /api/settings '{}'
  check "$1: writes are served again" st_is 200
}
if [ -n "$HOOKS" ]; then
  before=$(n_replaced "$R")
  if hold_restore "$R"; then
    get /api/status
    check "while installing: requests that read the catalog get 503" err_is 503 unavailable
    get "/api/jobs/$RJ"
    check "while installing: the job is still served" sh -c '[ "$1" = 200 ] && [ "$2" = running ]' _ "$ST" "$(jb .job.state)"
    F="$R/$(staged_of "$R")"
    flip_byte "$F" 100
    release
    refused "tampered copy" "does not match"
    check "tampered copy: removed" [ ! -e "$F" ]
  else
    fail "tampered copy: the restore was not held after its journal"
  fi
  stop

  if hold_restore "$R"; then
    F="$R/$(staged_of "$R")"
    mv "$F" "$W/outside.db"
    OSHA=$(sha256sum "$W/outside.db" | cut -c1-64)
    ln -s "$W/outside.db" "$F"
    release
    refused "symlinked copy" "private regular file"
    check "symlinked copy: the link is gone" sh -c '[ ! -e "$1" ] && [ ! -L "$1" ]' _ "$F"
    check "symlinked copy: its target untouched" eq "$(sha256sum "$W/outside.db" | cut -c1-64)" "$OSHA"
  else
    fail "symlinked copy: the restore was not held after its journal"
  fi
  stop

  if hold_restore "$R"; then
    F="$R/$(staged_of "$R")"
    sqlite3 "$F" "PRAGMA journal_mode=DELETE; UPDATE settings SET value = 'ffffffffffffffffffffffffffffffff' WHERE key = 'library_id'" > /dev/null
    H=$(sha256sum "$F" | cut -c1-64) Z=$(wc -c < "$F" | tr -d ' ')
    jq -c --arg h "$H" --argjson z "$Z" '.staged_sha256 = $h | .staged_size = $z' "$(journal "$R")" > "$W/j" && cat "$W/j" > "$(journal "$R")"
    release
    refused "other library with a matching hash" "library"
  else
    fail "other library: the restore was not held after its journal"
  fi
  stop

  # A staged copy that records work in progress (changed with a matching hash): never installed.
  if hold_restore "$R"; then
    F="$R/$(staged_of "$R")"
    sqlite3 "$F" "PRAGMA journal_mode=DELETE; $LIVE_OP" > /dev/null
    H=$(sha256sum "$F" | cut -c1-64) Z=$(wc -c < "$F" | tr -d ' ')
    jq -c --arg h "$H" --argjson z "$Z" '.staged_sha256 = $h | .staged_size = $z' "$(journal "$R")" > "$W/j" && cat "$W/j" > "$(journal "$R")"
    release
    refused "staged copy with work in progress" "work in progress"
    check "staged copy with work in progress: no op came in" eq "$(sql "$R" "SELECT count(*) FROM ops")" 0
  else
    fail "staged copy with work in progress: the restore was not held after its journal"
  fi
  stop
else
  skip "staged copies that fail the install's checks: HOOKS_BIN is not set"
  sql "$R" "DELETE FROM assets WHERE id > 7"
fi

# ---- fail closed: refused starts --------------------------------------------------------------
printf '{"format":"okphotos-native-restore","version":1}' > "$(journal "$R")"
run_fg "$R" "$BIN"
check "invalid journal: start refused (1)" eq "$RC" 1
printf '{"format":"okphotos-native-restore","version":1,"phase":"staged","snapshot":"%s","at":"x","sha256":"%s","size":1,"schema":1,"assets":1,"staged":"state/../../../etc/x","replaced":"","staged_sha256":"%s","staged_size":1,"library_id":"%s","staged_at":"x","keep_settings":true,"prev_config":null}' \
  "$S" "$SHA" "$SHA" "$LIB" > "$(journal "$R")"
run_fg "$R" "$BIN"
check "escaping journal: start refused (1)" eq "$RC" 1
check "refused starts left the catalog" assets_are "$R" 7
# A journal of the earlier live restore whose swap never happened: only the journal goes.
printf '{"format":"okphotos-native-restore","version":1,"snapshot":"okphotos-20000101T000000Z.db.gz","at":"2000-01-01T00:00:00Z","sha256":"%s","size":1,"schema":1,"assets":1,"staged":"state/snapshots/restore-gone.db","replaced":"state/catalog/okphotos.db.replaced-gone","keep_settings":true,"prev_config":null}' \
  "$SHA" > "$(journal "$R")"
check "undone legacy journal: the daemon starts" start "$R"
check "undone legacy journal: removed" [ ! -e "$(journal "$R")" ]
check "undone legacy journal: no install" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name = 'okphotos-20000101T000000Z.db.gz'")" 0
check "undone legacy journal: catalog unchanged" assets_are "$R" 7
stop
mv "$R/state/snapshots" "$W/snapshots.real"
ln -s "$W/snapshots.real" "$R/state/snapshots"
run_fg "$R" "$BIN"
check "state/snapshots a symlink: start refused (1)" eq "$RC" 1
rm -f "$R/state/snapshots"
mv "$W/snapshots.real" "$R/state/snapshots"
mv "$(cat_of "$R")" "$W/cat.db"
run_fg "$R" "$BIN"
check "no catalog and no journal: start refused (1)" eq "$RC" 1
mv "$W/cat.db" "$(cat_of "$R")"

# ---- a restored catalog: work from before the restore is never resumed -------------------------
check "restored root carries the reconcile flag with a baseline" eq "$(sql "$R" "SELECT json_type(value, '\$.baseline.ops') || json_type(value, '\$.baseline.verify_runs') FROM settings WHERE key = 'restore.reconcile_needed'")" integerinteger
BASE_OPS=$(sql "$R" "SELECT json_extract(value, '\$.baseline.ops') FROM settings WHERE key = 'restore.reconcile_needed'")
sql "$R" "$LIVE_OP"
OPID=$(sql "$R" "SELECT max(id) FROM ops")
check "an operation queued after the restore is above the baseline" [ "$OPID" -gt "$BASE_OPS" ]
check "work queued after the restore: the daemon starts" start "$R"
get /api/backup
check "GET /api/backup: reconcile_needed" sh -c 'jq -e ".reconcile_needed.baseline.ops == ($2 | tonumber) and (.reconcile_needed.snapshot | type) == \"string\"" "$1" >/dev/null' _ "$W/body" "$BASE_OPS"
sleep 0.5
check "the held operation did not run" eq "$(sql "$R" "SELECT state FROM ops WHERE id = $OPID")" queued
post /api/storage/ops/retry '{"all_failed":true}'
check "retry while reconcile is needed: 409 reconcile_needed" err_is 409 reconcile_needed
stop
# A flag without a baseline (an earlier build installed it): all recorded work counts as older.
sql "$R" "UPDATE settings SET value = '{\"snapshot\":\"$S\",\"restored_at\":\"2026-12-01T00:00:00Z\"}' WHERE key = 'restore.reconcile_needed'"
log_mark
run_fg "$R" "$BIN"
check "flag without a baseline and a queued op: start refused (1)" eq "$RC" 1
check "refused start says why" log_wait "records work in progress"
check "refused start: the op is kept" eq "$(sql "$R" "SELECT state FROM ops WHERE id = $OPID")" queued
check "refused start: the flag is kept, unchanged" eq "$(sql "$R" "SELECT json_type(value, '\$.baseline') IS NULL FROM settings WHERE key = 'restore.reconcile_needed'")" 1
sql "$R" "UPDATE ops SET state = 'cancelled' WHERE id = $OPID"
check "flag without a baseline, no work: the daemon starts" start "$R"
check "the baseline was recorded" eq "$(sql "$R" "SELECT json_extract(value, '\$.baseline.ops') FROM settings WHERE key = 'restore.reconcile_needed'")" "$OPID"
check "the flag stays" eq "$(reconcile_flag "$R")" 1
stop

# ---- crash recovery (HOOKS_BIN) -----------------------------------------------------------------
if [ -n "$HOOKS" ]; then
  # Crash in the restore job right after the journal: the next start installs.
  sql "$R" "DELETE FROM assets WHERE id > 7"
  USE=$HOOKS; start "$R" BK_CRASH_AT=19 || fail "hooks daemon starts"; USE=
  _n=0
  while :; do
    post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
    [ "$ST" = 409 ] && [ $_n -lt 200 ] || break
    _n=$((_n + 1)); sleep 0.05
  done
  wait_exit
  check "crash 19: the daemon ended at the crash point ($RC)" eq "$RC" 77
  check "crash 19: journal staged" eq "$(jq -r .phase "$(journal "$R")" 2>/dev/null)" staged
  check "crash 19: catalog untouched" assets_are "$R" 7
  check "crash 19: next start installs" start "$R"
  check "crash 19: restored" assets_are "$R" 25
  stop
  # Crashes during the live install (the same points a start's install has): the next start
  # completes it.
  for n in 20 21 22 23; do
    sql "$R" "DELETE FROM assets WHERE id > 7"
    USE=$HOOKS; start "$R" BK_CRASH_AT=$n || fail "hooks daemon starts ($n)"; USE=
    _n=0
    while :; do
      post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
      [ "$ST" = 409 ] && [ $_n -lt 200 ] || break
      _n=$((_n + 1)); sleep 0.05
    done
    wait_exit
    check "crash $n: the daemon ended at the crash point ($RC)" eq "$RC" 77
    check "crash $n: journal kept" [ -f "$(journal "$R")" ]
    [ "$n" = 21 ] && check "crash 21: catalog moved aside (no catalog file)" [ ! -e "$(cat_of "$R")" ]
    check "crash $n: next start recovers" start "$R"
    check "crash $n: restored (25 assets)" assets_are "$R" 25
    check "crash $n: journal gone" [ ! -e "$(journal "$R")" ]
    check "crash $n: no staging" no_staging "$R"
    check "crash $n: integrity" integrity_ok "$R"
    check "crash $n: reconcile flag" eq "$(sql "$R" "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 1
    check "crash $n: snapshot row ok" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name = '$S' AND state = 'ok'")" 1
    get /api/backup
    check "crash $n: last_restore installed" eq "$(jb .last_restore.state)" installed
    stop
  done
  # Backup crashes: the manifest never names a missing or partial snapshot.
  for n in 10 11 12; do
    sleep 1.1
    USE=$HOOKS; start "$R" BK_CRASH_AT=$n || fail "hooks daemon starts ($n)"; USE=
    post /api/backup/run '{}'
    wait_exit
    check "backup crash $n: ended at the crash point ($RC)" eq "$RC" 77
    m=$(manifest_snap "$R")
    check "backup crash $n: manifest names an intact snapshot" sh -c '[ -z "$2" ] || gzip -t "$1/backup/catalog/$2"' _ "$R" "$m"
    start "$R" || fail "start after backup crash $n"
    sleep 1.1
    job /api/backup/run '{}'
    check "backup crash $n: next backup succeeds ($JMSG)" eq "$JSTATE" done
    check "backup crash $n: no staging" eq "$(ls -A "$R/state/snapshots")" ""
    check "backup crash $n: no local rows" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE state = 'local'")" 0
    stop
  done
  S=$(manifest_snap "$R")
else
  skip "crash points 10-12 and 19-23: HOOKS_BIN is not set"
fi

# ---- retention, empty catalog, missing backup root ---------------------------------------------
start "$R" || fail "start for retention"
put /api/settings '{"backup":{"retention":{"daily":3,"weekly":0,"monthly":0}}}'
check "retention settings" st_is 200
for d in 01 02 03 04 05 06; do cp "$R/backup/catalog/$S" "$R/backup/catalog/okphotos-202001${d}T000000Z.db.gz"; done
cp "$R/backup/catalog/$S" "$R/backup/catalog/okphotos-20200106T120000Z.db.gz"
sleep 1.1
job /api/backup/run '{}'
check "retention run done ($JMSG)" eq "$JSTATE" done
check "retention result fits a job message" sh -c 'printf "%s" "$1" | jq -e . >/dev/null' _ "$JMSG"
check "retention kept 3 days" eq "$(ls "$R/backup/catalog" | grep -c '^okphotos-.*\.db\.gz$')" 3
check "manifest's snapshot kept" [ -f "$R/backup/catalog/$(manifest_snap "$R")" ]
check "rows follow the root" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name LIKE 'okphotos-202001%'")" 0
stop
sql "$R" "DELETE FROM assets"
start "$R" || fail "start with an empty catalog"
sleep 1.1
job /api/backup/run '{}'
check "empty catalog over a non-empty backup: refused" sh -c '[ "$1" = failed ] && case "$2" in conflict:*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
stop

R3="$W/r3"
new_root "$R3"
start "$R3" || fail "start r3"
rmdir "$R3/backup"
job /api/backup/run '{}'
check "no backup root: job failed root_offline" sh -c '[ "$1" = failed ] && case "$2" in root_offline:*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
get /api/backup/snapshots
check "no backup root: listing 503" err_is 503 root_offline
check "no backup root: not created" [ ! -e "$R3/backup" ]
check "no backup root: nothing staged" eq "$(ls -A "$R3/state/snapshots" 2>/dev/null)" ""
mkdir -m 700 "$R3/backup"
stop

# ---- the reconcile after a restore: storage actions held until a clean verify of both roots ---------
R4="$W/r4"
new_root "$R4"
WR4=$R4/originals/w PR4=$R4/originals/p
mkdir -p "$WR4/2026" "$PR4"
start "$R4" || fail "start r4"
put /api/storage/roots "{\"working\":\"$WR4\",\"picked\":\"$PR4\",\"backup\":\"$R4/backup\",\"create_markers\":true}"
check "r4: tier roots set" st_is 200
for _p in $(jb '.probe_jobs[]?.job_id // empty'); do wait_job "$_p"; done
printf p > "$WR4/2026/.X.JPG.part-99999"
job /api/storage/verify '{"depth":"quick"}'
check "r4: verify before the backup finds the leftover part" sh -c '[ "$1" = done ] && printf "%s" "$2" | jq -e ".findings.leftover_part == 1 and (.plan_id | type) == \"string\"" >/dev/null' _ "$JSTATE" "$JMSG"
RP1=$(jm .plan_id)
job /api/backup/run '{}'
check "r4: backup done" eq "$JSTATE" done
S4=$(manifest_snap "$R4")
# The install with the picked root away: no reconcile verify can start, the flag holds storage.
mv "$PR4" "$PR4.away"
log_mark
restore "{\"replace\":true,\"snapshot\":\"$S4\"}"
check "r4: restore installed live ($JSTATE: $JMSG)" eq "$JSTATE" done
check "r4: no verify job in the result while a tier root is offline" eq "$(jm .verify_job_id)" null
check "r4: no reconcile verify while a tier root is offline" log_wait "a tier root is not online"
check "r4: flag set after the install" eq "$(reconcile_flag "$R4")" 1
get /api/backup
check "r4: GET /api/backup reconcile_needed (snapshot, baseline)" sh -c 'jq -e ".reconcile_needed.snapshot == \"$2\" and .reconcile_needed.baseline.verify_runs == 1" "$1" >/dev/null' _ "$W/body" "$S4"
post /api/storage/apply "{\"plan_id\":\"$RP1\",\"kinds\":[\"remove_part\"]}"
check "r4: the repair plan of a verify from before the restore: 409 reconcile_needed" err_is 409 reconcile_needed
check "r4: the part is still there" [ -f "$WR4/2026/.X.JPG.part-99999" ]
check "r4: no batch was recorded" eq "$(sql "$R4" "SELECT count(*) FROM batches")" 0
stop
mv "$PR4.away" "$PR4"
log_mark
start "$R4" || fail "r4: restart with both roots"
check "r4: the reconcile verify starts by itself (both roots online)" log_wait "quick verify of both tier roots started"
VJ=$(tail -n +"$((LOGN + 1))" "$W/log" | sed -n 's/.*quick verify of both tier roots started (job \([0-9]*\)).*/\1/p' | head -n 1)
wait_job "$(printf 'j_%05d' "${VJ:-0}")"
check "r4: the reconcile verify ended ($JSTATE)" eq "$JSTATE" done
check "r4: it finds the part and holds storage" log_wait "NOT reconciled"
check "r4: flag kept after a verify with findings" eq "$(reconcile_flag "$R4")" 1
post /api/storage/apply "{\"plan_id\":\"$RP1\",\"kinds\":[\"remove_part\"]}"
check "r4: the old repair plan stays refused" sh -c '[ "$1" = 409 ] && jq -e ".error == \"reconcile_needed\" or .error == \"plan_stale\"" "$2" >/dev/null' _ "$ST" "$W/body"
post /api/storage/trash/empty '{"confirm":true}'
check "r4: empty trash held: 409 reconcile_needed" err_is 409 reconcile_needed
post /api/storage/ops/retry '{"all_failed":true}'
check "r4: retry held: 409 reconcile_needed" err_is 409 reconcile_needed
post /api/import '{"scan_id":"s_00001"}'
check "r4: import held: 409 reconcile_needed" err_is 409 reconcile_needed
post /api/import/in-place '{"folder":"2026"}'
check "r4: add in place held: 409 reconcile_needed" err_is 409 reconcile_needed
RP2=$(sql "$R4" "SELECT plan_id FROM verify_runs WHERE id = 2")
check "r4: the reconcile verify made a repair plan" [ -n "$RP2" ]
job /api/storage/apply "{\"plan_id\":\"$RP2\",\"kinds\":[\"remove_part\"]}"
check "r4: its repair plan runs while held ($JSTATE: $JMSG)" eq "$JSTATE" done
check "r4: the part is removed" [ ! -e "$WR4/2026/.X.JPG.part-99999" ]
job /api/storage/verify '{"depth":"quick","roles":["working"]}'
check "r4: a clean verify of one root" sh -c '[ "$1" = done ] && printf "%s" "$2" | jq -e "([.findings[]] | add // 0) == 0" >/dev/null' _ "$JSTATE" "$JMSG"
check "r4: one root is not a reconcile: flag kept" eq "$(reconcile_flag "$R4")" 1
log_mark
job /api/storage/verify '{"depth":"quick"}'
check "r4: a clean verify of both roots" sh -c '[ "$1" = done ] && printf "%s" "$2" | jq -e "([.findings[]] | add // 0) == 0 and .complete" >/dev/null' _ "$JSTATE" "$JMSG"
check "r4: reconciled: flag cleared" eq "$(reconcile_flag "$R4")" 0
check "r4: the log says so" log_wait "the restore is reconciled"
get /api/backup
check "r4: GET /api/backup reconcile_needed null" eq "$(jb .reconcile_needed)" null
post /api/import '{"scan_id":"s_00001"}'
check "r4: import no longer held (unknown scan)" sh -c '[ "$1" != 409 ] && [ "$1" != 503 ]' _ "$ST"
post /api/storage/trash/empty '{"confirm":true}'
check "r4: empty trash no longer held" st_is 202
wait_job "$(jb .job_id)"
check "r4: empty trash done" eq "$JSTATE" done
stop

# ---- the install is atomic with the writers (HOOKS_BIN) -------------------------------------------
if [ -n "$HOOKS" ]; then
  R5="$W/r5"
  new_root "$R5"
  seed "$R5" 3
  sql "$R5" "INSERT INTO ops(kind, src_root, src, step, state, created_at, updated_at, last_error) VALUES('remove_part', 'working', '2026/.x.part-1', 'remove', 'failed', $NOW_SQL, $NOW_SQL, '{\"error\":\"io_error\",\"message\":\"seeded\"}')"
  OP5=$(sql "$R5" "SELECT max(id) FROM ops")
  HOLD=$W/bk.hold RHOLD=$W/runner.hold
  USE=$HOOKS; start "$R5" BK_HOLD_AT=30 BK_HOLD_FILE="$HOLD" OKPHOTOS_TEST_RUNNER_HOLD="$RHOLD" || fail "r5 starts"; USE=
  job /api/backup/run '{}'
  check "r5: backup done" eq "$JSTATE" done
  S5=$(manifest_snap "$R5")
  # A storage_ops job that starts after the restore's first check (hold point 30) is seen by its
  # last check: not staged, the gate opens again.
  : > "$HOLD"; : > "$RHOLD"; log_mark
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S5\"}"
  RJ=$(jb .job_id)
  check "r5: restore job held before the gate closes" log_wait "test hold point 30"
  post /api/storage/ops/retry "{\"ids\":[$OP5]}"
  check "r5: a retry starts storage_ops meanwhile" sh -c '[ "$1" = 200 ] && jq -e ".retried == 1" "$2" >/dev/null' _ "$ST" "$W/body"
  rm -f "$HOLD"
  wait_job "$RJ"
  check "r5: restore refused by its last check (storage_ops) ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && case "$2" in job_running:*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
  check "r5: not staged: no journal" [ ! -e "$(journal "$R5")" ]
  check "r5: not staged: no staged copy" no_staging "$R5"
  post /api/backup/run '{"x":1}'
  check "r5: the gate is open again (a write is answered, not 503)" err_is 400 invalid_json
  get /api/backup
  check "r5: nothing pending" eq "$(jb .restore_pending)" null
  # The first check also sees storage_ops (it was missing from the writers).
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S5\"}"
  check "r5: restore while storage_ops runs: 409 job_running" err_is 409 job_running
  rm -f "$RHOLD"
  stop
  sql "$R5" "UPDATE ops SET state = 'failed' WHERE id = $OP5"

  # Inside the window (hold point 31: the library is quiet) writes are refused, writer jobs not
  # submitted and requests that read the catalog wait outside (503); the jobs and the event
  # stream are served. Then the restore is installed and everything is served again, by the same
  # process.
  USE=$HOOKS; start "$R5" BK_HOLD_AT=31 BK_HOLD_FILE="$HOLD" || fail "r5 restarts"; USE=
  P5=$PID
  : > "$HOLD"; log_mark
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S5\"}"
  RJ=$(jb .job_id)
  check "r5: restore job held with the library quiet" log_wait "test hold point 31"
  put /api/settings '{"verify":"hash"}'
  check "r5: write while installing: 503 unavailable" err_is 503 unavailable
  check "r5: ... saying the catalog is being replaced" sh -c 'jq -e ".message | test(\"restore in progress\")" "$1" >/dev/null' _ "$W/body"
  post /api/storage/ops/retry "{\"ids\":[$OP5]}"
  check "r5: retry while installing: 503" err_is 503 unavailable
  get /api/status
  check "r5: a catalog read while installing: 503 unavailable" err_is 503 unavailable
  get /api/assets
  check "r5: the asset list while installing: 503 unavailable" err_is 503 unavailable
  get "/api/jobs/$RJ"
  check "r5: the restore job is served while installing" sh -c '[ "$1" = 200 ] && [ "$2" = running ]' _ "$ST" "$(jb .job.state)"
  get /api/jobs
  check "r5: the job list is served while installing" st_is 200
  get /
  check "r5: the UI is served while installing" st_is 200
  check "r5: the refused retry changed nothing" eq "$(sql "$R5" "SELECT state FROM ops WHERE id = $OP5")" failed
  rm -f "$HOLD"
  wait_job "$RJ"
  check "r5: restore installed after the window ($JSTATE: $JMSG)" eq "$JSTATE" done
  check "r5: same process" sh -c 'kill -0 "$1" && [ "$1" = "$2" ]' _ "$P5" "$PID"
  put /api/settings '{"verify":"hash"}'
  check "r5: installed: writes are served again" st_is 200
  get /api/backup
  check "r5: installed" sh -c '[ "$1" = installed ] && [ "$2" = 3 ] && [ "$3" = null ]' _ "$(jb .last_restore.state)" "$(sql "$R5" 'SELECT count(*) FROM assets')" "$(jb .restore_pending)"
  stop

  # A write request that outlasts the drain wait: the restore is refused (not staged, nothing
  # deadlocks), the write completes, the gate opens again.
  USE=$HOOKS; start "$R5" BK_HOLD_AT=30 BK_HOLD_FILE="$HOLD" BK_DRAIN_MS=800 OKPHOTOS_TEST_SLOW_WRITE=/api/settings:4000 || fail "r5 slow start"; USE=
  : > "$HOLD"; log_mark
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S5\"}"
  RJ=$(jb .job_id)
  check "r5: held before the gate (slow write)" log_wait "test hold point 30"
  curl -q --noproxy 127.0.0.1 -sS --max-time 30 -o "$W/slow.body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' \
    -H 'Content-Type: application/json' --data-binary '{"verify":"size"}' "$URL/api/settings" > "$W/slow.code" 2>&1 &
  SLOW=$!
  sleep 1
  rm -f "$HOLD"
  wait_job "$RJ"
  check "r5: a slow write outlasts the drain: restore refused ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && case "$2" in job_running:*"in time"*) exit 0;; esac; exit 1' _ "$JSTATE" "$JMSG"
  wait "$SLOW"
  check "r5: the slow write completed (200)" eq "$(cat "$W/slow.code")" 200
  check "r5: its change is kept" eq "$(sql "$R5" "SELECT json_extract(value, '\$.verify') FROM settings WHERE key = 'config'")" size
  post /api/backup/run '{"x":1}'
  check "r5: the gate is open again after the timeout" err_is 400 invalid_json
  check "r5: no journal after the timeout" [ ! -e "$(journal "$R5")" ]
  stop

  # A write in progress when the gate closes is waited for: it commits before the journal.
  USE=$HOOKS; start "$R5" BK_HOLD_AT=30 BK_HOLD_FILE="$HOLD" OKPHOTOS_TEST_SLOW_WRITE=/api/settings:2000 || fail "r5 drain start"; USE=
  : > "$HOLD"; log_mark
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S5\"}"
  RJ=$(jb .job_id)
  check "r5: held before the gate (drain)" log_wait "test hold point 30"
  curl -q --noproxy 127.0.0.1 -sS --max-time 30 -o "$W/slow.body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' \
    -H 'Content-Type: application/json' --data-binary '{"verify":"hash"}' "$URL/api/settings" > "$W/slow.code" 2>&1 &
  SLOW=$!
  sleep 1
  rm -f "$HOLD"
  wait_job "$RJ"
  wait "$SLOW"
  check "r5: the restore waited for the write and was installed ($JSTATE: $JMSG)" eq "$JSTATE" done
  check "r5: the write in progress completed (200)" eq "$(cat "$W/slow.code")" 200
  check "r5: ... and its settings are the ones the restore kept" eq "$(sql "$R5" "SELECT json_extract(value, '\$.verify') FROM settings WHERE key = 'config'")" hash
  check "r5: journal gone" [ ! -e "$(journal "$R5")" ]
  stop

  # An end of the server loop that nobody asked for is a failure, and is logged.
  log_mark
  run_fg "$R5" "$HOOKS" OKPHOTOS_TEST_HOST_STOP_MS=300
  check "unrequested end of the server loop: exit status 1 ($RC)" eq "$RC" 1
  check "unrequested end of the server loop: logged" log_wait "ended without a stop request"
else
  skip "staging atomicity and server-loop checks: HOOKS_BIN is not set"
fi

# ---- requests keep coming while restores are installed live ---------------------------------------
# Readers and writers hammer the daemon through three restores in a row: every answer is a 200
# or the 503 of the closed gates (never a 500, never a hang), the process stays, and what is
# served afterwards is the restored catalog.
R6="$W/r6"
new_root "$R6"
seed "$R6" 40
start "$R6" || fail "start r6"
P6=$PID
job /api/backup/run '{}'
check "r6: backup done" eq "$JSTATE" done
S6=$(manifest_snap "$R6")
: > "$W/hammer"; : > "$W/hammer.codes"
hammer() { # N: one client looping until $W/hammer is removed
  while [ -e "$W/hammer" ]; do
    for _u in "GET /api/assets?limit=5" "GET /api/status" "GET /api/backup" "GET /api/folders"; do
      curl -q --noproxy 127.0.0.1 -g -sS --max-time 30 -o /dev/null -w "%{http_code} ${_u#* }\n" -X "${_u%% *}" "$URL${_u#* }"
    done
    curl -q --noproxy 127.0.0.1 -sS --max-time 30 -o /dev/null -w '%{http_code} marks\n' -X POST -H 'X-OKPhotos: 1' \
      -H 'Content-Type: application/json' --data-binary "{\"ids\":[$1],\"rating\":$1}" "$URL/api/assets/marks"
    curl -q --noproxy 127.0.0.1 -sS --max-time 30 -o /dev/null -w '%{http_code} settings\n' -X PUT -H 'X-OKPhotos: 1' \
      -H 'Content-Type: application/json' --data-binary '{}' "$URL/api/settings"
  done >> "$W/hammer.codes.$1" 2>&1
}
hammer 1 & H1=$!
hammer 2 & H2=$!
hammer 3 & H3=$!
for _k in 1 2 3; do
  restore "{\"replace\":true,\"snapshot\":\"$S6\"}"
  check "r6: restore $_k under load ($JSTATE: $JMSG)" eq "$JSTATE" done
done
sleep 0.3
rm -f "$W/hammer"
wait "$H1" "$H2" "$H3"
cat "$W"/hammer.codes.? > "$W/hammer.codes"
check "r6: the clients got answers" [ "$(grep -c '^200 ' "$W/hammer.codes")" -gt 20 ]
check "r6: every answer is 200 or 503 ($(cut -d' ' -f1 "$W/hammer.codes" | sort | uniq -c | tr -s ' \n' ' '))" sh -c '! grep -qv "^200 \|^503 " "$1"' _ "$W/hammer.codes"
check "r6: the same process served all of it" sh -c 'kill -0 "$1" && [ "$1" = "$2" ]' _ "$P6" "$PID"
get /api/status
check "r6: the restored catalog is served" sh -c '[ "$1" = 200 ] && [ "$2" = 40 ]' _ "$ST" "$(jb .library.assets)"
post /api/assets/marks '{"ids":[40],"rating":2}'
check "r6: an edit after the last restore" st_is 200
stop
check "r6: ... is in the catalog file" eq "$(sql "$R6" 'SELECT rating FROM assets WHERE id = 40')" 2
check "r6: three previous catalogs kept" eq "$(n_replaced "$R6")" 3
check "r6: integrity" integrity_ok "$R6"
check "r6: no journal, no staging" sh -c '[ ! -e "$1" ] && ! ls "$2"/state/snapshots/restore-* >/dev/null 2>&1' _ "$(journal "$R6")" "$R6"

echo "backup.sh: $PASSES passed, $FAILS failed, $SKIPS skipped"
[ "$FAILS" -eq 0 ]
