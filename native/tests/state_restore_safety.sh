#!/bin/bash
# native/tests/state_restore_safety.sh - what a live restore of a Go library (okphotos-native
# --state; native/EXISTING.md "Restore", native/bk_restore_go.h) must never do. No Go:
# native/compat/state/restore.sh checks the same install against okphotosd, with a snapshot a real
# older okphotosd wrote.
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_restore_safety.sh          (from the repository root; `make native-check`)
#
# A library made by this daemon on a new STATE (3 JPEGs, a rating, snapshot S1; then another
# rating and other settings). Covers:
#  1. a snapshot of an OLDER catalog schema (every migration but the last, built with sqlite3 from
#     internal/catalog/migrations): its staged copy is migrated only after hash, integrity and
#     library checks, installed live (same pid, same endpoint, no restart), the catalog then holds
#     exactly the shipped migrations, the snapshot file is untouched, no scratch is left; an older
#     snapshot with work in progress, one of another library and one of a NEWER schema are refused
#     with the catalog unchanged and nothing staged;
#  2. with HOOKS_BIN, a restore that fails AFTER config.json took the snapshot's settings (while
#     completing it; when the restored catalog does not open): the job fails, the previous catalog
#     (the same file) and the previous settings - config.json byte for byte, and the running
#     daemon's copy - are back in the same process, nothing is kept of the attempt; a kill inside
#     that undo leaves a state the next start serves; on a new install there is no library again;
#  3. with HOOKS_BIN, a swap of okphotosd's kind a kill interrupted (the catalog moved aside, a
#     journal without the "native" member): the start puts the catalog back AND serves it (never
#     "no library" over a catalog that exists);
#  4. a restore into a STATE that has folders but no catalog (`config_only`): the backup root must
#     still be named; the folders config.json already holds are kept (never replaced by the
#     snapshot's) and are not adopted as this library's roots (no marker written, offline); an
#     okdisk:// root the snapshot records is written to config.json but its endpoint is not
#     authorized by that (never contacted) until the operator starts the daemon with it.
# Isolated HOME, scratch under TMPDIR, numeric 127.0.0.1 only. Needs curl, jq, sqlite3, gzip,
# sha256sum, python3 and okphotoctl (OKPHOTOCTL, default build/okphotoctl).
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_restore_safety.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 gzip sha256sum python3; do
  command -v "$t" >/dev/null || { echo "state_restore_safety.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "state_restore_safety.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make "$CTL" >/dev/null 2>&1 || { echo "state_restore_safety.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")
HOOKS=${HOOKS_BIN:-}

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-restore-safety.XXXXXX") || exit 1
S=$(cd "$S" && pwd -P)
chmod 700 "$S"
SERVER= LISTENER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  [ -n "$LISTENER" ] && kill "$LISTENER" 2>/dev/null && wait "$LISTENER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP=
export no_proxy='*' NO_PROXY='*' http_proxy= HTTP_PROXY= all_proxy= ALL_PROXY=
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }
has() { if grep -q -- "$2" "$S/d.err"; then pass; else fail "$1: no [$2] in the log: $(tail -n 4 "$S/d.err")"; fi; }
hasnt() { if grep -q -- "$2" "$S/d.err"; then fail "$1: [$2] in the log"; else pass; fi; }

T="$S/lib"
ST="$T/state" CA="$T/cache" WK="$T/working" PK="$T/picked" BK="$T/backup" DB="$T/state/catalog/okphotos.db"
J="$ST/snapshots/restore.json"
mkdir -p "$T" "$WK" "$PK" "$BK" "$S/src"
for i in 1 2 3; do
  "$CTL" export "synthetic:$((180 + 20 * i))x100" --out "$S/src/p$i.jpg" --quality 90 --metadata none --no-icc >/dev/null ||
    { echo "state_restore_safety.sh: cannot make a JPEG" >&2; exit 1; }
done

URL= CODE=
start() { # [VAR=VALUE...] BIN ARGS...
  : >"$S/d.out"; : >"$S/d.err"
  (umask 077 && exec env "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null) &
  SERVER=$!
  URL=
  for _ in $(seq 300); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  echo "state_restore_safety.sh: server did not start: $(cat "$S/d.err")" >&2; exit 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop exit" "$?" 0
  SERVER=
}
died() { # DESC STATUS: the daemon ended by itself with STATUS
  for _ in $(seq 150); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  wait "$SERVER" 2>/dev/null
  eq "$1: exit status" "$?" "$2"
  SERVER=
}
req() { # METHOD PATH [BODY]
  local args=(-sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  CODE=$(curl "${args[@]}" "${URL}${2#/}") || CODE=000
}
j() { jq -r "$@" "$S/body" 2>/dev/null; }
jobstate() { # ID: waits for the end; prints the state ($S/job)
  local s=timeout
  for _ in $(seq 900); do
    req GET "/api/jobs/$1"
    cp "$S/body" "$S/job"
    s=$(j '.job.state // empty')
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$s"
}
waitjob() { local s; s=$(jobstate "$1"); eq "job $1 ($(jq -r .job.kind "$S/job"))" "$s" done; [ "$s" = done ] || jq -c '.job | {error}' "$S/job" >&2; }
idle() {
  for _ in $(seq 400); do
    req GET "/api/jobs?state=queued,running"
    [ "$(j '.jobs | length')" = 0 ] && return 0
    sleep 0.1
  done
  fail "jobs still running: $(cat "$S/body")"
}
# post_restore BODY: POST a restore (409 job_running while the reconcile verify of the last one runs)
post_restore() {
  for _ in $(seq 300); do
    req POST /api/backup/restore "$1"
    [ "$CODE/$(j .error)" = 409/job_running ] || break
    sleep 0.1
  done
  eq "restore accepted" "$CODE" 202
}
sql() { sqlite3 -bail -cmd '.timeout 5000' "$DB" "$@"; }
state_of() { echo "$(sql 'SELECT count(*) FROM assets')/$(sql "SELECT rating FROM assets WHERE name = 'p1.jpg'")"; }
staged() { ls -A "$ST/snapshots" 2>/dev/null | grep -c -e '^restore' -e 'upgrade-'; }
nrepl() { ls "$ST/catalog" | grep -c '^okphotos.db.replaced-'; }
settings() { jq -cS .settings "$ST/config.json"; }
N=("$BIN" --state "$ST" --cache "$CA")

# ---- the library, snapshot S1, then newer work and other settings -----------------------------------------
start "${N[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "library created" "$CODE" 200
LIB=$(j .library_id)
for jid in $(j '.probe_jobs[].job_id'); do waitjob "$jid"; done
req PUT /api/settings '{"apply":{"policy":"manual"},"backup":{"schedule":{"mode":"off"}}}'
eq "settings" "$CODE" 200
req POST /api/import/scan "{\"source\":\"$S/src\",\"dest_folder\":\"Trip\"}"
SCAN=$(j .scan_id)
waitjob "$(j .job_id)"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
waitjob "$(j .job_id)"
for _ in $(seq 400); do
  [ "$(sql "SELECT count(*) FROM assets WHERE stored_path IS NOT NULL AND stored_path <> ''")" = 3 ] && break
  sleep 0.1
done
P1=$(sql "SELECT id FROM assets WHERE name = 'p1.jpg'")
req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":2}"
eq "rating 2" "$CODE" 200
idle
req POST /api/backup/run '{}'
eq "backup" "$CODE" 202
waitjob "$(j .job_id)"
S1=$(jq -r .job.result.snapshot.name "$S/job")
case "$S1" in okphotos-*.db.gz) pass ;; *) fail "no snapshot: $(cat "$S/job")" ;; esac
SET1=$(settings)
req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
eq "rating 5" "$CODE" 200
req PUT /api/settings '{"verify":"size","backup":{"retention":{"daily":9}}}'
eq "other settings than S1's" "$CODE" 200
SETX=$(settings)
[ "$SETX" != "$SET1" ] && pass || fail "the settings did not change"
stop
eq "before: 3 photos, rating 5" "$(state_of)" 3/5
NMIG=$(ls internal/catalog/migrations/*.sql | wc -l)
cp "$BK/catalog/$S1" "$S/S1.gz"
S1SHA=$(sha256sum <"$S/S1.gz")

# ---- 1. a snapshot of an older catalog schema ---------------------------------------------------------------
# mkold OUT LAST LIBRARY [SQL]: a checkpointed WAL catalog holding the migrations 1..LAST as
# okphotosd records them (internal/catalog/migrate.go), of LIBRARY, with one collection.
mkold() {
  local out=$1 last=$2 lib=$3 extra=${4:-} n=0 f
  rm -f "$out" "$out-wal" "$out-shm"
  {
    echo "PRAGMA journal_mode = WAL;"
    echo "CREATE TABLE IF NOT EXISTS schema_migrations (
			version    INTEGER PRIMARY KEY,
			name       TEXT NOT NULL,
			sha256     TEXT NOT NULL,
			applied_at TEXT NOT NULL
		);"
    for f in internal/catalog/migrations/*.sql; do
      n=$((n + 1))
      [ "$n" -le "$last" ] || break
      echo "BEGIN;"
      cat "$f"
      echo ";"
      echo "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES($n, '$(basename "$f")', '$(sha256sum <"$f" | cut -c1-64)', '2026-01-01T00:00:00Z');"
      echo "PRAGMA user_version = $n;"
      echo "COMMIT;"
    done
    echo "INSERT INTO settings(key, value) VALUES('library_id', '$lib');"
    echo "INSERT INTO collections(id, name, name_fold, created_at, updated_at) VALUES(1, 'Older', 'older', '2026-01-01T00:00:00Z', '2026-01-01T00:00:00Z');"
    echo "$extra"
    echo "PRAGMA wal_checkpoint(TRUNCATE);"
  } | sqlite3 -bail "$out" >/dev/null || { echo "state_restore_safety.sh: cannot build an older catalog" >&2; exit 1; }
}
snap() { gzip -c "$1" >"$BK/catalog/$2"; } # FILE NAME: a snapshot file on the backup root
if [ "$NMIG" -ge 2 ]; then
  OLDV=$((NMIG - 1))
  SOLD=okphotos-20200101T000000Z.db.gz SWORK=okphotos-20200102T000000Z.db.gz SFOR=okphotos-20200103T000000Z.db.gz
  mkold "$S/old.db" "$OLDV" "$LIB"
  eq "the older catalog: schema $OLDV" "$(sqlite3 "$S/old.db" 'PRAGMA user_version')/$(sqlite3 "$S/old.db" 'SELECT count(*) FROM schema_migrations')" "$OLDV/$OLDV"
  snap "$S/old.db" "$SOLD"
  OLDSHA=$(sha256sum <"$BK/catalog/$SOLD")
  mkold "$S/work.db" "$OLDV" "$LIB" "INSERT INTO batches(id, plan_id, kind, kinds, created_at) VALUES(1, 'p_1', 'sync', '[\"store\"]', '2026-01-01T00:00:00Z');
    INSERT INTO ops(id, batch_id, kind, src_root, src, dst_root, dst, step, state, attempts, bytes, created_at, updated_at)
      VALUES(1, 1, 'store', 'inbox', 'x', 'working', 'x', 'copy', 'queued', 0, 1, '2026-01-01T00:00:00Z', '2026-01-01T00:00:00Z');" 2>/dev/null &&
    snap "$S/work.db" "$SWORK" || SWORK=
  mkold "$S/foreign.db" "$OLDV" "$(printf '%032d' 7)"
  snap "$S/foreign.db" "$SFOR"
  start "${N[@]}"
  PID0=$SERVER URL0=$URL INO=$(st_ino "$DB") NR0=$(nrepl)
  # refused first: another library, work in progress, a newer schema
  post_restore "{\"snapshot\":\"$SFOR\",\"replace\":true}"
  eq "older snapshot of another library: refused before any migration" "$(jobstate "$(j .job_id)")/$(jq -r .job.error.error "$S/job")" failed/snapshot_invalid
  jq -r .job.error.message "$S/job" | grep -q 'library_id' && pass || fail "foreign older snapshot: $(jq -c .job.error "$S/job")"
  hasnt "foreign older snapshot never migrated" "was migrated to this program's catalog schema"
  if [ -n "$SWORK" ]; then
    post_restore "{\"snapshot\":\"$SWORK\",\"replace\":true}"
    eq "older snapshot with work in progress: refused" "$(jobstate "$(j .job_id)")/$(jq -r .job.error.error "$S/job")" failed/snapshot_invalid
    hasnt "older snapshot with work in progress never migrated" "was migrated to this program's catalog schema"
    jq -r .job.error.message "$S/job" | grep -qi 'work' && pass || fail "older snapshot with work in progress: $(jq -c .job.error "$S/job")"
  fi
  gzip -dc "$S/S1.gz" >"$S/newer.db"
  sqlite3 "$S/newer.db" "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES($((NMIG + 1)), '9999_future.sql', '$(printf '%064d' 1)', '2026-01-01T00:00:00Z'); PRAGMA user_version = $((NMIG + 1));"
  SNEW=okphotos-20200104T000000Z.db.gz
  snap "$S/newer.db" "$SNEW"
  post_restore "{\"snapshot\":\"$SNEW\",\"replace\":true}"
  eq "snapshot of a newer schema: refused" "$(jobstate "$(j .job_id)")/$(jq -r .job.error.error "$S/job")" failed/snapshot_invalid
  jq -r .job.error.message "$S/job" | grep -q 'another OKPhotos' && pass || fail "newer snapshot: $(jq -c .job.error "$S/job")"
  eq "refusals: the catalog is the same file, nothing staged, no journal, nothing kept" "$(st_ino "$DB")/$(staged)/$([ -e "$J" ] && echo journal)/$(nrepl)" "$INO/0//$NR0"
  req GET /api/status
  eq "refusals: served as before" "$CODE/$(j .library.assets)" 200/3
  req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":4}"
  eq "refusals: writes go on" "$CODE" 200
  # the restore of the older snapshot: migrated on the staged copy, installed live
  post_restore "{\"snapshot\":\"$SOLD\",\"replace\":true}"
  RJ=$(j .job_id)
  eq "older snapshot: restored" "$(jobstate "$RJ")/$(jq -r '.job.error // "none"' "$S/job")" done/none
  eq "older snapshot: result" "$(jq -c '.job.result | [.snapshot.name, .library_id, .assets]' "$S/job")" "[\"$SOLD\",\"$LIB\",0]"
  kill -0 "$PID0" 2>/dev/null && [ "$SERVER" = "$PID0" ] && [ "$URL" = "$URL0" ] && pass || fail "older snapshot: the daemon did not stay"
  eq "older snapshot: no restart" "$(grep -c '^http://127.0.0.1:' "$S/d.out")" 1
  has "older snapshot: migrated before the install" "the staged copy of $SOLD was migrated to this program's catalog schema"
  has "older snapshot: installed" "the restore of $SOLD was installed"
  has "older snapshot: served by the same process" "the new catalog is served (same process, same endpoint)"
  req GET /api/status
  eq "older snapshot: the same process serves it" "$CODE/$(j -c '[.library.library_id, .library.assets]')" "200/[\"$LIB\",0]"
  eq "older snapshot: exactly the shipped schema now" "$(sql 'SELECT count(*) FROM schema_migrations')/$(sql 'PRAGMA user_version')/$(sql 'PRAGMA journal_mode')/$(sql 'PRAGMA integrity_check')" "$NMIG/$NMIG/wal/ok"
  eq "older snapshot: its rows" "$(sql 'SELECT name FROM collections')/$(sql "SELECT value FROM settings WHERE key = 'library_id'")" "Older/$LIB"
  eq "older snapshot: migration hashes are the shipped files'" "$(sql "SELECT group_concat(sha256, ',') FROM (SELECT sha256 FROM schema_migrations ORDER BY version)")" \
    "$(for f in internal/catalog/migrations/*.sql; do sha256sum <"$f" | cut -c1-64; done | paste -sd, -)"
  eq "older snapshot: the backups row records the file's own schema" "$(sql "SELECT state || '/' || schema_version || '/' || sha256 FROM backups WHERE name = '$SOLD'")" "ok/$OLDV/$(echo "$OLDSHA" | cut -c1-64)"
  eq "older snapshot: the snapshot file is untouched" "$(sha256sum <"$BK/catalog/$SOLD")" "$OLDSHA"
  eq "older snapshot: no journal, no staging, no migration scratch" "$([ -e "$J" ] && echo journal)$(staged)" 0
  eq "older snapshot: the previous catalog kept whole" "$(nrepl)/$(sqlite3 "file:$ST/catalog/$(ls "$ST/catalog" | grep '^okphotos.db.replaced-' | tail -1)?immutable=1" 'SELECT count(*) FROM assets')" "$((NR0 + 1))/3"
  req POST /api/collections '{"name":"After"}'
  eq "older snapshot: writes at once" "$CODE/$(sql "SELECT count(*) FROM collections")" 200/2
  req GET /api/backup
  eq "older snapshot: last_restore" "$(j -c '[.last_restore.state, .last_restore.snapshot, .restore_pending]')" "[\"installed\",\"$SOLD\",null]"
  stop
  start "${N[@]}"
  req GET /api/status
  eq "older snapshot: a restart opens it as any catalog" "$CODE/$(j .library.assets)" 200/0
  hasnt "older snapshot: nothing to upgrade at the next start" "upgraded catalog"
  # back to S1's catalog for what follows
  idle
  post_restore "{\"snapshot\":\"$S1\",\"replace\":true}"
  eq "S1 again" "$(jobstate "$(j .job_id)")" done
  idle
  req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
  req PUT /api/settings '{"verify":"size","backup":{"retention":{"daily":9}}}'
  eq "the newer state again" "$CODE" 200
  stop
  rm -f "$BK/catalog/$SOLD" "$BK/catalog/$SFOR" "$BK/catalog/$SNEW"
  [ -n "$SWORK" ] && rm -f "$BK/catalog/$SWORK"
  SETX=$(settings)
else
  echo "state_restore_safety.sh: one migration only: no older schema to restore" >&2
fi
eq "before the failure cases" "$(state_of)/$([ "$(settings)" != "$SET1" ] && echo other)" 3/5/other

if [ -n "$HOOKS" ] && [ -x "$HOOKS" ]; then
  H=("$HOOKS" --state "$ST" --cache "$CA")
  # ---- 2. a restore that fails after config.json took the snapshot's settings ---------------------------------
  for n in 45 46; do
    start BK_FAIL_AT=$n "${H[@]}"
    PID0=$SERVER
    idle
    CFG0=$(sha256sum <"$ST/config.json") INO=$(st_ino "$DB") NR0=$(nrepl)
    req GET /api/settings
    cp "$S/body" "$S/settings.before"
    post_restore "{\"snapshot\":\"$S1\",\"replace\":true,\"keep_settings\":false}"
    eq "fail $n: the job failed, no result" "$(jobstate "$(j .job_id)")/$(jq -r .job.error.error "$S/job")/$(jq -c .job.result "$S/job")" \
      "failed/$([ $n = 45 ] && echo io_error || echo snapshot_invalid)/null"
    kill -0 "$PID0" 2>/dev/null && pass || fail "fail $n: the daemon did not stay"
    has "fail $n: config.json had been written and was put back" "config.json is again what it was before the restore"
    eq "fail $n: config.json byte for byte" "$(sha256sum <"$ST/config.json")" "$CFG0"
    req GET /api/settings
    cmp -s "$S/body" "$S/settings.before" && pass || fail "fail $n: the running daemon serves other settings: $(cat "$S/body")"
    eq "fail $n: the previous catalog is the catalog (same file, one name), nothing kept of the attempt" \
      "$(st_ino "$DB")/$(st_nlink "$DB")/$(nrepl)/$(staged)/$([ -e "$J" ] && echo journal)" "$INO/1/$NR0/0/"
    req GET /api/status
    eq "fail $n: served by the same process" "$CODE/$(j .library.assets)" 200/3
    eq "fail $n: its rows and its copy of the settings" "$(state_of)/$(sql "SELECT value FROM settings WHERE key = 'config'" | jq -cS .)" "3/5/$SETX"
    eq "fail $n: no reconcile asked of a catalog that was not restored" "$(sql "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 0
    req GET /api/backup
    eq "fail $n: last_restore" "$(j -c '[.last_restore.state, .restore_pending]')" '["failed",null]'
    req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
    eq "fail $n: writes served again" "$CODE" 200
    stop
    eq "fail $n: integrity" "$(sql 'PRAGMA integrity_check')" ok
  done
  # a kill inside the undo: 46 (config.json still the snapshot's, the journal there: the next start
  # completes the restore), 47 (config.json back, the journal gone, the restored catalog still in
  # place with the previous one kept: an installed restore with the settings kept)
  start BK_FAIL_AT=46 BK_CRASH_AT=46 "${H[@]}"
  idle
  post_restore "{\"snapshot\":\"$S1\",\"replace\":true,\"keep_settings\":false}"
  died "kill at the start of the undo" 77
  [ -e "$J" ] && pass || fail "kill 46: no journal"
  start "${N[@]}"
  has "kill 46: the start completes the restore" "the restore of $S1 was installed"
  req GET /api/status
  eq "kill 46: S1 with its settings" "$CODE/$(state_of)/$(settings)" "200/3/2/$SET1"
  idle
  req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
  req PUT /api/settings '{"verify":"size","backup":{"retention":{"daily":9}}}'
  stop
  start BK_FAIL_AT=46 BK_CRASH_AT=47 "${H[@]}"
  idle
  NR0=$(nrepl)
  post_restore "{\"snapshot\":\"$S1\",\"replace\":true,\"keep_settings\":false}"
  died "kill in the middle of the undo" 77
  eq "kill 47: no journal, a catalog, the previous one kept" "$([ -e "$J" ] && echo journal)/$(sqlite3 "file:$DB?immutable=1" 'PRAGMA integrity_check')/$(nrepl)" "/ok/$((NR0 + 1))"
  start "${N[@]}"
  req GET /api/status
  eq "kill 47: the restored catalog under the settings that were kept" "$CODE/$(state_of)/$(settings)" "200/3/2/$SETX"
  has "kill 47: it is a restored catalog (its reconcile starts)" "reconcile after a restore"
  idle
  req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
  stop
  # a new install: the restored catalog does not open - no library again, config.json as it was
  ST4="$S/new/state" CA4="$S/new/cache"
  mkdir -p "$S/new"
  start BK_FAIL_AT=46 "$HOOKS" --state "$ST4" --cache "$CA4"
  PID0=$SERVER
  CFG4=$(sha256sum <"$ST4/config.json")
  post_restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\",\"keep_settings\":false}"
  eq "new install, fail 46: failed" "$(jobstate "$(j .job_id)")/$(jq -r .job.error.error "$S/job")" failed/snapshot_invalid
  kill -0 "$PID0" 2>/dev/null && pass || fail "new install, fail 46: the daemon did not stay"
  req GET /api/status
  eq "new install, fail 46: still no library" "$CODE/$(j .library)" 200/null
  eq "new install, fail 46: no catalog, no journal, config.json as it was" \
    "$(ls "$ST4/catalog" 2>/dev/null | grep -c .)/$(ls -A "$ST4/snapshots" | grep -c restore)/$(sha256sum <"$ST4/config.json")" "0/0/$CFG4"
  req PUT /api/settings '{"verify":"size"}'
  eq "new install, fail 46: the daemon still serves writes" "$CODE" 200
  stop

  # ---- 3. a swap of okphotosd's kind interrupted: the catalog moved aside ---------------------------------------
  : >"$S/hold"
  start BK_HOLD_AT=32 BK_HOLD_FILE="$S/hold" "${H[@]}"
  idle
  post_restore "{\"snapshot\":\"$S1\",\"replace\":true}"
  for _ in $(seq 300); do grep -q "test hold point 32" "$S/d.err" && break; sleep 0.1; done
  [ -e "$J" ] && pass || fail "moved aside: no journal at the hold"
  kill -KILL "$SERVER"
  wait "$SERVER" 2>/dev/null
  SERVER=
  rm -f "$S/hold"
  REPL=$(jq -r .replaced "$J")
  jq 'del(.native)' "$J" >"$S/journal.go" && cat "$S/journal.go" >"$J" # as okphotosd writes it
  for sfx in "" -wal -shm; do [ -e "$DB$sfx" ] && mv "$DB$sfx" "$REPL$sfx"; done # backup.moveDB
  [ ! -e "$DB" ] && [ -e "$REPL" ] && pass || fail "moved aside: setup"
  start "${N[@]}"
  has "moved aside: undone at the start" "an interrupted restore of $S1 was undone"
  req GET /api/status
  eq "moved aside: the library is served, not \"no library\"" "$CODE/$(j -c '[.library.library_id, .library.assets]')" "200/[\"$LIB\",3]"
  eq "moved aside: the previous catalog is back, journal and staging gone" "$(state_of)/$([ -e "$J" ] && echo journal)$(staged)/$([ -e "$REPL" ] && echo kept)" "3/5/0/"
  req POST /api/assets/marks "{\"ids\":[$P1],\"rating\":5}"
  eq "moved aside: writes served" "$CODE" 200
  stop
else
  echo "state_restore_safety.sh: HOOKS_BIN not set: failures inside the install are not tested" >&2
fi

# ---- 4. folders but no catalog (config_only); roots the restore inherits ------------------------------------
[ -e "$BK/catalog/$S1" ] || cp "$S/S1.gz" "$BK/catalog/$S1"
eq "S1 is the file that was written" "$(sha256sum <"$BK/catalog/$S1")" "$S1SHA"
ST5="$S/cfg/state" CA5="$S/cfg/cache" OTHER="$S/cfg/other-working" OTHERP="$S/cfg/other-picked"
mkdir -p "$S/cfg" "$OTHER" "$OTHERP"
start "$BIN" --state "$ST5" --cache "$CA5"
PID0=$SERVER
req PUT /api/storage/roots "{\"working\":\"$OTHER\",\"picked\":\"$OTHERP\",\"backup\":\"$BK\",\"config_only\":true}"
eq "folders only" "$CODE/$(ls "$ST5/catalog" 2>/dev/null | grep -c .)" 200/0
req GET /api/status
eq "folders only: no library" "$(j .library)" null
req POST /api/backup/restore '{}'
eq "folders only: the configured backup root is not restored from unasked" "$CODE/$(j -r '[.error, .param] | join(" ")')" "400/bad_request root"
req POST /api/backup/restore "{\"root\":\"$OTHER\"}"
eq "folders only: the configured working folder is not a backup root" "$CODE/$(j .error)" 409/marker_missing
[ -e "$ST5/catalog/okphotos.db" ] && fail "folders only: a catalog after refused restores" || pass
post_restore "{\"root\":\"$BK\",\"snapshot\":\"$S1\"}"
eq "folders only: restored" "$(jobstate "$(j .job_id)")/$(jq -c '.job.result | [.library_id, .assets]' "$S/job")" "done/[\"$LIB\",3]"
kill -0 "$PID0" 2>/dev/null && pass || fail "folders only: the daemon did not stay"
eq "folders only: config.json keeps the folders it had, never the snapshot's" \
  "$(jq -r '[.roots.working, .roots.picked, .roots.backup] | join(" ")' "$ST5/config.json")" "$OTHER $OTHERP $BK"
eq "folders only: the catalog's copies are config.json's" \
  "$(sqlite3 "$ST5/catalog/okphotos.db" "SELECT group_concat(value, ' ') FROM (SELECT value FROM settings WHERE key IN ('root.working', 'root.picked') ORDER BY key DESC)")" "$OTHER $OTHERP"
req GET /api/storage/roots
eq "folders only: the kept folders are not adopted as this library's roots" \
  "$(j -r '[.roots[] | select(.role == "working" or .role == "picked") | .state] | join(" ")')/$(find "$OTHER" "$OTHERP" -mindepth 1 | wc -l)" "offline offline/0"
idle
req POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
[ "$CODE" = 202 ] && jobstate "$(j .job_id)" >/dev/null
req GET /api/status
eq "folders only: the restored library is served" "$CODE/$(j -c '[.library.library_id, .library.assets]')" "200/[\"$LIB\",3]"
stop
eq "folders only: nothing was written to the kept folders, nor to the library's own roots" \
  "$(find "$OTHER" "$OTHERP" -mindepth 1 | wc -l)/$(ls "$WK/.okphotos")/$(ls "$PK/.okphotos")" "0/root.json/root.json"

# an okdisk:// root the snapshot records: written to config.json, its endpoint authorized by nobody
cat >"$S/listen.py" <<'PYEOF'
import socket, sys
s = socket.socket()
s.bind(("127.0.0.1", 0))
s.listen(8)
print(s.getsockname()[1], flush=True)
while True:
    c, _ = s.accept()
    with open(sys.argv[1], "a") as f:
        f.write("connection\n")
    c.close()
PYEOF
: >"$S/conn.log"
python3 -I "$S/listen.py" "$S/conn.log" >"$S/listen.port" 2>/dev/null &
LISTENER=$!
for _ in $(seq 100); do [ -s "$S/listen.port" ] && break; sleep 0.1; done
PORT=$(head -n1 "$S/listen.port")
case "$PORT" in '' | *[!0-9]*) echo "state_restore_safety.sh: no listener" >&2; exit 1 ;; esac
ODURI="okdisk://127.0.0.1:$PORT/Picked"
gzip -dc "$S/S1.gz" >"$S/od.db"
sqlite3 "$S/od.db" "INSERT INTO settings(key, value) VALUES('root.picked', '$ODURI') ON CONFLICT(key) DO UPDATE SET value = excluded.value"
SOD=okphotos-20200105T000000Z.db.gz
gzip -c "$S/od.db" >"$BK/catalog/$SOD"
ST6="$S/od/state" CA6="$S/od/cache"
mkdir -p "$S/od"
start "$BIN" --state "$ST6" --cache "$CA6" --okdisk-from-config
has "inherited okdisk: nothing authorized at the start" "config.json has no okdisk:// root"
post_restore "{\"root\":\"$BK\",\"snapshot\":\"$SOD\"}"
eq "inherited okdisk: restored" "$(jobstate "$(j .job_id)")" done
eq "inherited okdisk: the snapshot's root is in config.json" "$(jq -r .roots.picked "$ST6/config.json")" "$ODURI"
req GET /api/storage/roots
eq "inherited okdisk: not online" "$(j -r '[.roots[] | select(.role == "picked") | .state] | first')" offline
idle
req POST /api/storage/verify '{"depth":"quick","roles":["picked"]}'
[ "$CODE" = 202 ] && jobstate "$(j .job_id)" >/dev/null
req GET /api/storage/roots
eq "inherited okdisk: the endpoint was never contacted" "$(wc -l <"$S/conn.log")" 0
hasnt "inherited okdisk: not authorized by the restore" "okdisk endpoint authorized by the operator"
stop
# the operator's decision, at a start: --okdisk-from-config now names what config.json holds
start "$BIN" --state "$ST6" --cache "$CA6" --okdisk-from-config
has "inherited okdisk: authorized by the operator's flag at the next start" "okdisk endpoint authorized by the operator (--okdisk-from-config): $ODURI"
stop
start "$BIN" --state "$ST6" --cache "$CA6"
hasnt "inherited okdisk: and by nothing else" "okdisk endpoint authorized by the operator"
stop
rm -f "$BK/catalog/$SOD"

echo "state_restore_safety.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
