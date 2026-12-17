#!/bin/bash
# native/tests/state_store_drain.sh - the wake-up of the storage runner on an existing Go library
# (okphotos-native --state DIR): every store operation an import queues is run by a storage_ops
# job without any later request, whatever the runner that was there is doing when it is queued.
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_store_drain.sh                (from the repository root;
#                                                           `make native-check` does this)
#
# The fault this guards against: storage_kick found the runner's slot taken and did nothing,
# while that runner had already found nothing to run (its last look was before the operation
# was committed) and was ending; the operation stayed queued until some later request kicked
# again (a restart, GET /api/storage/plan or /ops).
#
# No Go here: the tree is written the way okphotosd leaves it (as native/tests/state_import.sh).
# Every image is synthetic (build/okphotoctl export); nothing outside the scratch directory is
# read or written; only 127.0.0.1. The drain is watched in the catalog file only: no request
# that kicks the runner (GET /api/storage/plan, /ops) is made while waiting.
#
# Checks:
#   1. $BIN: STORE_DRAIN_ROUNDS (default 12) imports of two or three files each, one after the
#      other: after each import every operation ends without another request.
#   2. $HOOKS_BIN (OKPHOTOS_TEST_RUNNER_TRACE, st_ops.c): a runner kept at each point of its end
#      ("idle": nothing found, slot not given up; "exit": its function returns; "destroy": its
#      slot is torn down) while an import of two files queues its operations: they run (at
#      "exit" and "destroy" while the first runner is still there), exactly once each.
#   3. no spin: operations blocked by an offline root or failed for good are not run again by
#      kicks, the runner ends and stays ended (the trace does not grow), and they resume / stay
#      as the contract says; apply.policy manual: no batch, no operation other than the stores.
#   4. a stop of the daemon with a kick pending: nothing more is run, the operations are queued
#      at the next start and run there.
#   5. the writer gate: a restore is refused (job_running) while a runner is at any of the
#      points, also after it gave its slot up; while a restore installs no runner starts.
# Needs curl, jq, sqlite3, sha256sum.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
HOOKS_BIN=${HOOKS_BIN:?set HOOKS_BIN to the absolute path of okphotos-native-hooks}
[ -x "$BIN" ] || { echo "state_store_drain.sh: $BIN is not executable" >&2; exit 1; }
[ -x "$HOOKS_BIN" ] || { echo "state_store_drain.sh: $HOOKS_BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum; do
  command -v "$t" >/dev/null || { echo "state_store_drain.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "state_store_drain.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_store_drain.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")
ROUNDS=${STORE_DRAIN_ROUNDS:-12}

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-store-drain.XXXXXX") || exit 1
S=$(cd "$S" && pwd -P)
chmod 700 "$S"
SERVER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP= OKPHOTOS_IMPORT_KILL_AT=
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

# ---- a Go tree (as native/tests/state_import.sh), manual only: no apply policy, no scheduler ----
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_store_drain.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")
marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}
mkgo() { # T
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" \
    "$t/working" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '$t/picked'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  cat >"$t/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$t/working",
    "picked": "$t/picked",
    "backup": "$t/backup"
  },
  "settings": {
    "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
    "auto_demote": false,
    "verify": "hash",
    "transfers_per_root": 2,
    "watchdog_seconds": 30,
    "cache": {"originals_cap_bytes": 0, "previews_cap_bytes": 1000000000, "embedded_cap_bytes": 1000000000,
              "proxies_cap_bytes": 1000000000, "inbox_min_free_bytes": 1073741824},
    "backup": {"schedule": {"mode": "off", "at": "03:00", "interval_minutes": null, "after_apply": false},
               "retention": {"daily": 7, "weekly": 4, "monthly": 12}},
    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
  }
}
EOF
  chmod 600 "$t/state/config.json"
}

URL=
start() { # start [ENV=VALUE...] -- ARGS...: serve with $DAEMON (default $BIN), set URL
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  env ${envs[@]+"${envs[@]}"} "${DAEMON:-$BIN}" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $*: no URL: $(tail -5 "$S/d.err")"
  exit 1
}
stop() { # [NAME]: SIGTERM, a clean exit within 20 s
  local st=timeout
  kill -TERM "$SERVER" 2>/dev/null
  for _ in $(seq 200); do kill -0 "$SERVER" 2>/dev/null || { wait "$SERVER"; st=$?; break; }; sleep 0.1; done
  [ "$st" = timeout ] && kill -KILL "$SERVER" 2>/dev/null
  eq "${1:-stop}: exit status" "$st" 0
  SERVER=
}
req() { # METHOD PATH [BODY]: sets ST, $S/body
  local args=(-s -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl -s --path-as-is "${args[@]}" "${URL}${2#/}") || ST=000
}
j() { jq -r "$1" "$S/body"; }
wait_job() { # ID: until it ends; JSTATE
  JSTATE=timeout
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    case "$(j '.job.state // empty')" in done | failed | cancelled) JSTATE=$(j .job.state); break ;; esac
    sleep 0.05
  done
}
T= DB=
q() { sqlite3 -batch -cmd '.timeout 5000' "$DB" "$1"; }
live() { q "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')"; }
ops() { q "SELECT ifnull(group_concat(state || ':' || attempts, ','), '') FROM (SELECT state, attempts FROM ops ORDER BY id)"; }

# Images: every file has its own bytes (the chart at its own size).
NIMG=0
mkdir -p "$S/src"
newdir() { # N: a new source directory with N new images; SRC set
  SRC="$S/src/d$NIMG"
  mkdir -p "$SRC"
  for _ in $(seq "$1"); do
    NIMG=$((NIMG + 1))
    "$CTL" export "synthetic:$((64 + NIMG))x48" --out "$SRC/p$NIMG.jpg" --quality 90 --metadata none --no-icc >/dev/null ||
      { echo "state_store_drain.sh: export failed" >&2; exit 1; }
  done
}
NIMP=0
import() { # NAME DEST: scan SRC and import it into the folder DEST, until the import job ended
  req POST /api/import/scan "{\"source\":\"$SRC\",\"dest_folder\":\"$2\"}"
  [ "$ST" = 202 ] || { fail "$1: scan: $ST $(cat "$S/body")"; return 1; }
  local scan
  scan=$(j .scan_id)
  wait_job "$(j .job_id)"
  [ "$JSTATE" = done ] || { fail "$1: scan job $JSTATE"; return 1; }
  req POST /api/import "{\"scan_id\":\"$scan\"}"
  [ "$ST" = 202 ] || { fail "$1: import: $ST $(cat "$S/body")"; return 1; }
  wait_job "$(j .job_id)"
  NIMP=$((NIMP + 1))
  eq "$1: import job" "$JSTATE" done
}
# drained NAME [TENTHS]: every operation ends, watched in the catalog alone (no request is made)
drained() {
  local n=
  for _ in $(seq "${2:-100}"); do
    n=$(live)
    [ "$n" = 0 ] && { pass; return 0; }
    sleep 0.1
  done
  fail "$1: $n operation(s) never ran: $(q "SELECT group_concat(id || ' ' || kind || ' ' || state || ' ' || step || ' attempts ' || attempts, '; ') FROM ops WHERE state NOT IN ('done')")"
  return 1
}
all_stored() { # NAME: every asset is in the working root with its bytes, the inbox is empty
  local bad=0
  while IFS='|' read -r name tier sp hex ls; do
    [ "$tier/$ls" = working/none ] && [ "$(sha256sum "$T/working/$sp" 2>/dev/null | cut -c1-64)" = "$hex" ] ||
      { echo "  asset $name: $tier $sp $ls" >&2; bad=1; }
  done < <(q "SELECT name, tier, stored_path, lower(hex(coalesce(file_sha256, sha256))), local_state FROM assets")
  eq "$1: every asset stored with its bytes" "$bad" 0
  eq "$1: the inbox is empty" "$(find "$T/state/inbox" -type f | wc -l)" 0
  eq "$1: integrity" "$(q 'PRAGMA integrity_check')/$(q 'PRAGMA foreign_key_check' | wc -l)" ok/0
}

# The trace of the hooks build: a line per point a storage_ops job passed.
TR="$S/trace"
tcount() { grep -c "^$1\$" "$TR" 2>/dev/null || true; }
tlines() { wc -l <"$TR" 2>/dev/null || echo 0; }
until_trace() { # NAME POINT COUNT: the trace has COUNT lines of POINT
  for _ in $(seq 100); do
    [ "$(tcount "$2")" -ge "$3" ] && { pass; return 0; }
    sleep 0.1
  done
  fail "$1: $(tcount "$2") '$2' lines in the trace, want $3: $(tr '\n' ' ' <"$TR" 2>/dev/null)"
  return 1
}
quiet() { # NAME: no storage_ops job does anything for 1.5 s
  local a b
  a="$(tlines)/$(ops)"
  sleep 1.5
  b="$(tlines)/$(ops)"
  eq "$1: no runner activity" "$b" "$a"
}

# ==== 1. repeated imports of several files, the production binary =================================
T="$S/lib1"
DB="$T/state/catalog/okphotos.db"
mkgo "$T"
start -- --state "$T/state" --cache "$T/cache"
STUCK=0
for r in $(seq "$ROUNDS"); do
  newdir $((2 + r % 2))
  import "round $r" "R/$r" || break
  drained "round $r: the store operations ran" || { STUCK=$((STUCK + 1)); req GET /api/storage/ops; drained "round $r: after a kick by GET /api/storage/ops"; }
done
eq "rounds: imports whose operations stayed queued" "$STUCK" 0
eq "rounds: every operation done, once" "$(q "SELECT count(*) || '/' || ifnull(sum(state = 'done' AND attempts = 1 AND kind = 'store'), 0) FROM ops")" "$NIMG/$NIMG"
eq "rounds: manual policy: no batch" "$(q 'SELECT count(*) FROM batches')" 0
all_stored "rounds"
stop "rounds"

# ==== 2. a runner kept at each point of its end while an import queues two operations =============
DAEMON=$HOOKS_BIN
T="$S/lib2"
DB="$T/state/catalog/okphotos.db"
mkgo "$T"
: >"$TR"
start "OKPHOTOS_TEST_RUNNER_TRACE=$TR" -- --state "$T/state" --cache "$T/cache"
N=0
for point in idle exit destroy; do
  base=$(tcount "$point")
  exits=$(tcount exit)
  : >"$TR.$point"
  newdir 1
  import "$point: first import" "H/$point/1"
  N=$((N + 1))
  until_trace "$point: the first runner is kept there" "$point" $((base + 1))
  eq "$point: its operation is done" "$(q "SELECT count(*) FROM ops WHERE state = 'done'")/$(live)" "$N/0"
  newdir 2
  import "$point: second import, two files" "H/$point/2"
  N=$((N + 2))
  if [ "$point" = idle ]; then
    # only that runner can run them (it holds the slot), and it is kept: queued until it goes on
    sleep 0.3
    eq "idle: queued behind the kept runner" "$(live)" 2
    rm -f "$TR.idle"
    drained "idle: the kept runner looks again and runs them"
    for _ in $(seq 100); do [ "$(tcount exit)" -gt "$exits" ] && break; sleep 0.1; done
    sleep 0.3
    eq "idle: that one runner did it all (no other storage_ops job)" "$(($(tcount exit) - exits))" 1
  else
    # the first runner gave its slot up: a new runner runs them while the first is still there
    drained "$point: run while the first runner is still at its end"
    [ -e "$TR.$point" ] && pass || fail "$point: the hold file is gone"
    rm -f "$TR.$point"
  fi
  eq "$point: every operation done, once" "$(q "SELECT count(*) || '/' || ifnull(sum(state = 'done' AND attempts = 1), 0) FROM ops")" "$N/$N"
  # the runners end: as many destroyed as exited, and nothing more happens
  for _ in $(seq 100); do [ "$(tcount exit)" = "$(tcount destroy)" ] && break; sleep 0.1; done
  eq "$point: every runner ended" "$(tcount exit)" "$(tcount destroy)"
  quiet "$point: afterwards"
done
all_stored "points"

# ==== 3. no spin on blocked and failed operations; manual policy ==================================
# blocked: the working root is offline (its marker moved aside; roots are checked live)
mv "$T/working/.okphotos/root.json" "$T/working/.okphotos/held-root.json"
: >"$TR.idle"
base=$(tcount idle)
newdir 1
import "blocked: first import" "B/1"
until_trace "blocked: a runner is kept at idle" idle $((base + 1))
newdir 3
import "blocked: second import, three files" "B/2"
N=$((N + 4))
rm -f "$TR.idle"
for _ in $(seq 100); do [ "$(q "SELECT count(*) FROM ops WHERE state = 'blocked'")" = 4 ] && [ "$(tcount exit)" = "$(tcount destroy)" ] && break; sleep 0.1; done
eq "blocked: four operations blocked, never attempted" "$(q "SELECT count(*) || '/' || sum(attempts) || '/' || group_concat(DISTINCT json_extract(last_error, '$.error')) FROM ops WHERE state = 'blocked'")" "4/0/root_offline"
# three kicks came while the runner was kept: it looked again once (not once per kick) and ended
eq "blocked: one more look for the kicks, then the runner ended" "$(($(tcount idle) - base))" 2
quiet "blocked"
req GET /api/storage/ops
eq "blocked: GET /api/storage/ops with the root offline" "$ST/$(j .counts.blocked)" 200/4
quiet "blocked: after a request (nothing runnable: no runner)"
mv "$T/working/.okphotos/held-root.json" "$T/working/.okphotos/root.json"
quiet "blocked: the root is back, nobody asked yet"
req GET /api/storage/ops
drained "blocked: the root is back: they run at the next look (GET /api/storage/ops)"
eq "blocked: every operation done, once" "$(q "SELECT count(*) || '/' || ifnull(sum(state = 'done' AND attempts = 1), 0) FROM ops")" "$N/$N"

# failed: another file is at a destination (the store never overwrites it)
newdir 1
mkdir -p "$T/working/F"
printf 'not the photo' >"$T/working/F/$(basename "$SRC"/*.jpg)"
import "failed: import" "F"
for _ in $(seq 100); do [ "$(q "SELECT count(*) FROM ops WHERE state = 'failed'")" = 1 ] && break; sleep 0.1; done
FAILED=$(q "SELECT state || ':' || attempts || ':' || step || ':' || json_extract(last_error, '$.error') FROM ops WHERE state NOT IN ('done')")
eq "failed: the store failed for good" "$FAILED" "failed:1:put:dest_exists"
: >"$TR.idle"
base=$(tcount idle)
newdir 1
import "failed: an import with the failed operation there" "F2/1"
until_trace "failed: a runner is kept at idle" idle $((base + 1))
newdir 2
import "failed: two more files" "F2/2"
N=$((N + 3))
rm -f "$TR.idle"
for _ in $(seq 100); do [ "$(live)" = 0 ] && [ "$(tcount exit)" = "$(tcount destroy)" ] && break; sleep 0.1; done
eq "failed: the new operations ran, the failed one was not run again" \
  "$(q "SELECT ifnull(sum(state = 'done' AND attempts = 1), 0) FROM ops")/$(q "SELECT state || ':' || attempts || ':' || step || ':' || json_extract(last_error, '$.error') FROM ops WHERE state NOT IN ('done')")" "$N/$FAILED"
quiet "failed"
req GET /api/storage/ops
eq "failed: GET /api/storage/ops" "$ST/$(j .counts.failed)" 200/1
req GET /api/storage/plan
eq "failed: GET /api/storage/plan" "$ST" 200
quiet "failed: after requests"
eq "failed: the foreign file is untouched, the inbox copy kept" "$(cat "$T/working/F/"*.jpg)/$(find "$T/state/inbox" -type f | wc -l)" "not the photo/1"
eq "manual policy: no batch, only store operations" "$(q 'SELECT count(*) FROM batches')/$(q "SELECT count(*) FROM ops WHERE kind <> 'store'")" 0/0
eq "manual policy: no automatic apply" "$(grep -c 'storage: automatic apply' "$S/d.err")" 0

# ==== 4. a stop with a kick pending: nothing more is run ==========================================
: >"$TR.idle"
base=$(tcount idle)
newdir 1
import "stop: first import" "S/1"
until_trace "stop: a runner is kept at idle" idle $((base + 1))
newdir 2
import "stop: second import, two files" "S/2"
N=$((N + 3))
eq "stop: two operations queued behind the kept runner" "$(q "SELECT count(*) || '/' || sum(attempts) FROM ops WHERE state = 'queued'")" "2/0"
stop "stop with a kick pending"
eq "stop: they were not run by the stopping runner" "$(q "SELECT count(*) || '/' || sum(attempts) FROM ops WHERE state = 'queued'")" "2/0"
eq "stop: the runner did not look again" "$(($(tcount idle) - base))" 1
rm -f "$TR.idle"
HOLDF="$S/restore.hold"
rm -f "$HOLDF"
start "OKPHOTOS_TEST_RUNNER_TRACE=$TR" BK_HOLD_AT=32 "BK_HOLD_FILE=$HOLDF" -- --state "$T/state" --cache "$T/cache"
drained "stop: they run at the next start"
eq "stop: every operation done once, the failed one as it was" \
  "$(q "SELECT ifnull(sum(state = 'done' AND attempts = 1), 0) FROM ops")/$(q "SELECT state || ':' || attempts || ':' || step || ':' || json_extract(last_error, '$.error') FROM ops WHERE state NOT IN ('done')")" "$N/$FAILED"

# ==== 5. the writer gate ==========================================================================
# The failed operation is retried into place first (a restore refuses a library with work left).
rm -f "$T/working/F/"*.jpg
req POST /api/storage/ops/retry "{\"ids\":[$(q "SELECT id FROM ops WHERE state = 'failed'")]}"
eq "gate: retry of the failed operation" "$ST/$(j .retried)" 200/1
drained "gate: the retried operation ran"
N=$((N + 1))
all_stored "gate: before the backup"
req POST /api/backup/run '{}'
eq "gate: a backup to restore from" "$ST" 202
wait_job "$(j .job_id)"
eq "gate: backup done" "$JSTATE" done
SNAP=$(q "SELECT name FROM backups WHERE state = 'ok' ORDER BY at DESC LIMIT 1")
restore_refused() { # NAME: a restore now is refused as job_running and stages nothing
  req POST /api/backup/restore "{\"snapshot\":\"$SNAP\",\"replace\":true}"
  local got="$ST/$(j '.error // empty')"
  if [ "$ST" = 202 ]; then
    wait_job "$(j .job_id)"
    got="job $JSTATE/$(j '.job.error.error // empty')"
  fi
  case "$got" in 409/job_running | "job failed/job_running") pass ;; *) fail "$1: restore: $got" ;; esac
  req GET /api/backup
  eq "$1: nothing staged" "$(j .restore_pending)/$([ -e "$T/state/snapshots/restore.json" ] && echo journal)" "null/"
}
for point in idle exit destroy; do
  base=$(tcount "$point")
  : >"$TR.$point"
  newdir 1
  import "gate $point: import" "G/$point"
  N=$((N + 1))
  until_trace "gate $point: a runner is kept there" "$point" $((base + 1))
  eq "gate $point: its operation is done" "$(live)" 0
  restore_refused "gate $point"
  rm -f "$TR.$point"
  for _ in $(seq 100); do [ "$(tcount exit)" = "$(tcount destroy)" ] && break; sleep 0.1; done
  newdir 2
  import "gate $point: the gate is open again: an import of two files" "G/$point/2"
  N=$((N + 2))
  drained "gate $point: its operations ran"
done
eq "gate: every operation done" "$(q "SELECT count(*) || '/' || ifnull(sum(state = 'done'), 0) FROM ops")" "$N/$N"
for _ in $(seq 100); do [ "$(tcount exit)" = "$(tcount destroy)" ] && break; sleep 0.1; done
# a restore that is installing keeps the gates closed: no runner starts, whatever asks (hold point
# 32: staged and journaled, the swap not begun); released, it is installed by the same process
: >"$HOLDF"
for _ in $(seq 100); do
  req POST /api/backup/restore "{\"snapshot\":\"$SNAP\",\"replace\":true}"
  [ "$ST/$(j '.error // empty')" = 409/job_running ] || break
  sleep 0.1
done
eq "restore: accepted" "$ST" 202
RJ=$(j .job_id)
for _ in $(seq 200); do grep -q 'test hold point 32' "$S/d.err" 2>/dev/null && break; sleep 0.1; done
grep -q 'test hold point 32' "$S/d.err" && pass || fail "restore: not held"
[ -f "$T/state/snapshots/restore.json" ] && pass || fail "restore: no journal at the hold"
HELD="$(tlines)/$(ops)"
newdir 2
req POST /api/import/scan "{\"source\":\"$SRC\",\"dest_folder\":\"Z\"}"
eq "restore: an import scan is refused" "$ST" 503
req GET /api/storage/ops
eq "restore: GET /api/storage/ops waits outside" "$ST" 503
req GET /api/storage/plan
eq "restore: GET /api/storage/plan waits outside" "$ST" 503
sleep 1
eq "restore: no runner started, no operation changed" "$(tlines)/$(ops)" "$HELD"
rm -f "$HOLDF"
wait_job "$RJ"
eq "restore: installed by the same process" "$JSTATE/$(j '.job.error.error // empty')" done/
[ -f "$T/state/snapshots/restore.json" ] && fail "restore: the journal is left" || pass
req GET /api/storage/ops
eq "restore: GET /api/storage/ops served again" "$ST" 200
req GET /api/backup
eq "restore: last_restore" "$(j .last_restore.state)/$(j .restore_pending)" installed/null
stop "restored"

echo "state_store_drain.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
