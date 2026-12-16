#!/bin/bash
# native/compat/okdisk/backup_previews.sh - OPT-IN end-to-end compatibility test (not part of
# `make native-check`): okphotos-native backs up the catalog of a served Go library to an
# okdisk:// backup root and publishes shared previews to an okdisk:// previews root on a REAL
# OKDisk server (Go okdisk-dav), then the real Go okphotosd reads both on the same --state.
#
#   GO=/abs/go sh native/compat/okdisk/backup_previews.sh       (from the repository root)
#   BIN=/abs/okphotos-native OKPHOTOSD=/abs/okphotosd GO=/abs/go KEEP=1 sh native/compat/okdisk/backup_previews.sh
#
# Inputs (read only): OKDISK_REPO (default ../okdisk beside the main checkout), OKDISK_REV (main):
# only its TRACKED sources, through `git archive`, as native/compat/okdisk/run.sh builds them;
# BIN (default build/okphotos-native), OKPHOTOSD (default build/okphotosd, built with `make daemon`
# when missing; GOPROXY=off GOTOOLCHAIN=local). Everything else is created under a new
# build/okdisk-bkpv.XXXXXX (own HOME, TMPDIR, GOCACHE, GOPATH; KEEP=1 keeps it): the OKDisk
# archive and build, its pilot fixture (synthetic), the library (3 JPEGs made with Pillow), and a
# tiny Go checker compiled inside this module (it imports okphotos/internal/sharedpreview and
# internal/fsx). Servers bind 127.0.0.1 on ephemeral ports; proxies point at a dead port.
#
# Steps:
#   1. okdisk-dav (writable) with folders okphotos/backup and okphotos/previews on share "empty".
#   2. okphotosd makes the library (local working/picked/backup roots), imports 3 JPEGs (its CACHE
#      gets their thumbnails and previews), stops.
#   3. okphotos-native --okdisk okdisk://127.0.0.1:P/empty/okphotos: PUT /api/storage/roots moves
#      backup and previews to the okdisk folders (markers created over OKDisk), backs up (snapshot +
#      latest.json checked over plain DAV), builds the shared previews (APP15 markers checked over
#      DAV), a rerun skips them, warm restores a removed cache thumbnail; stops.
#   4. The Go checker (fsx.FetchBatch + sharedpreview.UnwrapJPEG) accepts every native-written
#      shared object and its stripped bytes equal the cache renditions.
#   5. okphotosd on the same --state: both okdisk roots online; GET /api/backup and
#      /api/backup/snapshots (and validate=1) list native's snapshot as ok and latest; its
#      previews build finds every native object current (nothing rewritten: bytes unchanged over
#      DAV); its warm (shared thumbnails only) restores a removed cache thumbnail byte for byte.
#   6. okphotos-native restores the catalog from the okdisk backup root, live (the snapshot fetched
#      from the real server, the same process serving the result); okphotosd reopens it.
set -u
umask 077

die() { echo "okdisk-bkpv: FAIL: $*" >&2; exit 1; }
say() { echo "okdisk-bkpv: $*"; }
PASSES=0 FAILS=0
pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "not ok - $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

[ -f native/compat/okdisk/driver.c ] || die "run from the repository root"
REPO=$(pwd -P)
for t in curl jq sqlite3 sha256sum python3 gzip git; do command -v "$t" >/dev/null || die "$t not found"; done
python3 -I -c 'import PIL' 2>/dev/null || die "python3 PIL (Pillow) not found"
GO=${GO:-$(command -v go 2>/dev/null || true)}
for p in "$HOME/.local/go/bin/go" /usr/local/go/bin/go; do [ -n "$GO" ] || { [ -x "$p" ] && GO=$p; } || true; done
[ -n "$GO" ] && [ -x "$GO" ] || die "Go not found (set GO=/abs/go)"
BIN=${BIN:-$REPO/build/okphotos-native}
case "$BIN" in /*) ;; *) BIN=$REPO/$BIN ;; esac
[ -x "$BIN" ] || die "$BIN is not executable (make native)"
OKDISK_REV=${OKDISK_REV:-main}
if [ -z "${OKDISK_REPO:-}" ]; then
  common=$(git rev-parse --path-format=absolute --git-common-dir)
  OKDISK_REPO=$(dirname "$(dirname "$common")")/okdisk
fi

mkdir -p build
T=$(mktemp -d "$REPO/build/okdisk-bkpv.XXXXXX") || die "scratch"
T=$(cd "$T" && pwd -P)
mkdir "$T/home" "$T/tmp" "$T/src" "$T/out" "$T/lib" "$T/img"
DAVPID= SERVER=
cleanup() {
  st=$?
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  if [ -n "$DAVPID" ]; then kill -TERM "$DAVPID" 2>/dev/null; wait "$DAVPID" 2>/dev/null; fi
  if [ "$st" = 0 ] && [ -z "${KEEP:-}" ]; then chmod -R u+w "$T" 2>/dev/null; rm -rf "$T"
  else echo "okdisk-bkpv: kept $T" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

GOD=${OKPHOTOSD:-$REPO/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || die "$GOD is not executable"
  say "building build/okphotosd (offline)"
  HOME="$T/home" GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly GOCACHE="$T/gocache" GOPATH="$T/gopath" \
    make daemon GO="$GO" >"$T/out/daemon.log" 2>&1 || die "make daemon: $(tail -5 "$T/out/daemon.log")"
fi

export HOME="$T/home" TMPDIR="$T/tmp" LC_ALL=C
export GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=mod GOENV=off GOWORK=off GOTELEMETRY=off \
  GOCACHE="$T/gocache" GOPATH="$T/gopath" GONOSUMDB= GOSUMDB=off
dead=http://127.0.0.1:9
export http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead all_proxy=$dead
unset no_proxy NO_PROXY OKPHOTOS_STATE OKPHOTOS_CACHE OKPHOTOS_TEMP XDG_CACHE_HOME XDG_DATA_HOME

# ---------------------------------------------------------------- OKDisk (tracked sources only)
git -C "$OKDISK_REPO" rev-parse --git-dir >/dev/null 2>&1 || die "no OKDisk repository at $OKDISK_REPO"
OKDISK_SHA=$(git -C "$OKDISK_REPO" rev-parse --verify --quiet "$OKDISK_REV^{commit}") || die "no OKDisk revision $OKDISK_REV"
git -C "$OKDISK_REPO" archive --format=tar "$OKDISK_SHA" -- pilot/fixture.sh linux/core.mk linux/core \
  linux/include linux/dav linux/pool linux/cmd/okdisk-dav linux/go.mod | tar -x -C "$T/src"
(cd "$T/src" && make -s -f linux/core.mk core BUILD="$T/out" >"$T/out/core.log" 2>&1) || die "okdiskctl build: $(tail -5 "$T/out/core.log")"
CLI=$T/out/okdiskctl
cks=$(cksum <"$T/out/libokdisk.a" | cut -d' ' -f1)
CGO_ENABLED=1 CGO_CPPFLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$T/src/linux/core -I$T/src/linux/include -DOKD_CORE_CKSUM=$cks" \
  CGO_LDFLAGS="$T/out/libokdisk.a -lsqlite3" "$GO" build -C "$T/src/linux" -o "$T/out/okdisk-dav" ./cmd/okdisk-dav \
  >"$T/out/go.log" 2>&1 || die "okdisk-dav build: $(tail -5 "$T/out/go.log")"
say "OKDisk $OKDISK_SHA: okdiskctl + okdisk-dav built"
ROOT=$T/fx
sh "$T/src/pilot/fixture.sh" "$ROOT" "$CLI" >/dev/null || die "fixture"
ctl() { "$CLI" --state "$ROOT/state" "$@"; }
SHARE=empty
SID=$(ctl status | tr '{' '\n' | sed -n "s/.*\"id\":\"\([0-9a-f]\{32\}\)\",\"name\":\"$SHARE\".*/\1/p" | head -1)
[ -n "$SID" ] || die "fixture share id"
for d in backup previews; do ctl folder-create "$SID" "okphotos/$d" >/dev/null || die "folder-create $d"; done
"$T/out/okdisk-dav" --state "$ROOT/state" --ctl "$CLI" --host 127.0.0.1 --port 0 --writable >"$T/dav.out" 2>"$T/dav.err" &
DAVPID=$!
PORT=
for _ in $(seq 200); do
  PORT=$(sed -n 's/^DAV listening on 127\.0\.0\.1:\([1-9][0-9]*\)$/\1/p' "$T/dav.err" | head -1)
  [ -n "$PORT" ] && break
  kill -0 "$DAVPID" 2>/dev/null || die "okdisk-dav exited: $(cat "$T/dav.err")"
  sleep 0.05
done
[ -n "$PORT" ] || die "okdisk-dav: no listening line"
OKE="okdisk://127.0.0.1:$PORT/$SHARE/okphotos"
OKB="$OKE/backup" OKV="$OKE/previews"
say "okdisk-dav on 127.0.0.1:$PORT"
dav_get() { # REL-below-okphotos OUT -> http code (plain DAV, not the client)
  curl -s --noproxy '*' --globoff -m 20 -o "$2" -w '%{http_code}' "http://127.0.0.1:$PORT/$SHARE/okphotos/$1"
}

# ---------------------------------------------------------------- daemons
W=$T/lib
ST="$W/state" CA="$W/cache" WK="$W/working" PK="$W/picked" BK="$W/backup" DB="$W/state/catalog/okphotos.db"
mkdir -m 700 "$WK" "$PK" "$BK" "$W/src"
python3 -I - "$W/src" <<'EOF'
import sys
from PIL import Image
for i in range(3):
    Image.new("RGB", (96 + 8 * i, 64), (40 * i, 120, 200 - 30 * i)).save(f"{sys.argv[1]}/img{i}.jpg", quality=90)
EOF
ENVV=(env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C http_proxy=$dead HTTP_PROXY=$dead ALL_PROXY=$dead)
URL=
start() { # KIND ARGS...
  local kind=$1
  shift
  "${ENVV[@]}" "$@" --port 0 >"$T/d.out" 2>"$T/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$T/d.out" "$T/d.err" 2>/dev/null | head -1)
    else URL=$(head -n1 "$T/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  die "start $kind: no URL: $(cat "$T/d.err")"
}
stop() {
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "$1: stop exit status" "$?" 0
  SERVER=
}
CODE=
req() { # METHOD PATH [BODY]
  local args=(-s --noproxy '*' -o "$T/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  CODE=$(curl "${args[@]}" "${URL}${2#/}") || CODE=000
}
jqb() { jq -r "$1" "$T/body" 2>/dev/null; }
wait_job() { # ID -> state; $T/job
  local st=
  for _ in $(seq 600); do
    curl -s --noproxy '*' "${URL}api/jobs/$1" | jq '.job // .' >"$T/job" 2>/dev/null
    st=$(jq -r '.state // empty' "$T/job")
    case "$st" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
jj() { jq -r "$1" "$T/job" 2>/dev/null; }
sql() { sqlite3 -bail "$DB" "$@"; }
NATIVE=("$BIN" --state "$ST" --cache "$CA" --okdisk "$OKE")
GOD_=("$GOD" --state "$ST" --cache "$CA")

# ---- 2. okphotosd makes the library ------------------------------------------------------------
start go "${GOD_[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$CODE" 200
LIB=$(jqb .library_id)
for j in $(jqb '.probe_jobs[].job_id'); do wait_job "$j" >/dev/null; done
req POST /api/import/scan "{\"source\":\"$W/src\",\"dest_folder\":\"Trip\"}"
eq "go: scan" "$CODE" 202
SCAN=$(jqb .scan_id)
eq "go: scan job" "$(wait_job "$(jqb .job_id)")" done
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
eq "go: import" "$CODE" 202
eq "go: import job" "$(wait_job "$(jqb .job_id)")" done
stop go
eq "go: 3 assets" "$(sql 'SELECT count(*) FROM assets')" 3
ASSETS=$(sql "SELECT id || ':' || lower(hex(sha256)) || ':' || edit_rev FROM assets ORDER BY id")
crel() { echo "$1/$(echo "$2" | cut -c1-2)/$(echo "$2" | cut -c3-4)/$2-$3.jpg"; }
srel() { echo "$1/$(echo "$2" | cut -c1-2)/$2.jpg"; }
NPREV=0
for a in $ASSETS; do
  sha=$(echo "$a" | cut -d: -f2) rev=$(echo "$a" | cut -d: -f3)
  [ -f "$CA/$(crel thumbs "$sha" "$rev")" ] && pass || fail "go import left no cache thumbnail for $sha"
  [ -f "$CA/$(crel previews "$sha" "$rev")" ] && NPREV=$((NPREV + 1))
done
say "library $LIB: 3 assets, $NPREV cached previews"

# ---- 3. okphotos-native: okdisk backup and previews roots -------------------------------------
start native "${NATIVE[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$OKB\",\"previews\":\"$OKV\",\"create_markers\":true}"
eq "native: okdisk roots" "$CODE/$(jqb '[.roots[].state] | join(",")')" "200/online,online,online,online"
for j in $(jqb '.probe_jobs[].job_id'); do eq "native: probe" "$(wait_job "$j")" done; done
eq "native: backup marker over DAV" "$(dav_get backup/.okphotos/root.json "$T/m.json")/$(jq -r '.library_id + " " + .role' "$T/m.json")" "200/$LIB backup"
req POST /api/backup/run '{}'
eq "native: backup" "$(wait_job "$(jqb .job_id)")" done
SN=$(jj .result.snapshot.name)
eq "native: latest.json over DAV" "$(dav_get backup/catalog/latest.json "$T/latest.json")" 200
eq "native: manifest" "$(jq -r '.format + " " + .library_id + " " + .snapshot' "$T/latest.json")" "okphotos-backup $LIB $SN"
eq "native: snapshot over DAV" "$(dav_get "backup/catalog/$SN" "$T/snap.gz")" 200
eq "native: manifest sha256/size" "$(jq -r '.sha256 + " " + (.size|tostring)' "$T/latest.json")" \
  "$(sha256sum "$T/snap.gz" | cut -c1-64) $(wc -c <"$T/snap.gz" | tr -d ' ')"
gzip -dc "$T/snap.gz" >"$T/snap.db" && eq "native: snapshot integrity" "$(sqlite3 "$T/snap.db" 'PRAGMA integrity_check')" ok
req GET /api/backup/snapshots
eq "native: snapshots over okdisk" "$CODE/$(jqb '.snapshots[0].name + " " + .snapshots[0].state + " " + (.snapshots[0].latest|tostring)')" "200/$SN ok true"
req POST /api/storage/previews/build '{}'
eq "native: previews build" "$(wait_job "$(jqb .job_id)")" done
eq "native: previews result" "$(jj '.result | [.total, .ensured, .failed, .published, .current] | map(tostring) | join(" ")')" \
  "3 $NPREV 0 $((3 + NPREV)) 0"
mkdir -p "$T/shared"
for a in $ASSETS; do
  sha=$(echo "$a" | cut -d: -f2)
  eq "native: shared thumb over DAV" "$(dav_get "previews/$(srel thumbnails "$sha")" "$T/shared/t-$sha.jpg")" 200
  [ -f "$CA/$(crel previews "$sha" "$(echo "$a" | cut -d: -f3)")" ] &&
    eq "native: shared preview over DAV" "$(dav_get "previews/$(srel previews "$sha")" "$T/shared/p-$sha.jpg")" 200
done
req POST /api/storage/previews/build '{}'
eq "native: rerun" "$(wait_job "$(jqb .job_id)")/$(jj .result.published)/$(jj .result.current)" "done/0/$((3 + NPREV))"
A1=$(echo "$ASSETS" | head -1) ID1=$(echo "$A1" | cut -d: -f1) SHA1=$(echo "$A1" | cut -d: -f2) REV1=$(echo "$A1" | cut -d: -f3)
cp "$CA/$(crel thumbs "$SHA1" "$REV1")" "$T/thumb1.orig"
rm "$CA/$(crel thumbs "$SHA1" "$REV1")"
req POST /api/storage/previews/warm "{\"ids\":[$ID1]}"
eq "native: warm" "$CODE" 200
cmp -s "$CA/$(crel thumbs "$SHA1" "$REV1")" "$T/thumb1.orig" && pass || fail "native warm did not restore the clean thumbnail"
stop native

# ---- 4. the Go reader accepts the native-written shared objects --------------------------------
GC=$REPO/build/$(basename "$T")-gocheck
mkdir -p "$GC"
cat >"$GC/main.go" <<'EOF'
// Command gocheck (native/compat/okdisk/backup_previews.sh): reads shared previews with okphotosd's
// own code (fsx.FetchBatch over the previews root, sharedpreview.UnwrapJPEG) and compares the
// stripped bytes with the local cache renditions. Usage: gocheck ROOT LIBRARY CACHE SHA:REV...
package main

import (
	"bytes"
	"context"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/fsx"
	"okphotos/internal/sharedpreview"
)

func main() {
	rp, err := fsx.ParseRootPath(os.Args[1])
	if err != nil {
		fmt.Println("FAIL root:", err)
		os.Exit(1)
	}
	d, err := fsx.Open(fsx.Config{Path: rp, LibraryID: os.Args[2], Role: fsx.RolePreviews})
	if err == nil {
		err = d.Online()
	}
	if err != nil {
		fmt.Println("FAIL open:", err)
		os.Exit(1)
	}
	fails := 0
	for _, arg := range os.Args[4:] {
		parts := strings.Split(arg, ":")
		sha := parts[0]
		rev, _ := strconv.ParseInt(parts[1], 10, 64)
		var want [32]byte
		hex.Decode(want[:], []byte(sha))
		for _, kind := range []cache.Kind{cache.Thumbs, cache.Previews} {
			local := filepath.Join(os.Args[3], kind.String(), sha[:2], sha[2:4], fmt.Sprintf("%s-%d.jpg", sha, rev))
			lb, lerr := os.ReadFile(local)
			if lerr != nil {
				fmt.Println("skip", kind, sha[:8], "(no cache rendition)")
				continue
			}
			rel, _ := sharedpreview.RelPath(kind, sha)
			var got []byte
			var gerr error
			err := fsx.FetchBatch(context.Background(), d, []string{rel}, func(_ int, data []byte, e error) {
				got, gerr = append([]byte(nil), data...), e
			})
			if err == nil {
				err = gerr
			}
			var clean []byte
			if err == nil {
				clean, err = sharedpreview.UnwrapJPEG(got, kind, want, rev)
			}
			meta, _, ierr := sharedpreview.InspectJPEG(got)
			switch {
			case err != nil:
				fmt.Println("FAIL", kind, sha[:8], err)
				fails++
			case ierr != nil || meta.FormatVersion != sharedpreview.FormatVersion:
				fmt.Println("FAIL", kind, sha[:8], "inspect", ierr)
				fails++
			case !bytes.Equal(clean, lb):
				fmt.Println("FAIL", kind, sha[:8], "stripped bytes differ from the cache rendition")
				fails++
			default:
				fmt.Println("ok", kind, sha[:8])
			}
		}
	}
	os.Exit(fails)
}
EOF
(cd "$REPO" && "$GO" build -o "$T/out/gocheck" "./build/$(basename "$GC")") >"$T/out/gocheck.log" 2>&1 ||
  { rm -rf "$GC"; die "gocheck build: $(tail -5 "$T/out/gocheck.log")"; }
rm -rf "$GC"
ARGS=$(for a in $ASSETS; do echo "$a" | cut -d: -f2,3; done)
# shellcheck disable=SC2086
"$T/out/gocheck" "$OKV" "$LIB" "$CA" $ARGS >"$T/out/gocheck.out" 2>&1
eq "go reader accepts native shared previews" "$?" 0
eq "go reader objects" "$(grep -c '^ok ' "$T/out/gocheck.out")" "$((3 + NPREV))"
grep '^FAIL' "$T/out/gocheck.out" >&2

# ---- 5. okphotosd on the same --state ----------------------------------------------------------
# (removed before the start: okphotosd's cache index is read when it opens)
rm "$CA/$(crel thumbs "$SHA1" "$REV1")"
start go "${GOD_[@]}"
req GET /api/storage/roots
eq "go: okdisk roots online" "$(jqb '[.roots[] | .role + ":" + .state] | join(",")')" "working:online,picked:online,backup:online,previews:online"
req GET /api/backup
eq "go: last backup is native's" "$CODE/$(jqb '.last.name + " " + .last.state')" "200/$SN ok"
req GET /api/backup/snapshots
eq "go: lists native's snapshot" "$CODE/$(jqb '[.snapshots[] | select(.name == "'"$SN"'") | .state + " " + (.latest|tostring) + " " + .sha256] | first')" \
  "200/ok true $(sha256sum "$T/snap.gz" | cut -c1-64)"
req GET "/api/backup/snapshots?validate=1"
eq "go: native snapshot valid" "$CODE/$(jqb '[.snapshots[] | select(.name == "'"$SN"'") | (.valid|tostring)] | first')" "200/true"
req POST /api/storage/previews/build '{}'
eq "go: previews build over native objects" "$(wait_job "$(jqb .job_id)")/$(jj '.result.failed')" "done/0"
for f in "$T/shared"/*.jpg; do
  b=$(basename "$f") sha=$(basename "$f" .jpg | cut -c3-)
  case $b in t-*) r=$(srel thumbnails "$sha") ;; *) r=$(srel previews "$sha") ;; esac
  dav_get "previews/$r" "$T/again.jpg" >/dev/null
  cmp -s "$f" "$T/again.jpg" && pass || fail "okphotosd rewrote a current native object: $r"
done
req POST /api/storage/previews/warm "{\"ids\":[$ID1]}"
eq "go: warm" "$CODE" 200
cmp -s "$CA/$(crel thumbs "$SHA1" "$REV1")" "$T/thumb1.orig" && pass || fail "okphotosd warm did not restore the thumbnail from the native-written shared object"
# an edit okphotosd makes after the snapshot: the restore below takes it back
req POST /api/assets/marks "{\"ids\":[$ID1],\"rating\":5}"
eq "go: an edit after the snapshot" "$CODE" 200
stop go
eq "before the restore: the edit is in the catalog" "$(sql "SELECT rating FROM assets WHERE id = $ID1")" 5

# ---- 6. okphotos-native restores from the okdisk backup root, live -----------------------------
# The snapshot is fetched from the real OKDisk server (verified against its hash and the
# manifest's), installed by the running process (no restart), and okphotosd reopens the result.
start native "${NATIVE[@]}"
PIDN=$SERVER
for _ in $(seq 200); do
  req POST /api/backup/restore '{"replace":true}'
  [ "$CODE/$(jqb .error)" = 409/job_running ] || break
  sleep 0.1
done
eq "native: restore from okdisk accepted" "$CODE" 202
eq "native: restore from okdisk" "$(wait_job "$(jqb .job_id)")/$(jj '.error // "none"')" done/none
eq "native: restore result" "$(jj '.result | [.snapshot.name, .snapshot.sha256, .library_id, (.snapshot.latest|tostring)] | join(" ")')" \
  "$SN $(sha256sum "$T/snap.gz" | cut -c1-64) $LIB true"
kill -0 "$PIDN" 2>/dev/null && pass || fail "native: the daemon did not stay through the restore"
req GET /api/status
eq "native: the same process serves the restored catalog" "$CODE/$(jqb '.library.library_id + " " + (.library.assets|tostring)')" "200/$LIB 3"
eq "native: the snapshot's catalog (the later edit is gone)" "$(sql "SELECT rating FROM assets WHERE id = $ID1")" 0
req GET /api/backup
eq "native: last_restore" "$(jqb '[.last_restore.state, .last_restore.snapshot, (.restore_pending|tostring)] | join(" ")')" "installed $SN null"
eq "native: previous catalog kept, journal and staging gone" \
  "$(ls "$ST/catalog" | grep -c '^okphotos.db.replaced-')/$(ls -A "$ST/snapshots" 2>/dev/null | grep -c restore)" 1/0
eq "native: the snapshot on the server is untouched" "$(dav_get "backup/catalog/$SN" "$T/snap.after")/$(sha256sum <"$T/snap.after" | cut -c1-64)" \
  "200/$(sha256sum <"$T/snap.gz" | cut -c1-64)"
for _ in $(seq 200); do
  req GET "/api/jobs?state=queued,running"
  [ "$(jqb '.jobs | length')" = 0 ] && break
  sleep 0.1
done
req POST /api/assets/marks "{\"ids\":[$ID1],\"rating\":2}"
eq "native: an edit by the same process after the restore" "$CODE/$(sql "SELECT rating FROM assets WHERE id = $ID1")" 200/2
stop native
start go "${GOD_[@]}"
req GET /api/status
eq "go: reopens the restored library" "$CODE/$(jqb '.library.library_id + " " + (.library.assets|tostring)')" "200/$LIB 3"
req GET "/api/assets?limit=10"
eq "go: sees the edit made after the restore" "$(jqb '.items[] | select(.id == '"$ID1"') | .rating')" 2
req GET /api/backup
eq "go: the last backup is the restored snapshot" "$(jqb '.last.name')" "$SN"
stop go

say "okdisk=$OKDISK_SHA: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
