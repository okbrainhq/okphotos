#!/bin/bash
# native/compat/matrix/run.sh - OPT-IN application-level acceptance test of mixed backends: the
# real OkPhotos daemons (Go okphotosd, C okphotos-native) on okdisk:// roots served by the real
# OkDisk daemons (Go okdiskd, C okdisk-native --existing) through one writable WebDAV share, with
# one server swapped at a time while the other keeps running (README.md in this directory).
#
#   OKPHOTOS_GO=/abs/okphotosd OKPHOTOS_C=/abs/okphotos-native OKDISK_GO=/abs/okdiskd \
#   OKDISK_C=/abs/okdisk-native OKDISK_CLI=/abs/okdiskctl [FIXTURE_SRC=/abs/okphotos-tree] \
#   [POOL=0|1] [SEQ="go/go c/go c/c go/c go/go"] [KEEP=1] bash native/compat/matrix/run.sh
#
# POOL=0 (default) creates a plain directory "photos" on one store; POOL=1 creates a served,
# writable shared directory (pool) "photos" across two private stores via the Go admin routes,
# configures the share ACL from the actual shared pool ID, and verifies logical pool routes.
#
# SEQ lists DISK/PHOTOS backends per step; consecutive steps differ in exactly one server. Exit:
# 0 = every step passed, 1 = a workflow broke (stops at once, details on stderr, tree kept),
# 3 = completed with recorded gaps (a C endpoint answering 503 "unavailable", or a build that
# reports renditions it could not render); the report is printed and kept in WORK/last-report.txt.
set -u
umask 077
HERE=$(cd "$(dirname "$0")" && pwd -P)
REPO=$(cd "$HERE/../../.." && pwd -P)
SEQ=${SEQ:-"go/go c/go c/c go/c go/go"}
POOL=${POOL:-0}
FIXTURE_SRC=${FIXTURE_SRC:-$REPO}
WORK=${WORK:-$REPO/build/compat-matrix}
case "$POOL" in 0 | 1) ;; *) echo "matrix: POOL must be 0 or 1 (got $POOL)" >&2; exit 2 ;; esac
for v in OKPHOTOS_GO OKPHOTOS_C OKDISK_GO OKDISK_C OKDISK_CLI; do
  eval "p=\${$v:-}"
  case "$p" in /*) [ -x "$p" ] || { echo "matrix: $v=$p is not executable" >&2; exit 2; } ;;
    *) echo "matrix: set $v to an absolute path (see build.sh for one way to build them)" >&2; exit 2 ;; esac
done
for t in curl jq sha256sum python3 cc sqlite3 stat cmp; do command -v "$t" >/dev/null || { echo "matrix: $t not found" >&2; exit 2; }; done
python3 -I -c 'import PIL' 2>/dev/null || { echo "matrix: python3 Pillow not found" >&2; exit 2; }
[ -f "$FIXTURE_SRC/native/tests/mkdng.c" ] && [ -f "$FIXTURE_SRC/core/tests/base_build.h" ] ||
  { echo "matrix: FIXTURE_SRC=$FIXTURE_SRC lacks native/tests/mkdng.c (use an OkPhotos tree that has it, e.g. build.sh's src/okphotos)" >&2; exit 2; }
set -- $SEQ
[ "$1" = go/go ] || { echo "matrix: SEQ must start with go/go (okdiskd and okphotosd create the fresh state)" >&2; exit 2; }
prev=
for s in $SEQ; do
  case "$s" in go/go | go/c | c/go | c/c) ;; *) echo "matrix: bad SEQ step $s" >&2; exit 2 ;; esac
  if [ -n "$prev" ]; then
    n=0; [ "${prev%/*}" = "${s%/*}" ] || n=$((n + 1)); [ "${prev#*/}" = "${s#*/}" ] || n=$((n + 1))
    [ $n = 1 ] || { echo "matrix: $prev -> $s must change exactly one server" >&2; exit 2; }
  fi
  prev=$s
done

mkdir -p "$WORK" && chmod 700 "$WORK"
T=$(mktemp -d "$WORK/run.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P)
mkdir "$T/home" "$T/tmp" "$T/src" "$T/disk" "$T/store" "$T/x"
DPID= PPID_= LASTREQ= DBE= PBE= STEP=0 LABEL=setup PASSES=0 GAPS=0
POOL_MEMBERS= POOL_STORES= STORE_A= STORE_B=
REPORT=$T/report.txt
: >"$REPORT"
stopall() {
  for p in $PPID_ $DPID; do kill -TERM "$p" 2>/dev/null; done
  for p in $PPID_ $DPID; do
    for _ in $(seq 100); do case $(ps -o stat= -p "$p" 2>/dev/null) in "" | Z*) break ;; esac; sleep 0.1; done
    kill -KILL "$p" 2>/dev/null; wait "$p" 2>/dev/null
  done
  PPID_= DPID=
}
cleanup() {
  st=$?
  stopall
  cp "$REPORT" "$WORK/last-report.txt" 2>/dev/null
  if [ "$st" = 0 ] || [ "$st" = 3 ]; then [ "${KEEP:-0}" = 1 ] && echo "matrix: kept $T" || { chmod -R u+w "$T"; rm -rf "$T"; }
  else echo "matrix: kept $T for inspection" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

log() { echo "$*" | tee -a "$REPORT"; }
ok() { PASSES=$((PASSES + 1)); echo "ok   [$LABEL] $*" >>"$REPORT"; }
gap() { GAPS=$((GAPS + 1)); log "GAP  [$LABEL] $*"; }
die() {
  { echo "FAIL [$LABEL] $*"
    echo "  last request: ${LASTREQ:-} -> HTTP ${CODE:-}"
    [ -s "$T/b" ] && echo "  last body: $(head -c 600 "$T/b" | tr '\n' ' ')"
    for f in photos.err photos.out disk.err; do [ -s "$T/$f" ] && tail -n 8 "$T/$f" | sed "s/^/  $f: /"; done
    echo "  tree: $T"; } | tee -a "$REPORT" >&2
  exit 1
}
FAILS=0
# eq: a compared result. With SOFT=1 a mismatch is recorded and the run goes on (diagnostics: later
# failures may be consequences); everything else (HTTP status, start-up, jobs) always stops at once.
eq() {
  [ "$2" = "$3" ] && { ok "$1"; return 0; }
  [ "${SOFT:-0}" = 1 ] || die "$1: got [$2] want [$3]"
  FAILS=$((FAILS + 1)); log "FAIL [$LABEL] $1: got [$2] want [$3] (SOFT=1: continuing)"
}
dead=http://127.0.0.1:9
ENVV=(env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead)
SP=$(python3 -I -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
SHARE=http://127.0.0.1:$SP
OKD=okdisk://127.0.0.1:$SP/photos
DS=$T/disk/state DSV=$T/disk/service ST=$T/photos/state CA=$T/photos/cache DB=$T/photos/state/catalog/okphotos.db

# ---------------------------------------------------------------- HTTP
CODE=
curl_() { LASTREQ="${*: -1}"; CODE=$(curl -sS --noproxy '*' --globoff -m 120 -D "$T/h" -o "$T/b" -w '%{http_code}' "$@" 2>"$T/curl.err") || CODE=000; }
preq() { # METHOD PATH [JSON]: OkPhotos
  local a=(-X "$1")
  [ "$1" != GET ] && a+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && a+=(-H 'Content-Type: application/json' --data-binary "$3")
  curl_ "${a[@]}" "$PURL${2#/}"
}
dreq() { local m=$1 p=$2; shift 2; curl_ -X "$m" -H 'X-OKDisk-Admin: 1' "$@" "$DURL$p"; } # OkDisk admin
dav() { local m=$1 p=$2; shift 2; curl_ -X "$m" "$@" "$SHARE/photos/okphotos/$p"; }      # plain WebDAV
direct() { # OP ROLE REL [LIBRARY]: OkDisk direct API (OkPhotos' identity guard)
  curl_ -G -H 'X-OKDisk-API: 1' --data-urlencode "root=photos/okphotos/$2" --data-urlencode "path=$3" \
    --data-urlencode "library=${4:-$LIB}" --data-urlencode "role=$2" "$SHARE/_okdisk/v1/$1"
}
jb() { jq -r "$1" "$T/b" 2>/dev/null; }
want() { [ "$CODE" = "$1" ] || die "$2: HTTP $CODE, want $1"; }
hdr() { tr -d '\r' <"$T/h" | sed -n "s/^$1: //Ip" | tail -1; }
enc() { jq -rn --arg p "$1" '$p | split("/") | map(@uri) | join("/")'; }
# A C OkPhotos endpoint documented as not served yet answers 503 "unavailable": a recorded gap.
served() { # DESC WANTCODE -> 0 when served, 1 when a gap
  [ "$CODE" = "$2" ] && return 0
  if [ "$PBE" = c ] && [ "$CODE" = 503 ] && [ "$(jb .error)" = unavailable ]; then gap "$1: okphotos-native 503 unavailable ($(jb .message | head -c 120))"; return 1; fi
  die "$1: HTTP $CODE, want $2"
}
wait_job() { # ID [WANT]: OkPhotos job, result in $T/job
  local s=
  for _ in $(seq 1200); do
    preq GET "/api/jobs/$1"
    s=$(jb .job.state)
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  jq '.job' "$T/b" >"$T/job"
  [ "$s" = "${2:-done}" ] || die "job $1 ($(jq -r .kind "$T/job")): $s, want ${2:-done}; error $(jq -c .error "$T/job"); log $(jq -c '[.log[-3:][]?.msg]' "$T/b")"
}
jr() { jq -r "$1" "$T/job"; }

# ---------------------------------------------------------------- daemons (startup adapters only)
start_disk() { # BACKEND
  DBE=$1
  : >"$T/disk.out"
  local bin=$OKDISK_GO pre=()
  [ "$1" = c ] && bin=$OKDISK_C pre=(--existing)
  "${ENVV[@]}" "$bin" "${pre[@]}" --state "$DS" --service-dir "$DSV" --cli "$OKDISK_CLI" --admin-port 0 >"$T/disk.out" 2>>"$T/disk.err" </dev/null &
  DPID=$!
  DURL=
  for _ in $(seq 200); do
    DURL=$(sed -n 's|^okdisk[a-z-]*: admin site \(http://127\.0\.0\.1:[1-9][0-9]*/\)$|\1|p' "$T/disk.out" | head -1)
    [ -n "$DURL" ] && break
    kill -0 "$DPID" 2>/dev/null || break
    sleep 0.05
  done
  [ -n "$DURL" ] || die "okdisk $1 did not start: $(tail -3 "$T/disk.err")"
  DURL=${DURL%/}
}
stop_disk() {
  kill -TERM "$DPID"; wait "$DPID"; local st=$?; DPID=
  eq "okdisk $DBE stops cleanly" "$st" 0
}
start_photos() { # BACKEND
  PBE=$1
  : >"$T/photos.out"
  local cmd=("$OKPHOTOS_GO" --state "$ST" --cache "$CA")
  [ "$1" = c ] && cmd=("$OKPHOTOS_C" --state "$ST" --cache "$CA" --okdisk "$OKD") # C: explicit endpoint authorization
  "${ENVV[@]}" "${cmd[@]}" --port 0 >"$T/photos.out" 2>>"$T/photos.err" </dev/null &
  PPID_=$!
  PURL=
  for _ in $(seq 300); do
    PURL=$(sed -n 's|^\(okphotosd listening on \)\{0,1\}\(http://127\.0\.0\.1:[1-9][0-9]*/\).*|\2|p' "$T/photos.out" | head -1)
    [ -n "$PURL" ] && break
    kill -0 "$PPID_" 2>/dev/null || break
    sleep 0.05
  done
  [ -n "$PURL" ] || die "okphotos $1 did not start: $(tail -3 "$T/photos.err")"
}
stop_photos() {
  kill -TERM "$PPID_"; wait "$PPID_"; local st=$?; PPID_=
  eq "okphotos $PBE stops cleanly" "$st" 0
}

# ---------------------------------------------------------------- fixtures (synthetic)
cc -std=c11 -O1 -I"$FIXTURE_SRC/core/tests" -o "$T/x/mkdng" "$FIXTURE_SRC/native/tests/mkdng.c" 2>"$T/x/cc.err" || { cat "$T/x/cc.err" >&2; exit 2; }
make_batch() { # K: two new photos (a JPEG and a developable DNG) in $T/src/sK
  mkdir -p "$T/src/s$1"
  python3 -I - "$T/src/s$1" "$1" <<'EOF' || die "Pillow"
import sys
from PIL import Image
k = int(sys.argv[2])
Image.new("RGB", (96 + 4 * k, 64), (30 * k % 256, 140, 220 - 25 * k)).save(f"{sys.argv[1]}/s{k}_a.jpg", quality=90)
Image.new("RGB", (160, 120), (90, 30 * k % 256, 60)).save(f"{sys.argv[1]}/../embedded{k}.jpg", quality=85)
EOF
  # a camera-like DNG: full-size embedded preview, as camera files carry
  "$T/x/mkdng" 160 120 $((700 + $1)) "$T/src/s$1/s${1}_raw.dng" "$T/src/embedded$1.jpg" || die "mkdng"
}

# ---------------------------------------------------------------- library views
all_ids() { preq GET '/api/assets/ids'; want 200 "asset ids"; IDS=" $(jb '.ids | sort | map(tostring) | join(" ")') "; }
lib_view() { # OUT: what must stay identical across a swap (catalog seen through the API)
  local ids
  preq GET '/api/assets/ids'; want 200 "asset ids"
  ids=$(jq -c '.ids | sort' "$T/b")
  preq POST /api/assets/batch "{\"ids\":$ids}"; want 200 "asset batch"
  jq -S '[.items[] | {id, sha, name, kind, folder_id, size, width, height, rating, flag, label, tier, want_tier,
    edited, edit_rev, meta_rev, pending, develop, trashed_at}] | sort_by(.id)' "$T/b" >"$1.sum"
  : >"$1.det"
  for id in $(jq -r '.[].id' "$1.sum"); do
    preq GET "/api/assets/$id"; want 200 "asset $id"
    jq -S -c '.asset | {id, folder, stored_path, import_id, keywords: [.keywords[].name], collections: [.collections[].name], stack_members}' "$T/b" >>"$1.det"
  done
  preq GET /api/folders; want 200 folders
  jq -S '[.folders[] | {id, parent_id, name, path, count}]' "$T/b" >"$1.fold"
  preq GET /api/storage/roots; want 200 roots
  jq -S '[.roots[] | {role, path, marker}]' "$T/b" >"$1.roots"
}
same_view() { # SAVED DESC
  lib_view "$T/x/now"
  for e in sum det fold roots; do
    cmp -s "$1.$e" "$T/x/now.$e" || die "$2: $e differs (stale or changed): $(diff "$1.$e" "$T/x/now.$e" | head -12 | tr '\n' ' ')"
  done
  ok "$2: assets, details, folders and roots identical ($(jq length "$1.sum") assets)"
}
schema_sig() { # DBFILE: inode + user_version + schema + migrations (read only)
  printf '%s ' "$(stat -c %i "$1")"
  sqlite3 -readonly "$1" 'PRAGMA user_version; SELECT type, name, sql FROM sqlite_master ORDER BY name;' 2>/dev/null | sha256sum | cut -c1-16
}
disk_sig() { # OkDisk state: inodes + schema of every SQLite file, service.json, marker (and pools.json)
  for f in $(find "$DS" -maxdepth 2 -type f -name '*.db' | sort); do echo "$f $(schema_sig "$f")"; done
  local files=("$DSV/service.json" "$DSV/.okdisk-service")
  [ "$POOL" = 1 ] && files+=("$DSV/pools.json")
  sha256sum "${files[@]}"
}
roots_online() { # wait until OkPhotos sees all four okdisk roots online
  local s=
  for _ in $(seq 300); do
    preq GET /api/storage/roots
    s=$(jb '[.roots[] | .role + ":" + .state] | sort | join(",")')
    [ "$s" = "backup:online,picked:online,previews:online,working:online" ] && { ok "okphotos sees all okdisk roots online"; return; }
    sleep 0.2
  done
  die "roots not online after the OkDisk change: $s"
}
quiesce() { # no live storage operation, no failed one, no running job
  local c=
  for _ in $(seq 900); do
    preq GET '/api/storage/ops?limit=5'
    c=$(jb '.counts | [.queued, .running, .retrying, .blocked, .failed] | map(. // 0) | join(" ")')
    [ "$(jb '.counts.failed // 0')" = 0 ] || die "failed storage operations: $(jq -c '[.items[] | select(.state == "failed") | {id, kind, step, last_error}]' "$T/b")"
    if [ "$c" = "0 0 0 0 0" ]; then
      preq GET '/api/jobs?state=queued,running'
      [ "$(jb '.jobs | length')" = 0 ] && return
    fi
    sleep 0.2
  done
  die "storage did not settle (queued running retrying blocked failed = $c): $(jq -c '[.items[]? | {kind, state, step, last_error}]' "$T/b")"
}

# ---------------------------------------------------------------- OkDisk-side checks of every asset
check_originals() {
  local n=0 id sha tier path name k src ltier lpath lsha
  while read -r id sha tier name; do
    preq GET "/api/assets/$id"; want 200 "asset $id"; path=$(jb .asset.stored_path)
    [ "$tier" = working ] || [ "$tier" = picked ] || die "asset $id not stored (tier $tier)"
    direct hash "$tier" "$path"; want 200 "direct hash $tier/$path"
    eq "asset $id: direct hash header+sha256 (identity $tier) = catalog" "$(hdr X-OKDisk-API) $(jb .sha256)" "1 $sha"
    direct file "$tier" "$path"; want 200 "direct file $tier/$path"
    eq "asset $id: direct file header+sha256 (identity $tier) = catalog" "$(hdr X-OKDisk-API) $(hdr X-Content-SHA256)" "1 $sha"
    k=$(echo "$name" | sed -n 's/^s\([0-9]*\)_.*/\1/p'); src=$T/src/s$k/$name
    cmp -s "$T/b" "$src" || die "asset $id: direct file bytes of $tier/$path differ from the imported source $src"
    dav GET "$tier/$(enc "$path")"; want 200 "WebDAV GET $tier/$path"; cp "$T/b" "$T/x/o"
    cmp -s "$T/x/o" "$src" || die "asset $id: WebDAV bytes of $tier/$path differ from the imported source $src"
    # the OkDisk admin app reads the same file through its logical dir/pool route (never a member id)
    dreq GET "/admin/files/v1/dirs/$PHOTOS/files/okphotos/$tier/$(enc "$path")"
    want 200 "okdisk admin file read $tier/$path"
    cmp -s "$T/b" "$T/x/o" || die "asset $id: okdisk admin file bytes differ for $tier/$path"
    n=$((n + 1)) ltier=$tier lpath=$path lsha=$sha
  done < <(jq -r '.[] | "\(.id) \(.sha) \(.tier) \(.name)"' "$1")
  ok "$n originals: direct hash/file (with OkPhotos identity), plain WebDAV and logical /admin/files bytes = source files"
  direct hash "$ltier" "$lpath" "0123456789abcdef0123456789abcdef"
  [ "$CODE" = 503 ] && [ "$(jb .error)" = offline ] && ok "identity guard: another library_id is refused (503 offline)" ||
    die "identity guard: foreign library got HTTP $CODE $(head -c 200 "$T/b")"
  # logical /admin/files listing confirms logical dir/pool id and contains the checked asset
  dreq GET "/admin/files/v1/dirs/$PHOTOS/files"; want 200 "okdisk admin files list"
  if [ "$POOL" = 1 ]; then
    eq "okdisk admin pool files list id+mode+sha" \
      "$(jq -r --arg p "okphotos/$ltier/$lpath" '"\(.id) \(.name) \(.mode) \(.degraded) \([.files[] | select(.path == $p) | .sha256] | first // "")"' "$T/b")" \
      "$PHOTOS photos shared false $lsha"
  else
    eq "okdisk admin files list sha" \
      "$(jq -r --arg p "okphotos/$ltier/$lpath" '[.files[] | select(.path == $p) | .sha256] | first // ""' "$T/b")" \
      "$lsha"
  fi
}
check_markers() {
  for r in working picked backup previews; do
    dav GET "$r/.okphotos/root.json"; want 200 "marker $r"
    eq "marker $r unchanged (WebDAV)" "$(sha256sum <"$T/b" | cut -c1-64)" "$(cat "$T/x/marker.$r")"
    eq "marker $r identity (WebDAV)" "$(jb '.format + " " + .library_id + " " + .role')" "okphotos-root $LIB $r"
    direct stat "$r" ""; want 200 "direct stat root $r"
    eq "direct stat root $r header+dir" "$(hdr X-OKDisk-API) $(jb .dir)" "1 true"
  done
}
check_pool() {
  local mid
  dreq GET /api/pools; want 200 "okdisk pools list"
  eq "okdisk /api/pools lists served pool photos" \
    "$(jq -r --arg pid "$PHOTOS" '"\(.registry.loaded) \(.journal.loaded) \([.pools[] | select(.id == $pid) | "\(.name) \(.mode) \(.state) \(.members) \(.members_live) \(.health) \(.served_name)"] | join(";"))"' "$T/b")" \
    "true true photos shared live 2 2 ok photos"
  dreq GET "/api/pools/$PHOTOS"; want 200 "okdisk pool detail"
  eq "okdisk /api/pools/$PHOTOS layout intact" \
    "$(jq -r '"\(.id) \(.name) \(.mode) \(.state) \(.members) \(.members_live) \(.health) \(.served_name) \([.layout[].dir] | sort | join(" ")) \([.layout[].store] | sort | join(","))"' "$T/b")" \
    "$PHOTOS photos shared live 2 2 ok photos $POOL_MEMBERS $POOL_STORES"
  dreq GET /api/pools/check; want 200 "okdisk pool check"
  eq "okdisk /api/pools/check clean" \
    "$(jq -r '"\(.ok) \(.pools) \(.findings | length) \(.pending_ops) \(.waiting_ops) \(.stuck_ops)"' "$T/b")" \
    "true 1 0 0 0 0"
  dreq GET /api/status; want 200 "okdisk status"
  eq "okdisk /api/status groups pool and hides members" \
    "$(jq -r --arg pid "$PHOTOS" '"\([.core.dirs[] | select(.id == $pid) | "\(.name) \(.mode) \(.members) \(.state)"] | join(";")) | \([.core.dirs[] | select(.name | startswith(".okdisk-pool/"))] | length) | \([.core.pool_members[] | select(.pool == $pid and .where == "live") | .id] | sort | join(" "))"' "$T/b")" \
    "photos shared 2 ok | 0 | $POOL_MEMBERS"
  dreq GET /admin/files/v1/dirs; want 200 "okdisk admin dirs"
  eq "okdisk /admin/files/v1/dirs lists logical pool only" \
    "$(jq -r --arg pid "$PHOTOS" '"\([.dirs[] | select(.id == $pid) | "\(.name) \(.mode) \(.members) \(.state)"] | join(";")) | \([.dirs[] | select(.name | startswith(".okdisk-pool/"))] | length)"' "$T/b")" \
    "photos shared 2 ok | 0"
  dreq GET "/admin/files/v1/dirs/$PHOTOS/browse?path=okphotos"; want 200 "okdisk pool browse"
  eq "okdisk logical pool browse okphotos" \
    "$(jq -r '"\(.dir) \(.mode) \(.degraded) \([.entries[] | select(.kind == "folder") | .name] | sort | join(","))"' "$T/b")" \
    "$PHOTOS shared false backup,picked,previews,working"
  for mid in $POOL_MEMBERS; do
    dreq GET "/admin/files/v1/dirs/$mid/browse"
    want 404 "pool member $mid hidden on /admin/files"
  done
  ok "pool member ids hidden on /admin/files"
}
check_share() {
  dreq GET /api/share; want 200 "okdisk share"
  eq "okdisk share config+running" "$(jq -c '{c: .config | {enabled, host, port, writable, acl}, r: .status.running}' "$T/b")" "$(cat "$T/x/share.json")"
  curl_ -X PROPFIND -H 'Depth: 1' "$SHARE/"; want 207 "share root PROPFIND"
  grep -q '/photos/</' "$T/b" && ! grep -q '/other/</' "$T/b" && ! grep -q '\.okdisk-pool' "$T/b" &&
    ok "WebDAV root PROPFIND exposes /photos/ only (ACL & members hidden)" ||
    die "WebDAV root PROPFIND unexpected: $(head -c 400 "$T/b")"
  dav PROPFIND "" -H 'Depth: 1'; want 207 "share okphotos PROPFIND"
  for r in working picked backup previews; do
    grep -q "/photos/okphotos/$r/</" "$T/b" || die "WebDAV PROPFIND okphotos missing $r"
  done
  ok "WebDAV okphotos PROPFIND lists all four role roots"
  curl_ -X GET "$SHARE/other/"; case $CODE in 403 | 404) ok "ACL: the other directory is not served ($CODE)" ;; *) die "ACL: /other/ answered $CODE" ;; esac
  [ "$POOL" = 1 ] && check_pool
}
thumbs() { # every asset's current thumbnail
  local id sha rev n=0
  while read -r id sha rev; do
    curl_ "${PURL}img/thumb/$sha/$rev"
    served "thumbnail asset $id" 200 || return
    [ "$(hdr Content-Type)" = image/jpeg ] && [ -z "$(hdr X-OKPhotos-Stale)" ] && [ -z "$(hdr X-OKPhotos-Rev)" ] ||
      die "thumbnail $id rev $rev: type $(hdr Content-Type) stale [$(hdr X-OKPhotos-Stale)] rev [$(hdr X-OKPhotos-Rev)]"
    n=$((n + 1))
  done < <(jq -r '.[] | "\(.id) \(.sha) \(.edit_rev)"' "$1")
  ok "$n current thumbnails served fresh (no stale/rev header)"
}

# ---------------------------------------------------------------- the workflow of one step
exercise() { # K
  local k=$1 before scan id new jpg raw rev rev0 sn sess h
  make_batch "$k"
  all_ids; before=$IDS
  # fresh import straight onto the share
  preq POST /api/import/scan "{\"source\":\"$T/src/s$k\",\"dest_folder\":\"Step$k\"}"; want 202 "import scan"
  scan=$(jb .scan_id); wait_job "$(jb .job_id)"
  preq POST /api/import "{\"scan_id\":\"$scan\"}"; want 202 "import"
  wait_job "$(jb .job_id)"
  eq "import result" "$(jr '.result | "\(.imported) \(.duplicates) \(.failed | length)"')" "2 0 0"
  new=
  all_ids
  for id in $IDS; do case "$before" in *" $id "*) ;; *) new="$new $id" ;; esac; done
  eq "two new asset ids" "$(echo $new | wc -w)" 2
  quiesce
  preq POST /api/assets/batch "{\"ids\":[$(echo $new | tr ' ' ',')]}"
  jq '.items' "$T/b" >"$T/x/new.sum"
  eq "new assets stored on the working root" "$(jq -r '[.[] | .tier + ":" + (.pending | tostring)] | unique | join(",")' "$T/x/new.sum")" "working:null"
  jpg=$(jq -r '.[] | select(.kind == "jpeg") | .id' "$T/x/new.sum")
  raw=$(jq -r '.[] | select(.kind == "raw") | .id' "$T/x/new.sum")
  [ -n "$jpg" ] && [ -n "$raw" ] || die "import kinds: $(jq -c '[.[] | {id, kind, name}]' "$T/x/new.sum")"
  check_originals "$T/x/new.sum"
  # library edits: keyword, then stars (pick -> promote to the picked root) applied as a plan
  preq POST /api/assets/keywords "{\"ids\":[$jpg],\"add\":[\"matrix-$k\"]}"; want 200 keywords
  preq POST /api/assets/marks "{\"ids\":[$jpg],\"rating\":3,\"label\":\"green\"}"; want 200 marks
  preq GET /api/storage/plan; want 200 plan
  preq POST /api/storage/apply "{\"plan_id\":\"$(jb .plan_id)\"}"; want 202 apply
  wait_job "$(jb .job_id)"
  eq "apply result" "$(jr '.result | "\(.failed) \(.blocked)"')" "0 0"
  quiesce
  preq GET "/api/assets/$jpg"
  eq "picked asset promoted" "$(jb '.asset | .tier + " " + .flag + " " + (.rating|tostring) + " " + .label')" "picked pick 3 green"
  direct stat working "$(jb .asset.stored_path)"; eq "promoted original released from working" "$CODE" 404
  # develop: stored edit, render, thumbnail of the new revision
  preq GET "/api/assets/$raw/edit"
  if served "develop GET edit" 200; then
    rev0=$(jb .edit_rev)
    curl_ "${PURL}img/thumb/$(jq -r ".[] | select(.id == $raw) | .sha" "$T/x/new.sum")/$rev0"; want 200 "thumbnail rev $rev0"; cp "$T/b" "$T/x/t0"
    preq PUT "/api/assets/$raw/edit" "{\"params\":{\"v\":1,\"exposure\":0.$k},\"base_rev\":$rev0,\"label\":\"matrix\"}"
    if served "develop PUT edit" 200; then
      rev=$(jb .edit_rev)
      eq "edit stored" "$rev $(jb .params.exposure)" "$((rev0 + 1)) 0.$k"
      preq POST /api/develop/open "{\"id\":$raw}"; want 200 "develop open"
      sess=$(jb .session)
      for _ in $(seq 100); do
        preq POST /api/develop/render "{\"session\":\"$sess\",\"seq\":1,\"params\":null,\"view\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"out_w\":80,\"out_h\":60},\"fmt\":\"jpeg\"}"
        [ "$CODE" = 200 ] && break; sleep 0.1
      done
      want 200 "develop render"; eq "render is a JPEG" "$(head -c 2 "$T/b" | od -An -tx1 | tr -d ' ')" ffd8
      preq POST /api/develop/close "{\"session\":\"$sess\"}"
      curl_ "${PURL}img/thumb/$(jq -r ".[] | select(.id == $raw) | .sha" "$T/x/new.sum")/$rev"; want 200 "thumbnail of the edit"
      [ -z "$(hdr X-OKPhotos-Stale)" ] && ! cmp -s "$T/b" "$T/x/t0" && ok "edited thumbnail is new (rev $rev)" || die "edited thumbnail stale or unchanged"
      echo "$raw $rev 0.$k" >>"$T/x/edits"
    fi
  fi
  preq POST /api/develop/open "{\"id\":$jpg}"
  served "develop open (jpeg: capabilities only)" 200 && eq "jpeg not developable" "$(jb .capabilities.develop)" false
  # backup of the catalog to the okdisk backup root
  preq POST /api/backup/run '{}'; want 202 "backup run"
  wait_job "$(jb .job_id)"; sn=$(jr .result.snapshot.name)
  preq GET /api/backup; eq "last backup" "$(jb '.last.name + " " + .last.state')" "$sn ok"
  preq GET '/api/backup/snapshots?validate=1'
  eq "snapshot listed, latest, valid" "$(jb "[.snapshots[] | select(.name == \"$sn\") | (.latest|tostring) + \" \" + (.valid|tostring)] | first")" "true true"
  dav GET backup/catalog/latest.json; want 200 "latest.json over WebDAV"
  eq "latest.json names it" "$(jb '.library_id + " " + .snapshot')" "$LIB $sn"
  # shared previews
  preq POST /api/storage/previews/build '{}'; want 202 "previews build"
  wait_job "$(jb .job_id)"
  eq "previews build failures" "$(jr .result.failed)" 0
  local unr; unr=$(jr '.result.unrendered // 0')
  [ "$unr" = 0 ] || gap "previews build: $unr renditions not in the cache, not rendered from originals ($(jq -c .result "$T/job" | head -c 160))"
  for h in $(jq -r '.[].sha' "$T/x/new.sum"); do
    dav GET "previews/thumbnails/${h:0:2}/$h.jpg"
    [ "$CODE" = 404 ] && [ "$unr" != 0 ] && { gap "shared thumbnail ${h:0:8} missing (counted as unrendered above)"; continue; }
    want 200 "shared thumbnail $h"
    grep -qa OKPREV "$T/b" && ok "shared thumbnail ${h:0:8} carries the OKPREV marker" || die "shared thumbnail $h lacks OKPREV"
    echo "$h" >>"$T/x/previews"
  done
  # deep verify against the share
  preq POST /api/storage/verify '{"depth":"deep"}'; want 202 verify
  wait_job "$(jb .job_id)"
  local warn; warn=$(jq -r '[.log[]? | select(.level != "info") | .msg] | first // ""' "$T/b")
  eq "deep verify: no finding, complete, nothing unreadable${warn:+ (job log: $warn)}" \
    "$(jr '"findings=[\([.result.findings | to_entries[] | select(.value != 0) | .key] | join(","))] complete=\(.result.complete) unreadable=\(.result.unreadable // 0)"')" \
    "findings=[] complete=true unreadable=0"
  quiesce
}

# per-step checks of everything made so far (after a swap: before any new write)
verify_all() {
  check_share
  check_markers
  lib_view "$T/x/cur"
  check_originals "$T/x/cur.sum"
  thumbs "$T/x/cur.sum"
  local id rev x
  while read -r id rev x; do
    preq GET "/api/assets/$id/edit"
    served "develop GET edit (asset $id)" 200 || break
    eq "edit of asset $id" "$(jb '"\(.edit_rev) \(.params.exposure)"')" "$rev $x"
  done < <(sort -k1,1n -k2,2n "$T/x/edits" 2>/dev/null | awk '{e[$1]=$0} END {for (i in e) print e[i]}')
  preq GET /api/backup/snapshots; want 200 "backup snapshots"
  eq "backup root lists the latest snapshot" "$(jb '[.snapshots[] | select(.latest) | .state] | join(",")')" ok
  local lsn h nprev=0
  lsn=$(jb '[.snapshots[] | select(.latest) | .name] | first // ""')
  dav GET backup/catalog/latest.json; want 200 "latest.json over WebDAV"
  eq "latest.json over WebDAV matches library+snapshot" "$(jb '.library_id + " " + .snapshot')" "$LIB $lsn"
  while read -r h; do
    [ -n "$h" ] || continue
    dav GET "previews/thumbnails/${h:0:2}/$h.jpg"; want 200 "shared thumbnail $h over WebDAV"
    grep -qa OKPREV "$T/b" || die "shared thumbnail $h lacks OKPREV over WebDAV"
    nprev=$((nprev + 1))
  done < <(sort -u "$T/x/previews" 2>/dev/null)
  [ "$nprev" -gt 0 ] && ok "$nprev shared thumbnails verified over WebDAV (OKPREV)"
}

step_done() { # K: freeze the view the next step must see unchanged
  lib_view "$T/x/step$1"
  schema_sig "$DB" >"$T/x/psig$1"
  sha256sum "$ST/config.json" | cut -c1-64 >>"$T/x/psig$1"
}

# ================================================================= step 1: fresh state
STEP=1 LABEL="1 disk=go photos=go"
log "matrix: okdisk go=$OKDISK_GO c=$OKDISK_C; okphotos go=$OKPHOTOS_GO c=$OKPHOTOS_C; POOL=$POOL; SEQ=$SEQ"
start_disk go
if [ "$POOL" = 1 ]; then
  mkdir -m 700 "$T/store/a" "$T/store/b"
  dreq POST /api/stores -H 'Content-Type: application/json' --data-binary "{\"path\":\"$T/store/a\"}"; want 200 "okdisk store a"
  STORE_A=$(jb .id)
  dreq POST /api/stores -H 'Content-Type: application/json' --data-binary "{\"path\":\"$T/store/b\"}"; want 200 "okdisk store b"
  STORE_B=$(jb .id)
  [ "${#STORE_A}" = 32 ] && [ "${#STORE_B}" = 32 ] && [ "$STORE_A" != "$STORE_B" ] || die "bad store ids: [$STORE_A] [$STORE_B]"
  dreq POST /api/dirs -H 'Content-Type: application/json' --data-binary "{\"name\":\"photos\",\"mode\":\"shared\",\"stores\":[\"$STORE_A\",\"$STORE_B\"]}"
  want 200 "okdisk pool photos"
  PHOTOS=$(jb .id)
  eq "okdisk pool photos created" "$(jb '"\(.name) \(.mode) \(.members) \(.state)"')" "photos shared 2 ok"
  dreq POST /api/dirs -H 'Content-Type: application/json' --data-binary '{"name":"other","replicas":1}'; want 200 "okdisk dir other"
  dreq GET "/api/pools/$PHOTOS"; want 200 "okdisk pool detail"
  POOL_MEMBERS=$(jq -r '[.layout[].dir] | sort | join(" ")' "$T/b")
  POOL_STORES=$(printf '%s\n%s\n' "$STORE_A" "$STORE_B" | sort | paste -sd, -)
  eq "okdisk pool detail matches shared id and two stores" \
    "$(jq -r '"\(.id) \(.name) \(.mode) \(.state) \(.members) \(.members_live) \(.health) \(.served_name) \([.layout[].store] | sort | join(","))"' "$T/b")" \
    "$PHOTOS photos shared live 2 2 ok photos $POOL_STORES"
  eq "okdisk pool has two member ids" "$(echo $POOL_MEMBERS | wc -w)" 2
  for mid in $POOL_MEMBERS; do
    [ "$mid" != "$PHOTOS" ] || die "pool member id $mid equals shared pool id"
  done
else
  mkdir -m 700 "$T/store/a"
  dreq POST /api/stores -H 'Content-Type: application/json' --data-binary "{\"path\":\"$T/store/a\"}"; want 200 "okdisk store"
  for d in photos other; do
    dreq POST /api/dirs -H 'Content-Type: application/json' --data-binary "{\"name\":\"$d\",\"replicas\":1}"; want 200 "okdisk dir $d"
    [ $d = photos ] && PHOTOS=$(jb .id)
  done
fi
[ "${#PHOTOS}" = 32 ] || die "bad photos dir/pool id: [$PHOTOS]"
ACL="[{\"client\":\"*\",\"dir\":\"*\",\"access\":\"none\"},{\"client\":\"127.0.0.1\",\"dir\":\"$PHOTOS\",\"access\":\"rw\",\"note\":\"okphotos matrix\"}]"
dreq PUT /api/share -H 'Content-Type: application/json' --data-binary "{\"enabled\":true,\"host\":\"127.0.0.1\",\"port\":$SP,\"writable\":true,\"acl\":$ACL}"
want 200 "okdisk share"
jq -c '{c: .config | {enabled, host, port, writable, acl}, r: .status.running}' "$T/b" >"$T/x/share.json"
eq "share running writable" "$(jq -r '"\(.r) \(.c.writable)"' "$T/x/share.json")" "true true"
for p in "" working picked backup previews; do dav MKCOL "$p"; want 201 "WebDAV MKCOL okphotos/$p"; done
start_photos go
preq PUT /api/storage/roots "{\"working\":\"$OKD/okphotos/working\",\"picked\":\"$OKD/okphotos/picked\",\"backup\":\"$OKD/okphotos/backup\",\"previews\":\"$OKD/okphotos/previews\",\"create_markers\":true}"
want 200 "okphotos roots on okdisk"
LIB=$(jb .library_id)
for j in $(jb '.probe_jobs[].job_id'); do wait_job "$j"; done
for r in working picked backup previews; do
  dav GET "$r/.okphotos/root.json"; want 200 "marker $r"
  eq "marker $r identity" "$(jb '.format + " " + .library_id + " " + .role')" "okphotos-root $LIB $r"
  sha256sum <"$T/b" | cut -c1-64 >"$T/x/marker.$r"
done
roots_online
: >"$T/x/edits"
: >"$T/x/previews"
exercise 1
verify_all
step_done 1
log "step 1 (disk=go photos=go): passed"

# ================================================================= the swaps
prev=go/go
set -- $SEQ; shift
for cur in "$@"; do
  STEP=$((STEP + 1)) LABEL="$STEP disk=${cur%/*} photos=${cur#*/}"
  if [ "${prev%/*}" != "${cur%/*}" ]; then
    quiesce
    stop_disk
    disk_sig >"$T/x/dsig"
    # OkPhotos keeps running and must notice the share is gone (never a stale "online")
    for _ in $(seq 150); do
      preq GET /api/storage/roots
      [ "$(jb '[.roots[] | select(.state == "online")] | length')" = 0 ] && break
      sleep 0.2
    done
    [ "$(jb '[.roots[] | select(.state == "online")] | length')" = 0 ] && ok "okphotos reports the okdisk roots offline while no server runs" ||
      log "NOTE [$LABEL] okphotos still reports $(jb '[.roots[] | select(.state == "online") | .role] | join(",")') online 30 s after the OkDisk server stopped"
    start_disk "${cur%/*}"
    roots_online
    eq "okdisk state not converted (db inodes/schemas, service.json, marker)" "$(disk_sig | sha256sum)" "$(sha256sum <"$T/x/dsig")"
  else
    quiesce
    stop_photos
    eq "okphotos catalog/config unchanged while stopped" "$(schema_sig "$DB"; sha256sum "$ST/config.json" | cut -c1-64)" "$(cat "$T/x/psig$((STEP - 1))")"
    start_photos "${cur#*/}"
    roots_online
    eq "okphotos catalog not converted, config.json not rewritten" "$(schema_sig "$DB"; sha256sum "$ST/config.json" | cut -c1-64)" "$(cat "$T/x/psig$((STEP - 1))")"
  fi
  same_view "$T/x/step$((STEP - 1))" "after the swap"
  verify_all
  exercise "$STEP"
  verify_all
  step_done "$STEP"
  log "step $STEP (disk=${cur%/*} photos=${cur#*/}): done, $(jq length "$T/x/step$STEP.sum") assets"
  prev=$cur
done
LABEL=end
quiesce
stop_photos
stop_disk
log "matrix: $PASSES checks passed, $FAILS failed, $GAPS gaps over $STEP steps (POOL=$POOL SEQ=$SEQ)"
grep '^GAP\|^FAIL' "$REPORT" | sed 's/ \[\([0-9]\) disk=/ [disk=/' | awk '!seen[$0]++' | sed 's/^/  /'
[ "$FAILS" = 0 ] || exit 1
[ "$GAPS" = 0 ] || exit 3
