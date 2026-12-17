#!/bin/sh
# native/tests/storage.sh - the native storage engine (native/storage.c, st_*.c) over HTTP.
#
#   BIN=/abs/build/okphotos-native sh native/tests/storage.sh     (from the repository root;
#                                                                  `make native-check` does this)
#
# Runs the real daemon "$BIN" --root ROOT --port 0 on fresh roots made by "$BIN" init under one
# mktemp -d directory in $TMPDIR (native-check puts it below build/), reads the URL from its
# first stdout line and checks the storage endpoints with curl and jq. Catalog rows are seeded
# with the sqlite3 CLI only while the daemon is stopped; while it runs the catalog is only read.
# Covers roots and markers, store, the sync plan and apply (promote, demote, move, sidecar_put,
# trash), ops listing and retry, refusals (dest_exists, symlinks), crash recovery, verify and
# repair plans, empty trash, cache, temp, offline roots, and the regressions of "only ENOENT is
# missing": unreadable originals, folders, cache copies and trash are never reported missing,
# repaired, forgotten or deleted; and a freshly imported library verifies clean.
# Needs curl, jq, sqlite3, sha256sum and build/okphotoctl (make core). Synthetic data only; no
# network beyond the daemon's own 127.0.0.1 port. KEEP=1 keeps the scratch directory.
set -u
. "$(dirname "$0")/lib/compat.sh"

here=$(cd "$(dirname "$0")/../.." && pwd) || exit 2
cd "$here" || exit 2
die() { echo "storage.sh: $*" >&2; exit 2; }
BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || die "$BIN is not executable"
for c in curl jq sqlite3 sha256sum; do command -v "$c" >/dev/null || die "$c not found"; done
[ "$(id -u)" != 0 ] || die "run as a normal user: the permission checks need one"
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"

W=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-storage.XXXXXX") || exit 2
W=$(cd "$W" && pwd -P) || exit 2
PID=
cleanup() {
  if [ -n "$PID" ]; then kill "$PID" 2>/dev/null; wait "$PID" 2>/dev/null; fi
  chmod -R u+rwX "$W" 2>/dev/null
  if [ -n "${KEEP:-}" ]; then echo "kept $W" >&2; else rm -rf "$W"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

FAILS=0 CHECKS=0
check() { # check DESC COMMAND...
  _d=$1; shift
  CHECKS=$((CHECKS + 1))
  if "$@"; then :; else FAILS=$((FAILS + 1)); echo "FAIL: $_d" >&2; fi
}
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }

# ---- the daemon --------------------------------------------------------------------------------
start() { # start ROOT: runs the daemon, sets URL
  : > "$W/url"
  "$BIN" --root "$1" --port 0 > "$W/url" 2>> "$W/server.log" &
  PID=$!
  _i=0
  while [ ! -s "$W/url" ]; do
    _i=$((_i + 1)); [ $_i -gt 200 ] && die "the daemon printed no URL: $(tail -5 "$W/server.log")"
    sleep 0.05
  done
  URL=$(head -1 "$W/url"); URL=${URL%/}
}
# how_ended STATUS: "exit status N" or "killed by signal N" (a shell's wait status).
how_ended() { if [ "$1" -gt 128 ]; then echo "killed by signal $(($1 - 128))"; else echo "exit status $1"; fi; }
# daemon_gone: true (once, with the reason and the log's tail on stderr) when the daemon under
# test has ended by itself; a failed request calls it, so a daemon death is never silent.
daemon_gone() {
  [ -n "$PID" ] || return 1
  case $(ps -o stat= -p "$PID" 2>/dev/null) in ''|Z*) ;; *) return 1;; esac
  wait "$PID"; _st=$?
  echo "  the daemon (pid $PID) ended by itself: $(how_ended $_st); its log ends:" >&2
  tail -20 "$W/server.log" | sed 's/^/    /' >&2
  PID=
  return 0
}
# stop: SIGTERM; the daemon must end with status 0 (a check, so a crash at shutdown is seen).
stop() {
  [ -n "$PID" ] || return 0
  if daemon_gone; then
    CHECKS=$((CHECKS + 1)) FAILS=$((FAILS + 1)); echo "FAIL: the daemon was running until stop" >&2; return 0
  fi
  kill "$PID" 2>/dev/null; wait "$PID"; _st=$?
  CHECKS=$((CHECKS + 1))
  [ "$_st" = 0 ] || { FAILS=$((FAILS + 1)); echo "FAIL: SIGTERM ended the daemon (pid $PID) with $(how_ended $_st)" >&2
    tail -20 "$W/server.log" | sed 's/^/    /' >&2; }
  PID=
}

# req METHOD PATH [curl args]: ST is the status, $W/body the body.
req() {
  _m=$1 _p=$2; shift 2
  : > "$W/body"
  ST=$(curl -sS --max-time 60 --path-as-is -o "$W/body" -w '%{http_code}' -X "$_m" -H 'X-OKPhotos: 1' "$@" "$URL$_p" 2>> "$W/curl.err") ||
    { echo "  curl $_m $_p: $(tail -1 "$W/curl.err")" >&2; ST=000; daemon_gone || :; }
}
get() { req GET "$1"; }
send() { req "$1" "$2" -H 'Content-Type: application/json' --data-binary "$3"; }
j() { jq -r "$1" "$W/body" 2>/dev/null; }
expect() { # expect DESC STATUS [JQ-TEST...]: the status and every jq test on the body
  _d=$1 _s=$2; shift 2
  _ok=1
  [ "$ST" = "$_s" ] || _ok=0
  for _e in "$@"; do
    if [ $_ok = 1 ] && ! jq -e "$_e" "$W/body" >/dev/null 2>&1; then _ok=0; echo "  failed: $_e" >&2; fi
  done
  CHECKS=$((CHECKS + 1))
  [ $_ok = 1 ] || { FAILS=$((FAILS + 1)); echo "FAIL: $_d (HTTP $ST): $(head -c 400 "$W/body")" >&2; }
}

# wait_job ID: polls GET /api/jobs/ID until it ends (90 s); JSTATE, and $W/result the job's
# result object (storage's final message "result {...}"; at most 255 bytes, so a long result
# leaves out zero findings and says "truncated":true).
wait_job() {
  _t=$(($(date +%s) + 90))
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(j '.job.state // empty')
    case $JSTATE in done|failed|cancelled) break;; esac
    [ "$(date +%s)" -gt $_t ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  jq -c '.job.result // (.job.progress.message // "" | sub("^result "; "") | fromjson?) // empty' "$W/body" > "$W/result" 2>/dev/null
}
rt() { jq -e "$1" "$W/result" >/dev/null 2>&1 || { echo "  result: $(head -c 400 "$W/result")" >&2; return 1; }; }
rv() { jq -r "$1" "$W/result" 2>/dev/null; }

# ---- the catalog -------------------------------------------------------------------------------
q() { sqlite3 -batch -cmd '.timeout 5000' "$DB" "$1"; }
# ops_idle: waits until no operation is queued or running (60 s).
ops_idle() {
  _t=$(($(date +%s) + 60))
  while [ "$(q "SELECT count(*) FROM ops WHERE state IN ('queued','running')")" != 0 ]; do
    [ "$(date +%s)" -gt $_t ] && { echo "  ops live: $(q "SELECT id, kind, step, state FROM ops WHERE state IN ('queued','running')")" >&2; return 1; }
    sleep 0.1
  done
}
op_state() { # op_state ID STATE [SECONDS]: waits until the operation is in STATE
  [ -n "$1" ] || { echo "  no operation" >&2; return 1; }
  _t=$(($(date +%s) + ${3:-60}))
  while [ "$(q "SELECT state FROM ops WHERE id = $1")" != "$2" ]; do
    [ "$(date +%s)" -gt $_t ] && { echo "  op $1: $(q "SELECT state, step, last_error FROM ops WHERE id = $1")" >&2; return 1; }
    sleep 0.1
  done
}
# seed_asset FOLDER NAME CONTENT (daemon stopped): an imported asset waiting in the inbox (tier
# '', import i_00001, the inbox copy inbox/i_00001/<sha>.<ext>); recovery queues its store.
seed_asset() {
  printf '%s' "$3" > "$W/blob"
  _h=$(sha256sum "$W/blob" | cut -c1-64)
  _x=$(printf '%s' "${2##*.}" | tr 'A-Z' 'a-z')
  mkdir -p "$R/inbox/i_00001" && cp "$W/blob" "$R/inbox/i_00001/$_h.$_x"
  sqlite3 -batch "$DB" "INSERT OR IGNORE INTO folders (parent_id, name, name_fold, path, path_fold, created_at)
      VALUES (NULL, '$1', lower('$1'), '$1', lower('$1'), '2026-12-16T00:00:00Z');
    INSERT INTO assets (sha256, size, kind, folder_id, name, name_fold, imported_at, want_path, import_id)
      VALUES (x'$_h', $(wc -c < "$W/blob"), 'jpeg', (SELECT id FROM folders WHERE path = '$1'), '$2', lower('$2'),
              '2026-12-16T00:00:00Z', '$1/$2', 'i_00001');
    SELECT id FROM assets WHERE name = '$2';"
}
id_of() { q "SELECT id FROM assets WHERE name = '$1'"; }
content() { cat "$1" 2>/dev/null; }
bad_copies() { find "$R/originals/w/.okphotos/trash" -name '*.bad-*' 2>/dev/null | wc -l | tr -d ' '; }

# ==== a root with the inbox/store model ==========================================================
R=$W/root
DB=$R/state/catalog/okphotos.db
"$BIN" init --root "$R" >/dev/null 2>> "$W/server.log" || die "init failed"
LIB=$(sqlite3 -batch "$DB" "SELECT value FROM settings WHERE key = 'library_id'")
start "$R"

get /api/storage/roots
expect "roots unset" 200 '.library_id | length == 32' '.roots[0].state == "unset"' '.roots[3].role == "previews"'
get '/api/storage/roots?x=1';      expect "unknown query" 400 '.param == "x"'
req DELETE /api/storage/roots;     expect "405" 405 '.error == "method_not_allowed"'
get /api/storage/plan;             expect "no tier roots: no plan" 503 '.error == "root_offline"'
get /api/storage/temp;             expect "temp default" 200 '.source == "default"'
get /api/storage/cache;            expect "cache" 200 '.kinds[0].kind == "thumbs"' '.kinds[4].count == 0'

# ---- PUT roots: refusals, then markers ---------------------------------------------------------
WR=$R/originals/w PR=$R/originals/p BK=$R/backup
mkdir -p "$WR" "$PR"
send PUT /api/storage/roots "{\"working\":\"/tmp\",\"picked\":\"$PR\",\"backup\":\"$BK\"}"
expect "outside the root" 400 '.reason == "outside_root"' '.param == "working"'
send PUT /api/storage/roots "{\"working\":\"$PR/../w\",\"picked\":\"$PR\",\"backup\":\"$BK\"}"
expect "dot-dot" 400 '.reason == "not_absolute"'
mkdir -p "$W/outside" && ln -s "$W/outside" "$R/originals/link"
send PUT /api/storage/roots "{\"working\":\"$R/originals/link\",\"picked\":\"$PR\",\"backup\":\"$BK\",\"create_markers\":true}"
expect "symlink root refused" 400 '.param == "working"'
check "nothing written through the symlink" eq "$(ls -A "$W/outside")" ""
rm "$R/originals/link"
send PUT /api/storage/roots "{\"working\":\"$WR\",\"picked\":\"$WR\",\"backup\":\"$BK\"}"
expect "overlap" 400 '.reason == "overlap"'
send PUT /api/storage/roots "{\"working\":\"$WR\",\"picked\":\"$PR\",\"backup\":\"$BK\"}"
expect "marker_missing" 409 '.error == "marker_missing"' '.roles[2] != null'
check "no marker without confirmation" test ! -e "$WR/.okphotos"
send PUT /api/storage/roots "{\"working\":\"$WR\",\"picked\":\"$PR\",\"backup\":\"$BK\",\"previews\":\"okdisk://nas/x\",\"create_markers\":true}"
expect "previews refused" 400 '.reason == "unsupported"'
ROOTS="{\"working\":\"$WR\",\"picked\":\"$PR\",\"backup\":\"$BK\",\"create_markers\":true}"
send PUT /api/storage/roots "$ROOTS"
expect "roots set" 200 ".library_id == \"$LIB\"" '.roots[0].state == "online"' '.roots[1].state == "online"' \
  '.roots[2].state == "online"' '.probe_jobs[2].job_id != null'
PROBES=$(j '.probe_jobs[].job_id')
for _p in $PROBES; do wait_job "$_p"; done
check "markers" test -f "$WR/.okphotos/root.json" -a -f "$PR/.okphotos/root.json" -a -f "$BK/.okphotos/root.json"
get /api/storage/roots;            expect "probe ok" 200 '.roots[0].probe.ok == true'
check "probe cleaned up" eq "$(ls -A "$WR/.okphotos" | grep -c '^probe-')" 0
send PUT /api/storage/roots "$ROOTS"
expect "same roots again keep the library" 200 ".library_id == \"$LIB\""
stop

# ---- store: inbox -> working root (STORAGE.md 8.1), queued by the recovery at start ------------
A1=$(seed_asset 2026 A1.JPG alpha-bytes-1)
A2=$(seed_asset 2026 B2.JPG beta-bytes-22)
A3=$(seed_asset 2026 C3.JPG gamma-bytes-333)
start "$R"
check "stores ran" ops_idle
check "stores done" eq "$(q "SELECT count(*) FROM ops WHERE kind = 'store' AND state = 'done'")" 3
check "stored files" test -f "$WR/2026/A1.JPG" -a -f "$WR/2026/C3.JPG"
check "tier working, inbox released (cap 0)" eq "$(q "SELECT count(*) FROM assets WHERE tier = 'working' AND local_state = 'none'")" 3
check "inbox drained" test ! -e "$R/inbox/i_00001"
check "stored bytes" eq "$(content "$WR/2026/B2.JPG")" beta-bytes-22

# ---- the sync plan: promote (pick), sidecar_put (stars), trash ----------------------------------
get /api/storage/plan;             expect "empty plan" 200 '.totals.count == 0' '.kind == "sync"'
stop
q "UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = $A1;
   UPDATE assets SET rating = 3, meta_rev = meta_rev + 1 WHERE id = $A2;
   UPDATE assets SET trashed_at = '2026-12-16T00:00:00Z' WHERE id = $A3;"
start "$R"
get /api/storage/plan
expect "plan groups" 200 '.groups[0].count == 1' '.groups[3].count == 1' '.groups[4].count == 1' '.groups[1].count == 0' \
  '.groups[1].held == true'
PLAN=$(j .plan_id)
get /api/storage/plan;             expect "same diff, same id" 200 ".plan_id == \"$PLAN\""
get '/api/storage/plan/items?plan_id=x&kind=promote'
expect "items of a stale plan" 409 ".current_plan_id == \"$PLAN\""
get "/api/storage/plan/items?plan_id=$PLAN&kind=promote"
expect "promote items" 200 ".items[0].asset_id == $A1" '.items[0].dst.root == "picked"'
send POST /api/storage/apply '{"plan_id":"p_0000"}';                      expect "apply stale" 409 '.error == "plan_stale"'
send POST /api/storage/apply "{\"plan_id\":\"$PLAN\",\"kinds\":[\"nope\"]}"; expect "bad kinds" 400 '.param == "kinds"'
send POST /api/storage/apply "{\"plan_id\":\"$PLAN\",\"kinds\":[\"demote\"]}"; expect "plan_empty" 409 '.error == "plan_empty"'
send POST /api/storage/apply "{\"plan_id\":\"$PLAN\"}";                  expect "apply" 202 '.batch_id > 0'
BATCH=$(j .batch_id)
wait_job "$(j .job_id)"
check "apply job done" eq "$JSTATE" done
check "apply result" rt '.done == 3'
check "batch done" eq "$(q "SELECT count(*) FROM ops WHERE batch_id = $BATCH AND state = 'done'")" 3
check "promoted and released" test -f "$PR/2026/A1.JPG" -a ! -e "$WR/2026/A1.JPG"
check "sidecar beside the promoted copy" test -f "$PR/2026/A1.JPG.okp"
check "sidecar_put" grep -q '"rating": 3' "$WR/2026/B2.JPG.okp"
check "trashed" eq "$(q "SELECT count(*) FROM assets WHERE id = $A3 AND stored_path LIKE '.okphotos/trash/%'")" 1
check "trashed file moved" test ! -e "$WR/2026/C3.JPG"
check "batch summary" eq "$(q "SELECT count(*) FROM batches WHERE id = $BATCH AND finished_at IS NOT NULL AND summary LIKE '%\"done\":3%'")" 1
get /api/storage/plan;             expect "converged" 200 '.totals.count == 0'

# ---- move (rename), then unpick -> held demote ----------------------------------------------------
stop
q "UPDATE assets SET name = 'B2-renamed.JPG', name_fold = 'b2-renamed.jpg', want_path = '2026/B2-renamed.JPG' WHERE id = $A2;
   UPDATE assets SET flag = 'none', want_tier = 'working', meta_rev = meta_rev + 1 WHERE id = $A1;"
start "$R"
get /api/storage/plan;             expect "demote + move" 200 '.groups[1].count == 1' '.groups[2].count == 1'
send POST /api/storage/apply "{\"plan_id\":\"$(j .plan_id)\",\"kinds\":[\"move\",\"demote\"]}"
expect "apply move and demote" 202
wait_job "$(j .job_id)"
check "moved with its sidecar" test -f "$WR/2026/B2-renamed.JPG" -a -f "$WR/2026/B2-renamed.JPG.okp" -a ! -e "$WR/2026/B2.JPG"
check "demoted" test -f "$WR/2026/A1.JPG" -a ! -e "$PR/2026/A1.JPG" -a ! -e "$PR/2026/A1.JPG.okp"
check "demote recorded its sidecar revision" eq "$(q "SELECT sidecar_rev_stored = meta_rev FROM assets WHERE id = $A1")" 1

# ---- ops listing, retry refusals -------------------------------------------------------------------
get '/api/storage/ops?state=done&limit=2'
expect "ops listing" 200 '.items[1].id != null' '.next != null' '.counts.failed == 0'
get '/api/storage/ops?state=bogus';                        expect "ops bad state" 400
send POST /api/storage/ops/retry '{"ids":[999999]}';      expect "retry unknown" 404
send POST /api/storage/ops/retry '{"ids":[1]}';           expect "retry an op that did not fail" 409 '.ids[0] != null'

# ---- a store that finds another file at its destination fails and never overwrites -------------
printf 'someone else' > "$WR/2026/D4.JPG"
stop
A4=$(seed_asset 2026 D4.JPG delta-bytes-4)
start "$R"
check "store with a foreign file ran" ops_idle
FOP=$(q "SELECT id FROM ops WHERE asset_id = $A4 AND kind = 'store'")
check "dest_exists fails" eq "$(q "SELECT state FROM ops WHERE id = $FOP AND last_error LIKE '%dest_exists%'")" failed
check "foreign file untouched" eq "$(content "$WR/2026/D4.JPG")" "someone else"
get '/api/storage/ops?state=failed'
expect "failed listed" 200 '.counts.failed == 1' '.items[0].last_error.error == "dest_exists"'
rm "$WR/2026/D4.JPG"
send POST /api/storage/ops/retry "{\"ids\":[$FOP]}";    expect "retry" 200 '.retried == 1'
check "retried store ran" ops_idle
check "retried store done" eq "$(q "SELECT state FROM ops WHERE id = $FOP")" done
check "retried store wrote" eq "$(content "$WR/2026/D4.JPG")" delta-bytes-4

# ---- a symlink planted inside a tier root: refused, nothing lands outside ------------------------
mkdir -p "$W/outside2" && ln -s "$W/outside2" "$WR/evil"
stop
A5=$(seed_asset evil E5.JPG eps-bytes-5)
start "$R"
check "symlink store ran" ops_idle
check "symlink store failed" eq "$(q "SELECT state FROM ops WHERE asset_id = $A5 AND kind = 'store'")" failed
check "nothing written outside through a symlink" eq "$(ls -A "$W/outside2")" ""
rm "$WR/evil"

# ---- crash recovery: an operation left running mid-put with its part file -------------------------
stop
A6=$(seed_asset 2026 F6.JPG phi-bytes-66)
H6=$(sha256sum "$W/blob" | cut -c1-64)
OP6=$(q "INSERT INTO ops (kind, asset_id, src_root, src, dst_root, dst, step, state, attempts, created_at, updated_at)
           VALUES ('store', $A6, 'inbox', 'i_00001/$H6.jpg', 'working', '2026/F6.JPG', 'put', 'running', 1,
                   '2026-12-16T00:00:00Z', '2026-12-16T00:00:00Z');
         SELECT max(id) FROM ops;")
printf half > "$WR/2026/.F6.JPG.part-$OP6"
mkdir -p "$R/cache/tmp" && echo x > "$R/cache/tmp/st-leftover" && echo y > "$R/cache/tmp/other-module"
start "$R"
check "interrupted op replayed" op_state "$OP6" done
check "the part removed by its owner" test ! -e "$WR/2026/.F6.JPG.part-$OP6"
check "only own staging removed" test ! -e "$R/cache/tmp/st-leftover" -a -f "$R/cache/tmp/other-module"
check "replayed bytes" eq "$(content "$WR/2026/F6.JPG")" phi-bytes-66

# ---- malformed rows (a hand-edited or damaged catalog): failed closed, never run, no hang -------
# Each would otherwise come back "blocked" with every root online and be picked again forever.
stop
TS="'2026-12-16T00:00:00Z'"
MAL=$(q "INSERT INTO ops (kind, asset_id, src_root, src, dst_root, dst, step, state, created_at, updated_at) VALUES
           ('promote', $A6, NULL, '2026/F6.JPG', 'picked', '2026/F6.JPG', 'local', 'queued', $TS, $TS),
           ('sidecar_put', $A6, NULL, NULL, NULL, NULL, 'build', 'blocked', $TS, $TS),
           ('trash', $A6, 'inbox', '2026/F6.JPG', 'working', '.trash/F6.JPG', 'mkdir', 'retrying', $TS, $TS),
           ('store', $A6, 'inbox', 'i_00001/x.jpg', 'working', NULL, 'mkdir', 'queued', $TS, $TS);
         SELECT group_concat(id) FROM (SELECT id FROM ops ORDER BY id DESC LIMIT 4);")
# legitimate rows without a root on one side (or both) keep their meaning
printf p > "$WR/2026/.Z.JPG.part-777"
VPART=$(q "INSERT INTO ops (kind, src_root, src, step, state, created_at, updated_at)
             VALUES ('remove_part', 'working', '2026/.Z.JPG.part-777', 'remove', 'queued', $TS, $TS); SELECT max(id) FROM ops;")
VADOPT=$(q "INSERT INTO ops (kind, step, state, created_at, updated_at) VALUES ('adopt', 'check', 'queued', $TS, $TS); SELECT max(id) FROM ops;")
start "$R"
for _m in $(echo "$MAL" | tr , ' '); do
  check "malformed op $_m failed closed" op_state "$_m" failed 20
  check "malformed op $_m: reason recorded" eq "$(q "SELECT json_extract(last_error, '\$.error') FROM ops WHERE id = $_m")" malformed_op
done
check "rootless remove_part still runs" op_state "$VPART" done 20
check "its part file removed" test ! -e "$WR/2026/.Z.JPG.part-777"
check "rootless adopt is not called malformed" eq "$(q "SELECT state IN ('skipped','failed') AND ifnull(json_extract(last_error, '\$.error'),'') <> 'malformed_op' FROM ops WHERE id = $VADOPT")" 1
check "malformed rows touched no file" eq "$(content "$WR/2026/F6.JPG")" phi-bytes-66
check "malformed rows: nothing in picked" test ! -e "$PR/2026/F6.JPG"
check "malformed rows are logged" grep -q "is malformed" "$W/server.log"
M1=${MAL%%,*}
send POST /api/storage/ops/retry "{\"ids\":[$M1]}"; expect "a malformed op can be retried" 200 '.retried == 1'
check "a retried malformed op fails closed again" op_state "$M1" failed 20
check "the storage runner is idle" ops_idle
# SIGTERM still stops the daemon promptly (bounded: a hang is a failure, not a stuck test)
kill "$PID" 2>/dev/null
_i=0; while kill -0 "$PID" 2>/dev/null && [ $_i -lt 200 ]; do sleep 0.05; _i=$((_i + 1)); done
if kill -0 "$PID" 2>/dev/null; then
  CHECKS=$((CHECKS + 1)) FAILS=$((FAILS + 1)); echo "FAIL: SIGTERM did not stop the daemon within 10 s" >&2
  kill -9 "$PID" 2>/dev/null; wait "$PID" 2>/dev/null
else
  wait "$PID"; _st=$?
  check "SIGTERM after malformed rows: exit 0 ($(how_ended $_st))" eq "$_st" 0
fi
PID=
q "DELETE FROM ops WHERE id IN ($MAL, $VPART, $VADOPT)"
start "$R"

# ---- verify: missing, unknown, leftover part; then the repair plan ---------------------------------
rm "$WR/2026/D4.JPG"
printf stray > "$WR/2026/stray.JPG"
printf p > "$WR/2026/.X.JPG.part-99999"
send POST /api/storage/verify '{"depth":"quick","roles":["working"]}'; expect "verify" 202
wait_job "$(j .job_id)"
check "verify done" eq "$JSTATE" done
check "verify findings" rt '.findings.missing == 1 and .findings.unknown == 1 and .findings.leftover_part == 1 and (.plan_id | type) == "string" and .complete == true and .unreadable == 0'
RPLAN=$(rv .plan_id)
get "/api/storage/plan?plan_id=$RPLAN"
expect "repair plan" 200 '.kind == "repair"' '.groups[2].count == 1' '.groups[1].count == 1' '.groups[3].count == 1' '.groups[2].held == true'
get "/api/storage/plan/items?plan_id=$RPLAN&kind=forget"; expect "repair items" 200 '.items[0].finding == "missing"'
# (adopt repairs now run as in Go; native/tests/reconcile.sh covers them end to end)
send POST /api/storage/apply "{\"plan_id\":\"$RPLAN\",\"kinds\":[\"remove_part\",\"forget\"]}"; expect "repair apply" 202
wait_job "$(j .job_id)"
check "part removed, unknown file kept" test ! -e "$WR/2026/.X.JPG.part-99999" -a -f "$WR/2026/stray.JPG"
check "forgotten" eq "$(q "SELECT count(*) FROM assets WHERE id = $A4")" 0
send POST /api/storage/apply "{\"plan_id\":\"$RPLAN\",\"kinds\":[\"remove_part\",\"forget\"]}"
expect "a group is applied once" 409 '.error == "plan_empty"'
rm "$WR/2026/stray.JPG"

# ---- regression: an unreadable original is not judged by a deep verify ----------------------------
chmod 000 "$WR/2026/A1.JPG"
send POST /api/storage/verify '{"depth":"deep","roles":["working"]}'; expect "deep verify (unreadable file)" 202
wait_job "$(j .job_id)"
chmod 644 "$WR/2026/A1.JPG"
check "unreadable file: done" eq "$JSTATE" done
check "unreadable file: no finding, counted, not complete" \
  rt '([.findings[]] | add // 0) == 0 and .unreadable == 1 and .complete == false and .plan_id == null'

# ---- deep verify: a corrupted copy with an intact cached copy -> restore --------------------------
H2=$(q "SELECT lower(hex(sha256)) FROM assets WHERE id = $A2")
CC=$R/cache/originals/$(printf %.2s "$H2")/$(printf %s "$H2" | cut -c3-4)/$H2.jpg
mkdir -p "$(dirname "$CC")" && printf beta-bytes-22 > "$CC"
printf BETA-BYTES-22 > "$WR/2026/B2-renamed.JPG"
send POST /api/storage/verify '{"depth":"deep","roles":["working"]}'; expect "deep verify" 202
wait_job "$(j .job_id)"
check "deep: hash mismatch" rt '.findings.hash_mismatch == 1 and .bytes_hashed > 0 and .unreadable == 0'
DPLAN=$(rv .plan_id)
# regression: the cache copy cannot be read -> the restore waits (retrying), drops nothing
chmod 000 "$CC"
send POST /api/storage/apply "{\"plan_id\":\"$DPLAN\",\"kinds\":[\"restore\"]}"; expect "restore apply" 202
RJOB=$(j .job_id)
ROP=$(q "SELECT max(id) FROM ops WHERE kind = 'restore'")
check "unreadable cache copy: restore retrying" op_state "$ROP" retrying 30
check "unreadable cache copy: io_error" eq "$(q "SELECT json_extract(last_error, '\$.error') FROM ops WHERE id = $ROP")" io_error
check "unreadable cache copy kept" test -f "$CC"
check "bad tier copy not touched yet" eq "$(content "$WR/2026/B2-renamed.JPG")" BETA-BYTES-22
check "nothing quarantined yet" eq "$(bad_copies)" 0
chmod 644 "$CC"
check "restore done once readable" op_state "$ROP" done 60
wait_job "$RJOB"
check "restored bytes" eq "$(content "$WR/2026/B2-renamed.JPG")" beta-bytes-22
check "the bad copy quarantined, not deleted" eq "$(bad_copies)" 1

# ---- regression: the recorded copy cannot be read -> no quarantine, no rewrite ---------------------
printf BETA-BYTES-22 > "$WR/2026/B2-renamed.JPG"
send POST /api/storage/verify '{"depth":"deep","roles":["working"]}'; expect "deep verify 2" 202
wait_job "$(j .job_id)"
check "deep 2: hash mismatch" rt '.findings.hash_mismatch == 1'
DPLAN=$(rv .plan_id)
chmod 000 "$WR/2026/B2-renamed.JPG"
send POST /api/storage/apply "{\"plan_id\":\"$DPLAN\",\"kinds\":[\"restore\"]}"; expect "restore apply 2" 202
RJOB=$(j .job_id)
ROP=$(q "SELECT max(id) FROM ops WHERE kind = 'restore'")
check "unreadable tier copy: restore retrying" op_state "$ROP" retrying 30
check "unreadable tier copy stays in place" test -e "$WR/2026/B2-renamed.JPG"
check "unreadable tier copy not quarantined" eq "$(bad_copies)" 1
chmod 644 "$WR/2026/B2-renamed.JPG"
check "unreadable tier copy unchanged" eq "$(content "$WR/2026/B2-renamed.JPG")" BETA-BYTES-22
check "restore 2 done once readable" op_state "$ROP" done 60
wait_job "$RJOB"
check "restored bytes 2" eq "$(content "$WR/2026/B2-renamed.JPG")" beta-bytes-22

# ---- regression: an unreadable folder: not missing, and forget waits -------------------------------
stop
A8=$(seed_asset locked H8.JPG eta-bytes-8)
start "$R"
check "H8 stored" ops_idle
check "H8 file" eq "$(content "$WR/locked/H8.JPG")" eta-bytes-8
chmod 000 "$WR/locked"
send POST /api/storage/verify '{"depth":"quick","roles":["working"]}'; expect "verify (unreadable folder)" 202
wait_job "$(j .job_id)"
chmod 755 "$WR/locked"
check "unreadable folder: done" eq "$JSTATE" done
check "unreadable folder: not missing, counted" rt '(.findings.missing // 0) == 0 and .unreadable == 1 and .complete == false and .plan_id == null'
check "unreadable folder: asset kept" eq "$(q "SELECT count(*) FROM assets WHERE id = $A8")" 1
rm "$WR/locked/H8.JPG"
send POST /api/storage/verify '{"depth":"quick","roles":["working"]}'; expect "verify (H8 gone)" 202
wait_job "$(j .job_id)"
check "H8 missing, forget planned" rt '.findings.missing == 1 and (.plan_id | type) == "string"'
FPLAN=$(rv .plan_id)
chmod 000 "$WR/locked"
send POST /api/storage/apply "{\"plan_id\":\"$FPLAN\",\"kinds\":[\"forget\"]}"; expect "forget apply" 202
FJOB=$(j .job_id)
FOP=$(q "SELECT max(id) FROM ops WHERE kind = 'forget'")
check "unreadable folder: forget retrying" op_state "$FOP" retrying 30
check "unreadable folder: asset not forgotten" eq "$(q "SELECT count(*) FROM assets WHERE id = $A8")" 1
chmod 755 "$WR/locked"
check "forget done once readable" op_state "$FOP" done 60
wait_job "$FJOB"
check "forgotten once really missing" eq "$(q "SELECT count(*) FROM assets WHERE id = $A8")" 0

# ---- empty trash: an unreadable trash keeps its rows -----------------------------------------------
send POST /api/storage/trash/empty '{}';          expect "confirm required" 400 '.param == "confirm"'
chmod 000 "$WR/.okphotos/trash"
send POST /api/storage/trash/empty '{"confirm":true}'; expect "empty trash (unreadable)" 202
wait_job "$(j .job_id)"
chmod 755 "$WR/.okphotos/trash"
check "unreadable trash: job failed" eq "$JSTATE" failed
check "unreadable trash: the trashed asset stays" eq "$(q "SELECT count(*) FROM assets WHERE id = $A3")" 1
send POST /api/storage/trash/empty '{"confirm":true}'; expect "empty trash" 202
wait_job "$(j .job_id)"
check "empty trash done" eq "$JSTATE" done
check "trashed asset deleted" eq "$(q "SELECT count(*) FROM assets WHERE id = $A3")" 0
check "trash result" rt '.assets == 1'

# ---- cache, temp, previews, rebuild, bodies ----------------------------------------------------------
mkdir -p "$R/cache/previews/aa/bb"
printf 0123456789 > "$R/cache/previews/aa/bb/aabb000000000000000000000000000000000000000000000000000000000000-0.jpg"
send POST /api/storage/cache/evict '{"kinds":["thumbs"]}';    expect "thumbs never evicted" 400
send POST /api/storage/cache/evict '{"kinds":["previews"]}';  expect "evict previews" 200 '.by_kind.previews == 10'
send PUT /api/storage/temp '{"path":"/tmp"}';                 expect "temp outside refused" 400 '.param == "path"'
mkdir -p "$R/temp/sub"
send PUT /api/storage/temp "{\"path\":\"$R/temp/sub\"}";      expect "temp set" 200 '.source == "config"' '.writable == true'
send PUT /api/storage/temp '{"path":null}';                   expect "temp reset" 200 '.source == "default"'
send POST /api/storage/previews/warm '{"ids":[1,2]}';         expect "warm no-op" 200
send POST /api/storage/previews/build '{}';                   expect "build offline" 503 '.root == "previews"'
send POST /api/storage/rebuild/install '{}';                  expect "install needs rebuild_id" 400 '.error == "bad_request"' '.param == "rebuild_id"'
send POST /api/storage/rebuild/install '{"rebuild_id":"rb_none","replace":true}'; expect "install of no candidate" 404 '.error == "rebuild_not_found"'
send POST /api/storage/rebuild '{}';                          expect "rebuild started" 202 '(.job_id | test("^j_[0-9]{5,}$"))'
wait_job "$(j .job_id)"
check "rebuild job done" eq "$JSTATE" done
send POST /api/storage/apply 'not json';                      expect "invalid json" 400 '.error == "invalid_json"'
# regression: the executor once closed descriptor 0 (an st_root zeroed by memset) on every run,
# and with it whatever had been opened as fd 0 since (a client socket: "Empty reply"). The
# daemon's stdin (/dev/null for a background job) must be what it was after all the applies.
check "fd 0 of the daemon is still its stdin after the applies" eq "$(fd0_target "$PID")" /dev/null

# ---- an offline root: blocked, nothing written; resumes when it is back -----------------------------
stop
q "UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = $A1"
start "$R"
mv "$PR/.okphotos/root.json" "$PR/.okphotos/root.json.off"
get /api/storage/plan;             expect "blocked in the plan" 200 '.roots[1].state == "offline"' '.groups[0].blocked == 1'
send POST /api/storage/apply "{\"plan_id\":\"$(j .plan_id)\"}"; expect "apply while offline" 202
wait_job "$(j .job_id)"
check "blocked, nothing written" test "$(q "SELECT count(*) FROM ops WHERE kind = 'promote' AND state = 'blocked'")" = 1 -a ! -e "$PR/2026/A1.JPG"
send POST /api/storage/verify '{"roles":["picked"]}';          expect "verify offline" 503 '.root == "picked"'
mv "$PR/.okphotos/root.json.off" "$PR/.okphotos/root.json"
get /api/storage/ops;              expect "ops (kicks blocked work)" 200
check "resumed" op_state "$(q "SELECT max(id) FROM ops WHERE kind = 'promote'")" done 60
check "promoted when back" test -f "$PR/2026/A1.JPG"
check "no live operations at the end" eq "$(q "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')")" 0
stop

# ==== a fresh import verifies clean (imports land in the working tier root) =========================
R=$W/root2
DB=$R/state/catalog/okphotos.db
"$BIN" init --root "$R" >/dev/null 2>> "$W/server.log" || die "init 2 failed"
start "$R"
mkdir -p "$R/originals/working" "$R/originals/picked" "$R/inbox/card"
send PUT /api/storage/roots "{\"working\":\"$R/originals/working\",\"picked\":\"$R/originals/picked\",\"backup\":\"$R/backup\",\"create_markers\":true}"
expect "roots of root 2" 200 '.roots[0].state == "online"'
"$CTL" export synthetic:640x480 --out "$R/inbox/card/IMG_0001.JPG" --quality 90 --metadata none --no-icc >/dev/null || die "okphotoctl"
"$CTL" export synthetic:320x240 --out "$R/inbox/card/IMG_0002.JPG" --quality 85 --metadata none --no-icc >/dev/null || die "okphotoctl"
send POST /api/import/scan "{\"source\":\"$R/inbox/card\",\"dest_folder\":\"2026/Trip\"}"; expect "scan" 202
SCAN=$(j .scan_id)
wait_job "$(j .job_id)"
check "scan done" eq "$JSTATE" done
send POST /api/import "{\"scan_id\":\"$SCAN\"}";             expect "import" 202
wait_job "$(j .job_id)"
check "import done" eq "$JSTATE" done
check "imported into the working root" test -f "$R/originals/working/2026/Trip/IMG_0001.JPG" -a -f "$R/originals/working/2026/Trip/IMG_0002.JPG"
check "imported rows: tier working, stored_path below it" \
  eq "$(q "SELECT group_concat(tier || ':' || stored_path, ' ') FROM (SELECT tier, stored_path FROM assets ORDER BY stored_path)")" \
  "working:2026/Trip/IMG_0001.JPG working:2026/Trip/IMG_0002.JPG"
send POST /api/storage/verify '{"depth":"quick"}';            expect "verify after import" 202
wait_job "$(j .job_id)"
check "fresh import: quick verify clean" rt '.checked == 2 and ([.findings[]] | add // 0) == 0 and .plan_id == null and .complete == true and .unreadable == 0'
send POST /api/storage/verify '{"depth":"deep"}';             expect "deep verify after import" 202
wait_job "$(j .job_id)"
check "fresh import: deep verify clean" rt '([.findings[]] | add // 0) == 0 and .bytes_hashed > 0 and .plan_id == null and .complete == true'
stop

check "the daemon logged no fatal signal or sanitizer error" sh -c "! grep -Eq 'fatal signal|Sanitizer|runtime error' '$W/server.log'"
echo "storage.sh: $CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ] || { echo "--- daemon log (tail; KEEP=1 keeps $W)" >&2; tail -40 "$W/server.log" >&2; exit 1; }
