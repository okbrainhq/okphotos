#!/bin/bash
# native/compat/okdisk/tiers.sh - OPT-IN compatibility test (not in `make native-check`): the native
# storage engine on okdisk:// working and picked roots of a REAL OKDisk server, in a library made
# and imported by the REAL Go okphotosd, reopened by okphotosd at the end.
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] [GO=/abs/go] \
#     sh native/compat/okdisk/tiers.sh            (from the repository root; KEEP=1 keeps the tree)
#
# Inputs (read only): the OKDisk repository next to this checkout's main repository (OKDISK_REPO,
# OKDISK_REV default main): only TRACKED sources, through `git archive`, exactly as
# native/compat/okdisk/run.sh builds okdiskctl + okdisk-dav (GOPROXY=off GOTOOLCHAIN=local, fresh
# caches in the scratch tree). okphotosd: OKPHOTOSD, else build/okphotosd (built with
# `make daemon` when missing). Everything else is a new build/okdisk-tiers.XXXXXX (mode 700) with
# its own HOME and TMPDIR; both servers listen on 127.0.0.1 only; proxies point at a dead port.
#
# Steps:
#   1. okdisk-dav (pilot/fixture.sh state, share "empty", folders okphotos/working and
#      okphotos/picked) on a fixed loopback port.
#   2. okphotosd: a new library with okdisk:// working and picked roots (markers created over
#      OKDisk by okphotosd itself), a local backup root; okdisk-dav is stopped, then 4 JPEGs are
#      imported: they wait in STATE/inbox, their store operations blocked (root offline); stop.
#   3. okdisk-dav again; okphotos-native --state --okdisk: okphotosd's blocked store operations
#      resume and store on the server; pick 2 -> promote; demote 1; move 1; trash 1 + empty trash;
#      native imports 2 more JPEGs (Go's inbox flow) and stores them on the server;
#      deep verify finds nothing. Every stored original is read back over plain DAV (sha256 = its
#      catalog row); nothing is left on the server that the catalog does not name (but sidecars).
#   4. okphotosd reopens the library: its plan is empty, its deep verify finds nothing, its ops
#      list shows no failure; integrity_check and foreign_key_check pass.
# Needs curl, jq, sqlite3, sha256sum, python3 with PIL, Go and a C toolchain.
set -u
umask 077

die() { echo "tiers.sh: FAIL: $*" >&2; exit 1; }
say() { echo "tiers.sh: $*"; }
FAILS=0 PASSES=0
pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "not ok - $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

[ -f native/compat/okdisk/run.sh ] || die "run from the repository root"
REPO=$(pwd -P)
BIN=${BIN:-$REPO/build/okphotos-native}
case "$BIN" in /*) ;; *) BIN=$REPO/$BIN ;; esac
[ -x "$BIN" ] || die "$BIN is not executable (make native)"
for t in curl jq sqlite3 sha256sum python3; do command -v "$t" > /dev/null || die "$t not found"; done
python3 -I -c 'import PIL' 2> /dev/null || die "python3 PIL (Pillow) not found"
GO=${GO:-$(command -v go 2> /dev/null || true)}
for p in "$HOME/.local/go/bin/go" /usr/local/go/bin/go; do [ -n "$GO" ] || { [ -x "$p" ] && GO=$p; } || true; done
[ -n "$GO" ] || die "Go not found (set GO=/abs/go)"
OKDISK_REV=${OKDISK_REV:-main}
if [ -z "${OKDISK_REPO:-}" ]; then
  common=$(git rev-parse --path-format=absolute --git-common-dir)
  OKDISK_REPO=$(dirname "$(dirname "$common")")/okdisk
fi
GOD=${OKPHOTOSD:-$REPO/build/okphotosd}

mkdir -p build
T=$(mktemp -d "$REPO/build/okdisk-tiers.XXXXXX") || exit 1
T=$(cd "$T" && pwd -P)
chmod 700 "$T"
mkdir "$T/home" "$T/tmp" "$T/src" "$T/out" "$T/pics"
DAVPID= SERVER=
cleanup() {
  st=$?
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2> /dev/null
  if [ -n "$DAVPID" ]; then kill -TERM "$DAVPID" 2> /dev/null; wait "$DAVPID" 2> /dev/null; fi
  if [ "$st" = 0 ] && [ "${KEEP:-0}" != 1 ]; then chmod -R u+w "$T" 2> /dev/null; rm -rf "$T"
  else echo "tiers.sh: kept $T" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

GOENV_=(GOPROXY=off GOTOOLCHAIN=local GOENV=off GOWORK=off GOTELEMETRY=off GOSUMDB=off GOCACHE="$T/gocache" GOPATH="$T/gopath")
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || die "$GOD is not executable"
  say "building build/okphotosd (offline)"
  env "${GOENV_[@]}" GOFLAGS=-mod=readonly make daemon GO="$GO" > "$T/out/daemon.log" 2>&1 || die "make daemon: $(tail -5 "$T/out/daemon.log")"
fi

# ---- 1. okdisk-dav from OKDisk's tracked sources ------------------------------------------------
git -C "$OKDISK_REPO" rev-parse --git-dir > /dev/null 2>&1 || die "no OKDisk repository at $OKDISK_REPO"
OKDISK_SHA=$(git -C "$OKDISK_REPO" rev-parse --verify --quiet "$OKDISK_REV^{commit}") || die "no OKDisk revision $OKDISK_REV"
git -C "$OKDISK_REPO" archive --format=tar "$OKDISK_SHA" -- pilot/fixture.sh linux/core.mk linux/core \
  linux/include linux/dav linux/pool linux/cmd/okdisk-dav linux/go.mod | tar -x -C "$T/src"
(cd "$T/src" && env HOME="$T/home" TMPDIR="$T/tmp" make -s -f linux/core.mk core BUILD="$T/out" > "$T/out/core.log" 2>&1) ||
  die "okdiskctl build: $(tail -5 "$T/out/core.log")"
CLI=$T/out/okdiskctl
cks=$(cksum < "$T/out/libokdisk.a" | cut -d' ' -f1)
env HOME="$T/home" TMPDIR="$T/tmp" "${GOENV_[@]}" GOFLAGS=-mod=mod CGO_ENABLED=1 \
  CGO_CPPFLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$T/src/linux/core -I$T/src/linux/include -DOKD_CORE_CKSUM=$cks" \
  CGO_LDFLAGS="$T/out/libokdisk.a -lsqlite3" "$GO" build -C "$T/src/linux" -o "$T/out/okdisk-dav" ./cmd/okdisk-dav \
  > "$T/out/go.log" 2>&1 || die "okdisk-dav build: $(tail -5 "$T/out/go.log")"
say "OKDisk $OKDISK_SHA: okdiskctl + okdisk-dav built"
FX=$T/fx
env HOME="$T/home" TMPDIR="$T/tmp" sh "$T/src/pilot/fixture.sh" "$FX" "$CLI" > /dev/null || die "fixture"
ctl() { env HOME="$T/home" TMPDIR="$T/tmp" "$CLI" --state "$FX/state" "$@"; }
SID=$(ctl status | tr '{' '\n' | sed -n 's/.*"id":"\([0-9a-f]\{32\}\)","name":"empty".*/\1/p' | head -1)
[ -n "$SID" ] || die "fixture share id"
for d in working picked; do ctl folder-create "$SID" "okphotos/$d" > /dev/null || die "folder-create $d"; done
PORT=$(python3 -I -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
dav_start() {
  : > "$T/dav.err"
  env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" "$T/out/okdisk-dav" --state "$FX/state" --ctl "$CLI" \
    --host 127.0.0.1 --port "$PORT" --writable > "$T/dav.out" 2> "$T/dav.err" &
  DAVPID=$!
  for _ in $(seq 200); do
    grep -q "^DAV listening on 127.0.0.1:$PORT\$" "$T/dav.err" && return 0
    kill -0 "$DAVPID" 2> /dev/null || break
    sleep 0.05
  done
  die "okdisk-dav did not start on $PORT: $(cat "$T/dav.err")"
}
dav_stop() { kill -TERM "$DAVPID"; wait "$DAVPID"; DAVPID=; }
pct() { printf '%s' "$1" | jq -sRr @uri | sed 's/%2F/\//g'; }
dav_get() { # TIER REL OUT -> http code (a plain DAV read, not the native client)
  curl -s --noproxy '*' --globoff -m 20 -o "$3" -w '%{http_code}' "http://127.0.0.1:$PORT/empty/okphotos/$1/$(pct "$2")"
}
OKD="okdisk://127.0.0.1:$PORT/empty/okphotos"
dav_start

# ---- 2. okphotosd makes the library and imports while the root is away -----------------------------
ST="$T/state" CA="$T/cache" BK="$T/backup" DB="$T/state/catalog/okphotos.db"
mkdir -m 700 "$BK" "$T/pics/day1"
python3 -I - "$T/pics/day1" << 'EOF'
import sys
from PIL import Image
for i in range(4):
    Image.new("RGB", (64 + i, 48), (50 * i, 120, 200 - 40 * i)).save(f"{sys.argv[1]}/img{i}.jpg", quality=90)
EOF
ENVV=(env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C http_proxy=http://127.0.0.1:9 https_proxy=http://127.0.0.1:9)
URL=
start() { # KIND ARGS...
  local kind=$1
  shift
  "${ENVV[@]}" "$@" --port 0 > "$T/d.out" 2>> "$T/d.err" < /dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$T/d.out" 2> /dev/null)
    else URL=$(head -n1 "$T/d.out" 2> /dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2> /dev/null || break
    sleep 0.1
  done
  die "start $kind: no URL: $(tail -5 "$T/d.err")"
}
stop() {
  kill -TERM "$SERVER" 2> /dev/null
  wait "$SERVER"
  eq "$1: stop exit status" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]: CODE, $T/body
  local args=(-s --noproxy '*' -o "$T/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  CODE=$(curl "${args[@]}" "${URL}${2#/}") || CODE=000
}
jqb() { jq -r "$1" "$T/body" 2> /dev/null; }
waitjob() { # ID -> final state
  local s=
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    s=$(jqb '.job.state // .state // empty')
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$s"
}
sql() { sqlite3 -bail "$DB" "$@"; }
GOD_=("$GOD" --state "$ST" --cache "$CA")
NATIVE=("$BIN" --state "$ST" --cache "$CA" --okdisk "$OKD")

start go "${GOD_[@]}"
req PUT /api/storage/roots "{\"working\":\"$OKD/working\",\"picked\":\"$OKD/picked\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$CODE" 200
LIB=$(jqb .library_id)
for j in $(jqb '.probe_jobs[].job_id'); do eq "go: probe $j" "$(waitjob "$j")" done; done
for r in working picked; do
  code=$(dav_get "$r" .okphotos/root.json "$T/tmp/m.json")
  eq "go: $r marker over DAV" "$code/$(jq -r '.library_id + " " + .role' "$T/tmp/m.json")" "200/$LIB $r"
done
# a cap for cached originals: stored copies stay on the SSD (as their cache copies)
req PUT /api/settings '{"cache":{"originals_cap_bytes":100000000}}'
eq "go: settings" "$CODE" 200
dav_stop
req POST /api/import/scan "{\"source\":\"$T/pics\",\"dest_folder\":\"Trip\"}"
eq "go: scan" "$CODE" 202
SCAN=$(jqb .scan_id)
eq "go: scan job" "$(waitjob "$(jqb .job_id)")" done
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "go: import" "$CODE" 202
eq "go: import job" "$(waitjob "$(jqb .job_id)")" done
for _ in $(seq 100); do [ "$(sql "SELECT count(*) FROM ops WHERE kind = 'store' AND state = 'blocked'")" = 4 ] && break; sleep 0.1; done
eq "go: stores blocked (root away)" "$(sql "SELECT count(*) FROM ops WHERE kind = 'store' AND state = 'blocked'")" 4
eq "go: in the inbox" "$(sql "SELECT count(*) FROM assets WHERE tier = '' AND local_state = 'inbox'")" 4
stop go

# ---- 3. native on the okdisk roots ---------------------------------------------------------------
dav_start
start native "${NATIVE[@]}"
grep -q "storage: recovery: 4 operations resume" "$T/d.err" && pass || fail "native recovery: $(grep 'storage:' "$T/d.err" | tail -3)"
wait_ops() {
  local n=
  for _ in $(seq 600); do
    req GET /api/storage/ops
    n=$(jqb '.counts.queued + .counts.running + .counts.retrying + .counts.blocked')
    [ "$n" = 0 ] && return 0
    sleep 0.1
  done
  fail "operations did not settle: $(jqb -c '[.items[] | [.id,.kind,.step,.state,.last_error]]')"
}
apply() { # KINDS_JSON|-
  req GET /api/storage/plan
  local pid
  pid=$(jqb .plan_id)
  if [ "$1" = - ]; then req POST /api/storage/apply "{\"plan_id\":\"$pid\"}"; else req POST /api/storage/apply "{\"plan_id\":\"$pid\",\"kinds\":$1}"; fi
  eq "native: apply $1" "$CODE" 202
  eq "native: apply $1 job" "$(waitjob "$(jqb .job_id)")" done
  wait_ops
}
wait_ops
eq "native: okphotosd's stores done" "$(sql "SELECT group_concat(state || ':' || step, ' ') FROM ops WHERE kind = 'store'")" \
  "done:unpin done:unpin done:unpin done:unpin"
eq "native: stored on okdisk" "$(sql "SELECT count(*) FROM assets WHERE tier = 'working'")" 4
eq "native: inbox copies became cache copies" "$(sql "SELECT group_concat(local_state, ' ') FROM assets")" "cached cached cached cached"
IDS=($(sql "SELECT id FROM assets ORDER BY id"))
# the first one's cache copy goes: its promote fetches it from the okdisk root (hash checked)
SHA0=$(sql "SELECT lower(hex(coalesce(file_sha256, sha256))) FROM assets WHERE id = ${IDS[0]}")
rm "$CA/originals/${SHA0:0:2}/${SHA0:2:2}/$SHA0.jpg" || fail "no cache copy of ${IDS[0]}"
req POST /api/assets/marks "{\"ids\":[${IDS[0]},${IDS[1]}],\"flag\":\"pick\",\"with_stack\":false}"
eq "native: pick" "$CODE" 200
apply -
eq "native: promoted" "$(sql "SELECT count(*) FROM assets WHERE tier = 'picked'")" 2
eq "native: fetched from okdisk into the cache" "$(sha256sum < "$CA/originals/${SHA0:0:2}/${SHA0:2:2}/$SHA0.jpg" | cut -c1-64)" "$SHA0"
req POST /api/assets/marks "{\"ids\":[${IDS[1]}],\"flag\":\"none\",\"with_stack\":false}"
apply '["demote","sidecar_put"]'
eq "native: demoted" "$(sql "SELECT tier FROM assets WHERE id = ${IDS[1]}")" working
req POST /api/folders '{"op":"create","parent_id":null,"name":"Elsewhere"}'
FID=$(sql "SELECT id FROM folders WHERE name = 'Elsewhere'")
req POST /api/assets/move "{\"ids\":[${IDS[2]}],\"folder_id\":$FID,\"with_stack\":false}"
eq "native: move asset" "$CODE" 200
apply '["move"]'
eq "native: moved" "$(sql "SELECT stored_path FROM assets WHERE id = ${IDS[2]}")" "Elsewhere/$(sql "SELECT name FROM assets WHERE id = ${IDS[2]}")"
TRASHNAME=$(sql "SELECT stored_path FROM assets WHERE id = ${IDS[3]}")
req POST /api/assets/trash "{\"ids\":[${IDS[3]}],\"trashed\":true,\"with_stack\":false}"
apply '["trash"]'
TP=$(sql "SELECT stored_path FROM assets WHERE id = ${IDS[3]}")
case "$TP" in .okphotos/trash/*) pass ;; *) fail "trash path $TP" ;; esac
eq "native: trashed file on the server" "$(dav_get working "$TP" "$T/tmp/t.bin")" 200
req POST /api/storage/trash/empty '{"confirm":true}'
eq "native: empty trash" "$(waitjob "$(jqb .job_id)")" done
eq "native: trashed file gone from the server" "$(dav_get working "$TP" "$T/tmp/t.bin")" 404
eq "native: trashed row gone" "$(sql "SELECT count(*) FROM assets WHERE id = ${IDS[3]}")" 0
eq "native: old place gone" "$(dav_get working "$TRASHNAME" "$T/tmp/t.bin")" 404
# native's own import: STATE/inbox, then its store operations put the files on the okdisk root
mkdir -m 700 -p "$T/pics2/day2"
python3 -I - "$T/pics2/day2" << 'EOF2'
import sys
from PIL import Image
for i in range(2):
    Image.new("RGB", (80 + i, 60), (200, 30 * i, 90)).save(f"{sys.argv[1]}/new{i}.jpg", quality=88)
EOF2
req POST /api/import/scan "{\"source\":\"$T/pics2\",\"dest_folder\":\"Trip\"}"
eq "native: scan" "$CODE" 202
SCAN=$(jqb .scan_id)
eq "native: scan job" "$(waitjob "$(jqb .job_id)")" done
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "native: import" "$CODE/$(jqb .import_id)" 202/i_00002
eq "native: import job" "$(waitjob "$(jqb .job_id)")" done
wait_ops
eq "native: its import stored on okdisk" "$(sql "SELECT group_concat(tier || ':' || stored_path || ':' || local_state, ' ') FROM assets WHERE import_id = 'i_00002' ORDER BY id")" \
  "working:Trip/day2/new0.jpg:cached working:Trip/day2/new1.jpg:cached"
eq "native: its inbox drained" "$(find "$ST/inbox" -type f | wc -l)" 0
req POST /api/storage/verify '{"depth":"deep"}'
eq "native: deep verify" "$(waitjob "$(jqb .job_id)")" done
eq "native: deep verify complete" "$(jqb '.job.result.complete')/$(jqb '.job.result.unreadable')" "true/0"
eq "native: deep verify clean" "$(sql "SELECT count(*) FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs)")" 0
# every original read back over plain DAV is its catalog row; sidecars of picked photos exist
while IFS='|' read -r id tier path sha; do
  code=$(dav_get "$tier" "$path" "$T/tmp/o.bin")
  eq "DAV $tier/$path" "$code/$(sha256sum < "$T/tmp/o.bin" | cut -c1-64)" "200/$(printf '%s' "$sha" | tr 'A-F' 'a-f')"
  if [ "$(sql "SELECT flag FROM assets WHERE id = $id")" = pick ]; then
    eq "DAV sidecar $tier/$path.okp" "$(dav_get "$tier" "$path.okp" "$T/tmp/s.json")/$(jq -r .sha256 "$T/tmp/s.json")" \
      "200/$(printf '%s' "$sha" | tr 'A-F' 'a-f')"
  fi
done < <(sql "SELECT id, tier, stored_path, hex(coalesce(file_sha256, sha256)) FROM assets ORDER BY id")
if find "$FX" -name '*.part-*' | grep -q .; then fail "temp files left in the OKDisk stores"; else pass; fi
eq "native: no failed ops" "$(sql "SELECT count(*) FROM ops WHERE state = 'failed'")" 0
stop native

# ---- 4. okphotosd reopens the library ------------------------------------------------------------
start go "${GOD_[@]}"
req GET /api/storage/roots
eq "go: roots online" "$(jqb '[.roots[] | select(.role == "working" or .role == "picked") | .state] | join(",")')" "online,online"
req GET /api/storage/plan
eq "go: plan empty" "$CODE/$(jqb .totals.count)" 200/0
LASTRUN=$(sql "SELECT ifnull(max(id), 0) FROM verify_runs")
req POST /api/storage/verify '{"depth":"deep"}'
eq "go: deep verify" "$CODE" 202
eq "go: deep verify job" "$(waitjob "$(jqb .job_id)")" done
eq "go: deep verify finds nothing" "$(sql "SELECT count(*) FROM verify_findings WHERE run_id > $LASTRUN")" 0
eq "go: verify run done" "$(sql "SELECT state FROM verify_runs WHERE id > $LASTRUN ORDER BY id DESC LIMIT 1")" done
req GET '/api/storage/ops?state=failed,blocked,retrying'
eq "go: no failed, blocked or retrying operation" "$(jqb '.items | length')" 0
stop go
eq "integrity_check" "$(sql 'PRAGMA integrity_check')" ok
eq "foreign_key_check" "$(sql 'PRAGMA foreign_key_check' | wc -l)" 0
dav_stop

say "okdisk $OKDISK_SHA, okphotosd $GOD: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1
exit 0
