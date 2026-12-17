#!/bin/sh
# native/tests/live_restore_wal.sh - live restore must refuse when an external SQLite reader
# blocks a complete WAL TRUNCATE checkpoint or keeps -wal/-shm files beside the catalog, leaving
# the previous catalog open and current, and succeed live once the reader releases.
#
#   BIN=/abs/build/okphotos-native sh native/tests/live_restore_wal.sh
#
# Synthetic data only, isolated HOME, 127.0.0.1 only. Needs curl, jq, python3, sqlite3.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "live_restore_wal.sh: $BIN is not executable" >&2; exit 2; }
for tool in curl jq python3 sqlite3; do
  command -v "$tool" >/dev/null || { echo "live_restore_wal.sh: $tool not found" >&2; exit 2; }
done

MARK=.okphotos-native-live-wal-test
W=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-live-wal.XXXXXX") || exit 2
chmod 700 "$W" || exit 2
W=$(cd "$W" && pwd -P) || exit 2
: > "$W/$MARK" || exit 2
HOME="$W/home"
mkdir -p "$HOME" && chmod 700 "$HOME" || exit 2
export HOME

PID= RPID=
stop_reader() {
  [ -n "$RPID" ] || return 0
  kill -TERM "$RPID" 2>/dev/null
  wait "$RPID" 2>/dev/null
  RPID=
}
stop_daemon() {
  [ -n "$PID" ] || return 0
  kill -TERM "$PID" 2>/dev/null
  wait "$PID" 2>/dev/null
  PID=
}
cleanup() {
  [ -n "$RPID" ] && kill -KILL "$RPID" 2>/dev/null && wait "$RPID" 2>/dev/null
  [ -n "$PID" ] && kill -KILL "$PID" 2>/dev/null && wait "$PID" 2>/dev/null
  if [ -f "$W/$MARK" ] && [ -z "${KEEP:-}" ]; then rm -rf "$W"; else echo "kept $W" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

FAILS=0 PASSES=0
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
pass() { PASSES=$((PASSES + 1)); }
check() {
  _d=$1; shift
  if "$@"; then pass; else fail "$_d"; fi
}
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }

start_daemon() {
  : > "$W/out"
  "$BIN" --root "$1" --port 0 > "$W/out" 2>> "$W/log" &
  PID=$!
  _i=0
  while [ $_i -lt 400 ]; do
    URL=$(head -n 1 "$W/out" 2>/dev/null)
    case $URL in http://127.0.0.1:*/) URL=${URL%/}; return 0;; esac
    if ! kill -0 "$PID" 2>/dev/null; then wait "$PID"; PID=; return 1; fi
    sleep 0.05; _i=$((_i + 1))
  done
  stop_daemon
  return 1
}

req() {
  _m=$1 _p=$2; shift 2
  ST=$(curl -q --noproxy 127.0.0.1 -g -sS --max-time 30 -o "$W/body" -w '%{http_code}' -X "$_m" \
       -H 'X-OKPhotos: 1' "$@" "$URL$_p") || ST=000
}
get() { req GET "$@"; }
post() { req POST "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
put() { req PUT "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
jb() { jq -r "$1" "$W/body"; }

wait_job() {
  _i=0
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(jb '.job.state // empty' 2>/dev/null)
    case $JSTATE in done|failed|cancelled) break;; esac
    _i=$((_i + 1)); [ $_i -gt 1200 ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  JERR=$(jb '.job.error.error // empty' 2>/dev/null)
  JMSG=$(jb 'if .job.result != null then (.job.result | tojson)
             elif .job.error != null then "\(.job.error.error): \(.job.error.message)"
             else (.job.progress.message // .job.message // "") end' 2>/dev/null)
}

run_restore() {
  _n=0
  while :; do
    post /api/backup/restore "$1"
    [ "$ST" = 409 ] && [ "$(jb .error)" = job_running ] && [ $_n -lt 200 ] || break
    _n=$((_n + 1)); sleep 0.05
  done
  if [ "$ST" = 202 ]; then
    wait_job "$(jb .job_id)"
  else
    JSTATE="http-$ST" JERR="" JMSG=$(head -c 300 "$W/body")
  fi
}

# start_reader TAG: holds a real external SQLite read transaction on $DB until $W/$TAG.release.
start_reader() {
  _tag=$1
  rm -f "$W/$_tag.ready" "$W/$_tag.release"
  python3 -I - "$DB" "$W/$_tag.ready" "$W/$_tag.release" <<'PYEOF' &
import os, sqlite3, sys, time

db_path, ready_path, release_path = sys.argv[1], sys.argv[2], sys.argv[3]
conn = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True, isolation_level=None)
conn.execute("BEGIN")
conn.execute("SELECT count(*) FROM assets").fetchall()
tmp = ready_path + ".tmp"
with open(tmp, "w") as f:
    f.write("ready\n")
os.replace(tmp, ready_path)
deadline = time.monotonic() + 60.0
while not os.path.exists(release_path) and time.monotonic() < deadline:
    time.sleep(0.05)
conn.execute("ROLLBACK")
conn.close()
PYEOF
  RPID=$!
  _i=0
  while [ $_i -lt 200 ]; do
    [ -f "$W/$_tag.ready" ] && return 0
    if ! kill -0 "$RPID" 2>/dev/null; then wait "$RPID"; RPID=; return 1; fi
    sleep 0.05; _i=$((_i + 1))
  done
  stop_reader
  return 1
}

release_reader() {
  : > "$W/$1.release"
  if [ -n "$RPID" ]; then
    wait "$RPID" 2>/dev/null
    RPID=
  fi
}

n_replaced() { ls "$R/state/catalog" | grep -c '^okphotos\.db\.replaced-[0-9TZ-]*$'; }

# ---- setup: isolated native root with 5 synthetic assets and one snapshot ----------------------
R="$W/root"
"$BIN" init --root "$R" >/dev/null || { echo "live_restore_wal.sh: init failed" >&2; exit 1; }
DB="$R/state/catalog/okphotos.db"
{
  echo "INSERT INTO folders(id, name, name_fold, path, path_fold, created_at) VALUES(1, 'f', 'f', 'f', 'f', '2026-12-01T00:00:00Z');"
  for i in 1 2 3 4 5; do
    printf "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, imported_at, want_path) VALUES(randomblob(32), %d, 'jpeg', 1, 'a%d.jpg', 'a%d.jpg', '2026-12-01T00:00:00Z', 'f/a%d.jpg');\n" "$i" "$i" "$i" "$i"
  done
  echo "PRAGMA wal_checkpoint(TRUNCATE);"
} | sqlite3 -bail "$DB" >/dev/null || { echo "live_restore_wal.sh: seed failed" >&2; exit 1; }

start_daemon "$R" || { echo "live_restore_wal.sh: daemon did not start: $(tail -5 "$W/log")" >&2; exit 1; }
DPID=$PID DURL=$URL
check "daemon serves on 127.0.0.1" [ -n "$DURL" ]

post /api/backup/run '{}'
check "backup accepted" eq "$ST" 202
wait_job "$(jb .job_id)"
check "backup job done ($JSTATE: $JMSG)" eq "$JSTATE" done
S=$(printf '%s' "$JMSG" | jq -r '.snapshot.name')
check "snapshot created" [ -f "$R/backup/catalog/$S" ]

# ---- case 1: external read transaction retains uncheckpointed WAL pages (busy/log check) -------
check "reader 1 holds external read transaction" start_reader r1
post /api/assets/marks '{"ids":[1],"rating":5}'
check "write rating=5 into WAL while reader 1 active" eq "$ST" 200
put /api/settings '{"transfers_per_root":3}'
check "write settings into WAL while reader 1 active" eq "$ST" 200
check "WAL file is non-empty before restore" [ -s "$DB-wal" ]

run_restore "{\"replace\":true,\"snapshot\":\"$S\",\"keep_settings\":false}"
check "case 1: restore refused while reader retains WAL ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && [ "$2" = io_error ] && case "$3" in *checkpoint*busy=1*) exit 0;; esac; exit 1' _ "$JSTATE" "$JERR" "$JMSG"
check "case 1: same daemon process still serves" sh -c 'kill -0 "$1" && [ "$1" = "$2" ] && [ "$3" = "$4" ]' _ "$DPID" "$PID" "$DURL" "$URL"
check "case 1: no catalog renamed aside" eq "$(n_replaced)" 0
check "case 1: no restore journal left" [ ! -e "$R/state/snapshots/restore.json" ]
check "case 1: no restore staging left" sh -c '! ls "$1"/state/snapshots/restore-* >/dev/null 2>&1' _ "$R"
get /api/assets/1
check "case 1: old catalog remains current (rating=5)" sh -c '[ "$1" = 200 ] && [ "$2" = 5 ]' _ "$ST" "$(jb .asset.rating)"
get /api/settings
check "case 1: old settings remain current (transfers_per_root=3)" sh -c '[ "$1" = 200 ] && [ "$2" = 3 ]' _ "$ST" "$(jb .transfers_per_root)"
put /api/settings '{"transfers_per_root":4}'
check "case 1: writes still succeed on old catalog" eq "$ST" 200
get /api/backup
check "case 1: nothing restore_pending" eq "$(jb .restore_pending)" null

release_reader r1

# ---- case 2: clean WAL + external read transaction (post-close -wal/-shm check & reattach) -----
# Checkpoint WAL to 0 frames while daemon is idle, then hold an external read transaction so
# PRAGMA wal_checkpoint(TRUNCATE) returns (0,0,0) and close leaves -wal/-shm on disk.
CK=$(sqlite3 -batch "$DB" "PRAGMA wal_checkpoint(TRUNCATE);")
check "clean WAL checkpoint before case 2 ($CK)" eq "$CK" "0|0|0"
check "reader 2 holds external read transaction on clean WAL" start_reader r2

run_restore "{\"replace\":true,\"snapshot\":\"$S\",\"keep_settings\":false}"
check "case 2: restore refused when -wal/-shm remain after close ($JSTATE: $JMSG)" sh -c '[ "$1" = failed ] && [ "$2" = io_error ] && case "$3" in *-wal*|*-shm*) exit 0;; esac; exit 1' _ "$JSTATE" "$JERR" "$JMSG"
check "case 2: same daemon process still serves" sh -c 'kill -0 "$1" && [ "$1" = "$2" ] && [ "$3" = "$4" ]' _ "$DPID" "$PID" "$DURL" "$URL"
check "case 2: no catalog renamed aside" eq "$(n_replaced)" 0
check "case 2: no restore journal left" [ ! -e "$R/state/snapshots/restore.json" ]
check "case 2: no restore staging left" sh -c '! ls "$1"/state/snapshots/restore-* >/dev/null 2>&1' _ "$R"
get /api/assets/1
check "case 2: reattached old catalog serves rating=5" sh -c '[ "$1" = 200 ] && [ "$2" = 5 ]' _ "$ST" "$(jb .asset.rating)"
get /api/settings
check "case 2: reattached old catalog serves transfers_per_root=4" sh -c '[ "$1" = 200 ] && [ "$2" = 4 ]' _ "$ST" "$(jb .transfers_per_root)"
put /api/settings '{"transfers_per_root":5}'
check "case 2: writes succeed on reattached old catalog" eq "$ST" 200
get /api/backup
check "case 2: nothing restore_pending" eq "$(jb .restore_pending)" null

release_reader r2

# ---- case 3: once external reader releases, restore succeeds live (same process) ---------------
run_restore "{\"replace\":true,\"snapshot\":\"$S\",\"keep_settings\":false}"
check "case 3: follow-up restore succeeds live ($JSTATE: $JMSG)" eq "$JSTATE" done
check "case 3: result names snapshot and 5 assets without restart_required" sh -c 'printf "%s" "$1" | jq -e ".snapshot.name == \"$2\" and .assets == 5 and (has(\"restart_required\") | not)" >/dev/null' _ "$JMSG" "$S"
check "case 3: same daemon process serves restored catalog" sh -c 'kill -0 "$1" && [ "$1" = "$2" ] && [ "$3" = "$4" ]' _ "$DPID" "$PID" "$DURL" "$URL"
get /api/status
check "case 3: status shows 5 assets" sh -c '[ "$1" = 200 ] && [ "$2" = 5 ]' _ "$ST" "$(jb .library.assets)"
get /api/assets/1
check "case 3: restored catalog serves snapshot rating=0" sh -c '[ "$1" = 200 ] && [ "$2" = 0 ]' _ "$ST" "$(jb .asset.rating)"
get /api/settings
check "case 3: restored catalog serves snapshot settings" sh -c '[ "$1" = 200 ] && [ "$2" != 5 ]' _ "$ST" "$(jb .transfers_per_root)"
check "case 3: exactly one previous catalog renamed aside" eq "$(n_replaced)" 1
check "case 3: no -wal/-shm beside previous catalog" sh -c '! ls "$1"/state/catalog/okphotos.db.replaced-*-wal "$1"/state/catalog/okphotos.db.replaced-*-shm >/dev/null 2>&1' _ "$R"
REPL=$(ls "$R/state/catalog" | grep '^okphotos\.db\.replaced-' | head -n 1)
check "case 3: previous catalog integrity ok" eq "$(sqlite3 -batch "$R/state/catalog/$REPL" 'PRAGMA integrity_check;')" ok
check "case 3: previous catalog preserved WAL rating=5" eq "$(sqlite3 -batch "$R/state/catalog/$REPL" 'SELECT rating FROM assets WHERE id = 1;')" 5
check "case 3: previous catalog preserved WAL transfers_per_root=5" eq "$(sqlite3 -batch "$R/state/catalog/$REPL" "SELECT json_extract(value, '\$.transfers_per_root') FROM settings WHERE key = 'config';")" 5
post /api/assets/marks '{"ids":[2],"rating":3}'
check "case 3: live write after restore succeeds" eq "$ST" 200
get /api/assets/2
check "case 3: live write persisted in restored catalog" sh -c '[ "$1" = 200 ] && [ "$2" = 3 ]' _ "$ST" "$(jb .asset.rating)"

stop_daemon

echo "live_restore_wal.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
