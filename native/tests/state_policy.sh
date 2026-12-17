#!/bin/bash
# native/tests/state_policy.sh - the automatic worker of a served Go library (native/policy.h):
# the storage apply policy (scheduled / idle, internal/storage/policy.go) and the backup scheduler
# (daily / interval / off, after_apply, internal/backup/schedule.go).
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_policy.sh         (from the repository root; `make native-check`)
#
# No Go and no real library: Go-shaped trees as native/tests/state_storage.sh builds them
# (config.json as json.MarshalIndent writes it, markers, a catalog made by `$BIN init`), under
# TMPDIR, local roots only, 127.0.0.1 only. The hooks build runs on a fake wall clock
# (OKPHOTOS_TEST_CLOCK, TZ=UTC) evaluated every 100 ms (OKPHOTOS_TEST_POLICY_TICK_MS).
#
# Checks: scheduled apply fires once at apply.at, not before, not twice a day, never for held
# demotions (auto_demote switched on live applies them), not when switched to manual, and a
# policy switched on after its time waits for the next day; idle apply fires after idle_minutes
# without input (GETs are not input; new input re-arms it); after_apply backs up once per
# closed batch while mode off makes no other backup; "Back up now" stays manual and counts as an
# attempt. The backup schedule takes its last attempt from the catalog's newest backups row
# (rows okphotosd wrote, across restarts and switches), catches a missed daily time up once,
# skips an unchanged catalog, an empty catalog and an offline root (no job, state failed, retry
# after 5 s ±20 %), then runs once the root is back; GET /api/backup reports last_attempt_at and
# next_at. The worker starts after recovery, stops before the shutdown (exit 0, quickly, with the
# real 30 s tick), and the native layout has no scheduler. A restore that is installing (held at
# a hooks hold point) keeps the whole worker out while the catalog is replaced: no apply, no
# backup, no row; afterwards the scheduler runs on the restored catalog, counting from the restore.
# First-run on a new STATE starts the worker once-only after the first PUT /api/storage/roots
# creates the library, runs recoveries and saves config.json (without restart), stays gated
# before then, handles start failure cleanly, and synchronizes with shutdown.
# Needs curl, jq, sqlite3, sha256sum, build/okphotoctl (make core).
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
HOOKS_BIN=${HOOKS_BIN:?set HOOKS_BIN to the absolute path of okphotos-native-hooks}
for b in "$BIN" "$HOOKS_BIN"; do [ -x "$b" ] || { echo "state_policy.sh: $b is not executable" >&2; exit 1; }; done
for t in curl jq sqlite3 sha256sum; do
  command -v "$t" >/dev/null || { echo "state_policy.sh: $t not found" >&2; exit 1; }
done
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_policy.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-policy.XXXXXX") || exit 1
chmod 700 "$S"
SERVER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP= TZ=UTC
export no_proxy='*' NO_PROXY='*' http_proxy= HTTP_PROXY= all_proxy= ALL_PROXY=
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }
# until_eq DESC WANT CMD...: CMD prints WANT within 15 s.
until_eq() {
  local d=$1 w=$2 g=
  shift 2
  for _ in $(seq 150); do
    g=$("$@" 2>/dev/null)
    [ "$g" = "$w" ] && { pass; return 0; }
    sleep 0.1
  done
  fail "$d: got [$g] want [$w]"
  return 1
}
# stays_eq DESC WANT CMD...: CMD prints WANT for 1.2 s (12 evaluations of the worker).
stays_eq() {
  local d=$1 w=$2 g=
  shift 2
  for _ in $(seq 12); do
    g=$("$@" 2>/dev/null)
    [ "$g" = "$w" ] || { fail "$d: got [$g] want [$w]"; return 1; }
    sleep 0.1
  done
  pass
}

CLOCK="$S/clock"
clock() { iso_to_epoch "$1" >"$CLOCK.tmp" && mv -f "$CLOCK.tmp" "$CLOCK"; } # ISO time

"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_policy.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")
SCHEMA=$(sqlite3 "$S/tpl/state/catalog/okphotos.db" 'SELECT max(version) FROM schema_migrations' 2>/dev/null || echo 1)

marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}

# config.json as json.MarshalIndent(config.File, "", "  ") + "\n" writes it. POLICY, AT, BMODE,
# BAT, BINT (a number or null), AFTER from the environment.
gofile() { # WORKING PICKED BACKUP
  printf '{\n  "version": 1,\n  "roots": {\n'
  printf '    "working": "%s",\n    "picked": "%s",\n    "backup": "%s"' "$1" "$2" "$3"
  printf '\n  },\n  "settings": {\n    "apply": {\n      "policy": "%s",\n      "at": "%s",\n' "${POLICY:-manual}" "${AT:-02:00}"
  printf '      "idle_minutes": 15\n    },\n    "auto_demote": false,\n    "verify": "hash",\n'
  printf '    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n    "cache": {\n      "originals_cap_bytes": 0,\n'
  printf '      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n      "proxies_cap_bytes": 1000000000,\n'
  printf '      "inbox_min_free_bytes": 20000000000\n    },\n    "backup": {\n      "schedule": {\n        "mode": "%s",\n' "${BMODE:-off}"
  printf '        "at": "%s",\n        "interval_minutes": %s,\n        "after_apply": %s\n      },\n' "${BAT:-03:00}" "${BINT:-null}" "${AFTER:-false}"
  printf '      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n      }\n    },\n'
  printf '    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
}

mkgo() { # T: a tree as okphotosd leaves it, local working/picked/backup roots with markers
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" \
    "$t/working" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '$t/picked'), ('root.backup', '$t/backup');
    INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
      (1, NULL, 'Trip', 'trip', 'Trip', 'trip', '2026-12-16T10:00:00Z');
    PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  gofile "$t/working" "$t/picked" "$t/backup" >"$t/state/config.json"
  chmod 600 "$t/state/config.json"
}

# addasset T NAME CONTENT: an imported original in STATE/inbox with its queued store operation
# (okphotosd's ingest); the runner stores it at start. Prints the asset id.
addasset() {
  local t=$1 name=$2 content=$3 imp=i_00007 sha size db=$1/state/catalog/okphotos.db id
  sha=$(printf '%s' "$content" | sha256sum | cut -c1-64)
  size=$(printf '%s' "$content" | wc -c)
  (umask 077 && mkdir -p "$t/state/inbox/$imp" && printf '%s' "$content" >"$t/state/inbox/$imp/$sha.jpg")
  sqlite3 "$db" "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, imported_at, import_id, want_path,
      local_state, tier, want_tier) VALUES(X'$sha', $size, 'jpeg', 1, '$name', lower('$name'), '2026-12-16T10:00:00Z',
      '$imp', 'Trip/$name', 'inbox', '', 'working');" >/dev/null
  id=$(sqlite3 "$db" "SELECT id FROM assets WHERE name = '$name'")
  sqlite3 "$db" "INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state,
      bytes, created_at, updated_at) VALUES(NULL, 'store', $id, 'inbox', '$imp/$sha.jpg', 'working', 'Trip/$name', 'mkdir',
      'queued', $size, '2026-12-16T10:00:01Z', '2026-12-16T10:00:01Z'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  echo "$id"
}

# seedbackup T AT: a backups row as okphotosd writes it after a backup at AT (YYYY-MM-DDTHH:MM:SSZ).
seedbackup() {
  local n
  n="okphotos-$(printf '%s' "$2" | tr -d ':-').db.gz"
  sqlite3 "$1/state/catalog/okphotos.db" "INSERT INTO backups(name, at, path, sha256, size, schema_version, asset_count,
    state, created_at, updated_at) VALUES('$n', '$2', 'catalog/$n', '$(printf '%064d' 0)', 1, $SCHEMA, 1, 'ok', '$2', '$2');
    PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
}

URL=
start() { # [ENV=V...] -- ARGS...: serve with HOOKS_BIN (or DAEMON) on the fake clock, set URL
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  : >"$S/d.out"
  env OKPHOTOS_TEST_CLOCK="$CLOCK" OKPHOTOS_TEST_POLICY_TICK_MS=100 ${envs[@]+"${envs[@]}"} "${DAEMON:-$HOOKS_BIN}" "$@" --port 0 \
    >"$S/d.out" 2>>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 100); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $*: no URL: $(tail -5 "$S/d.err")"
  return 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop: exit status" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY] -> $S/body, CODE
  local m=$1 p=$2
  shift 2
  if [ $# -gt 0 ]; then
    CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X "$m" -H 'Content-Type: application/json' -H 'X-OKPhotos: 1' \
      --data-binary "$1" "${URL%/}$p")
  else
    CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X "$m" "${URL%/}$p")
  fi
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
put() { req PUT /api/settings "$1"; eq "PUT settings $1" "$CODE" 200; }
mark() { req POST /api/assets/marks "{\"ids\":[$1],\"flag\":\"$2\"}"; eq "mark $1 $2" "$CODE" 200; }
wait_ops() {
  local n=
  for _ in $(seq 300); do
    n=$(curl -sS "${URL%/}/api/storage/ops" | jq -r '.counts.queued + .counts.running + .counts.retrying' 2>/dev/null)
    [ "$n" = 0 ] && return 0
    sleep 0.1
  done
  fail "operations did not settle"
}
db() { sqlite3 "$T/state/catalog/okphotos.db" "$1"; }
batches() { db 'SELECT count(*) FROM batches'; }
batches_done() { db "SELECT count(*) || '/' || ifnull(sum(finished_at IS NOT NULL), 0) FROM batches"; }
tier() { db "SELECT tier FROM assets WHERE id = $1"; }
bkjobs() { curl -sS "${URL%/}/api/jobs?kind=backup&limit=200" | jq -r '[.jobs[] | .state] | (length | tostring) + ":" + (map(select(. == "done")) | length | tostring)'; }
bkstatus() { curl -sS "${URL%/}/api/backup" | jq -r "$1"; }
okrows() { db "SELECT count(*) FROM backups WHERE state = 'ok'"; }

# ==== 1. the storage apply policy, after_apply backups, manual backups ===========================
T="$S/lib1"
mkgo "$T"
POLICY=scheduled gofile "$T/working" "$T/picked" "$T/backup" >"$T/state/config.json"
A=$(addasset "$T" a.jpg 'alpha bytes')
B=$(addasset "$T" b.jpg 'beta bytes')
C=$(addasset "$T" c.jpg 'gamma bytes')
clock 2027-03-10T01:59:00Z
: >"$S/d.err"
start -- --state "$T/state" --cache "$T/cache" || exit 1
wait_ops
eq "stores (no batch)" "$(tier "$A")$(tier "$B")$(tier "$C")/$(batches)" "workingworkingworking/0"
grep -q 'policy: automatic apply and backup scheduler started (last backup none)' "$S/d.err" && pass ||
  fail "worker start not logged: $(cat "$S/d.err")"
eq "worker starts before listening" \
  "$(grep -o -e 'policy: automatic' -e 'serving the Go library' "$S/d.err" | tr '\n' '|')" \
  "policy: automatic|serving the Go library|"

mark "$A" pick
stays_eq "scheduled: not before 02:00" 0 batches
clock 2027-03-10T02:00:30Z
until_eq "scheduled: fires at 02:00" "1/1" batches_done
wait_ops
eq "scheduled: A promoted" "$(tier "$A")" picked
grep -q 'storage: automatic apply (scheduled at 02:00): batch 1 (job j_' "$S/d.err" && pass || fail "apply not logged: $(grep storage: "$S/d.err")"
eq "scheduled: the job is storage_apply" "$(curl -sS "${URL%/}/api/jobs?kind=storage_apply" | jq -r '[.jobs[] | .state] | join(",")')" done

clock 2027-03-10T02:10:00Z
mark "$B" pick
stays_eq "scheduled: once a day" 1 batches
clock 2027-03-11T02:00:05Z
until_eq "scheduled: next day" "2/2" batches_done
wait_ops
eq "scheduled: B promoted" "$(tier "$B")" picked

# held demotions wait for approval; auto_demote switched on live applies them at the next time
mark "$A" none
req GET /api/storage/plan
eq "demote held" "$(jqb '.groups[] | select(.kind == "demote") | [.count, .held] | @csv')" "1,true"
clock 2027-03-12T02:00:05Z
stays_eq "scheduled: held demotion not applied" 2 batches
put '{"auto_demote":true}'
clock 2027-03-13T02:00:05Z
until_eq "scheduled: auto_demote applies" "3/3" batches_done
wait_ops
eq "demoted" "$(tier "$A")" working

# manual stays manual; switched on after its time it waits for the next day
put '{"apply":{"policy":"manual"}}'
mark "$A" pick
clock 2027-03-14T02:00:05Z
stays_eq "manual: nothing applied" 3 batches
clock 2027-03-14T02:30:00Z
put '{"apply":{"policy":"scheduled","at":"02:00"}}'
stays_eq "switched on after 02:00: not caught up" 3 batches
clock 2027-03-15T02:00:05Z
until_eq "scheduled again" "4/4" batches_done
wait_ops
eq "backup mode off: no backup so far" "$(bkjobs)/$(okrows)" "0:0/0"

# idle: after idle_minutes without input (GET is not input); after_apply backs up each batch
clock 2027-03-15T03:00:00Z
put '{"apply":{"policy":"idle","idle_minutes":1},"backup":{"schedule":{"mode":"off","after_apply":true}}}'
mark "$C" pick
clock 2027-03-15T03:00:50Z
for _ in 1 2 3; do req GET /api/storage/plan; req GET /api/backup; done
stays_eq "idle: not before a minute" 4 batches
clock 2027-03-15T03:01:01Z
until_eq "idle: fires" "5/5" batches_done
wait_ops
eq "idle: C promoted" "$(tier "$C")" picked
grep -q 'storage: automatic apply (idle for 1 minutes): batch 5' "$S/d.err" && pass || fail "idle apply not logged"
until_eq "after_apply: one backup" "1:1" bkjobs
until_eq "after_apply: snapshot row" 1 okrows
clock 2027-03-15T03:05:00Z
mark "$C" none
clock 2027-03-15T03:05:40Z
stays_eq "idle: new input re-arms" 5 batches
clock 2027-03-15T03:06:01Z
until_eq "idle: fires again" "6/6" batches_done
wait_ops
until_eq "after_apply: second backup" "2:2" bkjobs
clock 2027-03-15T03:30:00Z
stays_eq "idle: no input, no apply" 6 batches
clock 2027-03-17T04:00:00Z
stays_eq "mode off: no other backup" "2:2" bkjobs
req POST /api/backup/run '{}'
eq "back up now" "$CODE" 202
until_eq "back up now: done" "3:3" bkjobs
until_eq "back up now: last attempt" "2027-03-17T04:00:00Z" bkstatus .last_attempt_at
eq "mode off: next_at" "$(bkstatus .next_at)" null
stop
eq "integrity" "$(db 'PRAGMA integrity_check')/$(db 'PRAGMA foreign_key_check' | wc -l)" ok/0

# ==== 2. the backup schedule across restarts and switches =========================================
T="$S/lib2"
mkgo "$T"
BMODE=daily BAT=03:00 gofile "$T/working" "$T/picked" "$T/backup" >"$T/state/config.json"
D=$(addasset "$T" d.jpg 'delta bytes')
seedbackup "$T" 2027-03-10T03:00:00Z # okphotosd's backup of today
# operations that ended more than 30 days ago (real time) are pruned once a day, failed ones stay
sqlite3 "$T/state/catalog/okphotos.db" "INSERT INTO batches(id, plan_id, kind, kinds, created_at, applied_at, finished_at)
  VALUES (90, 'p_old', 'sync', '[\"promote\"]', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z'),
         (91, 'p_old2', 'sync', '[\"promote\"]', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z');
  INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, bytes, created_at, updated_at) VALUES
    (90, 'promote', $D, 'working', 'Trip/d.jpg', 'picked', 'Trip/d.jpg', 'done', 'done', 1, '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z'),
    (91, 'promote', $D, 'working', 'Trip/d.jpg', 'picked', 'Trip/d.jpg', 'local', 'failed', 1, '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z');
  PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
clock 2027-03-10T10:00:00Z
: >"$S/d.err"
start -- --state "$T/state" --cache "$T/cache" || exit 1
wait_ops
grep -q 'scheduler started (last backup 2027-03-10T03:00:00Z)' "$S/d.err" && pass || fail "last backup not read: $(grep policy: "$S/d.err")"
until_eq "prune: old done op and its batch gone, failed kept" "91:failed" db "SELECT group_concat(b.id || ':' || o.state) FROM batches b JOIN ops o ON o.batch_id = b.id WHERE b.id >= 90"
eq "prune: batch 90 gone" "$(db 'SELECT count(*) FROM batches WHERE id = 90')" 0
stays_eq "today's okphotosd backup: none now" "0:0" bkjobs
eq "status" "$(bkstatus '.last_attempt_at + " " + .next_at')" "2027-03-10T03:00:00Z 2027-03-11T03:00:00Z"
stop
start -- --state "$T/state" --cache "$T/cache" || exit 1
stays_eq "restart: still none" "0:0" bkjobs
clock 2027-03-11T03:00:10Z
until_eq "daily: runs at 03:00" "1:1" bkjobs
until_eq "daily: last attempt / next" "2027-03-11T03:00:10Z 2027-03-12T03:00:00Z" bkstatus '.last_attempt_at + " " + .next_at'

# interval: unchanged catalog skipped (no job), a change backs up
put '{"backup":{"schedule":{"mode":"interval","interval_minutes":15}}}'
req POST /api/backup/run '{}'
until_eq "manual run" "2:2" bkjobs
clock 2027-03-11T03:20:00Z
until_eq "unchanged: skipped" "2027-03-11T03:20:00Z" bkstatus .last_attempt_at
eq "unchanged: no job" "$(bkjobs)" "2:2"
grep -q 'backup: scheduled backup skipped: the catalog has not changed since the last backup' "$S/d.err" && pass || fail "unchanged skip not logged"
eq "next_at" "$(bkstatus .next_at)" 2027-03-11T03:35:00Z
mark "$D" pick
clock 2027-03-11T03:36:00Z
until_eq "changed: backs up" "3:3" bkjobs

# offline root (and a changed catalog): skipped without a job, failed, retried after 5 s +-20 %;
# back online it runs
mark "$D" none
mv "$T/backup/.okphotos/root.json" "$S/root.json.aside"
clock 2027-03-11T03:52:00Z
until_eq "offline: failed" failed bkstatus .state
eq "offline: error" "$(bkstatus '.error.error + " " + (.error.message | startswith("skipped: the backup root is not online")|tostring)')" "root_offline true"
eq "offline: no job" "$(bkjobs)" "3:3"
NEXT=$(iso_to_epoch "$(bkstatus .next_at)")
BASE=$(iso_to_epoch 2027-03-11T03:52:00Z)
eq "offline: retry in 4..6 s" "$([ $((NEXT - BASE)) -ge 4 ] && [ $((NEXT - BASE)) -le 6 ] && echo ok || echo "$((NEXT - BASE))")" ok
mv "$S/root.json.aside" "$T/backup/.okphotos/root.json"
clock 2027-03-11T03:52:07Z
until_eq "online again: runs" "4:4" bkjobs
until_eq "online again: idle" idle bkstatus .state
put '{"backup":{"schedule":{"mode":"daily","at":"03:00"}}}'
stop

# switch: started days later it catches the missed daily time up once; a backup okphotosd made
# today means none now
clock 2027-03-14T09:00:00Z
start -- --state "$T/state" --cache "$T/cache" || exit 1
until_eq "missed: caught up once" "5:5" bkjobs
stays_eq "missed: only once" "5:5" bkjobs
eq "next" "$(bkstatus .next_at)" 2027-03-15T03:00:00Z
stop
seedbackup "$T" 2027-03-15T03:00:00Z
clock 2027-03-15T08:00:00Z
start -- --state "$T/state" --cache "$T/cache" || exit 1
stays_eq "okphotosd backed up today: none" "5:5" bkjobs
eq "last attempt from okphotosd's row" "$(bkstatus .last_attempt_at)" 2027-03-15T03:00:00Z
stop
eq "integrity" "$(db 'PRAGMA integrity_check')/$(db 'PRAGMA foreign_key_check' | wc -l)" ok/0

# ==== 3. an empty catalog is never backed up automatically ========================================
T="$S/lib3"
mkgo "$T"
BMODE=daily BAT=03:00 gofile "$T/working" "$T/picked" "$T/backup" >"$T/state/config.json"
clock 2027-03-10T10:00:00Z
: >"$S/d.err"
start -- --state "$T/state" --cache "$T/cache" || exit 1
until_eq "empty: skipped" "2027-03-10T10:00:00Z 2027-03-11T03:00:00Z" bkstatus '.last_attempt_at + " " + .next_at'
grep -q 'backup: scheduled backup skipped: catalog is empty (0 assets)' "$S/d.err" && pass || fail "empty skip not logged"
stays_eq "empty: no job" "0:0" bkjobs
stop

# ==== 3b. a restore: nothing automatic runs while the catalog is replaced ===========================
# The restore job of a Go library installs the snapshot live (same process). While it holds the
# library (hold point 32 of the hooks binary: staged and journaled, the swap not begun) the worker
# stays outside the closed writer gate: no scheduled apply, no scheduled backup, no row in the
# catalog that is about to be replaced. Afterwards the scheduler runs again on the restored
# catalog, counting from the restore (backup.Service.Restore: lastTry = now).
T="$S/lib5"
mkgo "$T"
A=$(addasset "$T" a.jpg 'alpha bytes')
B=$(addasset "$T" b.jpg 'beta bytes')
clock 2027-04-01T01:00:00Z
: >"$S/d.err"
HOLDF="$S/restore.hold"
rm -f "$HOLDF"
start BK_HOLD_AT=32 BK_HOLD_FILE="$HOLDF" -- --state "$T/state" --cache "$T/cache" || exit 1
PID5=$SERVER
wait_ops
req POST /api/backup/run '{}'
eq "restore: a manual backup to restore from" "$CODE" 202
until_eq "restore: backup done" "1:1" bkjobs
SNAP=$(db "SELECT name FROM backups WHERE state = 'ok' ORDER BY at DESC LIMIT 1")
put '{"apply":{"policy":"scheduled","at":"02:00"},"backup":{"schedule":{"mode":"daily","at":"03:00"}}}'
mark "$A" pick
req GET /api/storage/plan
eq "restore: the plan has work for 02:00" "$(jqb '.groups[] | select(.kind == "promote") | .count')" 1
jobend() { curl -sS "${URL%/}/api/jobs/$1" | jq -r '.job | select(.state == "done" or .state == "failed" or .state == "cancelled") | .state + "/" + (.error.error // "") + "/" + (.result.snapshot.name // "")'; }
alljobs() { curl -sS "${URL%/}/api/jobs?limit=200" | jq -r '.jobs | length'; }
: >"$HOLDF"
for _ in $(seq 100); do
  req POST /api/backup/restore "{\"snapshot\":\"$SNAP\",\"replace\":true}"
  [ "$CODE/$(jqb .error)" = 409/job_running ] || break
  sleep 0.1
done
eq "restore: accepted" "$CODE" 202
RJ=$(jqb .job_id)
until_eq "restore: held with the library quiet" 1 grep -c 'test hold point 32' "$S/d.err"
[ -f "$T/state/snapshots/restore.json" ] && pass || fail "restore: no journal at the hold"
req POST /api/assets/marks "{\"ids\":[$B],\"flag\":\"pick\"}"
eq "restore: writes refused meanwhile" "$CODE" 503
HELD="$(batches)/$(okrows)/$(bkjobs)/$(alljobs)"
eq "restore: before the times pass" "$HELD" "0/1/1:1/$(alljobs)"
clock 2027-04-01T02:00:30Z
stays_eq "restore: no scheduled apply at 02:00" "$HELD" sh -c "echo \"\$(sqlite3 '$T/state/catalog/okphotos.db' 'SELECT count(*) FROM batches')/\$(sqlite3 '$T/state/catalog/okphotos.db' \"SELECT count(*) FROM backups WHERE state = 'ok'\")/\$(curl -sS '${URL%/}/api/jobs?kind=backup&limit=200' | jq -r '[.jobs[] | .state] | (length | tostring) + \":\" + (map(select(. == \"done\")) | length | tostring)')/\$(curl -sS '${URL%/}/api/jobs?limit=200' | jq -r '.jobs | length')\""
clock 2027-04-01T03:00:30Z
stays_eq "restore: no scheduled backup at 03:00" "1:1" bkjobs
eq "restore: nothing started, nothing written" "$(batches)/$(okrows)/$(bkjobs)/$(alljobs)" "$HELD"
eq "restore: ops untouched" "$(db "SELECT count(*) FROM ops WHERE state IN ('queued','running','cancelled')")" 0
eq "restore: the worker says why (once)" "$(grep -c 'policy: the catalog is being replaced' "$S/d.err")" 1
eq "restore: no automatic apply" "$(grep -c 'storage: automatic apply' "$S/d.err")" 0
eq "restore: no scheduled backup" "$(grep -c 'backup: scheduled backup started' "$S/d.err")" 0
[ -f "$T/state/snapshots/restore.json" ] && pass || fail "restore: the journal is gone before the install"
# released: installed by the same process; the worker runs again on the restored catalog
rm -f "$HOLDF"
until_eq "restore: the job is a success" "done//$SNAP" jobend "$RJ"
kill -0 "$PID5" 2>/dev/null && [ "$SERVER" = "$PID5" ] && pass || fail "restore: the daemon did not stay"
grep -q "backup: recover: the restore of $SNAP was installed" "$S/d.err" && pass || fail "restore: not installed: $(tail -5 "$S/d.err")"
eq "restore: last_restore" "$(bkstatus .last_restore.state)/$(bkstatus .restore_pending)" installed/null
eq "restore: the snapshot's catalog (A not picked)" "$(db "SELECT flag FROM assets WHERE id = $A")" none
[ -f "$T/state/snapshots/restore.json" ] && fail "restore: the journal is left" || pass
until_eq "restore: writes resumed" 1 grep -c 'policy: writes resumed' "$S/d.err"
eq "restore: the 03:00 that passed during the restore is not run on the restored catalog" "$(bkstatus .next_at)" 2027-04-02T03:00:00Z
stays_eq "restore: no backup right after it" "1:1" bkjobs
clock 2027-04-02T03:00:30Z
until_eq "restore: the scheduler runs again the next day" "2:2" bkjobs
eq "restore: that backup is recorded in the restored catalog" "$(db "SELECT count(*) FROM backups WHERE state = 'ok' AND name <> '$SNAP'")" 1
stop
eq "restore: integrity" "$(db 'PRAGMA integrity_check')/$(db 'PRAGMA foreign_key_check' | wc -l)" ok/0

# ==== 3c. first-run on a new STATE: policy starts once-only after PUT /api/storage/roots =========
T="$S/lib_first"
mkdir -p "$T/w" "$T/p" "$T/b" "$T/src" && chmod 700 "$T"
"$CTL" export synthetic:64x48 --out "$T/src/first_a.jpg" --quality 85 --metadata none --no-icc >/dev/null || exit 1
"$CTL" export synthetic:80x60 --out "$T/src/first_b.jpg" --quality 85 --metadata none --no-icc >/dev/null || exit 1
clock 2027-05-01T01:58:00Z
: >"$S/d.err"
start -- --state "$T/state" --cache "$T/cache" || exit 1
req GET /api/status
eq "first-run: library null at start" "$CODE/$(jqb .library)" "200/null"
eq "first-run: no worker before library" "$(grep -c 'policy:' "$S/d.err")" 0
put '{"apply":{"policy":"scheduled","at":"02:00"},"backup":{"schedule":{"mode":"daily","at":"03:00","after_apply":true}}}'
stays_eq "first-run: settings alone do not start worker" 0 grep -c 'policy:' "$S/d.err"
req PUT /api/storage/roots "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\",\"config_only\":true}"
eq "first-run: config_only accepted" "$CODE" 200
stays_eq "first-run: config_only does not start worker" 0 grep -c 'policy:' "$S/d.err"
req PUT /api/storage/roots "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\"}"
eq "first-run: missing markers refused" "$CODE/$(jqb .error)" "409/marker_missing"
eq "first-run: refused PUT does not start worker" "$(grep -c 'policy:' "$S/d.err")" 0

# First real PUT /api/storage/roots creates the library, runs recoveries, saves config.json and
# starts the policy worker once-only without restarting the daemon.
req PUT /api/storage/roots "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\",\"create_markers\":true}"
eq "first-run: PUT /api/storage/roots creates library" "$CODE" 200
eq "first-run: worker started once" "$(grep -c 'policy: automatic apply and backup scheduler started (last backup none)' "$S/d.err")" 1
until_eq "first-run: empty catalog skipped and next_at set" "2027-05-01T01:58:00Z 2027-05-01T03:00:00Z" bkstatus '.last_attempt_at + " " + .next_at'
req PUT /api/storage/roots "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\"}"
eq "first-run: second PUT /api/storage/roots ok" "$CODE" 200
eq "first-run: worker still started once-only" "$(grep -c 'policy: automatic apply and backup scheduler started' "$S/d.err")" 1

# Import two synthetic JPEGs via HTTP (no restart) and wait for their store ops to land on working.
req POST /api/import/scan "{\"source\":\"$T/src\",\"dest_folder\":\"First\"}"
eq "first-run: import scan accepted" "$CODE" 202
FSCAN=$(jqb .scan_id)
until_eq "first-run: import scan done" "done//null" sh -c "curl -sS '${URL%/}/api/jobs/$(jqb .job_id)' | jq -r '.job | select(.state == \"done\" or .state == \"failed\" or .state == \"cancelled\") | .state + \"/\" + (.error.error // \"\") + \"/\" + (if .state == \"done\" then \"null\" else \"err\" end)'"
req POST /api/import "{\"scan_id\":\"$FSCAN\"}"
eq "first-run: import accepted" "$CODE" 202
until_eq "first-run: import done" "done" sh -c "curl -sS '${URL%/}/api/jobs/$(jqb .job_id)' | jq -r '.job | select(.state == \"done\" or .state == \"failed\" or .state == \"cancelled\") | .state'"
wait_ops
FA=$(db "SELECT id FROM assets WHERE name = 'first_a.jpg'")
FB=$(db "SELECT id FROM assets WHERE name = 'first_b.jpg'")
eq "first-run: imported assets stored on working" "$(tier "$FA")/$(tier "$FB")" "working/working"

# Scheduled apply + after_apply backup without restart.
clock 2027-05-01T01:59:00Z
mark "$FA" pick
stays_eq "first-run scheduled: not before 02:00" 0 batches
clock 2027-05-01T02:00:30Z
until_eq "first-run scheduled: fires at 02:00" "1/1" batches_done
wait_ops
eq "first-run scheduled: A promoted" "$(tier "$FA")" picked
until_eq "first-run after_apply: backup 1" "1:1" bkjobs
until_eq "first-run after_apply: snapshot row" 1 okrows
until_eq "first-run after_apply: backup 1 timestamp" "2027-05-01T02:00:30Z" bkstatus .last_attempt_at

# Idle apply + after_apply backup without restart.
clock 2027-05-01T02:10:00Z
put '{"apply":{"policy":"idle","idle_minutes":1}}'
mark "$FB" pick
clock 2027-05-01T02:10:45Z
stays_eq "first-run idle: not before 1 min" 1 batches
clock 2027-05-01T02:11:05Z
until_eq "first-run idle: fires" "2/2" batches_done
wait_ops
eq "first-run idle: B promoted" "$(tier "$FB")" picked
until_eq "first-run after_apply: backup 2" "2:2" bkjobs
until_eq "first-run after_apply: backup 2 timestamp" "2027-05-01T02:11:05Z" bkstatus .last_attempt_at
eq "first-run after_apply: snapshot kept" "$(okrows)" 1

# Scheduled daily backup without restart.
clock 2027-05-01T02:30:00Z
mark "$FA" none
clock 2027-05-01T03:00:10Z
until_eq "first-run daily backup: fires at 03:00" "3:3" bkjobs
until_eq "first-run daily backup: times" "2027-05-01T03:00:10Z 2027-05-02T03:00:00Z" bkstatus '.last_attempt_at + " " + .next_at'
eq "first-run daily backup: snapshot kept" "$(okrows)" 1
eq "first-run: worker started strictly once" "$(grep -c 'policy: automatic apply and backup scheduler started' "$S/d.err")" 1
stop
eq "first-run: integrity" "$(db 'PRAGMA integrity_check')/$(db 'PRAGMA foreign_key_check' | wc -l)" ok/0

# Failure handling: policy_start failure logs clearly, leaves scheduler cleanly off, no partial state.
T="$S/lib_fail"
mkdir -p "$T/w" "$T/p" "$T/b" && chmod 700 "$T"
: >"$S/d.err"
start OKPHOTOS_TEST_POLICY_START_FAIL=1 -- --state "$T/state" --cache "$T/cache" || exit 1
req PUT /api/storage/roots "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\",\"create_markers\":true}"
eq "first-run start fail: PUT succeeds" "$CODE" 200
grep -q 'cannot start the apply policy and backup scheduler:' "$S/d.err" && pass || fail "first-run start fail: error not logged: $(cat "$S/d.err")"
eq "first-run start fail: no started log" "$(grep -c 'policy: automatic apply and backup scheduler started' "$S/d.err")" 0
eq "first-run start fail: next_at null" "$(bkstatus .next_at)" null
stop

# Shutdown synchronization: SIGTERM while first PUT /api/storage/roots is in flight must never
# spawn an orphaned worker thread or deadlock.
T="$S/lib_shut"
mkdir -p "$T/w" "$T/p" "$T/b" && chmod 700 "$T"
: >"$S/d.err"
start OKPHOTOS_TEST_SLOW_WRITE=/api/storage/roots:400 -- --state "$T/state" --cache "$T/cache" || exit 1
curl -sS -o /dev/null -X PUT -H 'Content-Type: application/json' -H 'X-OKPhotos: 1' \
  --data-binary "{\"working\":\"$T/w\",\"picked\":\"$T/p\",\"backup\":\"$T/b\",\"create_markers\":true}" \
  "${URL%/}/api/storage/roots" 2>/dev/null &
CPID=$!
sleep 0.15
stop
wait "$CPID" 2>/dev/null
eq "first-run shutdown race: no worker spawned after stop" "$(grep -c 'policy: automatic apply and backup scheduler started' "$S/d.err")" 0

T="$S/lib3" # the empty library again, for the lifecycle checks below

# ==== 4. lifecycle with the real clock and tick; the native layout has no scheduler ===============
rm -f "$CLOCK"
: >"$S/d.err"
DAEMON=$BIN start -- --state "$T/state" --cache "$T/cache" || exit 1
until_eq "real clock: empty catalog skipped at start" 1 grep -c 'catalog is empty' "$S/d.err"
T0=$(now_ms)
stop
eq "stop with a 30 s tick is prompt" "$([ $(($(now_ms) - T0)) -lt 3000 ] && echo ok || echo slow)" ok
: >"$S/d.err"
DAEMON=$BIN start -- --root "$S/tpl" || exit 1
req GET /api/backup
eq "native layout: next_at null" "$(jqb .next_at)" null
stop
eq "native layout: no worker" "$(grep -c 'policy:' "$S/d.err")" 0

echo "state_policy.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
