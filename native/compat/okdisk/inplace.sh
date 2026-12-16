#!/bin/bash
# native/compat/okdisk/inplace.sh - OPT-IN compatibility test (not in `make native-check`): add in
# place on okdisk:// working and picked roots of a REAL OKDisk server, by the REAL Go okphotosd and
# by okphotos-native on two copies of one library, compared row by row.
#
#   BIN=$PWD/build/okphotos-native [OKPHOTOSD=$PWD/build/okphotosd] [GO=/abs/go] \
#     sh native/compat/okdisk/inplace.sh          (from the repository root; KEEP=1 keeps the tree)
#
# Inputs (read only): as native/compat/okdisk/tiers.sh (OKDISK_REPO, OKDISK_REV default main, only
# tracked sources through `git archive`, GOPROXY=off GOTOOLCHAIN=local); everything else is a new
# build/okdisk-inplace.XXXXXX (mode 700); both servers listen on 127.0.0.1 only.
#
# Steps:
#   1. okdisk-dav (pilot/fixture.sh state, share "empty"); okphotosd makes a library with okdisk://
#      working and picked roots (its own markers) and a local backup root; stop. The tree is
#      copied: A for okphotosd, B for native (same library id, same roots).
#   2. Files are put on the roots over plain DAV (synthetic JPEGs, a DNG+JPEG pair, a sidecar with
#      marks/keywords/edit, a newer-version sidecar, the bytes of another photo, an empty file, a
#      file at the top of the root, a case-folded name clash across the roots, a dot name).
#   3. okphotosd adds in place on A (tier null), native on B: the job results (counts, damaged,
#      failed codes) and the catalogs (every asset column but ids and times, keywords, edit
#      history, stacks, folders) match; nothing on the server changed (every file and its sha256
#      over DAV before and after both runs); a second native run finds everything known.
#   4. okphotosd reopens B: the same storage plan as on A, a deep verify that finds nothing,
#      integrity_check and foreign_key_check.
# Needs curl, jq, sqlite3, sha256sum, python3 with PIL, Go and a C toolchain.
set -u
umask 077

die() { echo "inplace.sh: FAIL: $*" >&2; exit 1; }
say() { echo "inplace.sh: $*"; }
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
T=$(mktemp -d "$REPO/build/okdisk-inplace.XXXXXX") || exit 1
T=$(cd "$T" && pwd -P)
chmod 700 "$T"
mkdir "$T/home" "$T/tmp" "$T/src" "$T/out" "$T/pics" "$T/a" "$T/b"
DAVPID= SERVER=
cleanup() {
  st=$?
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2> /dev/null
  if [ -n "$DAVPID" ]; then kill -TERM "$DAVPID" 2> /dev/null; wait "$DAVPID" 2> /dev/null; fi
  if [ "$st" = 0 ] && [ "${KEEP:-0}" != 1 ]; then chmod -R u+w "$T" 2> /dev/null; rm -rf "$T"
  else echo "inplace.sh: kept $T" >&2; fi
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
sql() { sqlite3 -bail "$1" "$2"; }
DBA="$T/a/state/catalog/okphotos.db" DBB="$T/b/state/catalog/okphotos.db"

# ---- 1. okphotosd makes the library; two copies ---------------------------------------------------
mkdir -m 700 "$T/a/backup"
start go "$GOD" --state "$T/a/state" --cache "$T/a/cache"
req PUT /api/storage/roots "{\"working\":\"$OKD/working\",\"picked\":\"$OKD/picked\",\"backup\":\"$T/a/backup\",\"create_markers\":true}"
eq "go: roots" "$CODE" 200
for j in $(jqb '.probe_jobs[].job_id'); do eq "go: probe $j" "$(waitjob "$j")" done; done
stop go
cp -a "$T/a/." "$T/b/"
# B's config names its own backup root (the same library id; the marker was copied with it)
python3 -I -c '
import json, sys
p, old, new = sys.argv[1:]
c = json.load(open(p))
assert c["roots"]["backup"] == old
c["roots"]["backup"] = new
json.dump(c, open(p, "w"), indent=2)
' "$T/b/state/config.json" "$T/a/backup" "$T/b/backup" || die "B config"
sqlite3 "$DBB" "UPDATE settings SET value = '$T/b/backup' WHERE key = 'root.backup'; PRAGMA wal_checkpoint(TRUNCATE);" > /dev/null

# ---- 2. files on the roots over plain DAV -------------------------------------------------------------
dav() { # METHOD TIER REL [FILE] -> http code
  local a=(-s --noproxy '*' --globoff -m 20 -o /dev/null -w '%{http_code}' -X "$1")
  [ -n "${4-}" ] && a+=(--data-binary @"$4" -H 'Expect:')
  curl "${a[@]}" "http://127.0.0.1:$PORT/empty/okphotos/$2/$(pct "$3")"
}
put() { # TIER REL FILE
  local d=${2%/*} acc= c
  if [ "$d" != "$2" ]; then
    for seg in ${d//\// }; do
      acc=${acc:+$acc/}$seg
      c=$(dav MKCOL "$1" "$acc"); case $c in 201 | 405) ;; *) die "MKCOL $1/$acc: $c" ;; esac
    done
  fi
  c=$(dav PUT "$1" "$2" "$3"); case $c in 201 | 204) ;; *) die "PUT $1/$2: $c" ;; esac
}
P=$T/pics
python3 -I -c '
import sys
from PIL import Image
for n, (w, h, c) in {"p": (96, 64, (200, 40, 40)), "q": (80, 60, (40, 200, 40)), "o": (70, 50, (40, 40, 200)),
                     "m": (66, 44, (200, 200, 40)), "n": (64, 48, (90, 20, 160)), "c": (50, 50, (10, 10, 10))}.items():
    Image.new("RGB", (w, h), c).save(f"{sys.argv[1]}/{n}.jpg", quality=90)
' "$P" || die "jpegs"
cc -std=c11 -O1 -Icore/tests -o "$T/out/mkdng" native/tests/mkdng.c || die "mkdng"
"$T/out/mkdng" 256 192 3 "$P/r3.dng" || die "dng"
: > "$P/empty"
XH=$(sha256sum < "$P/p.jpg" | cut -c1-64)
printf '%s\n' "{\"format\":\"okphotos-sidecar\",\"version\":1,\"sha256\":\"$XH\",\"size\":1,\"name\":\"x.jpg\",\"meta_rev\":4,
 \"marks\":{\"rating\":3,\"flag\":\"none\",\"label\":\"red\"},\"keywords\":[\"k1\",\" Kyoto \"],\"edit_rev\":2,
 \"edit\":{\"exposure\": 0.5, \"wb\":{\"temp\":5000}},\"captured_at\":null,\"captured_offset\":null,
 \"imported_at\":\"2026-01-02T03:04:05+01:00\",\"written_at\":\"2026-01-02T03:04:05Z\",\"future_field\":1}" > "$P/x.okp"
printf '{"format":"okphotos-sidecar","version":2}' > "$P/bad.okp"
put working Trip/IP/x.jpg "$P/p.jpg"
put working Trip/IP/x.jpg.okp "$P/x.okp"
put working Trip/IP/._x.jpg "$P/c.jpg"
put working Trip/IP/dup.jpg "$P/q.jpg"
put working Trip/IP/empty.jpg "$P/empty"
put working Trip/IP/s.dng "$P/r3.dng"
put working Trip/IP/s.jpg "$P/n.jpg"
put working top.jpg "$P/c.jpg"
put working P/q.jpg "$P/m.jpg"
put picked P/y.jpg "$P/q.jpg"
put picked P/Q.jpg "$P/o.jpg"
put picked P/bad.jpg "$P/m.jpg"
put picked P/bad.jpg.okp "$P/bad.okp"
manifest() { # every file below both roots with its size and sha256 (plain DAV: PROPFIND Depth 1 + GET)
  python3 -I -c '
import hashlib, http.client, re, sys, urllib.parse
port = int(sys.argv[1])
def req(m, path, depth=None):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    c.request(m, path, headers={"Depth": depth} if depth else {})
    r = c.getresponse(); b = r.read(); c.close()
    return r.status, b
out = []
def walk(d):
    st, b = req("PROPFIND", d, "1")
    assert st == 207, (d, st)
    for h in re.findall(r"<(?:[A-Za-z]+:)?href>([^<]*)</", b.decode()):
        h = urllib.parse.urlsplit(h).path
        if h.rstrip("/") == d.rstrip("/"): continue
        if h.endswith("/"): walk(h)
        else:
            st, data = req("GET", h)
            out.append("%s %d %d %s" % (urllib.parse.unquote(h), st, len(data), hashlib.sha256(data).hexdigest()))
for t in ("working", "picked"): walk("/empty/okphotos/%s/" % t)
print("\n".join(sorted(out)))
' "$PORT"
}
manifest > "$T/before"
eq "DAV listing sees the files (and both markers)" "$(grep -c " 200 " "$T/before")" 15

# ---- 3. add in place: okphotosd on A, native on B ------------------------------------------------------
result() { # canonical job result: counts, damaged and failed (codes) sorted
  jq -c '.job.result | {added, known, damaged: ([.damaged[] | [.root, .rel, .damaged]] | sort), failed: ([.failed[] | [.root, .rel, .error]] | sort)}' "$T/body"
}
start go "$GOD" --state "$T/a/state" --cache "$T/a/cache"
req POST /api/import/in-place '{"folder":"","tier":null}'
eq "go: in-place" "$CODE" 202
eq "go: in-place job" "$(waitjob "$(jqb .job_id)")" done
result > "$T/res.go"
stop go
start native "$BIN" --state "$T/b/state" --cache "$T/b/cache" --okdisk "$OKD"
req POST /api/import/in-place '{"folder":"","tier":null}'
eq "native: in-place" "$CODE" 202
eq "native: in-place job" "$(waitjob "$(jqb .job_id)")" done
result > "$T/res.c"
eq "same job result as okphotosd" "$(cat "$T/res.c")" "$(cat "$T/res.go")"
say "result: $(cat "$T/res.c")"
rows() { # DB -> every asset (by place) without ids and times
  sqlite3 -bail "$1" "SELECT a.tier, a.stored_path, f.path, a.name, a.name_fold, lower(hex(a.sha256)), lower(hex(a.file_sha256)), a.size, a.kind,
      a.width, a.height, a.orientation, a.make, a.model, a.lens, a.iso, a.shutter, a.aperture, a.focal, a.embedded_width,
      a.embedded_height, a.captured_at, a.captured_offset, a.rating, a.flag, a.label,
      a.meta_rev, a.sidecar_rev_stored, a.edit_rev, a.edit_json, a.local_state, a.want_tier, a.want_path, a.source_path, a.import_id,
      a.damaged, a.develop_reason, a.copy_of, a.copy_name, a.live_ops, a.trashed_at, a.stack_top, (SELECT s.stored_path FROM assets s WHERE s.id = a.stack_id),
      a.stored_verified_at IS NOT NULL, a.imported_at = '2026-01-02T02:04:05Z',
      (SELECT group_concat(name, ',') FROM (SELECT k.name FROM keywords k JOIN asset_keywords ak ON ak.keyword_id = k.id WHERE ak.asset_id = a.id ORDER BY k.name)),
      (SELECT group_concat(e.rev || ':' || e.label || ':' || e.params, ';') FROM edit_history e WHERE e.asset_id = a.id)
    FROM assets a JOIN folders f ON f.id = a.folder_id ORDER BY a.tier, a.stored_path" 2>&1
}
rows "$DBA" > "$T/rows.go"
rows "$DBB" > "$T/rows.c"
if diff "$T/rows.go" "$T/rows.c" > "$T/rows.diff"; then pass; else fail "catalog rows differ: $(cat "$T/rows.diff")"; fi
eq "rows: one per added file" "$(grep -c . "$T/rows.c")" "$(jq .added "$T/res.go")"
eq "folders" "$(sql "$DBB" "SELECT group_concat(path, ' ') FROM (SELECT path FROM folders ORDER BY path)")" \
  "$(sql "$DBA" "SELECT group_concat(path, ' ') FROM (SELECT path FROM folders ORDER BY path)")"
req POST /api/import/in-place '{"folder":"","tier":null}'
eq "native: rerun" "$(waitjob "$(jqb .job_id)")" done
eq "native: rerun finds all known" "$(jq -c '.job.result | [.added, .known]' "$T/body")" "$(jq -c '[0, .added + .known]' "$T/res.go")"
stop native
manifest > "$T/after"
if diff "$T/before" "$T/after" > "$T/m.diff"; then pass; else fail "the okdisk roots changed: $(cat "$T/m.diff")"; fi

# ---- 4. okphotosd reopens B ---------------------------------------------------------------------------
plan() { req GET /api/storage/plan; jq -c '[.items[]? | [.kind, .tier // .dst_root // null]] | sort' "$T/body"; }
findings() { sql "$1" "SELECT phase || ' ' || finding || ' ' || ifnull(repair, '') || ' ' || ifnull(src_root, '') || ' ' || ifnull(src, '') || ' ' || ifnull(size, '') || ' ' || ifnull(detail, '') FROM verify_findings WHERE run_id > $2 ORDER BY 1"; }
deep() { # DB -> the findings of a new deep verify
  local last
  last=$(sql "$1" "SELECT ifnull(max(id), 0) FROM verify_runs")
  req POST /api/storage/verify '{"depth":"deep"}'
  eq "deep verify job" "$(waitjob "$(jqb .job_id)")" done
  findings "$1" "$last"
}
start go "$GOD" --state "$T/a/state" --cache "$T/a/cache"
plan > "$T/plan.go"
deep "$DBA" > "$T/find.go"
stop go
start go "$GOD" --state "$T/b/state" --cache "$T/b/cache"
plan > "$T/plan.c"
eq "go on B: the same storage plan as on A" "$(cat "$T/plan.c")" "$(cat "$T/plan.go")"
say "plan: $(cat "$T/plan.c")"
deep "$DBB" > "$T/find.c"
eq "go on B: deep verify finds what it finds on A (unknown: the duplicate bytes, empty and top-level files)" "$(cat "$T/find.c")" "$(cat "$T/find.go")"
say "findings: $(tr '\n' ';' < "$T/find.c")"
stop go
eq "integrity_check" "$(sql "$DBB" 'PRAGMA integrity_check')" ok
eq "foreign_key_check" "$(sql "$DBB" 'PRAGMA foreign_key_check' | wc -l)" 0
dav_stop

say "okdisk $OKDISK_SHA, okphotosd $GOD: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1
exit 0
