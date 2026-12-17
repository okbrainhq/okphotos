#!/bin/bash
# native/tests/state_rebuild.sh - the catalog rebuild of a Go library by the native daemon
# (okphotos-native --state; native/RECONCILE.md "Go library", native/st_rebuild_go.c). No Go:
# native/compat/state/rebuild.sh checks the same against okphotosd (its own rebuild, its reopen).
#
#   BIN=/abs/build/okphotos-native [HOOKS_BIN=...] sh native/tests/state_rebuild.sh   (from the
#                                                             repo root; `make native-check`)
#
# A library of real JPEGs and DNGs made by this daemon on a new STATE (import, marks, keywords, an
# edit, a promotion; the plan applied: sidecars on the roots). Covers:
#  1. the catalog lost: no library; refusals that read nothing; the candidate (report, private,
#     no -wal), shown by GET /api/storage/rebuild; the explicit install while running; the photos
#     with their marks, keywords, edit and stack; a restart; no root file ever changed;
#  2. the whole STATE lost: a new STATE, `config_only` folders, rebuild from config.json, install;
#  3. replacing a catalog: only with "replace": true; installed LIVE by the running daemon (the
#     job ends done, same pid, same endpoint, no restart), the previous catalog kept whole,
#     reads and writes served from the new one at once; a tampered or partial candidate, a
#     candidate without an unread count, a root without its marker; a lost catalog is not
#     replaced by a partial candidate either unless the request says "accept_partial": true; a
#     cancelled rebuild leaves no candidate;
#  4. with HOOKS_BIN: a kill at each step of either install - in the running daemon, and again
#     while the next start completes it - is completed or repeated safely; an install journal a
#     kill left is installed by the next start, or refused when the catalog changed since; a new
#     catalog that does not open is replaced by the kept one in the same process;
#  5. okdisk:// roots (the in-memory OKDisk v1 fixture of okdisk_client.sh on 127.0.0.1): an
#     endpoint nobody authorized gets no connection; authorized roots are rebuilt (verified
#     downloads, sidecars), a file the server cannot give makes the candidate partial, a share
#     that stops being this library's root stops the rebuild with no candidate left;
#  6. 12000 files: the report is longer than a job result may be (cut there, whole in report.json).
# Isolated HOME, scratch under TMPDIR, numeric 127.0.0.1 only. Needs curl, jq, sqlite3,
# sha256sum, python3, cc and okphotoctl (OKPHOTOCTL, default build/okphotoctl).
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_rebuild.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 cc; do
  command -v "$t" >/dev/null || { echo "state_rebuild.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_rebuild.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make "$CTL" >/dev/null 2>&1 || { echo "state_rebuild.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")
HOOKS=${HOOKS_BIN:-}

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-rebuild.XXXXXX") || exit 1
S=$(cd "$S" && pwd -P)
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

T="$S/lib"
ST="$T/state" CA="$T/cache" WK="$T/working" PK="$T/picked" BK="$T/backup" DB="$T/state/catalog/okphotos.db"
RB="$ST/catalog/rebuild"
mkdir -p "$T" "$WK" "$PK" "$BK" "$S/src/Trip/Day 2"
cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || { echo "state_rebuild.sh: cannot build mkdng" >&2; exit 1; }
jpg() { "$CTL" export "synthetic:$1" --out "$2" --quality 90 --metadata none --no-icc >/dev/null || { echo "jpg $2 failed" >&2; exit 1; }; }
dng() { # W H SEED OUT
  "$S/mkdng" "$1" "$2" "$3" "$S/raw.dng" &&
    "$CTL" export "$S/raw.dng" --out "$S/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$S/mkdng" "$1" "$2" "$3" "$4" "$S/prev.jpg" || { echo "dng $4 failed" >&2; exit 1; }
}
jpg 200x100 "$S/src/Trip/a.jpg"
jpg 220x100 "$S/src/Trip/b.jpg"
jpg 240x100 "$S/src/Trip/pair.jpg"
jpg 260x100 "$S/src/Trip/Day 2/d.jpg"
dng 320 240 31 "$S/src/Trip/pair.dng"
dng 300 200 32 "$S/src/Trip/solo.dng"

URL= CODE=
start() { # [VAR=VALUE...] BIN ARGS...
  : >"$S/d.out"; : >"$S/d.err"
  (umask 077 && exec env "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null) &
  SERVER=$!
  URL=
  for _ in $(seq 300); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  echo "state_rebuild.sh: server did not start: $(cat "$S/d.err")" >&2; exit 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop exit" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]
  local args=(-sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  CODE=$(curl "${args[@]}" "${URL}${2#/}") || CODE=000
}
j() { jq -r "$@" "$S/body" 2>/dev/null; }
waitjob() { # ID [STATE]: $S/job
  local s=
  for _ in $(seq 900); do
    req GET "/api/jobs/$1"
    cp "$S/body" "$S/job"
    s=$(j '.job.state // empty')
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  eq "job $1 ($(jq -r .job.kind "$S/job"))" "$s" "${2:-done}"
  [ "$s" = "${2:-done}" ] || echo "  $(jq -c '.job | {error, message}' "$S/job")" >&2
}
sql() { sqlite3 -bail -cmd '.timeout 5000' "$DB" "$@"; }
ops_idle() {
  for _ in $(seq 400); do
    [ "$(sql "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')")" = 0 ] && return 0
    sleep 0.1
  done
  fail "ops still live"
}
tree() { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum); }
id_of() { sql "SELECT id FROM assets WHERE name = '$1'"; }
N=("$BIN" --state "$ST" --cache "$CA")
rebuild() { # [BODY]: RID, $S/job
  local body=${1:-}
  [ -n "$body" ] || body='{}'
  req POST /api/storage/rebuild "$body"
  eq "rebuild accepted" "$CODE" 202
  waitjob "$(j .job_id)"
  RID=$(jq -r .job.result.rebuild_id "$S/job")
}

# ---- the library ---------------------------------------------------------------------------------
start "${N[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "library created" "$CODE" 200
LIB=$(j .library_id)
for jid in $(j '.probe_jobs[].job_id'); do waitjob "$jid"; done
req PUT /api/settings '{"apply":{"policy":"manual"},"backup":{"schedule":{"mode":"off"}}}'
eq "settings" "$CODE" 200
req POST /api/import/scan "{\"source\":\"$S/src\",\"dest_folder\":\"\"}"
SCAN=$(j .scan_id)
waitjob "$(j .job_id)"
req POST /api/import "{\"scan_id\":\"$SCAN\"}"
waitjob "$(j .job_id)"
for _ in $(seq 400); do
  [ "$(sql "SELECT count(*) FROM assets WHERE stored_path IS NOT NULL AND stored_path <> ''")" = 6 ] && break
  sleep 0.1
done
ops_idle
A=$(id_of a.jpg) B=$(id_of b.jpg) SOLO=$(id_of solo.dng)
req POST /api/assets/marks "{\"ids\":[$A],\"rating\":4,\"label\":\"blue\",\"flag\":\"pick\"}"
eq "marks" "$CODE" 200
req POST /api/assets/keywords "{\"ids\":[$B],\"add\":[\"temple\",\"night\"]}"
eq "keywords" "$CODE" 200
req PUT "/api/assets/$SOLO/edit" '{"params": {"v": 1, "exposure": 0.7, "contrast": 20}, "label": "Look"}'
eq "edit" "$CODE" 200
req GET /api/storage/plan
req POST /api/storage/apply "{\"plan_id\":\"$(j .plan_id)\"}"
eq "apply" "$CODE" 202
waitjob "$(j .job_id)"
ops_idle
stop
eq "6 photos, one picked, 3 sidecars" "$(sql "SELECT count(*) || '/' || sum(tier = 'picked') FROM assets")/$(find "$WK" "$PK" -name '*.okp' | wc -l)" 6/1/3
PA=$(sql "SELECT stored_path FROM assets WHERE id = $A")
mkdir -p "$WK/Copies" && cp "$PK/$PA" "$WK/Copies/a-copy.jpg" # a second copy of a picked photo
echo "not a photo" >"$WK/README.txt"
: >"$WK/Trip/empty.jpg"
WK0=$(tree "$WK") PK0=$(tree "$PK")

# ---- 1. the catalog is lost ------------------------------------------------------------------------
mv "$DB" "$ST/catalog/okphotos.db.replaced-lost" # (a kept previous catalog is not a catalog)
rm -f "$DB-wal" "$DB-shm"
start "${N[@]}"
req GET /api/status
eq "no library" "$(j .library)" null
req GET /api/storage/rebuild
eq "nothing built" "$CODE/$(j -c '[.candidate, .install_pending, .last_install, .library]')" '200/[null,null,null,false]'
req GET /api/assets
eq "the catalog routes still say no_library" "$CODE/$(j .error)" 409/no_library
req POST /api/storage/rebuild '{"nope":1}'
eq "unknown field" "$CODE/$(j .param)" 400/nope
req POST /api/storage/rebuild '{"working":7}'
eq "path type" "$CODE/$(j .param)" 400/working
req POST /api/storage/rebuild "{\"working\":\"relative\",\"picked\":\"$PK\"}"
eq "relative path" "$CODE/$(j .error)/$(j .reason)" 400/root_invalid/not_absolute
req POST /api/storage/rebuild "{\"working\":\"$WK\",\"picked\":\"$WK/Trip\"}"
eq "overlap" "$CODE/$(j .error)/$(j .reason)" 400/root_invalid/overlap
req POST /api/storage/rebuild "{\"working\":\"$CA/x\",\"picked\":\"$PK\"}"
eq "inside CACHE" "$CODE/$(j .reason)" 400/inside_state
req POST /api/storage/rebuild "{\"working\":\"$PK\",\"picked\":\"$WK\"}"
eq "roles swapped" "$CODE/$(j .error)" 409/root_foreign
req POST /api/storage/rebuild "{\"working\":\"$S/src\",\"picked\":\"$PK\"}"
eq "no marker" "$CODE/$(j .error)" 409/marker_missing
req POST /api/storage/rebuild "{\"working\":\"$S/nowhere\",\"picked\":\"$PK\"}"
eq "missing folder" "$CODE/$(j .error)/$(j .root)" 503/root_offline/working
req POST /api/storage/rebuild/install '{}'
eq "install needs an id" "$CODE/$(j .param)" 400/rebuild_id
req POST /api/storage/rebuild/install '{"rebuild_id":"rb_x"}'
eq "unknown candidate" "$CODE/$(j .error)" 404/rebuild_not_found
[ ! -e "$RB/candidate.db" ] && pass || fail "a refused request left a candidate"
rebuild
jq .job.result "$S/job" >"$S/rep.json"
eq "report" "$(jq -c '[.assets, .by_tier, .folders, .stacks, .edited, .sidecars_used, .unread, .library_id]' "$S/rep.json")" \
  "[6,{\"picked\":1,\"working\":5},2,1,1,3,0,\"$LIB\"]"
eq "report: lists" "$(jq -c '[(.duplicates | map(.path)), (.damaged | map(.path + ": " + .reason)), (.failed | map(.path)), (.no_sidecar | length), .renamed]' "$S/rep.json")" \
  '[["Copies/a-copy.jpg"],["Trip/empty.jpg: empty: not catalogued"],["README.txt"],3,[]]'
eq "candidate: private file, nothing beside it but its records" "$(st_mode "$RB/candidate.db")/$(ls "$RB" | tr '\n' ' ')" "600/candidate.db rebuild.json report.json "
req GET /api/storage/rebuild
eq "candidate shown with its report" "$(j -c '[.candidate.rebuild_id, .candidate.assets, .candidate.complete, .candidate.report.stacks, .candidate.library_id]')" "[\"$RID\",6,true,1,\"$LIB\"]"
req GET /api/status
eq "no library until the install" "$(j .library)" null
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "install accepted" "$CODE" 202
waitjob "$(j .job_id)"
eq "install result" "$(jq -c .job.result "$S/job")" "{\"rebuild_id\":\"$RID\",\"library_id\":\"$LIB\",\"assets\":6,\"replaced\":null}"
req GET /api/status
eq "the library is back" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",6]"
eq "marks, tier, keywords, edit, stack" \
  "$(sql "SELECT rating || flag || label || tier || sidecar_rev_stored FROM assets WHERE name = 'a.jpg' AND tier = 'picked'")|$(sql "SELECT group_concat(k.name, ',') FROM (SELECT name FROM keywords ORDER BY name) k")|$(sql "SELECT edit_rev || edit_json FROM assets WHERE name = 'solo.dng'")|$(sql "SELECT kind || stack_top FROM assets WHERE stack_id IS NOT NULL ORDER BY kind" | tr '\n' ' ')" \
  "4pickbluepicked$(sql "SELECT meta_rev FROM assets WHERE name = 'a.jpg' AND tier = 'picked'")|night,temple|1{\"v\":1,\"exposure\":0.7,\"contrast\":20}|jpeg0 raw1 "
eq "the copy of a picked photo: one asset, in the tier its flag asks for" "$(sql "SELECT count(*) FROM assets WHERE name IN ('a.jpg', 'a-copy.jpg')")/$(sql "SELECT tier FROM assets WHERE name = 'a.jpg'")" 1/picked
eq "rows as okphotosd's: WAL, schema, ids anew, nothing invented" \
  "$(sql 'PRAGMA journal_mode')/$(sql 'SELECT count(*) FROM schema_migrations')/$(sql "SELECT count(*) FROM ops")/$(sql "SELECT count(*) FROM assets WHERE import_id IS NOT NULL OR source_path <> ''")" \
  "wal/$(ls internal/catalog/migrations/*.sql | wc -l)/0/0"
eq "config.json keeps the roots; the catalog has its copies" "$(jq -r '.roots.working + "|" + .roots.picked' "$ST/config.json")|$(sql "SELECT value FROM settings WHERE key = 'root.working'")" "$WK|$PK|$WK"
req GET /api/storage/rebuild
eq "after the install" "$(j -c '[.candidate, .install_pending, .last_install.state, .library]')" '[null,null,"installed",true]'
req GET "/api/assets?limit=50"
eq "photos listed (the RAW+JPEG pair is one stack)" "$CODE/$(j '.items | length')" 200/5
req GET "/img/thumb/$(sql "SELECT lower(hex(sha256)) || '/' || edit_rev FROM assets WHERE name = 'b.jpg'")"
eq "a thumbnail of a rebuilt photo" "$CODE" 200
req POST /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
eq "verify" "$CODE" 202
waitjob "$(j .job_id)"
eq "deep verify: every rebuilt photo is where the catalog says" "$(jq -c '.job.result | [.complete, .checked, (.findings.missing // 0), (.findings.hash_mismatch // 0), (.findings.misplaced // 0)]' "$S/job")" '[true,6,0,0,0]'
stop
eq "no root file changed" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"
eq "integrity" "$(sql 'PRAGMA integrity_check')/$(sql 'PRAGMA foreign_key_check' | wc -l)" ok/0
start "${N[@]}"
req GET /api/status
eq "restart: the library opens as any other" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",6]"
stop

# ---- 2. the whole STATE is lost: a new STATE, the folders only, rebuild, install ------------------------------
N2=("$BIN" --state "$T/state2" --cache "$T/cache2")
start "${N2[@]}"
req POST /api/storage/rebuild '{}'
eq "no folders configured yet" "$CODE/$(j .param)" 400/working
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"config_only\":true}"
eq "folders only: no catalog" "$CODE/$(ls "$T/state2/catalog" 2>/dev/null | wc -l)" 200/0
rebuild
eq "rebuilt from config.json's folders" "$(jq -c '[.job.result.assets, .job.result.library_id]' "$S/job")" "[6,\"$LIB\"]"
stop
start "${N2[@]}" # a candidate survives a restart; nothing is installed without being asked
req GET /api/storage/rebuild
eq "restart with a candidate: still no library" "$(j -c '[.candidate.rebuild_id, .library]')" "[\"$RID\",false]"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
waitjob "$(j .job_id)"
req GET /api/status
eq "new STATE: the library" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",6]"
req GET /api/storage/roots
eq "new STATE: roots online" "$(j -c '[.roots[] | select(.role == "working" or .role == "picked") | .state]')" '["online","online"]'
stop
eq "no root file changed (2)" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"

# ---- 3. replacing a catalog ----------------------------------------------------------------------------
start "${N[@]}"
req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":2}" # not applied: only in the catalog
rebuild
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "replace must be asked for" "$CODE/$(j .error)" 409/library_exists
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":\"yes\"}"
eq "replace type" "$CODE/$(j .param)" 400/replace
PID0=$SERVER URL0=$URL NR0=$(ls "$ST/catalog" | grep -c '^okphotos.db.replaced-')
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
eq "replace accepted" "$CODE" 202
waitjob "$(j .job_id)"
REPL=$(jq -r .job.result.replaced "$S/job")
eq "installed live: done, okphotosd's result" "$(jq -c '[.job.state, .job.error, .job.result.rebuild_id, .job.result.assets, (.job.result | has("staged")), (.job.result.replaced | test("^okphotos\\.db\\.replaced-[0-9TZx]+$"))]' "$S/job")" \
  "[\"done\",null,\"$RID\",6,false,true]"
kill -0 "$PID0" 2>/dev/null && [ "$SERVER" = "$PID0" ] && [ "$URL" = "$URL0" ] && pass || fail "the install was not live (pid $PID0, $URL0)"
grep -q "$RID installed live" "$S/d.err" && pass || fail "no live install in the log: $(tail -n 4 "$S/d.err")"
eq "no restart: one start line" "$(grep -c '^http://127.0.0.1:' "$S/d.out")" 1
req GET /api/status
eq "same process serves the rebuilt catalog" "$CODE/$(j -c '[.library.library_id, .library.assets]')" "200/[\"$LIB\",6]"
req GET "/api/assets?limit=50"
eq "reads from the new catalog at once" "$CODE/$(j '.items | length')" 200/5
req GET /api/storage/rebuild
eq "installed" "$(j -c '[.candidate, .install_pending, .last_install.state, .last_install.rebuild_id, .last_install.replaced]')" "[null,null,\"installed\",\"$RID\",\"$REPL\"]"
eq "no journal, no candidate left" "$(ls "$RB" | grep -c -e '^install.json$' -e '^candidate.db$' -e '^rebuild.json$')" 0
eq "previous catalog kept whole, one name each" "$(sqlite3 "file:$ST/catalog/$REPL?immutable=1" "SELECT rating FROM assets WHERE name = 'b.jpg'")/$(st_nlink "$DB")/$(st_mode "$DB")/$(st_nlink "$ST/catalog/$REPL")" 2/1/600/1
eq "the rebuilt catalog: what the sidecars say" "$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")/$(sql 'SELECT count(*) FROM assets')" 0/6
eq "config.json's copies in the new catalog" "$(sql "SELECT value FROM settings WHERE key = 'root.working'")|$(sql "SELECT json_valid(value) FROM settings WHERE key = 'config'")" "$WK|1"
req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":1}"
eq "writes work at once, no restart" "$CODE/$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" 200/1
req GET "/img/thumb/$(sql "SELECT lower(hex(sha256)) || '/' || edit_rev FROM assets WHERE name = 'b.jpg'")"
eq "a thumbnail after the live install" "$CODE" 200
req POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
eq "a job starts after the live install" "$CODE" 202
waitjob "$(j .job_id)"
# a second live install in the same process (another previous catalog kept)
rebuild
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
waitjob "$(j .job_id)"
eq "a second live install: both previous catalogs kept" "$(jq -r .job.state "$S/job")/$(ls "$ST/catalog" | grep -c '^okphotos.db.replaced-')" "done/$((NR0 + 2))"
kill -0 "$PID0" 2>/dev/null && pass || fail "the daemon did not survive the second install"
stop
WAL_LEFT=$(ls "$DB-wal" "$DB-shm" 2>/dev/null | wc -l)
eq "integrity after the live installs" "$(sql 'PRAGMA integrity_check')/$(sql 'PRAGMA foreign_key_check' | wc -l)/$WAL_LEFT" ok/0/0
start "${N[@]}"
req GET /api/status
eq "a restart opens the live-installed catalog as any other" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",6]"
rebuild
# tampered candidate
printf 'x' >>"$RB/candidate.db"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
waitjob "$(j .job_id)" failed
eq "tampered candidate refused" "$(jq -r .job.error.error "$S/job")" snapshot_invalid
req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":5}"
eq "writes go on after a refused install" "$CODE" 200
# partial scan
chmod 000 "$WK/Trip/b.jpg"
rebuild
eq "partial scan reported" "$(jq -c '[.job.result.unread, .job.result.assets, (.job.result.failed | map(.path))]' "$S/job")" '[1,5,["README.txt","Trip/b.jpg"]]'
req GET /api/storage/rebuild
eq "partial candidate marked" "$(j .candidate.complete)" false
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
eq "a partial scan never replaces a working catalog" "$CODE/$(j .error)/$(j .reason)" 409/conflict/partial_scan
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true,\"accept_partial\":true}"
eq "not even when asked: accept_partial is for a lost catalog only" "$CODE/$(j .error)/$(j .reason)/$(j .unread)" 409/conflict/partial_scan/1
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true,\"accept_partial\":\"yes\"}"
eq "accept_partial type" "$CODE/$(j .param)" 400/accept_partial
# the catalog lost AND a partial candidate: not installed by default either
stop
mv "$DB" "$S/kept.db"
start "${N[@]}"
req GET /api/storage/rebuild
eq "lost catalog, partial candidate kept" "$(j -c '[.candidate.rebuild_id, .candidate.unread, .candidate.complete, .library]')" "[\"$RID\",1,false,false]"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "a partial scan is not installed by default, even without a catalog" "$CODE/$(j .error)/$(j .reason)/$(j .unread)" 409/conflict/partial_scan/1
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
eq "replace does not mean accept_partial" "$CODE/$(j .reason)" 409/partial_scan
req GET /api/status
eq "still no library, no catalog file, nothing made up" "$(j .library)/$(ls "$ST/catalog" | grep -c '^okphotos.db$')" null/0
# a candidate that records no unread count is never taken for a complete scan
cp "$RB/rebuild.json" "$S/rebuild.json.keep"
jq 'del(.unread)' "$S/rebuild.json.keep" >"$RB/rebuild.json"
req GET /api/storage/rebuild
eq "no unread count: not complete" "$(j -c '[.candidate.unread, .candidate.complete]')" '[null,false]'
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "no unread count: refused" "$CODE/$(j .error)/$(j .reason)/$(j .unread)" 409/conflict/partial_scan/null
jq '.unread = -3' "$S/rebuild.json.keep" >"$RB/rebuild.json"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
eq "a negative unread count: refused" "$CODE/$(j .reason)" 409/partial_scan
cp "$S/rebuild.json.keep" "$RB/rebuild.json"
# only the explicit request installs it (nothing is replaced; the report names what is missing)
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"accept_partial\":true}"
eq "accept_partial accepted for a lost catalog" "$CODE" 202
waitjob "$(j .job_id)"
req GET /api/status
eq "the partial catalog, on request" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",5]"
stop
# back to the whole catalog for what follows
rm -f "$DB" "$DB-wal" "$DB-shm"
mv "$S/kept.db" "$DB"
start "${N[@]}"
chmod 644 "$WK/Trip/b.jpg"
# with a catalog: a candidate without a count is refused too
rebuild
cp "$RB/rebuild.json" "$S/rebuild.json.keep"
jq 'del(.unread)' "$S/rebuild.json.keep" >"$RB/rebuild.json"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
eq "no unread count never replaces a catalog" "$CODE/$(j .reason)/$(j .unread)" 409/partial_scan/null
cp "$S/rebuild.json.keep" "$RB/rebuild.json"
# a root that lost its marker, or has another library's
mv "$PK/.okphotos/root.json" "$S/pk.json"
req POST /api/storage/rebuild '{}'
eq "no marker: nothing built" "$CODE/$(j .error)" 409/marker_missing
sed "s/$LIB/$(printf '%032d' 7)/" "$S/pk.json" >"$PK/.okphotos/root.json"
req POST /api/storage/rebuild '{}'
eq "another library's marker" "$CODE/$(j .error)" 409/root_foreign
mv "$S/pk.json" "$PK/.okphotos/root.json"
# a cancelled rebuild leaves no candidate
req POST /api/storage/rebuild '{}'
JID=$(j .job_id)
req POST "/api/jobs/$JID/cancel"
for _ in $(seq 300); do req GET "/api/jobs/$JID"; case "$(j .job.state)" in done | failed | cancelled) break ;; esac; sleep 0.1; done
case "$(j .job.state)" in
cancelled) [ ! -e "$RB/rebuild.json" ] && [ ! -e "$RB/candidate.db" ] && pass || fail "a cancelled rebuild left a candidate" ;;
done) pass ;; # it finished first
*) fail "cancelled rebuild: $(j -c .job)" ;;
esac
req POST /api/storage/rebuild '{}'
J1=$(j .job_id)
req POST /api/storage/rebuild '{}'
eq "one rebuild at a time" "$CODE/$(j .error)" 409/job_running
waitjob "$J1"
stop
eq "catalog intact" "$(sql 'PRAGMA integrity_check')/$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" ok/5

# ---- 4. a kill at each step of an install (the hooks build) ------------------------------------------------
if [ -n "$HOOKS" ] && [ -x "$HOOKS" ]; then
  H=("$HOOKS" --state "$ST" --cache "$CA")
  crashed() { # DESC
    for _ in $(seq 100); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
    wait "$SERVER" 2>/dev/null
    eq "$1: killed at the point" "$?" 97
    SERVER=
  }
  # (a) the kill happens in the running daemon, inside the live install
  for P in 10 11 12 13; do
    start OKPHOTOS_TEST_REBUILD_CRASH=$P "${H[@]}"
    rebuild
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
    crashed "live replace, point $P"
    eq "live point $P: a whole catalog at every instant" "$(sqlite3 "file:$DB?immutable=1" 'PRAGMA integrity_check' 2>&1)" ok
    eq "live point $P: the journal is what the start reads" "$(jq -r '.format + "/" + .layout + "/" + .rebuild_id' "$RB/install.json")" "okphotos-native-rebuild-install/go/$RID"
    start "${N[@]}"
    grep -q "rebuilt catalog $RID is installed" "$S/d.err" && pass || fail "live point $P: not completed: $(tail -n 4 "$S/d.err")"
    req GET /api/storage/rebuild
    eq "live point $P: completed" "$(j -c '[.install_pending, .last_install.state, .last_install.rebuild_id]')" "[null,\"installed\",\"$RID\"]"
    [ -f "$ST/catalog/$(j .last_install.replaced)" ] && pass || fail "live point $P: previous catalog not kept"
    req GET /api/status
    eq "live point $P: library" "$(j .library.assets)/$(st_nlink "$DB")" 6/1
    stop
  done
  # (b) the journal a kill left (point 10: staged, nothing swapped) and a second kill while the
  # next start installs it
  for P in 11 12 13; do
    start OKPHOTOS_TEST_REBUILD_CRASH=10 "${H[@]}"
    rebuild
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
    crashed "staged journal for point $P"
    eq "start point $P: the journal is staged" "$(jq -r .phase "$RB/install.json")" staged
    (umask 077 && exec env OKPHOTOS_TEST_REBUILD_CRASH=$P "${H[@]}" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null) &
    SERVER=$!
    crashed "replace at start, point $P"
    eq "point $P: a whole catalog at every instant" "$(sqlite3 "file:$DB?immutable=1" 'PRAGMA integrity_check' 2>&1)" ok
    start "${N[@]}"
    grep -q "rebuilt catalog $RID is installed" "$S/d.err" && pass || fail "point $P: not completed: $(tail -n 4 "$S/d.err")"
    req GET /api/storage/rebuild
    eq "point $P: completed" "$(j -c '[.install_pending, .last_install.state, .last_install.rebuild_id]')" "[null,\"installed\",\"$RID\"]"
    [ -f "$ST/catalog/$(j .last_install.replaced)" ] && pass || fail "point $P: previous catalog not kept"
    req GET /api/status
    eq "point $P: library" "$(j .library.assets)/$(st_nlink "$DB")" 6/1
    stop
  done
  # a journal left staged, then the catalog changes before the next start (another daemon served
  # the library): nothing is replaced
  start OKPHOTOS_TEST_REBUILD_CRASH=10 "${H[@]}"
  req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":2}"
  rebuild
  req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
  crashed "staged journal, then a change"
  sql "UPDATE assets SET rating = 3, meta_rev = meta_rev + 1 WHERE name = 'b.jpg'" # as another daemon would have
  start "${N[@]}"
  grep -q "staged candidate $RID is NOT installed" "$S/d.err" && pass || fail "a stale install was not refused: $(tail -n 4 "$S/d.err")"
  req GET /api/storage/rebuild
  eq "rejected and said so" "$(j -c '[.install_pending, .last_install.state, .candidate.rebuild_id]')" "[null,\"rejected\",\"$RID\"]"
  eq "the work is kept" "$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")/$(ls "$RB" | grep -c 'install.rejected')" 3/1
  req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":4}"
  eq "writes work after a rejected install" "$CODE" 200
  stop
  # the new catalog does not open: the kept one is put back, by the same process
  NREPL=$(ls "$ST/catalog" | grep -c '^okphotos.db.replaced-')
  start OKPHOTOS_TEST_REBUILD_FAIL=open "${H[@]}"
  PID0=$SERVER
  rebuild
  INO=$(st_ino "$DB")
  req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
  waitjob "$(j .job_id)" failed
  eq "a new catalog that does not open: not installed" "$(jq -r .job.error.error "$S/job")/$(jq -r '.job.result // "none"' "$S/job")" snapshot_invalid/none
  kill -0 "$PID0" 2>/dev/null && pass || fail "the daemon did not survive the refused catalog"
  eq "the previous catalog is the catalog again (same file), nothing kept of the attempt" "$(st_ino "$DB")/$(st_nlink "$DB")/$(ls "$ST/catalog" | grep -c '^okphotos.db.replaced-')/$(ls "$RB" | grep -c '^install.json$')" "$INO/1/$NREPL/0"
  req GET /api/status
  eq "served again by the same process" "$CODE/$(j .library.assets)" 200/6
  eq "its rows, not the candidate's" "$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" 4
  req GET /api/storage/rebuild
  eq "said so" "$(j -c '[.install_pending, .last_install.state]')" '[null,"rejected"]'
  req POST /api/assets/marks "{\"ids\":[$(id_of b.jpg)],\"rating\":5}"
  eq "writes work after the put-back" "$CODE/$(sql "SELECT rating FROM assets WHERE name = 'b.jpg'")" 200/5
  stop
  for P in 1 2; do
    rm -f "$DB" "$DB-wal" "$DB-shm"
    start "${N[@]}"
    rebuild
    stop
    start OKPHOTOS_TEST_REBUILD_CRASH=$P "${H[@]}"
    req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
    crashed "lost catalog, point $P"
    start "${N[@]}"
    req GET /api/status
    if [ "$P" = 1 ]; then
      eq "point 1: no library, the candidate is still there" "$(j .library)/$(ls "$RB" | grep -c '^candidate.db$')" null/1
      req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
      waitjob "$(j .job_id)"
      req GET /api/status
    fi
    eq "point $P: the library" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB\",6]"
    stop
  done
  eq "integrity after the kills" "$(sql 'PRAGMA integrity_check')" ok
else
  echo "state_rebuild.sh: HOOKS_BIN not set: the interrupted installs are not tested" >&2
fi
eq "no root file changed (end)" "$(tree "$WK")/$(tree "$PK")" "$WK0/$PK0"

# ---- 5. okdisk:// roots (the OKDisk v1 fixture) ----------------------------------------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.in"
grep -q 'serve_forever' "$S/fixture.in" && grep -q '^class S(socketserver' "$S/fixture.in" && grep -q 'def store_op' "$S/fixture.in" ||
  { echo "state_rebuild.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
cat >"$S/patch.py" <<'PYEOF'
_store_op = H.store_op
def _rb_store_op(self, s, sname, op, rel, q, data):
    if op == "file" and rel.endswith("io.jpg"):
        return self.fail(500, "io")
    if op == "file" and rel.endswith("gone.jpg"):
        return self.fail(409, "offline")
    return _store_op(self, s, sname, op, rel, q, data)
H.store_op = _rb_store_op

PYEOF
awk -v p="$S/patch.py" '/^class S\(socketserver/ { while ((getline l < p) > 0) print l } { print }' "$S/fixture.in" >"$S/fixture.py"
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_rebuild.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FURL="http://127.0.0.1:$OKP/_okdisk/v1"
LIB3=$(printf '%s' okdisk-rebuild | sha256sum | cut -c1-32)
qe() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
okd_marker() { # SHARE ROLE [LIBRARY]
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}' "${3:-$LIB3}" "$2" |
    curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @- \
      "$FURL/init?path=.okphotos%2Froot.json&root=$1"
}
okd_put() { # SHARE ROLE REL FILE
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @"$4" \
    "$FURL/put?library=$LIB3&path=$(qe "$3")&role=$2&root=$1"
}
okd_rm() { curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' "$FURL/remove?library=$LIB3&path=$(qe "$3")&role=$2&root=$1"; }
sidecar() { # FILE OUT MARKS-JSON [EXTRA]
  printf '{"format":"okphotos-sidecar","version":1,"sha256":"%s","size":%s,"meta_rev":4,"marks":%s,"keywords":["remote"],"edit_rev":0,"edit":null,"imported_at":"2026-11-01T08:00:00Z"%s}\n' \
    "$(sha256sum <"$1" | cut -c1-64)" "$(st_size "$1")" "$3" "${4-}" >"$2"
}
okd_mkdir() { curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' "$FURL/mkdir?library=$LIB3&path=$(qe "$3")&role=$2&root=$1"; }
eq "shares" "$(okd_marker W3 working)/$(okd_marker P3 picked)/$(okd_mkdir W3 working Remote)/$(okd_mkdir P3 picked Remote)" 204/204/204/204
jpg 180x120 "$S/r1.jpg"
jpg 190x120 "$S/r2.jpg"
dng 280 200 41 "$S/r3.dng"
sidecar "$S/r1.jpg" "$S/r1.okp" '{"rating":3,"flag":"none","label":"green"}'
sidecar "$S/r3.dng" "$S/r3.okp" '{"rating":5,"flag":"pick","label":"none"}'
eq "remote files" "$(okd_put W3 working Remote/r1.jpg "$S/r1.jpg")$(okd_put W3 working Remote/r1.jpg.okp "$S/r1.okp")$(okd_put W3 working Remote/r2.jpg "$S/r2.jpg")$(okd_put P3 picked Remote/r3.dng "$S/r3.dng")$(okd_put P3 picked Remote/r3.dng.okp "$S/r3.okp")$(okd_put P3 picked Remote/r1.jpg "$S/r1.jpg")" 204204204204204204
T3="$T/remote"
mkdir -p "$T3"
BODY3="{\"working\":\"$OKD/W3\",\"picked\":\"$OKD/P3\"}"
# an endpoint nobody authorized is never contacted
LOG0=$(wc -l <"$S/fix.log")
start "$BIN" --state "$T3/state" --cache "$T3/cache"
req POST /api/storage/rebuild "$BODY3"
eq "unauthorized okdisk roots" "$CODE/$(j .error)/$(j .root)" 503/root_offline/working
stop
eq "no request reached the unauthorized endpoint" "$(wc -l <"$S/fix.log")" "$LOG0"
N3=("$BIN" --state "$T3/state" --cache "$T3/cache" --okdisk "$OKD/W3" --okdisk "$OKD/P3")
start "${N3[@]}"
req POST /api/storage/rebuild "{\"working\":\"$OKD/P3\",\"picked\":\"$OKD/W3\"}"
eq "remote roles swapped" "$CODE/$(j .error)" 409/root_foreign
rebuild "$BODY3"
eq "remote report" "$(jq -c '[.job.result.assets, .job.result.by_tier, .job.result.sidecars_used, .job.result.unread, (.job.result.duplicates | map(.root + ":" + .path)), .job.result.library_id]' "$S/job")" \
  "[3,{\"picked\":1,\"working\":2},2,0,[\"picked:Remote/r1.jpg\"],\"$LIB3\"]"
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
waitjob "$(j .job_id)"
DB="$T3/state/catalog/okphotos.db"
req GET /api/status
eq "remote: the library" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB3\",3]"
eq "remote: sha, marks and keywords from the verified downloads" \
  "$(sql "SELECT lower(hex(sha256)) || rating || label || tier || meta_rev FROM assets WHERE name = 'r1.jpg'")|$(sql "SELECT rating || flag || tier || kind FROM assets WHERE name = 'r3.dng'")|$(sql 'SELECT count(*) FROM asset_keywords')|$(sql "SELECT imported_at FROM assets WHERE name = 'r1.jpg'")" \
  "$(sha256sum <"$S/r1.jpg" | cut -c1-64)3greenworking4|5pickpickedraw|2|2026-11-01T08:00:00Z"
eq "remote: config.json has the okdisk roots" "$(jq -r '.roots.working + "|" + .roots.picked' "$T3/state/config.json")" "$OKD/W3|$OKD/P3"
req POST /api/storage/verify '{"depth":"deep","roles":["working","picked"]}'
waitjob "$(j .job_id)"
eq "remote: deep verify agrees" "$(jq -c '.job.result | [.complete, (.findings.missing // 0), (.findings.hash_mismatch // 0)]' "$S/job")" '[true,0,0]'
eq "remote: nothing staged in the temp directory" "$(ls "$T3/cache/tmp" 2>/dev/null | grep -c okphotos-native-st)" 0
# a file the server cannot give: reported, the candidate partial, the catalog not replaced
eq "a bad file" "$(okd_put W3 working Remote/io.jpg "$S/r2.jpg")" 204
rebuild "$BODY3"
eq "remote read error: partial" "$(jq -c '[.job.result.unread, .job.result.assets, (.job.result.failed | map(.path))]' "$S/job")" '[1,3,["Remote/io.jpg"]]'
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
eq "remote partial: not installed over the catalog" "$CODE/$(j .reason)" 409/partial_scan
okd_rm W3 working Remote/io.jpg >/dev/null
# the share stops answering as this library's root in the middle: no candidate
eq "a file behind which the share goes away" "$(okd_put W3 working Remote/gone.jpg "$S/r2.jpg")" 204
req POST /api/storage/rebuild "$BODY3"
waitjob "$(j .job_id)" failed
eq "root offline mid-way: failed, no candidate left" "$(jq -r .job.error.error "$S/job")/$(ls "$T3/state/catalog/rebuild" | grep -c 'candidate\|rebuild.json')" root_offline/0
req GET /api/status
eq "remote: the catalog is untouched" "$(j .library.assets)" 3
stop
eq "remote: integrity" "$(sql 'PRAGMA integrity_check')" ok

# ---- 6. a large library: the report is longer than a job result may be ---------------------------------
T4="$T/big"
LIB4=$(printf '%s' big-rebuild | sha256sum | cut -c1-32)
mkdir -p "$T4/w/.okphotos" "$T4/p/.okphotos" "$T4/w/Big"
for r in working picked; do
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}\n' "$LIB4" "$r" >"$T4/$(printf '%s' "$r" | cut -c1)/.okphotos/root.json"
done
python3 -I -c 'import sys
for i in range(12000):
    open("%s/Big/a-photo-with-a-long-descriptive-file-name-%05d-0123456789abcdef.jpg" % (sys.argv[1], i), "w").write("not a real jpeg %d" % i)' "$T4/w"
DB="$T4/state/catalog/okphotos.db"
start "$BIN" --state "$T4/state" --cache "$T4/cache"
rebuild "{\"working\":\"$T4/w\",\"picked\":\"$T4/p\"}"
eq "large: the job result is cut, never the reason to fail" \
  "$(jq -c '[.job.result.assets, .job.result.unread, (.job.result.no_sidecar | length), .job.result.truncated.no_sidecar]' "$S/job")" '[12000,0,200,12000]'
eq "large: report.json is whole" "$(jq -c '[.assets, (.no_sidecar | length), has("truncated")]' "$T4/state/catalog/rebuild/report.json")" '[12000,12000,false]'
req GET /api/storage/rebuild
eq "large: the status names the report file" "$CODE/$(j -c '[.candidate.assets, .candidate.report, .candidate.report_file, (.candidate.report_bytes > 1048576)]')" \
  '200/[12000,null,"catalog/rebuild/report.json",true]'
req POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}"
waitjob "$(j .job_id)"
req GET /api/status
eq "large: the library" "$(j -c '[.library.library_id, .library.assets]')" "[\"$LIB4\",12000]"
stop
eq "large: integrity" "$(sql 'PRAGMA integrity_check')" ok

echo "state_rebuild.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
