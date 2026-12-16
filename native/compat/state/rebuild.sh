#!/bin/bash
# native/compat/state/rebuild.sh - OPT-IN compatibility harness: the catalog rebuild of a Go
# library by the native daemon (okphotos-native --state; native/RECONCILE.md "Go library",
# native/st_rebuild_go.c), checked against the real Go daemon. Not part of `make native-check`
# (which never runs Go); from the repository root:
#
#   BIN=$PWD/build/okphotos-native [HOOKS_BIN=$PWD/build/native/okphotos-native-hooks] \
#     [OKPHOTOSD=$PWD/build/okphotosd] [CTL=$PWD/build/okphotoctl] sh native/compat/state/rebuild.sh
#
# okphotosd makes a library of real JPEGs and DNGs (a RAW+JPEG stack, marks, keywords, an edit,
# a promotion to the picked root; the plan applied, so the sidecars are on the roots). Then:
#   1. oracle: on a copy of STATE without its catalog, `okphotosd rebuild-catalog` rebuilds it;
#   2. the catalog is deleted; the native daemon starts without a library, builds a candidate
#      (POST /api/storage/rebuild), shows it (job result, GET /api/storage/rebuild) and installs
#      it while running; report and rows equal okphotosd's own rebuild; no root file changed;
#   3. okphotosd reopens the library with no conversion; its quick verify finds nothing missing;
#   4. replacing the existing catalog: refused without "replace": true; installed LIVE (the job
#      ends done with okphotosd's result, same pid, same endpoint, no restart), the previous
#      catalog kept whole, reads and writes served from the new one at once; okphotosd reopens
#      it again with no conversion;
#   5. a tampered candidate, a partial scan (never over a catalog; without one only with
#      "accept_partial": true), a root without its marker;
#   6. with HOOKS_BIN: a kill at each step of the install - in the running daemon and again
#      while the next start completes it - is completed or repeated safely; an install journal a
#      kill left is refused when okphotosd changed the catalog in between (nothing lost).
# Fresh private tree under build/compat-state/ (KEEP=1 keeps it), 127.0.0.1 port 0, empty
# environment. Needs curl, jq, sqlite3, python3+PIL, cc.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
[ -d internal/catalog/migrations ] || { echo "rebuild.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 cc; do
  command -v "$t" >/dev/null || { echo "rebuild.sh: $t not found" >&2; exit 1; }
done
python3 -I -c 'import PIL' 2>/dev/null || { echo "rebuild.sh: python3 PIL (Pillow) not found" >&2; exit 1; }
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
CTL=${CTL:-$PWD/build/okphotoctl}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "rebuild.sh: $GOD is not executable" >&2; exit 1; }
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly make daemon >/dev/null || exit 1
fi
[ -x "$CTL" ] || { echo "rebuild.sh: $CTL is not executable (make build/okphotoctl)" >&2; exit 1; }
HOOKS=${HOOKS_BIN:-}
mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/rebuild.XXXXXX") || exit 1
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
RB="$ST/catalog/rebuild"
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK"
mkdir -p "$W/src/Trip" "$W/src/Trip/Day 2"
cc -std=c11 -O1 -Icore/tests -o "$W/mkdng" native/tests/mkdng.c || exit 1
dng() { # W H SEED OUT: a RAW with an embedded preview
  "$W/mkdng" "$1" "$2" "$3" "$W/raw.dng" &&
    "$CTL" export "$W/raw.dng" --out "$W/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$W/mkdng" "$1" "$2" "$3" "$4" "$W/prev.jpg" || { echo "dng $4 failed" >&2; exit 1; }
}
python3 -I - "$W/src/Trip" <<'EOF'
import sys
from PIL import Image
d = sys.argv[1]
for i, n in enumerate(["a.jpg", "b.jpg", "c.jpg", "pair.jpg", "Day 2/d.jpg"]):
    Image.new("RGB", (96 + 16 * i, 64), (30 * i, 140, 220 - 40 * i)).save(f"{d}/{n}", quality=90)
EOF
dng 320 240 21 "$W/src/Trip/pair.dng"
dng 300 200 22 "$W/src/Trip/solo.dng"
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)
NATIVE=("$BIN" --state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")
URL=
start() { # KIND [VAR=VALUE...] CMD...
  local kind=$1
  shift
  local extra=()
  while [ "${1#*=}" != "$1" ]; do extra+=("$1"); shift; done
  "${ENVV[@]}" "${extra[@]}" "$@" --port 0 >"$W/d.out" 2>"$W/d.err" </dev/null &
  SERVER=$!
  for _ in $(seq 300); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$W/d.out" 2>/dev/null)
    else URL=$(head -n1 "$W/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $kind: no URL: $(tail -n 5 "$W/d.err")"
  exit 1
}
stop() { kill -TERM "$SERVER" 2>/dev/null; wait "$SERVER"; eq "$1: stop exit status" "$?" 0; SERVER=; }
req() {
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
j() { jq -r "$@" "$W/body"; }
waitjob() { # ID [STATE]: $W/job
  local s=
  for _ in $(seq 900); do
    req GET "/api/jobs/$1"
    cp "$W/body" "$W/job"
    s=$(jq -r .job.state "$W/body")
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  eq "job $1 ($(jq -r '.job.kind' "$W/job"))" "$s" "${2:-done}"
  [ "$s" = "${2:-done}" ] || echo "  $(jq -c '.job | {error, message}' "$W/job")" >&2
}
sql() { sqlite3 -bail -cmd '.timeout 5000' "$DB" "$@"; }
ops_idle() {
  for _ in $(seq 300); do
    [ "$(sql "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')")" = 0 ] && return 0
    sleep 0.1
  done
  fail "ops still live"
}
tree() { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum); }
# What a rebuilt catalog holds, in an order and form that does not depend on ids or the clock.
dump() { # DB
  sqlite3 -bail -cmd '.timeout 5000' "$1" "
    SELECT 'asset', hex(a.sha256), ifnull(hex(a.file_sha256), ''), a.size, a.kind, f.path, a.name, a.name_fold, a.captured_at,
           ifnull(a.captured_offset, ''), a.make, a.model, a.lens, a.iso, a.shutter, a.aperture, a.focal, a.width, a.height,
           a.orientation, ifnull(a.embedded_width, ''), ifnull(a.embedded_height, ''), ifnull(a.develop_reason, ''), a.rating,
           a.flag, a.label, a.damaged, a.source_path, ifnull(a.import_id, ''), a.edit_rev, ifnull(a.edit_json, ''), a.meta_rev,
           a.tier, a.stored_path, a.sidecar_rev_stored, a.want_tier, a.want_path, a.trashed_at IS NULL,
           ifnull((SELECT s.name FROM assets s WHERE s.id = a.stack_id), ''), ifnull(a.stack_top, ''), a.imported_at
      FROM assets a JOIN folders f ON f.id = a.folder_id ORDER BY a.tier, a.stored_path;
    SELECT 'folder', path, path_fold, name, ifnull((SELECT p.path FROM folders p WHERE p.id = folders.parent_id), '') FROM folders ORDER BY path;
    SELECT 'keyword', a.name, k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id JOIN assets a ON a.id = ak.asset_id ORDER BY 2, 3;
    SELECT 'history', a.name, h.rev, h.label, h.params FROM edit_history h JOIN assets a ON a.id = h.asset_id ORDER BY 2, 3;
    SELECT 'setting', key, value FROM settings ORDER BY key;
    SELECT 'migration', version, sha256 FROM schema_migrations ORDER BY version;
    SELECT 'counts', (SELECT count(*) FROM ops), (SELECT count(*) FROM imports), (SELECT count(*) FROM collections), (SELECT count(*) FROM backups);
    PRAGMA user_version; PRAGMA journal_mode;"
}
# A rebuild report without what differs by design: ids and the candidate's own name.
report() { jq -S 'del(.rebuild_id, .candidate, .installed, .replaced, .unread) | (.. | objects) |= del(.asset_id)' "$1"; }

# ---- okphotosd makes the library ---------------------------------------------------------------------
start go "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$ST_" 200
LIB=$(j .library_id)
for jid in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$jid"; done
req PUT /api/settings '{"apply":{"policy":"manual"},"backup":{"schedule":{"mode":"off"}}}'
eq "go: settings" "$ST_" 200
req POST /api/import/scan "{\"source\":\"$W/src\",\"dest_folder\":\"\"}"
SCAN=$(j .scan_id)
waitjob "$(j .job_id)"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
waitjob "$(j .job_id)"
for _ in $(seq 300); do
  [ "$(sql "SELECT count(*) FROM assets WHERE stored_path IS NOT NULL AND stored_path <> ''")" = 7 ] && break
  sleep 0.1
done
ops_idle
id_of() { sql "SELECT id FROM assets WHERE name = '$1'"; }
A=$(id_of a.jpg) B=$(id_of b.jpg) C=$(id_of c.jpg) SOLO=$(id_of solo.dng)
req POST /api/assets/marks "{\"ids\":[$A],\"rating\":4,\"label\":\"blue\"}"
eq "go: marks a" "$ST_" 200
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
req POST /api/assets/marks "{\"ids\":[$C],\"flag\":\"reject\"}"
req POST /api/assets/keywords "{\"ids\":[$B],\"add\":[\"temple\",\"night\"]}"
eq "go: keywords b" "$ST_" 200
req PUT "/api/assets/$SOLO/edit" '{"params": {"v": 1, "exposure": 0.7, "contrast": 20}, "label": "Look"}'
eq "go: edit solo" "$ST_" 200
req GET /api/storage/plan
PLAN=$(j .plan_id)
req POST /api/storage/apply "{\"plan_id\":\"$PLAN\"}"
eq "go: apply" "$ST_" 202
waitjob "$(j .job_id)"
ops_idle
stop go
eq "go: 7 photos, one picked" "$(sql "SELECT count(*) || '/' || sum(tier = 'picked') FROM assets")" 7/1
eq "go: sidecars on the roots" "$(find "$WK" "$PK" -name '*.okp' | wc -l)" 4
# things a rebuild must judge: a second copy of a picked photo in the working root, a file at
# the top of a root, an empty file, a sidecar of other bytes, a symbolic link
PA=$(sql "SELECT stored_path FROM assets WHERE id = $A")
mkdir -p "$WK/Copies" && cp "$PK/$PA" "$WK/Copies/a-copy.jpg"
echo "not a photo" >"$WK/README.txt"
: >"$WK/Trip/empty.jpg"
python3 -I -c 'import sys
from PIL import Image
Image.new("RGB", (80, 60), (200, 30, 90)).save(sys.argv[1], quality=90)' "$WK/Trip/lone.jpg"
printf '{"format":"okphotos-sidecar","version":1,"sha256":"%064d","meta_rev":3,"marks":{"rating":5,"flag":"none","label":"red"}}' 0 >"$WK/Trip/lone.jpg.okp"
ln -s "$WK/Trip/lone.jpg" "$WK/Trip/link.jpg"
WK0=$(tree "$WK") PK0=$(tree "$PK")
dump "$DB" >"$W/orig.dump"

# ---- 1. the oracle: okphotosd's own rebuild on a copy of STATE without its catalog -------------------
cp -a "$ST" "$W/gstate" && rm -f "$W/gstate/catalog/"okphotos.db* && mkdir -m 700 "$W/gcache"
"${ENVV[@]}" "$GOD" rebuild-catalog --state "$W/gstate" --cache "$W/gcache" --json >"$W/go.json" 2>"$W/go.err"
eq "oracle: okphotosd rebuild-catalog" "$?" 0
dump "$W/gstate/catalog/okphotos.db" >"$W/go.dump"
eq "oracle: 8 photos" "$(jq -r .assets "$W/go.json")" 8

# ---- 2. the catalog is lost: the native daemon rebuilds and installs it -----------------------------------
rm -f "$DB" "$DB-wal" "$DB-shm"
start native "${NATIVE[@]}"
req GET /api/status
eq "native: no library" "$(j .library)" null
req GET /api/storage/rebuild
eq "native: nothing built yet" "$ST_/$(j -c '[.candidate, .install_pending, .library]')" '200/[null,null,false]'
req POST /api/storage/rebuild/install '{"rebuild_id":"rb_nope"}'
eq "install of an unknown candidate" "$ST_/$(j .error)" 404/rebuild_not_found
req POST /api/storage/rebuild "{\"working\":\"$PK\",\"picked\":\"$WK\"}"
eq "roots swapped: the markers decide" "$ST_/$(j .error)" 409/root_foreign
req POST /api/storage/rebuild "{\"working\":\"$W/src\",\"picked\":\"$PK\"}"
eq "a folder without a marker" "$ST_/$(j .error)" 409/marker_missing
req POST /api/storage/rebuild "{\"working\":\"okdisk://127.0.0.1:9/Photos\",\"picked\":\"$PK\"}"
eq "an okdisk endpoint nobody authorized: never contacted" "$ST_/$(j .error)" 503/root_offline
req POST /api/storage/rebuild "{\"working\":\"$ST/x\",\"picked\":\"$PK\"}"
eq "a root inside STATE" "$ST_/$(j .error)/$(j .reason)" 400/root_invalid/inside_state
[ ! -e "$RB/candidate.db" ] && pass || fail "a refused rebuild left a candidate"
req POST /api/storage/rebuild '{}'
eq "rebuild accepted" "$ST_" 202
waitjob "$(j .job_id)"
jq '.job.result' "$W/job" >"$W/c.json"
RID=$(jq -r .rebuild_id "$W/c.json")
eq "report equals okphotosd's" "$(report "$W/c.json")" "$(report "$W/go.json")"
eq "report: every file read" "$(jq -r .unread "$W/c.json")" 0
eq "report: the library of the markers" "$(jq -r .library_id "$W/c.json")" "$LIB"
req GET /api/storage/rebuild
eq "candidate shown" "$(j -c '[.candidate.rebuild_id, .candidate.assets, .candidate.complete, .candidate.report.assets]')" "[\"$RID\",8,true,8]"
eq "candidate file private, no -wal" "$(stat -c %a "$RB/candidate.db")/$(ls "$RB" | sort | tr '\n' ' ')" "600/candidate.db rebuild.json report.json "
req GET /api/status
eq "still no library before the install" "$(j .library)" null
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "install accepted (no catalog: nothing to replace)" "$ST_" 202
waitjob "$(j .job_id)"
eq "install result" "$(jq -c '.job.result' "$W/job")" "{\"rebuild_id\":\"$RID\",\"library_id\":\"$LIB\",\"assets\":8,\"replaced\":null}"
req GET /api/status
eq "native: the library is back" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",8]"
req GET /api/storage/rebuild
eq "after install" "$(j -c '[.candidate, .install_pending, .last_install.state, .library]')" '[null,null,"installed",true]'
req GET "/api/assets?limit=50"
eq "native: the photos are listed (the RAW+JPEG pair is one stack)" "$ST_/$(j '.items | length')" 200/7
req GET /api/storage/plan
eq "native: the plan shows what the roots do not reflect" "$ST_" 200
stop native
eq "no root file changed" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"
dump "$DB" >"$W/c.dump"
# imported_at of a photo without a sidecar is the time of the rebuild: only the four with one are compared
cut -d'|' -f1-40 "$W/c.dump" >"$W/c.cut" && cut -d'|' -f1-40 "$W/go.dump" >"$W/go.cut"
if cmp -s "$W/c.cut" "$W/go.cut"; then pass; else fail "catalog rows differ from okphotosd's rebuild: $(diff "$W/go.cut" "$W/c.cut" | head -20)"; fi
eq "imported_at from the sidecars" "$(grep '^asset' "$W/c.dump" | cut -d'|' -f7,41 | grep '^\(a\|b\|c\)\.jpg\|^solo\.dng' | sort)" \
  "$(grep '^asset' "$W/go.dump" | cut -d'|' -f7,41 | grep '^\(a\|b\|c\)\.jpg\|^solo\.dng' | sort)"
eq "marks, keywords and the edit came back" \
  "$(sql "SELECT name || ':' || rating || flag || label || ':' || tier FROM assets WHERE name IN ('a.jpg','c.jpg') ORDER BY name")|$(sql "SELECT count(*) FROM asset_keywords")|$(sql "SELECT edit_rev || edit_json FROM assets WHERE name = 'solo.dng'")" \
  'a.jpg:4pickblue:picked
c.jpg:0rejectnone:working|2|1{"v":1,"exposure":0.7,"contrast":20}'
eq "integrity" "$(sql 'PRAGMA integrity_check')/$(sql 'PRAGMA foreign_key_check' | wc -l)" ok/0

# ---- 3. okphotosd reopens it, no conversion -----------------------------------------------------------------
goverify() {
  req POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
  eq "go verify" "$ST_" 202
  waitjob "$(j .job_id)"
  eq "go verify: nothing missing, misplaced or mismatched" \
    "$(jq -c '.job.result.findings | [(.missing // 0), (.misplaced // 0), (.size_mismatch // 0), (.hash_mismatch // 0)]' "$W/job")" "[0,0,0,0]"
}
start go "${GO[@]}"
req GET /api/status
eq "go reopens: library and photos" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",8]"
req GET "/api/assets/$(id_of solo.dng)/edit"
eq "go: the edit" "$ST_/$(j -c .params)" '200/{"v":1,"exposure":0.7,"contrast":20}'
goverify
req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":2}"
eq "go: writes the rebuilt catalog" "$ST_" 200
stop go
eq "schema unchanged by okphotosd" "$(sql 'SELECT count(*) FROM schema_migrations')" "$(ls internal/catalog/migrations/*.sql | wc -l)"

# ---- 4. replacing an existing catalog: explicit, installed live by the running daemon ---------------------------
start native "${NATIVE[@]}"
PID0=$SERVER URL0=$URL
req POST /api/storage/rebuild '{}'
eq "rebuild beside a library" "$ST_" 202
waitjob "$(j .job_id)"
RID2=$(jq -r .job.result.rebuild_id "$W/job")
eq "the running catalog is untouched by a rebuild" "$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" 2
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID2\"}"
eq "replace must be asked for" "$ST_/$(j .error)" 409/library_exists
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID2\",\"replace\":false}"
eq "replace false" "$ST_/$(j .error)" 409/library_exists
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID2\",\"replace\":true}"
eq "replace accepted" "$ST_" 202
waitjob "$(j .job_id)"
REPL=$(jq -r .job.result.replaced "$W/job")
eq "installed live: okphotosd's result" "$(jq -c '.job.result | del(.replaced)' "$W/job")/$(jq -r '.job.error // "none"' "$W/job")" \
  "{\"rebuild_id\":\"$RID2\",\"library_id\":\"$LIB\",\"assets\":8}/none"
case "$REPL" in okphotos.db.replaced-*) pass ;; *) fail "replaced is not a kept catalog name: $REPL" ;; esac
kill -0 "$PID0" 2>/dev/null && [ "$SERVER" = "$PID0" ] && [ "$URL" = "$URL0" ] && pass || fail "the install was not live (pid $PID0, $URL0)"
eq "no restart: one start line, one live install" "$(grep -c '^http://127.0.0.1:' "$W/d.out")/$(grep -c "$RID2 installed live" "$W/d.err")" 1/1
req GET /api/storage/rebuild
eq "installed, nothing pending" "$(j -c '[.candidate, .install_pending, .last_install.state, .last_install.rebuild_id, .last_install.replaced]')" "[null,null,\"installed\",\"$RID2\",\"$REPL\"]"
[ -f "$ST/catalog/$REPL" ] && pass || fail "the previous catalog was not kept ($REPL)"
eq "the previous catalog is whole, one name each" "$(sqlite3 "file:$ST/catalog/$REPL?immutable=1" "SELECT rating FROM assets WHERE name = 'b.jpg'")/$(stat -c %h "$DB")/$(stat -c %h "$ST/catalog/$REPL")" 2/1/1
req GET /api/status
eq "the same process serves the rebuilt catalog: the sidecar state (b's rating was not applied yet)" "$ST_/$(j .library.assets)/$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" 200/8/0
req GET "/api/assets?limit=50"
eq "reads at once" "$ST_" 200
req POST /api/assets/marks "{\"ids\":[$(id_of c.jpg)],\"label\":\"green\"}"
eq "writes work at once, no restart" "$ST_/$(sql "SELECT label FROM assets WHERE name = 'c.jpg'")" 200/green
req POST /api/storage/rebuild '{}'
eq "a rebuild right after the live install" "$ST_" 202
waitjob "$(j .job_id)"
stop native
eq "closed whole" "$(sql 'PRAGMA integrity_check')/$(ls "$DB-wal" "$DB-shm" 2>/dev/null | wc -l)" ok/0
eq "no root file changed (2)" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"
start go "${GO[@]}"
req GET /api/status
eq "go reopens the live-replaced catalog" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",8]"
eq "go: no conversion" "$(sql 'SELECT count(*) FROM schema_migrations')/$(sql "SELECT label FROM assets WHERE name = 'c.jpg'")" "$(ls internal/catalog/migrations/*.sql | wc -l)/green"
goverify
req POST /api/assets/marks "{\"ids\":[$(id_of d.jpg)],\"rating\":1}"
eq "go: writes the live-replaced catalog" "$ST_" 200
stop go

# ---- 5. candidates that are never installed -----------------------------------------------------------------
start native "${NATIVE[@]}"
req POST /api/storage/rebuild '{}'
waitjob "$(j .job_id)"
RID3=$(jq -r .job.result.rebuild_id "$W/job")
# a candidate that was tampered with is never installed
printf 'x' >>"$RB/candidate.db"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID3\",\"replace\":true}"
eq "tampered candidate: accepted for checking" "$ST_" 202
waitjob "$(j .job_id)" failed
eq "tampered candidate: refused" "$(jq -r .job.error.error "$W/job")" snapshot_invalid
req POST /api/assets/marks "{\"ids\":[$(id_of d.jpg)],\"rating\":2}"
eq "writes go on after a refused install" "$ST_" 200
# a partial scan never replaces a working catalog
chmod 000 "$WK/Trip/lone.jpg"
req POST /api/storage/rebuild '{}'
waitjob "$(j .job_id)"
RID4=$(jq -r .job.result.rebuild_id "$W/job")
eq "partial scan reported" "$(jq -c '[.job.result.unread, .job.result.assets]' "$W/job")" "[1,7]"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID4\",\"replace\":true}"
eq "partial scan: never over a working catalog" "$ST_/$(j .error)/$(j .reason)" 409/conflict/partial_scan
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID4\",\"replace\":true,\"accept_partial\":true}"
eq "partial scan: not over a catalog even when asked" "$ST_/$(j .reason)" 409/partial_scan
# ... and without a catalog only on request (okphotosd reopens what was then installed)
stop native
mv "$DB" "$W/kept.db"
start native "${NATIVE[@]}"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID4\"}"
eq "partial scan: not installed by default without a catalog either" "$ST_/$(j .error)/$(j .reason)/$(j .unread)" 409/conflict/partial_scan/1
req GET /api/status
eq "no library, no catalog made up" "$(j .library)/$([ -e "$DB" ] && echo file)" null/
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID4\",\"accept_partial\":true}"
eq "partial scan: accepted on request" "$ST_" 202
waitjob "$(j .job_id)"
req GET /api/status
eq "the partial catalog on request" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",7]"
stop native
start go "${GO[@]}"
req GET /api/status
eq "go reopens the partial catalog" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",7]"
stop go
rm -f "$DB" "$DB-wal" "$DB-shm"
mv "$W/kept.db" "$DB"
start native "${NATIVE[@]}"
chmod 644 "$WK/Trip/lone.jpg"
# a root that is not there: nothing is built
mv "$PK/.okphotos" "$W/pk-marker"
req POST /api/storage/rebuild '{}'
eq "picked root without its marker" "$ST_/$(j .error)" 409/marker_missing
mv "$W/pk-marker" "$PK/.okphotos"
stop native
eq "catalog intact" "$(sql 'PRAGMA integrity_check')/$(sql "SELECT rating FROM assets WHERE name = 'd.jpg'")" ok/2

# ---- 6. a kill at each step of an install (the hooks build) --------------------------------------------------
if [ -n "$HOOKS" ] && [ -x "$HOOKS" ]; then
  HNATIVE=("$HOOKS" --state "$ST" --cache "$CA")
  crashed() { # DESC: the daemon died at the crash point
    for _ in $(seq 100); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
    wait "$SERVER" 2>/dev/null
    eq "$1: exit status of the kill" "$?" 97
    SERVER=
  }
  # (a) the kill happens in the running daemon, inside the live install
  for P in 10 11 12 13; do
    start native OKPHOTOS_TEST_REBUILD_CRASH=$P "${HNATIVE[@]}"
    req POST /api/storage/rebuild '{}'
    waitjob "$(j .job_id)"
    RID5=$(jq -r .job.result.rebuild_id "$W/job")
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID5\",\"replace\":true}"
    crashed "live replace, point $P"
    [ -f "$DB" ] && pass || fail "live point $P: no catalog after the kill"
    eq "live point $P: a catalog at every instant" "$(sqlite3 "file:$DB?immutable=1" 'PRAGMA integrity_check' 2>&1)" ok
    start native "${NATIVE[@]}"
    grep -q "rebuilt catalog $RID5 is installed" "$W/d.err" && pass || fail "live point $P: not completed: $(tail -n 5 "$W/d.err")"
    req GET /api/storage/rebuild
    eq "live point $P: completed" "$(j -c '[.install_pending, .last_install.state, .last_install.rebuild_id]')" "[null,\"installed\",\"$RID5\"]"
    [ -f "$ST/catalog/$(j .last_install.replaced)" ] && pass || fail "live point $P: previous catalog not kept"
    req GET /api/status
    eq "live point $P: library" "$(j .library.assets)" 8
    stop native
    eq "live point $P: no second name of the catalog" "$(stat -c %h "$DB")" 1
  done
  # (b) the journal a kill left (point 10: staged, nothing swapped), and a second kill while the
  # next start installs it
  for P in 11 12 13; do
    start native OKPHOTOS_TEST_REBUILD_CRASH=10 "${HNATIVE[@]}"
    req POST /api/storage/rebuild '{}'
    waitjob "$(j .job_id)"
    RID5=$(jq -r .job.result.rebuild_id "$W/job")
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID5\",\"replace\":true}"
    crashed "staged journal for point $P"
    "${ENVV[@]}" OKPHOTOS_TEST_REBUILD_CRASH=$P "${HNATIVE[@]}" --port 0 >"$W/d.out" 2>"$W/d.err" </dev/null &
    SERVER=$!
    crashed "replace at start, point $P"
    [ -f "$DB" ] && pass || fail "point $P: no catalog after the kill"
    eq "point $P: a catalog at every instant" "$(sqlite3 "file:$DB?immutable=1" 'PRAGMA integrity_check' 2>&1)" ok
    start native "${NATIVE[@]}"
    grep -q "rebuilt catalog $RID5 is installed" "$W/d.err" && pass || fail "point $P: not completed: $(tail -n 5 "$W/d.err")"
    req GET /api/storage/rebuild
    eq "point $P: completed" "$(j -c '[.install_pending, .last_install.state, .last_install.rebuild_id]')" "[null,\"installed\",\"$RID5\"]"
    [ -f "$ST/catalog/$(j .last_install.replaced)" ] && pass || fail "point $P: previous catalog not kept"
    req GET /api/status
    eq "point $P: library" "$(j .library.assets)" 8
    stop native
    eq "point $P: no second name of the catalog" "$(stat -c %h "$DB")" 1
  done
  # okphotosd serves the library between a journal a kill left and the next native start: the
  # install is refused, okphotosd's work is kept
  start native OKPHOTOS_TEST_REBUILD_CRASH=10 "${HNATIVE[@]}"
  req POST /api/storage/rebuild '{}'
  waitjob "$(j .job_id)"
  RID7=$(jq -r .job.result.rebuild_id "$W/job")
  req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID7\",\"replace\":true}"
  crashed "staged journal before okphotosd"
  start go "${GO[@]}"
  req POST /api/assets/marks "{\"ids\":[$(id_of d.jpg)],\"rating\":3}"
  eq "go: a mark after the install was journaled" "$ST_" 200
  stop go
  start native "${NATIVE[@]}"
  grep -q "staged candidate $RID7 is NOT installed" "$W/d.err" && pass || fail "the stale install was not refused: $(tail -n 5 "$W/d.err")"
  req GET /api/storage/rebuild
  eq "rejected, said so" "$(j -c '[.install_pending, .last_install.state, .candidate.rebuild_id]')" "[null,\"rejected\",\"$RID7\"]"
  eq "okphotosd's work is kept" "$(sql "SELECT rating FROM assets WHERE name = 'd.jpg'")" 3
  req POST /api/assets/marks "{\"ids\":[$(id_of d.jpg)],\"rating\":1}"
  eq "the library works" "$ST_" 200
  stop native
  # the catalog lost again: a kill before and after the one-step install
  for P in 1 2; do
    rm -f "$DB" "$DB-wal" "$DB-shm"
    start native "${HNATIVE[@]}"
    req POST /api/storage/rebuild '{}'
    waitjob "$(j .job_id)"
    RID6=$(jq -r .job.result.rebuild_id "$W/job")
    stop native
    start native OKPHOTOS_TEST_REBUILD_CRASH=$P "${HNATIVE[@]}"
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID6\"}"
    crashed "lost catalog, point $P"
    start native "${NATIVE[@]}"
    req GET /api/status
    if [ "$P" = 1 ]; then
      eq "point 1: still no library, the candidate is there" "$(j .library)/$(ls "$RB" | grep -c candidate.db)" null/1
      req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID6\"}"
      waitjob "$(j .job_id)"
      req GET /api/status
    fi
    eq "point $P: the library is there" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",8]"
    stop native
  done
  start go "${GO[@]}"
  req GET /api/status
  eq "go reopens after the interrupted installs" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",8]"
  goverify
  stop go
else
  echo "rebuild.sh: HOOKS_BIN not set: the interrupted installs are not tested" >&2
fi
eq "no root file changed (end)" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"

echo "rebuild.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
