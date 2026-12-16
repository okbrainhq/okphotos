#!/bin/bash
# native/compat/okdisk/rebuild.sh - OPT-IN compatibility test (not in `make native-check`): the
# catalog rebuild of the native daemon (native/st_rebuild_go.c, native/RECONCILE.md "Go library")
# on okdisk:// working and picked roots of a REAL OKDisk server, in a library made by the REAL Go
# okphotosd, compared with okphotosd's own rebuild and reopened by okphotosd at the end.
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] [GO=/abs/go] \
#     sh native/compat/okdisk/rebuild.sh          (from the repository root; KEEP=1 keeps the tree)
#
# Inputs (read only) and scratch as native/compat/okdisk/tiers.sh: the OKDisk repository next to
# this checkout's main repository (OKDISK_REPO, OKDISK_REV default main), only TRACKED sources
# through `git archive`; a new build/okdisk-rebuild.XXXXXX (mode 700) with its own HOME and TMPDIR;
# both servers on 127.0.0.1 only.
#
# Steps:
#   1. okdisk-dav on a fixed loopback port (share "empty", folders okphotos/working, /picked).
#   2. okphotosd: a library with okdisk:// working and picked roots, 4 JPEGs and a DNG imported
#      and stored on the server, marks and keywords, photos promoted; the plan applied (the
#      sidecars are on the server). The oracle: on a copy of STATE without its catalog,
#      `okphotosd rebuild-catalog`.
#   3. The catalog is deleted. okphotos-native --state without --okdisk: the rebuild is refused
#      and the server is never asked. With --okdisk: the candidate (report equal to okphotosd's),
#      the install while running, the rows equal to okphotosd's rebuild; every file on the server
#      is byte for byte what it was (read back over plain DAV).
#   4. okphotosd reopens the library: its deep verify finds nothing missing or mismatched.
# Needs curl, jq, sqlite3, sha256sum, python3 with PIL, Go and a C toolchain.
set -u
umask 077

die() { echo "rebuild.sh: FAIL: $*" >&2; exit 1; }
say() { echo "rebuild.sh: $*"; }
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
T=$(mktemp -d "$REPO/build/okdisk-rebuild.XXXXXX") || exit 1
T=$(cd "$T" && pwd -P)
chmod 700 "$T"
mkdir "$T/home" "$T/tmp" "$T/src" "$T/out" "$T/pics"
DAVPID= SERVER=
cleanup() {
  st=$?
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2> /dev/null
  if [ -n "$DAVPID" ]; then kill -TERM "$DAVPID" 2> /dev/null; wait "$DAVPID" 2> /dev/null; fi
  if [ "$st" = 0 ] && [ "${KEEP:-0}" != 1 ]; then chmod -R u+w "$T" 2> /dev/null; rm -rf "$T"
  else echo "rebuild.sh: kept $T" >&2; fi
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
    Image.new("RGB", (96 + 8 * i, 64), (50 * i, 120, 200 - 40 * i)).save(f"{sys.argv[1]}/img{i}.jpg", quality=90)
EOF
CTL=${CTL:-$REPO/build/okphotoctl}
[ -x "$CTL" ] || die "$CTL is not executable (make build/okphotoctl)"
cc -std=c11 -O1 -Icore/tests -o "$T/out/mkdng" native/tests/mkdng.c || die "mkdng"
"$T/out/mkdng" 320 240 51 "$T/tmp/raw.dng" && "$CTL" export "$T/tmp/raw.dng" --out "$T/tmp/prev.jpg" --max-width 1024 --quality 85 --metadata none > /dev/null &&
  "$T/out/mkdng" 320 240 51 "$T/pics/day1/raw.dng" "$T/tmp/prev.jpg" || die "dng"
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
dump() { # DB: what a rebuilt catalog holds, without ids and the clock
  sqlite3 -bail -cmd '.timeout 5000' "$1" "
    SELECT 'asset', hex(a.sha256), a.size, a.kind, f.path, a.name, a.captured_at, a.width, a.height, a.orientation,
           ifnull(a.embedded_width, ''), ifnull(a.develop_reason, ''), a.rating, a.flag, a.label, a.damaged, a.edit_rev,
           ifnull(a.edit_json, ''), a.meta_rev, a.tier, a.stored_path, a.sidecar_rev_stored, a.want_tier, a.want_path
      FROM assets a JOIN folders f ON f.id = a.folder_id ORDER BY a.tier, a.stored_path;
    SELECT 'folder', path FROM folders ORDER BY path;
    SELECT 'keyword', a.name, k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id JOIN assets a ON a.id = ak.asset_id ORDER BY 2, 3;
    SELECT 'setting', key, value FROM settings ORDER BY key;
    SELECT 'migration', version, sha256 FROM schema_migrations ORDER BY version;
    PRAGMA user_version; PRAGMA journal_mode;"
}
report() { jq -S 'del(.rebuild_id, .candidate, .installed, .replaced, .unread) | (.. | objects) |= del(.asset_id)' "$1"; }
server_files() { # every original and sidecar the catalog named, read over plain DAV: "tier path sha256"
  local tier rel f code
  while IFS='|' read -r tier rel; do
    for f in "$rel" "$rel.okp"; do
      code=$(dav_get "$tier" "$f" "$T/tmp/f.bin")
      [ "$code" = 200 ] && echo "$tier $f $(sha256sum < "$T/tmp/f.bin" | cut -c1-64)"
    done
  done < "$T/tmp/stored.txt"
}

# ---- 2. okphotosd makes the library on the server --------------------------------------------------
start go "${GOD_[@]}"
req PUT /api/storage/roots "{\"working\":\"$OKD/working\",\"picked\":\"$OKD/picked\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$CODE" 200
LIB=$(jqb .library_id)
for j in $(jqb '.probe_jobs[].job_id'); do eq "go: probe $j" "$(waitjob "$j")" done; done
req PUT /api/settings '{"apply":{"policy":"manual"},"backup":{"schedule":{"mode":"off"}}}'
eq "go: settings" "$CODE" 200
req POST /api/import/scan "{\"source\":\"$T/pics\",\"dest_folder\":\"Trip\"}"
SCAN=$(jqb .scan_id)
eq "go: scan job" "$(waitjob "$(jqb .job_id)")" done
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "go: import job" "$(waitjob "$(jqb .job_id)")" done
idle() {
  for _ in $(seq 600); do
    [ "$(sql "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')")" = 0 ] && return 0
    sleep 0.1
  done
  fail "operations did not settle"
}
for _ in $(seq 300); do [ "$(sql "SELECT count(*) FROM assets WHERE tier = 'working'")" = 5 ] && break; sleep 0.1; done
idle
eq "go: 5 stored on the server" "$(sql "SELECT count(*) FROM assets WHERE tier = 'working'")" 5
id_of() { sql "SELECT id FROM assets WHERE name = '$1'"; }
req POST /api/assets/marks "{\"ids\":[$(id_of img0.jpg)],\"rating\":4,\"flag\":\"pick\",\"label\":\"red\"}"
eq "go: marks" "$CODE" 200
req POST /api/assets/marks "{\"ids\":[$(id_of raw.dng)],\"rating\":2}"
req POST /api/assets/keywords "{\"ids\":[$(id_of img1.jpg)],\"add\":[\"harbour\"]}"
eq "go: keywords" "$CODE" 200
req GET /api/storage/plan
req POST /api/storage/apply "{\"plan_id\":\"$(jqb .plan_id)\"}"
eq "go: apply" "$CODE" 202
eq "go: apply job" "$(waitjob "$(jqb .job_id)")" done
idle
stop go
eq "go: photos promoted to the picked root" "$(sql "SELECT count(*) || '/' || sum(tier = 'picked') FROM assets")" 5/2
sql "SELECT tier || '|' || stored_path FROM assets ORDER BY 1" > "$T/tmp/stored.txt"
server_files > "$T/tmp/before.txt"
eq "5 originals and 3 sidecars on the server" "$(wc -l < "$T/tmp/before.txt")" 8
# the oracle: okphotosd's own rebuild on a copy of STATE without its catalog
cp -a "$ST" "$T/gstate" && rm -f "$T/gstate/catalog/"okphotos.db* && mkdir -m 700 "$T/gcache"
"${ENVV[@]}" "$GOD" rebuild-catalog --state "$T/gstate" --cache "$T/gcache" --json > "$T/tmp/go.json" 2> "$T/tmp/go.err"
eq "oracle: okphotosd rebuild-catalog" "$?/$(jq -r .assets "$T/tmp/go.json")" 0/5
dump "$T/gstate/catalog/okphotos.db" > "$T/tmp/go.dump"

# ---- 3. the catalog is lost: the native daemon rebuilds it from the server ------------------------------------
rm -f "$DB" "$DB-wal" "$DB-shm"
dav_stop # a listener in its place counts what an unauthorized daemon sends: nothing
python3 -I -c 'import socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(8); s.settimeout(4)
n = 0
try:
    while True:
        c, _ = s.accept(); n += 1; c.close()
except socket.timeout:
    pass
print(n)' "$PORT" > "$T/tmp/conns" &
LISTENER=$!
sleep 0.3
start native "$BIN" --state "$ST" --cache "$CA"
req POST /api/storage/rebuild '{}'
eq "no --okdisk: refused" "$CODE/$(jqb .error)" 503/root_offline
stop native
wait "$LISTENER"
eq "no --okdisk: no connection to the endpoint" "$(cat "$T/tmp/conns")" 0
dav_start
start native "${NATIVE[@]}"
req GET /api/status
eq "native: no library" "$(jqb .library)" null
req POST /api/storage/rebuild '{}'
eq "native: rebuild accepted" "$CODE" 202
eq "native: rebuild job" "$(waitjob "$(jqb .job_id)")" done
jq .job.result "$T/body" > "$T/tmp/c.json"
RID=$(jq -r .rebuild_id "$T/tmp/c.json")
eq "report equals okphotosd's" "$(report "$T/tmp/c.json")" "$(report "$T/tmp/go.json")"
eq "every file read" "$(jq -r .unread "$T/tmp/c.json")" 0
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "native: install accepted" "$CODE" 202
eq "native: install job" "$(waitjob "$(jqb .job_id)")" done
req GET /api/status
eq "native: the library is back" "$(jqb '.library.library_id + "/" + (.library.assets | tostring)')" "$LIB/5"
req POST /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
eq "native: deep verify" "$(waitjob "$(jqb .job_id)")" done
eq "native: verify finds the photos where the catalog says" "$(jq -c '.job.result | [.complete, (.findings.missing // 0), (.findings.hash_mismatch // 0), (.findings.misplaced // 0)]' "$T/body")" '[true,0,0,0]'
stop native
dump "$DB" > "$T/tmp/c.dump"
if cmp -s "$T/tmp/c.dump" "$T/tmp/go.dump"; then pass; else fail "rows differ from okphotosd's rebuild: $(diff "$T/tmp/go.dump" "$T/tmp/c.dump" | head -20)"; fi
server_files > "$T/tmp/after.txt"
if cmp -s "$T/tmp/before.txt" "$T/tmp/after.txt"; then pass; else fail "files on the server changed: $(diff "$T/tmp/before.txt" "$T/tmp/after.txt" | head)"; fi
eq "integrity" "$(sql 'PRAGMA integrity_check')/$(sql 'PRAGMA foreign_key_check' | wc -l)" ok/0

# ---- 4. okphotosd reopens it ------------------------------------------------------------------------------
start go "${GOD_[@]}"
req GET /api/status
eq "go reopens" "$(jqb '.library.library_id + "/" + (.library.assets | tostring)')" "$LIB/5"
req POST /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
eq "go: deep verify" "$(waitjob "$(jqb .job_id)")" done
eq "go: nothing missing or mismatched" "$(jq -c '.job.result.findings | [(.missing // 0), (.hash_mismatch // 0), (.size_mismatch // 0), (.misplaced // 0)]' "$T/body")" '[0,0,0,0]'
req POST /api/assets/marks "{\"ids\":[$(id_of img2.jpg)],\"rating\":1}"
eq "go: writes the rebuilt catalog" "$CODE" 200
stop go
dav_stop

say "$PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
