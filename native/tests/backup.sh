#!/bin/sh
# native/tests/backup.sh - backup, snapshots, settings, the staged restore and its install by the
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

# ---- restore: staged, then installed by the next start ----------------------------------------
stop
sql "$R" "DELETE FROM assets WHERE id > 5; UPDATE settings SET value = json_set(value, '\$.verify', 'size') WHERE key = 'config'"
check "live catalog changed" assets_are "$R" 5
start "$R" || fail "restart before the restore"
job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
check "restore job done ($JSTATE: $JMSG)" eq "$JSTATE" done
check "result: restart_required" eq "$(jm .restart_required)" true
check "result: library_id is the root's" eq "$(jm .library_id)" "$LIB"
check "result: snapshot and assets" sh -c '[ "$1" = "$2" ] && [ "$3" = 25 ] && [ "$4" = null ]' _ "$(jm .snapshot.name)" "$S" "$(jm .assets)" "$(jm .verify_job_id)"
check "journal written, phase staged" eq "$(jq -r .phase "$(journal "$R")" 2>/dev/null)" staged
ST_REL=$(staged_of "$R")
check "staged copy present" [ -f "$R/$ST_REL" ]
check "staged copy hash recorded" eq "$(sha256sum "$R/$ST_REL" | cut -c1-64)" "$(jq -r .staged_sha256 "$(journal "$R")")"
check "catalog not swapped while serving" assets_are "$R" 5
check "nothing moved aside while serving" eq "$(n_replaced "$R")" 0
get /api/backup
check "GET /api/backup: restore_pending" sh -c '[ "$1" = 200 ] && jq -e ".restore_pending.snapshot == \"$3\" and .restore_pending.restart_required" "$2" >/dev/null' _ "$ST" "$W/body" "$S"
put /api/settings '{"verify":"hash"}'
check "pending: PUT settings 503" err_is 503 unavailable
post /api/backup/run '{}'
check "pending: backup run 503" err_is 503 unavailable
post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
check "pending: a second restore is refused" sh -c '[ "$1" = 409 ] || [ "$1" = 503 ]' _ "$ST"
get /api/settings
check "pending: GET settings 200" st_is 200
get /api/status
check "pending: GET status 200" st_is 200
check "pending: catalog still unchanged" assets_are "$R" 5
check "pending: settings unchanged" eq "$(sql "$R" "SELECT json_extract(value, '\$.verify') FROM settings WHERE key = 'config'")" size
stop
start "$R" || fail "restart installs the restore: $(tail -3 "$W/log")"
check "installed: 25 assets" assets_are "$R" 25
check "installed: journal gone" [ ! -e "$(journal "$R")" ]
check "installed: no staging" no_staging "$R"
check "installed: previous catalog kept beside" eq "$(n_replaced "$R")" 1
check "installed: integrity ok" integrity_ok "$R"
check "installed: library_id is the root's" eq "$(sql "$R" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
check "installed: reconcile flag" eq "$(sql "$R" "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 1
check "installed: snapshot row ok" eq "$(sql "$R" "SELECT count(*) FROM backups WHERE name = '$S' AND state = 'ok'")" 1
check "installed: settings kept (keep_settings default)" eq "$(sql "$R" "SELECT json_extract(value, '\$.verify') FROM settings WHERE key = 'config'")" size
REPL=$(ls "$R/state/catalog" | grep '^okphotos\.db\.replaced-' | head -n 1)
check "the replaced catalog is the previous one" eq "$(sqlite3 "$R/state/catalog/$REPL" 'SELECT count(*) FROM assets')" 5
get /api/backup
check "GET /api/backup: last_restore installed" sh -c '[ "$1" = 200 ] && jq -e ".last_restore.state == \"installed\" and .last_restore.snapshot == \"$3\" and .restore_pending == null" "$2" >/dev/null' _ "$ST" "$W/body" "$S"
put /api/settings '{"verify":"size"}'
check "installed: writes allowed again" st_is 200

# keep_settings false: the snapshot's settings
job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\",\"keep_settings\":false}"
check "restore keep_settings=false staged" eq "$JSTATE" done
stop
start "$R" || fail "restart (keep_settings=false)"
check "snapshot settings taken" eq "$(sql "$R" "SELECT ifnull(json_extract(value, '\$.verify'), 'hash') FROM settings WHERE key = 'config'")" hash

# snapshot null: manifest gone, newest file damaged -> the newest valid one; then an older copy.
OLD=okphotos-20261101T000000Z.db.gz NEWEST=okphotos-29990101T000000Z.db.gz
cp "$R/backup/catalog/$S" "$R/backup/catalog/$OLD"
head -c 300 "$R/backup/catalog/$S" > "$R/backup/catalog/$NEWEST"
cp "$R/backup/catalog/latest.json" "$W/latest.json"
rm -f "$R/backup/catalog/latest.json"
job /api/backup/restore '{"replace":true,"snapshot":null}'
check "restore null skips the damaged newest" sh -c '[ "$1" = done ] && [ "$2" = "$3" ]' _ "$JSTATE" "$(jm .snapshot.name)" "$S"
stop
start "$R" || fail "restart (null)"
cp "$R/backup/catalog/$S" "$W/s.gz"
head -c 400 "$W/s.gz" > "$R/backup/catalog/$S"
job /api/backup/restore '{"replace":true}'
check "restore null falls back to an older copy" sh -c '[ "$1" = done ] && [ "$2" = "$3" ]' _ "$JSTATE" "$(jm .snapshot.name)" "$OLD"
stop
start "$R" || fail "restart (older copy)"
check "older copy installed" assets_are "$R" 25
cp "$W/s.gz" "$R/backup/catalog/$S"
cp "$W/latest.json" "$R/backup/catalog/latest.json"
rm -f "$R/backup/catalog/$NEWEST" "$R/backup/catalog/$OLD"
stop

# ---- a staged copy that fails its checks is never installed ------------------------------------
# stage ROOT: 7 assets in the catalog, then a staged restore of $S; the daemon is stopped after.
stage() {
  sql "$1" "DELETE FROM assets WHERE id > 7"
  start "$1" || { fail "start to stage"; return 1; }
  job /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
  [ "$JSTATE" = done ] || fail "staging ($JSTATE: $JMSG)"
  stop
  [ -f "$(journal "$1")" ]
}
before=$(n_replaced "$R")
stage "$R"
F="$R/$(staged_of "$R")"
flip_byte "$F" 100
check "tampered copy: the daemon starts" start "$R"
check "tampered copy: not installed" assets_are "$R" 7
check "tampered copy: journal gone" [ ! -e "$(journal "$R")" ]
check "tampered copy: removed" [ ! -e "$F" ]
check "tampered copy: nothing moved aside" eq "$(n_replaced "$R")" "$before"
get /api/backup
check "tampered copy: last_restore rejected" sh -c 'jq -e ".last_restore.state == \"rejected\" and (.last_restore.message | test(\"does not match\"))" "$1" >/dev/null' _ "$W/body"
stop

stage "$R"
F="$R/$(staged_of "$R")"
mv "$F" "$W/outside.db"
OSHA=$(sha256sum "$W/outside.db" | cut -c1-64)
ln -s "$W/outside.db" "$F"
check "symlinked copy: the daemon starts" start "$R"
check "symlinked copy: not installed" assets_are "$R" 7
check "symlinked copy: the link is gone" sh -c '[ ! -e "$1" ] && [ ! -L "$1" ]' _ "$F"
check "symlinked copy: its target untouched" eq "$(sha256sum "$W/outside.db" | cut -c1-64)" "$OSHA"
get /api/backup
check "symlinked copy: last_restore rejected" eq "$(jb .last_restore.state)" rejected
stop

stage "$R"
F="$R/$(staged_of "$R")"
sqlite3 "$F" "PRAGMA journal_mode=DELETE; UPDATE settings SET value = 'ffffffffffffffffffffffffffffffff' WHERE key = 'library_id'" > /dev/null
H=$(sha256sum "$F" | cut -c1-64) Z=$(wc -c < "$F" | tr -d ' ')
jq -c --arg h "$H" --argjson z "$Z" '.staged_sha256 = $h | .staged_size = $z' "$(journal "$R")" > "$W/j" && cat "$W/j" > "$(journal "$R")"
check "other library with a matching hash: the daemon starts" start "$R"
check "other library: not installed" assets_are "$R" 7
get /api/backup
check "other library: last_restore rejected (library)" sh -c 'jq -e ".last_restore.state == \"rejected\" and (.last_restore.message | test(\"library\"))" "$1" >/dev/null' _ "$W/body"
stop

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

# ---- crash recovery (HOOKS_BIN) -----------------------------------------------------------------
if [ -n "$HOOKS" ]; then
  # Crash in the restore job right after the journal: the next start installs.
  sql "$R" "DELETE FROM assets WHERE id > 7"
  USE=$HOOKS; start "$R" BK_CRASH_AT=19 || fail "hooks daemon starts"; USE=
  post /api/backup/restore "{\"replace\":true,\"snapshot\":\"$S\"}"
  wait_exit
  check "crash 19: the daemon ended at the crash point ($RC)" eq "$RC" 77
  check "crash 19: journal staged" eq "$(jq -r .phase "$(journal "$R")" 2>/dev/null)" staged
  check "crash 19: catalog untouched" assets_are "$R" 7
  check "crash 19: next start installs" start "$R"
  check "crash 19: restored" assets_are "$R" 25
  stop
  # Crashes during the install at start: the next start completes it.
  for n in 20 21 22 23; do
    stage "$R"
    run_fg "$R" "$HOOKS" BK_CRASH_AT=$n
    check "crash $n: the start ended at the crash point ($RC)" eq "$RC" 77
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

echo "backup.sh: $PASSES passed, $FAILS failed, $SKIPS skipped"
[ "$FAILS" -eq 0 ]
