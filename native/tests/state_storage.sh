#!/bin/bash
# native/tests/state_storage.sh - the storage engine on an existing Go okphotosd library
# (okphotos-native --state DIR [--okdisk URI], native/EXISTING.md "Storage").
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_storage.sh        (from the repository root; `make native-check`)
#
# No Go here: Go-shaped trees as native/tests/state.sh and go_config.sh build them (config.json
# as json.MarshalIndent writes it, .okphotos/root.json markers, a catalog made by `$BIN init`),
# with inbox assets as okphotosd's ingest leaves them (STATE/inbox/<import_id>/<sha>.<ext>, an
# asset row with tier '' and local_state 'inbox', a queued store operation, or none: storage
# recovery queues it). okdisk:// roots live in the private OKDisk v1 fixture of
# native/tests/okdisk_client.sh (python3, numeric 127.0.0.1 only, in-memory shares).
#
# Checks: store, promote, demote, move, trash and empty trash, deep verify, retry, cache and
# temp endpoints on local roots and on authorized okdisk roots (files checked on the fixture);
# an okdisk root of an endpoint the operator did not authorize is offline and never contacted;
# an authorized root without a marker blocks its operations until it has one; a crash (SIGKILL
# at a step, HOOKS_BIN) resumes at the next start, also from rows the way okphotosd writes them
# (ops.detail); config.json is the only place temp_dir is written; catalog integrity and foreign
# keys after every phase. Needs curl, jq, sqlite3, sha256sum, python3.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_storage.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "state_storage.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_storage.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-storage.XXXXXX") || exit 1
chmod 700 "$S"
SERVER= FIX= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  [ -n "$FIX" ] && kill "$FIX" 2>/dev/null && wait "$FIX" 2>/dev/null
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

# ---- the OKDisk fixture (numeric 127.0.0.1, ephemeral port) -----------------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.py"
grep -q 'serve_forever' "$S/fixture.py" || { echo "state_storage.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_storage.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FURL="http://127.0.0.1:$OKP/_okdisk/v1"

"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_storage.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}
okd_marker() { # SHARE ROLE: fsx.InitRoot over OKDisk (inspection op, no identity)
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}' "$LIB" "$2" |
    curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @- \
      "$FURL/init?path=.okphotos%2Froot.json&root=$1"
}
okd() { # OP SHARE ROLE REL -> body on stdout (stat, file, hash)
  local rel
  rel=$(jq -rn --arg r "$4" '$r|@uri')
  curl -sS -H 'X-OKDisk-API: 1' "$FURL/$1?library=$LIB&path=$rel&role=$3&root=$2"
}
okd_has() { # SHARE ROLE REL -> 1/0
  case "$(okd stat "$1" "$2" "$3")" in *'"dir": false'* | *'"dir":false'*) echo 1 ;; *) echo 0 ;; esac
}
okd_put() { # SHARE ROLE REL FILE
  local rel
  rel=$(jq -rn --arg r "$3" '$r|@uri')
  curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @"$4" \
    "$FURL/put?library=$LIB&path=$rel&role=$2&root=$1"
}

# config.json exactly as json.MarshalIndent(config.File, "", "  ") + "\n" writes it.
gofile() { # WORKING PICKED BACKUP; CAP (originals_cap_bytes), DEMOTE (auto_demote) from the environment
  q() { if [ -z "$1" ]; then printf 'null'; else printf '"%s"' "$1"; fi; }
  printf '{\n  "version": 1,\n  "roots": {\n'
  printf '    "working": %s,\n    "picked": %s,\n    "backup": %s' "$(q "$1")" "$(q "$2")" "$(q "$3")"
  printf '\n  },\n  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n'
  printf '      "idle_minutes": 15\n    },\n    "auto_demote": %s,\n    "verify": "hash",\n' "${DEMOTE:-false}"
  printf '    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n    "cache": {\n      "originals_cap_bytes": %s,\n' "${CAP:-0}"
  printf '      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n      "proxies_cap_bytes": 1000000000,\n'
  # Manual only, explicitly (apply.policy manual above, backup.schedule.mode off): the daemon runs
  # okphotosd's apply policy and backup scheduler (native/policy.c), and this test is about the
  # storage engine alone. native/tests/state_policy.sh tests the automatic work.
  printf '      "inbox_min_free_bytes": 20000000000\n    },\n    "backup": {\n      "schedule": {\n        "mode": "off",\n'
  printf '        "at": "03:00",\n        "interval_minutes": null,\n        "after_apply": false\n      },\n'
  printf '      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n      }\n    },\n'
  printf '    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
}

mkgo() { # T WORKING PICKED: a tree as okphotosd leaves it (local roots get their markers)
  local t=$1 w=$2 p=$3
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$w'),
    ('root.picked', '$p'), ('root.backup', '$t/backup');
    INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
      (1, NULL, 'Trip', 'trip', 'Trip', 'trip', '2026-12-16T10:00:00Z'),
      (2, NULL, 'Other', 'other', 'Other', 'other', '2026-12-16T10:00:00Z');
    PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  case "$w" in /*) mkdir -p "$w" && marker "$w" working ;; esac
  case "$p" in /*) mkdir -p "$p" && marker "$p" picked ;; esac
  marker "$t/backup" backup
  gofile "$w" "$p" "$t/backup" >"$t/state/config.json"
  chmod 600 "$t/state/config.json"
}

# addasset T NAME CONTENT [noop]: an imported original in STATE/inbox and its asset row, with
# the store operation okphotosd's ingest queues (or none with "noop": recovery queues it).
# Prints the asset id.
addasset() {
  local t=$1 name=$2 content=$3 imp=i_00007 sha ext size db=$1/state/catalog/okphotos.db
  ext=$(printf '%s' "${name##*.}" | tr 'A-Z' 'a-z')
  sha=$(printf '%s' "$content" | sha256sum | cut -c1-64)
  size=$(printf '%s' "$content" | wc -c)
  (umask 077 && mkdir -p "$t/state/inbox/$imp" && printf '%s' "$content" >"$t/state/inbox/$imp/$sha.$ext")
  sqlite3 "$db" "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, imported_at, import_id, want_path,
      local_state, tier, want_tier) VALUES(X'$sha', $size, 'jpeg', 1, '$name', lower('$name'), '2026-12-16T10:00:00Z',
      '$imp', 'Trip/$name', 'inbox', '', 'working');" >/dev/null
  local id
  id=$(sqlite3 "$db" "SELECT id FROM assets WHERE name = '$name'")
  [ "${4-}" = noop ] || sqlite3 "$db" "INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state,
      bytes, created_at, updated_at) VALUES(NULL, 'store', $id, 'inbox', '$imp/$sha.$ext', 'working', 'Trip/$name', 'mkdir',
      'queued', $size, '2026-12-16T10:00:01Z', '2026-12-16T10:00:01Z');" >/dev/null
  sqlite3 "$db" "PRAGMA wal_checkpoint(TRUNCATE)" >/dev/null
  echo "$id"
}

URL=
start() { # [ENV=V...] -- ARGS...: serve with BIN (or DAEMON), set URL
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  env ${envs[@]+"${envs[@]}"} "${DAEMON:-$BIN}" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null &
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
wait_job() { # JOB_ID -> final state
  local st=
  for _ in $(seq 300); do
    st=$(curl -sS "${URL%/}/api/jobs/$1" | jq -r '.job.state // .state // empty' 2>/dev/null)
    case "$st" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
# wait_ops: until no operation is queued, running or retrying (blocked ones wait for a root).
wait_ops() {
  local n=
  for _ in $(seq 300); do
    n=$(curl -sS "${URL%/}/api/storage/ops" | jq -r '.counts.queued + .counts.running + .counts.retrying' 2>/dev/null)
    [ "$n" = 0 ] && return 0
    sleep 0.1
  done
  fail "operations did not settle: $(curl -sS "${URL%/}/api/storage/ops" | jq -c '[.items[] | [.id,.kind,.step,.state,.last_error]]')"
}
db() { sqlite3 "$T/state/catalog/okphotos.db" "$1"; }
apply() { # KINDS_JSON|- : applies the current sync plan (optionally only KINDS), waits for its job
  req GET /api/storage/plan
  local pid
  pid=$(jqb .plan_id)
  if [ "$1" = - ]; then req POST /api/storage/apply "{\"plan_id\":\"$pid\"}"; else req POST /api/storage/apply "{\"plan_id\":\"$pid\",\"kinds\":$1}"; fi
  [ "$CODE" = 202 ] || { fail "apply $1: $CODE $(cat "$S/body")"; return 1; }
  eq "apply $1 job" "$(wait_job "$(jqb .job_id)")" done
  wait_ops
}
integrity() { # NAME: the catalog is sound (integrity, foreign keys, live_ops counters)
  eq "$1: integrity_check" "$(db 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(db 'PRAGMA foreign_key_check' | wc -l)" 0
  eq "$1: live_ops" "$(db "SELECT count(*) FROM assets a WHERE live_ops <> (SELECT count(*) FROM ops o WHERE o.asset_id = a.id
    AND o.state IN ('queued','running','retrying','blocked'))")" 0
}
shaof() { printf '%s' "$1" | sha256sum | cut -c1-64; }
TODAY=$(date -u +%Y-%m-%d)

# ==== 1. local roots ==============================================================================
T="$S/local"
mkgo "$T" "$T/working" "$T/picked"
A=$(addasset "$T" a.jpg 'alpha bytes of a photo')
B=$(addasset "$T" b.jpg 'beta bytes' noop)
start -- --state "$T/state" --cache "$T/cache" || exit 1
wait_ops
grep -q "storage: recovery: .*1 store operations created" "$S/d.err" && pass || fail "recovery did not queue the missing store: $(grep storage: "$S/d.err")"
eq "store a: file" "$(cat "$T/working/Trip/a.jpg" 2>/dev/null)" 'alpha bytes of a photo'
eq "store b: file" "$(cat "$T/working/Trip/b.jpg" 2>/dev/null)" 'beta bytes'
eq "store: catalog" "$(db "SELECT group_concat(tier || ':' || stored_path || ':' || local_state, ' ') FROM assets ORDER BY id")" \
  "working:Trip/a.jpg:none working:Trip/b.jpg:none"
eq "store: ops" "$(db "SELECT group_concat(kind || ':' || step || ':' || state || ':' || src_root || ':' || dst_root, ' ') FROM ops")" \
  "store:unpin:done:inbox:working store:unpin:done:inbox:working"
eq "store: detail as okphotosd" "$(db "SELECT detail FROM ops WHERE asset_id = $A")" '{"wrote":true}'
eq "store: inbox drained (cap 0: removed)" "$(find "$T/state/inbox" -type f | wc -l)/$(ls "$T/state/inbox")" "0/"
eq "store: no cache_entries rows (okphotosd's index is in memory)" "$(db 'SELECT count(*) FROM cache_entries')" 0
eq "store: nothing written below STATE but the catalog" "$(cd "$T/state" && find . -newer config.json -type f ! -path './catalog/*' ! -name lock | wc -l)" 0
eq "manual fixture: the scheduler is on and has nothing to do" \
  "$(grep -c 'policy: automatic apply and backup scheduler started' "$S/d.err")/$(curl -sS "${URL%/}/api/backup" | jq -r '[.state, .next_at] | @csv')/$(curl -sS "${URL%/}/api/jobs?kind=backup" | jq -r '.jobs | length')/$(db 'SELECT count(*) FROM batches')" \
  '1/"idle",/0/0'
integrity "store"

# Settings come from config.json: a cap for originals (PUT /api/settings, go_api.c) lets the
# next inbox copy become the cache copy.
req PUT /api/settings '{"cache":{"originals_cap_bytes":100000000}}'
eq "settings cap" "$CODE" 200
stop
C=$(addasset "$T" c.jpg 'gamma: cached after store')
CSHA=$(shaof 'gamma: cached after store')
start -- --state "$T/state" --cache "$T/cache" || exit 1
wait_ops
eq "store c: cached" "$(cat "$T/cache/originals/${CSHA:0:2}/${CSHA:2:2}/$CSHA.jpg" 2>/dev/null)" 'gamma: cached after store'
eq "store c: local_state" "$(db "SELECT local_state FROM assets WHERE id = $C")" cached
req GET /api/storage/cache
eq "cache: disks" "$(jqb '.disks.state.path + " " + .disks.cache.path')" "$T/state $T/cache"
eq "cache: originals" "$(jqb '.kinds[] | select(.kind == "originals") | [.bytes, .count, .cap_bytes] | @csv')" "25,1,100000000"
eq "cache: inbox from the catalog" "$(jqb '.inbox.count')" 0

# promote: pick a (marks through the library module) -> plan -> apply
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
eq "pick" "$CODE" 200
req GET /api/storage/plan
eq "plan: promote" "$(jqb '.groups[] | select(.kind == "promote") | .count')" 1
apply -
eq "promote: picked file" "$(cat "$T/picked/Trip/a.jpg" 2>/dev/null)" 'alpha bytes of a photo'
eq "promote: working released" "$(ls "$T/working/Trip" | tr "\n" " ")" "b.jpg c.jpg "
eq "promote: sidecar" "$(jq -r '.format + " " + .marks.flag' "$T/picked/Trip/a.jpg.okp" 2>/dev/null)" "okphotos-sidecar pick"
eq "promote: catalog" "$(db "SELECT tier || ':' || stored_path || ':' || (meta_rev = sidecar_rev_stored) FROM assets WHERE id = $A")" "picked:Trip/a.jpg:1"
eq "promote: op" "$(db "SELECT step || ':' || state || ':' || detail FROM ops WHERE kind = 'promote'")" 'done:done:{"wrote":true,"committed":true}'
eq "promote: fetched into the cache (copy phase), kept under the cap" "$(db "SELECT local_state FROM assets WHERE id = $A")" cached

# demote is held (auto_demote false) until asked for by kind
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"none\"}"
req GET /api/storage/plan
eq "plan: demote held" "$(jqb '.groups[] | select(.kind == "demote") | [.count, .held] | @csv')" "1,true"
apply '["demote","sidecar_put"]'
eq "demote: working file" "$(cat "$T/working/Trip/a.jpg" 2>/dev/null)" 'alpha bytes of a photo'
eq "demote: picked empty" "$(find "$T/picked/Trip" -type f | wc -l)" 0
eq "demote: catalog" "$(db "SELECT tier || ':' || stored_path FROM assets WHERE id = $A")" "working:Trip/a.jpg"

# move into another folder
req POST /api/assets/move "{\"ids\":[$B],\"folder_id\":2}"
eq "move asset" "$CODE" 200
apply '["move"]'
eq "move: file" "$(cat "$T/working/Other/b.jpg" 2>/dev/null)" 'beta bytes'
eq "move: catalog" "$(db "SELECT stored_path FROM assets WHERE id = $B")" "Other/b.jpg"
eq "move: detail" "$(db "SELECT detail FROM ops WHERE kind = 'move'")" '{"renamed":true}'

# trash, then empty the trash
req POST /api/assets/trash "{\"ids\":[$B],\"trashed\":true}"
eq "trash asset" "$CODE" 200
apply '["trash"]'
eq "trash: file in the root's trash" "$(cat "$T/working/.okphotos/trash/$TODAY/Other/b.jpg" 2>/dev/null)" 'beta bytes'
req POST /api/storage/trash/empty '{"confirm":true}'
eq "empty trash" "$(wait_job "$(jqb .job_id)")" done
eq "empty trash: file gone" "$(find "$T/working/.okphotos/trash" -type f | wc -l)" 0
eq "empty trash: row gone" "$(db "SELECT count(*) FROM assets WHERE id = $B")" 0
integrity "tier operations"

# deep verify: nothing to report; a changed file is found
req POST /api/storage/verify '{"depth":"deep"}'
eq "verify deep" "$(wait_job "$(jqb .job_id)")" done
eq "verify deep: clean" "$(db "SELECT count(*) FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs)")" 0
printf 'ALPHA bytes of a photo' >"$T/working/Trip/a.jpg"
req POST /api/storage/verify '{"depth":"deep"}'
eq "verify deep 2" "$(wait_job "$(jqb .job_id)")" done
eq "verify deep: hash_mismatch" "$(db "SELECT finding || ':' || ifnull(repair,'') FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs)")" \
  "hash_mismatch:restore" # the cache holds an intact copy
printf 'alpha bytes of a photo' >"$T/working/Trip/a.jpg"

# a store that meets a foreign file fails (never overwritten); retry after it went
stop
D=$(addasset "$T" d.jpg 'delta original')
printf 'someone else' >"$T/working/Trip/d.jpg"
start -- --state "$T/state" --cache "$T/cache" || exit 1
wait_ops
DOP=$(db "SELECT id FROM ops WHERE asset_id = $D AND kind = 'store'")
eq "store over a foreign file" "$(db "SELECT state || ':' || json_extract(last_error, '$.error') FROM ops WHERE id = $DOP")" "failed:dest_exists"
eq "foreign file kept" "$(cat "$T/working/Trip/d.jpg")" 'someone else'
rm "$T/working/Trip/d.jpg"
req POST /api/storage/ops/retry "{\"ids\":[$DOP]}"
eq "retry" "$CODE/$(jqb .retried)" 200/1
wait_ops
eq "retried store" "$(db "SELECT state FROM ops WHERE id = $DOP")/$(cat "$T/working/Trip/d.jpg")" "done/delta original"

# temp: the Go temp choice; PUT writes config.json temp_dir only (go_store_update)
req GET /api/storage/temp
eq "temp default" "$(jqb '.source + " " + .effective_path')" "default $T/cache/tmp"
mkdir -m 700 "$T/scratch"
req PUT /api/storage/temp "{\"path\":\"$T/scratch\"}"
eq "temp put" "$CODE/$(jqb .source)/$(jqb .effective_path)" "200/config/$T/scratch"
eq "temp in config.json" "$(jq -r .temp_dir "$T/state/config.json")" "$T/scratch"
eq "temp catalog copy" "$(db "SELECT json_extract(value, '$.cache.originals_cap_bytes') FROM settings WHERE key = 'config'")" 100000000
CFG=$(sha256sum <"$T/state/config.json")
req PUT /api/storage/temp "{\"path\":\"$T/state/inbox\"}"
eq "temp inside STATE refused" "$CODE/$(jqb .param)" 400/path
req PUT /api/storage/temp "{\"path\":\"$T/nope\"}"
eq "temp missing refused" "$CODE/$(jqb .param)" 400/path
eq "refusals change nothing" "$(sha256sum <"$T/state/config.json")" "$CFG"
req PUT /api/storage/temp '{"path":null}'
eq "temp reset" "$CODE/$(jq -r '.temp_dir // "unset"' "$T/state/config.json")" "200/unset"
req POST /api/storage/rebuild '{"nope":1}'
eq "rebuild served (state_rebuild.sh tests it): a bad body reads nothing" "$CODE/$(jqb .param)" 400/nope
req POST /api/storage/previews/build '{}'
[ "$CODE" != 200 ] && pass || fail "previews/build answered by storage"
stop

# ==== 2. crash and resume (HOOKS_BIN) ==============================================================
if [ -z "${HOOKS_BIN:-}" ]; then
  echo "state_storage.sh: SKIP crash tests (HOOKS_BIN is not set; make native-check sets it)" >&2
else
  # promote killed right after its commit point: the next start resumes at `sidecar`
  sqlite3 "$T/state/catalog/okphotos.db" "UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = $C" >/dev/null
  DAEMON=$HOOKS_BIN start OKPHOTOS_STORAGE_KILL_AT=promote:commit:after -- --state "$T/state" --cache "$T/cache" || exit 1
  req GET /api/storage/plan
  req POST /api/storage/apply "{\"plan_id\":\"$(jqb .plan_id)\"}"
  for _ in $(seq 100); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  kill -0 "$SERVER" 2>/dev/null && fail "the kill point did not fire" || pass
  wait "$SERVER" 2>/dev/null
  SERVER=
  eq "crash: committed, not released" "$(db "SELECT step || ':' || state FROM ops WHERE kind = 'promote' AND asset_id = $C")" "sidecar:running"
  eq "crash: both copies" "$(cat "$T/working/Trip/c.jpg")|$(cat "$T/picked/Trip/c.jpg")" "gamma: cached after store|gamma: cached after store"
  start -- --state "$T/state" --cache "$T/cache" || exit 1
  wait_ops
  eq "resumed promote" "$(db "SELECT step || ':' || state FROM ops WHERE kind = 'promote' AND asset_id = $C")" "done:done"
  eq "resumed: released" "$(ls "$T/working/Trip" | tr '\n' ' ')" "a.jpg d.jpg "
  stop

  # a store killed after its put: resumed (put finds the copy, verify decides)
  E=$(addasset "$T" e.jpg 'epsilon, killed mid-store')
  DAEMON=$HOOKS_BIN start OKPHOTOS_STORAGE_KILL_AT=store:put:after -- --state "$T/state" --cache "$T/cache" || exit 1
  for _ in $(seq 100); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  wait "$SERVER" 2>/dev/null
  SERVER=
  eq "crash in store" "$(db "SELECT step || ':' || state FROM ops WHERE asset_id = $E")" "put:running"
  start -- --state "$T/state" --cache "$T/cache" || exit 1
  wait_ops
  eq "resumed store" "$(db "SELECT step || ':' || state || ':' || tier FROM ops JOIN assets ON assets.id = asset_id WHERE asset_id = $E")" \
    "unpin:done:working"
  stop

  # a release that okphotosd left (its ops.detail says the commit point is behind it)
  cp "$T/working/Trip/a.jpg" "$T/picked/Trip/a.jpg"
  sqlite3 "$T/state/catalog/okphotos.db" "UPDATE assets SET tier = 'picked', want_tier = 'picked', flag = 'pick',
      meta_rev = meta_rev + 1 WHERE id = $A;
    INSERT INTO batches(plan_id, kind, kinds, created_at, applied_at) VALUES('p_gotest', 'sync', '[\"promote\"]', '2026-12-16T11:00:00Z', '2026-12-16T11:00:00Z');
    INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, attempts, bytes, detail, created_at, updated_at)
      VALUES(last_insert_rowid(), 'promote', $A, 'working', 'Trip/a.jpg', 'picked', 'Trip/a.jpg', 'release', 'running', 1, 22,
      '{\"wrote\":true,\"committed\":true}', '2026-12-16T11:00:00Z', '2026-12-16T11:00:00Z');" >/dev/null
  start -- --state "$T/state" --cache "$T/cache" || exit 1
  wait_ops
  eq "okphotosd's release resumed" "$(db "SELECT step || ':' || state FROM ops WHERE batch_id = (SELECT id FROM batches WHERE plan_id = 'p_gotest')")" "done:done"
  eq "okphotosd's release: source removed" "$(ls "$T/working/Trip" | tr '\n' ' ')" "d.jpg e.jpg "
  stop

  # the copy is lost between the copy phase and the release: the commit is taken back
  sqlite3 "$T/state/catalog/okphotos.db" "UPDATE assets SET flag = 'pick', want_tier = 'picked', meta_rev = meta_rev + 1 WHERE id = $E" >/dev/null
  DAEMON=$HOOKS_BIN start OKPHOTOS_STORAGE_KILL_AT=promote:sidecar:after -- --state "$T/state" --cache "$T/cache" || exit 1
  req GET /api/storage/plan
  req POST /api/storage/apply "{\"plan_id\":\"$(jqb .plan_id)\"}"
  for _ in $(seq 100); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  wait "$SERVER" 2>/dev/null
  SERVER=
  EOP=$(db "SELECT id FROM ops WHERE kind = 'promote' AND asset_id = $E")
  eq "killed before the release" "$(db "SELECT step FROM ops WHERE id = $EOP")/$(db "SELECT tier FROM assets WHERE id = $E")" "recheck/picked"
  rm "$T/picked/Trip/e.jpg"
  start -- --state "$T/state" --cache "$T/cache" || exit 1
  wait_ops
  eq "taken back" "$(db "SELECT step || ':' || state || ':' || json_extract(last_error, '$.error') FROM ops WHERE id = $EOP")" \
    "local:failed:hash_mismatch"
  eq "taken back: catalog at the source" "$(db "SELECT tier || ':' || stored_path || ':' || ifnull(stored_verified_at, 'none') FROM assets WHERE id = $E")" \
    "working:Trip/e.jpg:none"
  eq "taken back: source kept" "$(cat "$T/working/Trip/e.jpg")" 'epsilon, killed mid-store'
  req POST /api/storage/ops/retry "{\"ids\":[$EOP]}"
  wait_ops
  eq "retried promote" "$(db "SELECT state FROM ops WHERE id = $EOP")/$(cat "$T/picked/Trip/e.jpg" 2>/dev/null)" "done/epsilon, killed mid-store"
  stop
  integrity "crash and resume"
fi

# ==== 3. okdisk roots (authorized) ================================================================
T="$S/okd"
mkgo "$T" "$OKD/W1" "$OKD/P1"
eq "okdisk marker W1" "$(okd_marker W1 working)" 204
eq "okdisk marker P1" "$(okd_marker P1 picked)" 204
A=$(addasset "$T" a.jpg 'okdisk alpha')
B=$(addasset "$T" b.jpg 'okdisk beta')
start -- --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W1" --okdisk "$OKD/P1" || exit 1
wait_ops
eq "okdisk store: on the server" "$(okd file W1 working Trip/a.jpg)|$(okd file W1 working Trip/b.jpg)" "okdisk alpha|okdisk beta"
eq "okdisk store: catalog" "$(db "SELECT group_concat(tier || ':' || stored_path, ' ') FROM assets ORDER BY id")" "working:Trip/a.jpg working:Trip/b.jpg"
eq "okdisk store: inbox drained" "$(find "$T/state/inbox" -type f | wc -l)" 0
grep -q '"op": "put".*"rel": "Trip/\.a\.jpg\.part' "$S/fix.log" && fail "a .part name was sent over OKDisk" || pass
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
apply -
eq "okdisk promote: on P1" "$(okd file P1 picked Trip/a.jpg)" "okdisk alpha"
eq "okdisk promote: released from W1" "$(okd_has W1 working Trip/a.jpg)" 0
eq "okdisk promote: sidecar on P1" "$(okd file P1 picked Trip/a.jpg.okp | jq -r .marks.flag)" pick
eq "okdisk promote: catalog" "$(db "SELECT tier || ':' || stored_path FROM assets WHERE id = $A")" "picked:Trip/a.jpg"
req POST /api/storage/verify '{"depth":"deep"}'
VJID=$(jqb .job_id)
eq "okdisk verify" "$(wait_job "$VJID")" done
req GET "/api/jobs/$VJID"
eq "okdisk verify: complete" "$(jqb '.job.result.complete')/$(jqb '.job.result.unreadable')" "true/0"
eq "okdisk verify: clean" "$(db "SELECT count(*) FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs)")" 0
grep -q '"op": "hash"' "$S/fix.log" && pass || fail "deep verify did not ask the server's hash"
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"none\"}"
apply '["demote","sidecar_put"]'
eq "okdisk demote" "$(okd file W1 working Trip/a.jpg)|$(okd_has P1 picked Trip/a.jpg)|$(okd_has P1 picked Trip/a.jpg.okp)" "okdisk alpha|0|0"
req POST /api/assets/move "{\"ids\":[$B],\"folder_id\":2}"
apply '["move"]'
eq "okdisk move" "$(okd file W1 working Other/b.jpg)|$(okd_has W1 working Trip/b.jpg)" "okdisk beta|0"
req POST /api/assets/trash "{\"ids\":[$B],\"trashed\":true}"
apply '["trash"]'
eq "okdisk trash" "$(okd file W1 working ".okphotos/trash/$TODAY/Other/b.jpg")" "okdisk beta"
req POST /api/storage/trash/empty '{"confirm":true}'
eq "okdisk empty trash" "$(wait_job "$(jqb .job_id)")" done
eq "okdisk empty trash: file gone" "$(okd_has W1 working ".okphotos/trash/$TODAY/Other/b.jpg")" 0
eq "okdisk empty trash: row gone" "$(db "SELECT count(*) FROM assets WHERE id = $B")" 0
# a stored copy that changed on the server is found by a deep verify (the server's hash)
printf 'okdisk ALPHA' >"$S/bad"
okd stat W1 working Trip/a.jpg >/dev/null
curl -sS -o /dev/null -X POST -H 'X-OKDisk-API: 1' "$FURL/remove?library=$LIB&path=Trip%2Fa.jpg&role=working&root=W1"
eq "okdisk corrupt copy put" "$(okd_put W1 working Trip/a.jpg "$S/bad")" 204
req POST /api/storage/verify '{"depth":"deep"}'
eq "okdisk verify 2" "$(wait_job "$(jqb .job_id)")" done
eq "okdisk verify: hash_mismatch" "$(db "SELECT finding FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs)")" hash_mismatch
req GET /api/storage/roots
eq "okdisk roots online" "$(jqb '[.roots[0].state, .roots[1].state] | @csv')" '"online","online"'
req GET /api/status
eq "okdisk roots online in the status (live)" "$(jqb '[.library.roots[0].state, .library.roots[1].state] | @csv')" '"online","online"'
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations: $(grep violation "$S/fix.log" | head -3)" || pass
stop
integrity "okdisk"

# ==== 4. okdisk: authorized without a marker (blocked), and not authorized (never contacted) ===
T="$S/okd2"
mkgo "$T" "$OKD/W2" "$OKD/U2"
eq "okdisk marker W2" "$(okd_marker W2 working)" 204
A=$(addasset "$T" a.jpg 'blocked until the picked root is back')
start -- --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W2" || exit 1
wait_ops
eq "store with an unauthorized picked root" "$(okd file W2 working Trip/a.jpg)" 'blocked until the picked root is back'
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
req GET /api/storage/plan
eq "plan: picked root offline" "$(jqb '.roots[1].state')/$(jqb '.groups[] | select(.kind == "promote") | .blocked')" "offline/1"
req GET /api/status
eq "status: authorized working online, unauthorized picked offline" "$(jqb '[.library.roots[0].state, .library.roots[1].state] | @csv')" '"online","offline"'
apply -
eq "promote blocked" "$(db "SELECT state || ':' || json_extract(last_error, '$.error') FROM ops WHERE kind = 'promote'")" "blocked:root_offline"
eq "unauthorized share never contacted" "$(grep -c '"share": "U2"' "$S/fix.log")" 0
stop
# the same picked root authorized, but its share has no marker yet: offline, then online
sed_i "s#$OKD/U2#$OKD/M2#" "$T/state/config.json"
start -- --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W2" --okdisk "$OKD/M2" || exit 1
req GET /api/storage/ops
eq "no marker: still blocked" "$(db "SELECT state FROM ops WHERE kind = 'promote'")" blocked
eq "okdisk marker M2" "$(okd_marker M2 picked)" 204
for _ in $(seq 100); do # GET /api/storage/ops starts the runner for blocked operations whose roots are back
  req GET /api/storage/ops
  [ "$(db "SELECT state FROM ops WHERE kind = 'promote'")" = done ] && break
  sleep 0.1
done
eq "promote resumed once the marker is there" "$(db "SELECT state FROM ops WHERE kind = 'promote'")/$(okd file M2 picked Trip/a.jpg)" \
  "done/blocked until the picked root is back"
stop
integrity "okdisk offline"

# ==== 5. CACHE on another filesystem (opt-in: STATE_STORAGE_XDEV=DIR on another filesystem) =====
# The inbox copy becomes the cache copy by copy + fsync + rename + remove (cache.Adopt), and a
# fetch staged in the temp directory reaches CACHE the same way.
if [ -n "${STATE_STORAGE_XDEV:-}" ]; then
  X=$(mktemp -d "$STATE_STORAGE_XDEV/okp-xdev.XXXXXX") || exit 1
  chmod 700 "$X"
  trap 'rm -rf "$X"; cleanup' EXIT
  T="$S/xdev"
  CAP=100000000 mkgo "$T" "$T/working" "$T/picked"
  mv "$T/cache" "$X/cache"
  [ "$(st_dev "$X/cache")" != "$(st_dev "$T/state")" ] && pass || fail "STATE_STORAGE_XDEV is on the same filesystem"
  mkdir -m 700 "$T/tmp"
  A=$(addasset "$T" a.jpg 'across filesystems')
  ASHA=$(shaof 'across filesystems')
  start -- --state "$T/state" --cache "$X/cache" --temp "$T/tmp" || exit 1
  wait_ops
  eq "xdev store: cached by copy" "$(cat "$X/cache/originals/${ASHA:0:2}/${ASHA:2:2}/$ASHA.jpg" 2>/dev/null)" 'across filesystems'
  eq "xdev store: inbox copy removed" "$(find "$T/state/inbox" -type f | wc -l)" 0
  eq "xdev store: local_state" "$(db "SELECT local_state FROM assets WHERE id = $A")" cached
  rm "$X/cache/originals/${ASHA:0:2}/${ASHA:2:2}/$ASHA.jpg"
  req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
  apply -
  eq "xdev promote: fetched via temp into CACHE" "$(cat "$X/cache/originals/${ASHA:0:2}/${ASHA:2:2}/$ASHA.jpg" 2>/dev/null)" 'across filesystems'
  eq "xdev promote: picked" "$(cat "$T/picked/Trip/a.jpg")" 'across filesystems'
  eq "xdev: no staging left in temp" "$(ls -A "$T/tmp" | wc -l)" 0
  stop
  integrity "xdev"
else
  echo "state_storage.sh: SKIP the cross-filesystem cache test (STATE_STORAGE_XDEV=DIR on another filesystem runs it)" >&2
fi

echo "state_storage.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || { [ "${KEEP:-0}" = 1 ] || tail -30 "$S/d.err" >&2; exit 1; }
exit 0
