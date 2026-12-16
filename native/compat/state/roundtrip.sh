#!/bin/bash
# native/compat/state/roundtrip.sh - OPT-IN compatibility harness: Go -> native -> Go on one
# library made by the real Go daemon (native/EXISTING.md). Not part of `make native-check`
# (which never runs Go); run it from the repository root:
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] sh native/compat/state/roundtrip.sh
#   OKPHOTOS_COMPAT_GO=1 BIN=... sh native/tests/state.sh        (state.sh, then this)
#
# Without OKPHOTOSD, build/okphotosd is used, built first with `make daemon` (GOPROXY=off
# GOTOOLCHAIN=local: offline, the local toolchain, no download) when it is missing.
#
# Everything is synthetic and private: a fresh tree under build/compat-state/ (mode 700; KEEP=1
# keeps it), disposable HOME and TMPDIR inside it, small JPEGs made with Python/Pillow, both
# daemons on 127.0.0.1 port 0 with an empty environment. Steps:
#   1. okphotosd: new library (PUT /api/storage/roots, markers), import of 3 JPEGs (stored in
#      the working root), a rating; stop (exit 0).
#   2. okphotos-native --state/--cache on the same directories: library_id, assets, files (sha256
#      of every stored original = its catalog row), roots online; okphotosd cannot start (exit 3);
#      marks, keywords, a collection, a folder; stop (exit 0). config.json, the markers, every
#      root and cache file, schema_migrations and user_version are byte for byte unchanged, no
#      file is added but native's own job records (STATE/jobs, Go's history layout, which both
#      daemons read); integrity_check and foreign_key_check pass.
#   2b. native writes config.json: PUT /api/settings, PUT /api/storage/roots with a new picked
#      folder and create_markers; the catalog copies follow; a catalog backup to the backup root.
#   3. okphotosd again: sees every change (API and catalog) including native's settings and its
#      picked root/marker; rewriting the same settings gives byte-identical config.json; native
#      cannot start (exit 3); okphotosd lists native's snapshot and backs up after it; a Go
#      change; stop. 4. native again: sees the Go changes.
# Needs curl, jq, sqlite3, sha256sum, python3 with PIL.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
[ -d internal/catalog/migrations ] || { echo "roundtrip.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "roundtrip.sh: $t not found" >&2; exit 1; }
done
python3 -I -c 'import PIL' 2>/dev/null || { echo "roundtrip.sh: python3 PIL (Pillow) not found" >&2; exit 1; }
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "roundtrip.sh: $GOD is not executable" >&2; exit 1; }
  echo "roundtrip.sh: building build/okphotosd (offline)"
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly make daemon >/dev/null || exit 1
fi

mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/rt.XXXXXX") || exit 1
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

ST="$W/state" CA="$W/cache" WK="$W/working" PK="$W/picked" BK="$W/backup" DB="$W/state/catalog/okphotos.db"
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK" "$W/src"
mkdir -p "$W/src/day1"
python3 -I - "$W/src/day1" <<'EOF'
import sys
from PIL import Image
for i in range(3):
    Image.new("RGB", (64 + i, 48), (40 * i, 120, 200 - 30 * i)).save(f"{sys.argv[1]}/img{i}.jpg", quality=90)
EOF
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)

URL=
start() { # start KIND ARGS...: KIND go|native; sets URL, SERVER
  local kind=$1
  shift
  "${ENVV[@]}" "$@" --port 0 >"$W/d.out" 2>"$W/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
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
req() { # METHOD PATH [BODY]: sets ST_, $W/body
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
waitjob() { # ID: wait until done
  for _ in $(seq 300); do
    req GET "/api/jobs/$1"
    case "$(jq -r .job.state "$W/body")" in done) return 0 ;; failed | cancelled) fail "job $1: $(cat "$W/body")"; return 1 ;; esac
    sleep 0.1
  done
  fail "job $1 did not finish"
}
sql() { sqlite3 -bail "$DB" "$@"; }
# Files outside the catalog: path, type, mode, size, content (STATE/lock content: the pid).
files() {
  (cd "$W" && find state cache working picked backup \( -path state/lock -o -path state/catalog/okphotos.db \) -prune -o \
     -printf '%p %y %m %s\n' | LC_ALL=C sort &&
   find state cache working picked backup -type f ! -path state/lock ! -path state/catalog/okphotos.db -print0 |
     LC_ALL=C sort -z | xargs -0 -r sha256sum; ls state/catalog)
}
rows() { # the catalog content a round trip must keep
  sql "SELECT id, hex(sha256), size, folder_id, name, tier, stored_path, rating, flag, label, edit_rev, hex(file_sha256)
       FROM assets ORDER BY id; SELECT * FROM schema_migrations ORDER BY version; PRAGMA user_version;
       SELECT key, value FROM settings WHERE key IN ('library_id', 'root.working', 'root.picked', 'root.backup', 'config') ORDER BY key;"
}
lockout() { # KIND ARGS...: the other daemon exits 3 while one runs
  local kind=$1
  shift
  timeout 20 "${ENVV[@]}" "$@" --port 0 >"$W/l.out" 2>"$W/l.err" </dev/null
  eq "$kind refused while the other runs" "$?" 3
}
NATIVE=("$BIN" --state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")

# ---- 1. the Go daemon makes the library ----------------------------------------------------------
start go "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$ST_" 200
LIB=$(jq -r .library_id "$W/body")
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
req POST /api/import/scan "{\"source\":\"$W/src\",\"dest_folder\":\"Trip\"}"
eq "go: scan" "$ST_" 202
SCAN=$(jq -r .scan_id "$W/body")
waitjob "$(jq -r .job_id "$W/body")"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "go: import" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
for _ in $(seq 100); do
  [ "$(sql "SELECT count(*) FROM assets WHERE tier = 'working' AND stored_path IS NOT NULL")" = 3 ] && break
  sleep 0.1
done
eq "go: stored in working" "$(sql "SELECT count(*) FROM assets WHERE tier = 'working'")" 3
req POST /api/assets/marks '{"ids":[1],"rating":2}'
eq "go: rating" "$ST_" 200
# Manual only, explicitly: both daemons run the apply policy and the backup scheduler, and the
# default (`daily`) makes whichever daemon starts next catch the missed backup up at once. Step 2
# is about a daemon that changes nothing by itself (native/tests/state_policy.sh tests the
# schedules), so the library says so in config.json.
req PUT /api/settings '{"apply":{"policy":"manual"},"backup":{"schedule":{"mode":"off"}}}'
eq "go: manual apply, no backup schedule" "$ST_/$(jq -r '.apply.policy + " " + .backup.schedule.mode' "$W/body")" "200/manual off"
req GET /api/status
GOROOTS=$(jq -c '.library.roots' "$W/body")
eq "go: status roots" "$(echo "$GOROOTS" | jq -c '[.[] | .role + ":" + .state]')" '["working:online","picked:online","backup:online","previews:unset"]'
stop go
F1=$(files) R1=$(rows)
eq "library id" "$(sql "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"

# ---- 2. the native daemon on the same directories ------------------------------------------------
start native "${NATIVE[@]}"
grep -q "working root $WK: online" "$W/d.err" && pass || fail "native: working root not online: $(cat "$W/d.err")"
grep -q "picked root $PK: online" "$W/d.err" && pass || fail "native: picked root not online"
lockout go "${GO[@]}"
req GET /api/status
eq "native: library_id" "$(jq -r .library.library_id "$W/body")" "$LIB"
eq "native: assets" "$(jq -r .library.assets "$W/body")" 3
# every role of config.json with its live state, exactly as okphotosd reported it
eq "native: status roots = Go's" "$(jq -c '.library.roots' "$W/body")" "$GOROOTS"
req GET "/api/assets?limit=10"
eq "native: list" "$(jq -c '[.items[] | [.id, .name, .rating, .tier]]' "$W/body")" \
  '[[1,"img0.jpg",2,"working"],[2,"img1.jpg",0,"working"],[3,"img2.jpg",0,"working"]]'
# Every stored original is where the catalog says, with its bytes. (Raising a rating without a
# flag also picks: catalog.SetMarks rule R1, the same in both daemons.)
while IFS='|' read -r id sp sum; do
  got=$(sha256sum "$WK/$sp" 2>/dev/null | cut -c1-64)
  eq "native: file of asset $id" "$got" "$(echo "$sum" | tr 'A-F' 'a-f')"
done < <(sql "SELECT id, stored_path, hex(coalesce(file_sha256, sha256)) FROM assets ORDER BY id")
req POST /api/assets/marks '{"items":[{"id":1,"rating":4},{"id":2,"flag":"reject","label":"red"}]}'
eq "native: marks" "$ST_" 200
req POST /api/assets/keywords '{"ids":[1,3],"add":["temple","night"]}'
eq "native: keywords" "$ST_" 200
req POST /api/collections '{"name":"Best"}'
eq "native: collection" "$ST_" 200
COL=$(jq -r .collection.id "$W/body")
req POST "/api/collections/$COL/assets" '{"add":[1,3]}'
eq "native: collection assets" "$ST_" 200
req POST /api/folders '{"op":"create","parent_id":null,"name":"Later"}'
eq "native: folder" "$ST_" 200
req GET /api/storage/roots
eq "native: roots from config.json" "$ST_/$(jq -r '[.roots[].state] | join(",")' "$W/body")" 200/online,online,online,unset
req GET /api/settings
eq "native: settings from config.json" "$ST_" 200
eq "native: settings = Go's" "$(jq -cS . "$W/body")" "$(jq -cS .settings "$ST/config.json")"
req POST /api/import/scan "{\"source\":\"$W/src\"}"
# The import module serves the layout (native/compat/state/import.sh): a scan reads the source
# only and writes nothing (the files check below).
eq "native: import scan served" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
stop native
F2=$(files) R2=$(rows)
# The job history (STATE/jobs, Go's layout, read by both daemons): native's own jobs (the scan)
# are new records there, as okphotosd's would be; okphotosd's records stay byte for byte.
NEWJOBS=$(comm -13 <(echo "$F1" | awk '$1 ~ /^state\/jobs\// {print $1}' | sort -u) \
                   <(echo "$F2" | awk '$1 ~ /^state\/jobs\// {print $1}' | sort -u))
eq "native: only job records added" "$(echo "$NEWJOBS" | grep -Evc '^(state/jobs/j_[0-9]+\.(json|log))?$')" 0
F2K=$(echo "$F2" | awk -v n="$NEWJOBS" 'BEGIN { split(n, a, "\n"); for (i in a) if (a[i] != "") skip[a[i]] = 1 }
  !(($1 in skip) || ($2 in skip))')
eq "native: files (config.json, markers, roots, cache, Go's job records) unchanged" "$F2K" "$F1"
eq "native: schema, ids, paths unchanged" "$(echo "$R2" | grep -v '^[0-9]*|' )" "$(echo "$R1" | grep -v '^[0-9]*|')"
eq "native: integrity" "$(sql 'PRAGMA integrity_check')" ok
eq "native: foreign keys" "$(sql 'PRAGMA foreign_key_check' | wc -l)" 0
eq "native: no native marker" "$(find "$W" -name 'OKPHOTOS-NATIVE-v1' | wc -l)" 0
eq "native: catalog changes" "$(sql "SELECT group_concat(id || ':' || rating || ':' || flag || ':' || label, ' ') FROM (SELECT * FROM assets ORDER BY id)")" \
  "1:4:pick:none 2:0:reject:red 3:0:none:none"

# ---- 2b. native writes config.json (settings, a new picked root with its marker) ------------------
PK2="$W/picked2"
mkdir -m 700 "$PK2"
start native "${NATIVE[@]}"
req PUT /api/settings '{"verify":"size","apply":{"idle_minutes":45},"backup":{"retention":{"daily":9}}}'
eq "native: PUT settings" "$ST_" 200
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK2\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "native: PUT roots (new picked)" "$ST_/$(jq -r '.roots[1].state' "$W/body")" 200/online
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
req POST /api/backup/run '{}'
eq "native: backup run" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
NSNAP=$(jq -r .snapshot "$BK/catalog/latest.json")
eq "native: manifest library" "$(jq -r .library_id "$BK/catalog/latest.json")" "$LIB"
stop native
CFG_NATIVE=$(sha256sum <"$ST/config.json")
eq "native: catalog copy of root.picked" "$(sql "SELECT value FROM settings WHERE key = 'root.picked'")" "$PK2"
eq "native: catalog copy of settings" "$(sql "SELECT value FROM settings WHERE key = 'config'" | jq -c .)" "$(jq -c .settings "$ST/config.json")"
eq "native: marker of the new picked root" "$(jq -r '.library_id + " " + .role' "$PK2/.okphotos/root.json")" "$LIB picked"
eq "native: integrity after config writes" "$(sql 'PRAGMA integrity_check')" ok

# ---- 3. the Go daemon again ------------------------------------------------------------------------
start go "${GO[@]}"
lockout native "${NATIVE[@]}"
req GET /api/settings
eq "go again: native settings" "$(jq -r '.verify + " " + (.apply.idle_minutes|tostring) + " " + (.backup.retention.daily|tostring)' "$W/body")" "size 45 9"
req GET /api/storage/roots
eq "go again: native picked root" "$(jq -r '.roots[1].path + " " + .roots[1].state' "$W/body")" "$PK2 online"
# Go rewrites config.json with the same content: the bytes are the ones native wrote.
req PUT /api/settings '{"verify":"size"}'
eq "go again: same settings" "$ST_" 200
eq "go again: config.json bytes = native's" "$(sha256sum <"$ST/config.json")" "$CFG_NATIVE"
req PUT /api/settings '{"verify":"hash"}'
eq "go again: settings change" "$ST_" 200
req GET /api/backup/snapshots
eq "go again: snapshots" "$ST_" 200
grep -q "$NSNAP" "$W/body" && pass || fail "go again: native snapshot $NSNAP not listed: $(head -c 400 "$W/body")"
req POST /api/backup/run '{}'
eq "go again: backup after native's" "$ST_" 202
waitjob "$(jq -r .job_id "$W/body")"
# (Same day: retention keeps the newest of the day, so Go's snapshot replaces native's.)
eq "go again: manifest after native's" "$(jq -r '.library_id + " " + (.snapshot > "'"$NSNAP"'" | tostring)' "$BK/catalog/latest.json")" "$LIB true"
req GET /api/status
eq "go again: library_id" "$(jq -r .library.library_id "$W/body")" "$LIB"
eq "go again: roots" "$(jq -c '[.library.roots[0:2][] | .state]' "$W/body")" '["online","online"]'
req GET "/api/assets?limit=10"
eq "go again: marks" "$(jq -c '[.items[] | [.id, .rating, .flag, .label]]' "$W/body")" \
  '[[1,4,"pick","none"],[2,0,"reject","red"],[3,0,"none","none"]]'
req GET /api/keywords
eq "go again: keywords" "$(jq -c '[.keywords[] | [.name, .count]] | sort' "$W/body")" '[["night",2],["temple",2]]'
req GET /api/collections
eq "go again: collection" "$(jq -c '[.collections[] | [.name, .count]]' "$W/body")" '[["Best",2]]'
req GET /api/folders
jq -e '.. | objects | select(.name? == "Later")' "$W/body" >/dev/null && pass || fail "go again: folder Later: $(cat "$W/body")"
req POST /api/assets/marks '{"ids":[3],"rating":5}'
eq "go again: rating" "$ST_" 200
stop go
eq "go again: integrity" "$(sql 'PRAGMA integrity_check')" ok

# ---- 4. native once more ---------------------------------------------------------------------------
start native "${NATIVE[@]}"
req GET /api/assets/3
eq "native again: the Go change" "$(jq -r '.asset.rating // .rating' "$W/body")" 5
req GET /api/settings
eq "native again: the Go settings change" "$(jq -r .verify "$W/body")" hash
req GET /api/storage/roots
eq "native again: roots" "$(jq -r '[.roots[].state] | join(",")' "$W/body")" online,online,online,unset
stop native
eq "native again: schema unchanged" "$(sql 'SELECT count(*), max(version) FROM schema_migrations')" \
  "$(ls internal/catalog/migrations/*.sql | wc -l)|$(ls internal/catalog/migrations/*.sql | wc -l)"

echo "roundtrip.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
