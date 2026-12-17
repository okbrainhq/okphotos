#!/bin/sh
# native/tests/reconcile.sh - adopt repairs, sidecar reconcile and the catalog rebuild of the native
# storage engine (native/st_adopt.c, st_sidecar.c, st_verify.c, st_rebuild*.c; native/RECONCILE.md).
#
#   BIN=/abs/build/okphotos-native sh native/tests/reconcile.sh     (from the repository root;
#                                                                    `make native-check` does this)
#
# Runs the real daemon on fresh roots made by "$BIN" init under one mktemp -d directory in $TMPDIR
# (native-check: below build/), with synthetic originals only (okphotoctl's chart, mkdng's DNGs,
# bytes made here): adopt of unknown files with and without sidecars, duplicates, misplaced files
# (same bytes: re-pointed; other bytes: never re-pointed), interrupted adopt operations, sidecar
# checks and the takeover of newer sidecars after a restore, the rebuild with its report and
# candidate, its refusals, and the staged install (storage_rebuild_recover, driven by a small C
# program compiled here against the SDK headers) including interrupted and tampered installs.
# Every check compares root files before and after: nothing on a root is written by any of it.
# Catalog rows are seeded with the sqlite3 CLI only while the daemon is stopped.
# Needs curl, jq, sqlite3, sha256sum, cc, build/okphotoctl (make core) and the SDK headers
# (in-tree third_party/okcore/<os>-<arch>/ by default, override NATIVE_SDK or OKCORE_SDK). No network beyond 127.0.0.1. KEEP=1 keeps the scratch.
set -u
. "$(dirname "$0")/lib/compat.sh"

here=$(cd "$(dirname "$0")/../.." && pwd) || exit 2
cd "$here" || exit 2
die() { echo "reconcile.sh: $*" >&2; exit 2; }
BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || die "$BIN is not executable"
for c in curl jq sqlite3 sha256sum cc; do command -v "$c" >/dev/null || die "$c not found"; done
[ "$(id -u)" != 0 ] || die "run as a normal user"
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"
SDK=$(sh "$here/third_party/okcore/resolve-sdk.sh" --path) || die "cannot resolve OkCore SDK (NATIVE_SDK=...)"
[ -f "$SDK/include/ok/ok.h" ] || die "no OkCore SDK headers at $SDK (NATIVE_SDK=...)"

W=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-reconcile.XXXXXX") || exit 2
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
check() { _d=$1; shift; CHECKS=$((CHECKS + 1)); if "$@"; then :; else FAILS=$((FAILS + 1)); echo "FAIL: $_d" >&2; fi; }
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }

start() {
  : > "$W/url"
  "$BIN" --root "$1" --port 0 > "$W/url" 2>> "$W/server.log" &
  PID=$!
  _i=0
  while [ ! -s "$W/url" ]; do
    _i=$((_i + 1)); [ $_i -gt 200 ] && die "the daemon printed no URL: $(tail -5 "$W/server.log")"
    kill -0 "$PID" 2>/dev/null || die "the daemon ended at start: $(tail -5 "$W/server.log")"
    sleep 0.05
  done
  URL=$(head -1 "$W/url"); URL=${URL%/}
}
stop() {
  [ -n "$PID" ] || return 0
  kill "$PID" 2>/dev/null; wait "$PID"; _st=$?
  CHECKS=$((CHECKS + 1))
  [ "$_st" = 0 ] || { FAILS=$((FAILS + 1)); echo "FAIL: SIGTERM ended the daemon with status $_st" >&2; tail -20 "$W/server.log" >&2; }
  PID=
}
req() {
  _m=$1 _p=$2; shift 2
  : > "$W/body"
  ST=$(curl -sS --max-time 60 -o "$W/body" -w '%{http_code}' -X "$_m" -H 'X-OKPhotos: 1' "$@" "$URL$_p" 2>> "$W/curl.err") || ST=000
}
get() { req GET "$1"; }
send() { req "$1" "$2" -H 'Content-Type: application/json' --data-binary "$3"; }
j() { jq -r "$1" "$W/body" 2>/dev/null; }
expect() {
  _d=$1 _s=$2; shift 2
  _ok=1
  [ "$ST" = "$_s" ] || _ok=0
  for _e in "$@"; do
    if [ $_ok = 1 ] && ! jq -e "$_e" "$W/body" >/dev/null 2>&1; then _ok=0; echo "  failed: $_e" >&2; fi
  done
  CHECKS=$((CHECKS + 1))
  [ $_ok = 1 ] || { FAILS=$((FAILS + 1)); echo "FAIL: $_d (HTTP $ST): $(head -c 400 "$W/body")" >&2; }
}
wait_job() {
  _t=$(($(date +%s) + 120))
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(j '.job.state // empty')
    case $JSTATE in done|failed|cancelled) break;; esac
    [ "$(date +%s)" -gt $_t ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  cp "$W/body" "$W/job"
  jq -c '.job.result // (.job.progress.message // "" | sub("^result "; "") | fromjson?) // empty' "$W/body" > "$W/result" 2>/dev/null
}
rt() { jq -e "$1" "$W/result" >/dev/null 2>&1 || { echo "  result: $(head -c 400 "$W/result") job: $(head -c 300 "$W/job")" >&2; return 1; }; }
rv() { jq -r "$1" "$W/result" 2>/dev/null; }
jt() { jq -e "$1" "$2" >/dev/null 2>&1 || { echo "  $2: $(head -c 300 "$2" 2>/dev/null)" >&2; return 1; }; }
q() { sqlite3 -batch -cmd '.timeout 5000' "$DB" "$1"; }
ops_idle() {
  _t=$(($(date +%s) + 60))
  while [ "$(q "SELECT count(*) FROM ops WHERE state IN ('queued','running')")" != 0 ]; do
    [ "$(date +%s)" -gt $_t ] && { echo "  ops live: $(q "SELECT id, kind, step, state FROM ops WHERE state IN ('queued','running')")" >&2; return 1; }
    sleep 0.1
  done
}
sha() { sha256sum "$1" | cut -c1-64; }
# snapshot DIR...: every file below the tier roots with its hash (the roots' content)
snapshot() { (cd "$R/originals" && find . -type f ! -path '*/.okphotos/*' -print0 | sort -z | xargs -0 sha256sum) 2>/dev/null; }
render() { "$CTL" export "synthetic:$1" --out "$2" --quality 85 --metadata none --no-icc >/dev/null || die "okphotoctl export failed"; }
# sidecar FILE SHA META_REV RATING FLAG LABEL KEYWORDS_JSON EDIT_JSON [VERSION]
sidecar() {
  printf '{\n  "format": "okphotos-sidecar",\n  "version": %s,\n  "sha256": "%s",\n  "size": 0,\n  "name": "x",\n  "meta_rev": %s,\n  "marks": {"rating": %s, "flag": "%s", "label": "%s"},\n  "keywords": %s,\n  "edit_rev": 2,\n  "edit": %s,\n  "captured_at": null,\n  "captured_offset": null,\n  "imported_at": "2025-03-04T05:06:07+02:00",\n  "written_at": "2026-01-01T00:00:00Z",\n  "unknown_field": [1, 2]\n}\n' \
    "${9:-1}" "$2" "$3" "$4" "$5" "$6" "$7" "$8" > "$1"
}
apply_kinds() { # apply_kinds PLAN KINDS_JSON: applies and waits
  send POST /api/storage/apply "{\"plan_id\":\"$1\",\"kinds\":$2}"
  expect "apply $2" 202
  wait_job "$(j .job_id)"
  check "apply $2 done" eq "$JSTATE" done
  check "apply $2: ops ended" ops_idle
}
verify_both() {
  send POST /api/storage/verify '{"depth":"quick","roles":["working","picked"]}'
  expect "verify" 202
  wait_job "$(j .job_id)"
  check "verify done" eq "$JSTATE" done
}

IMG=$W/img
mkdir -p "$IMG"
cc -std=c11 -O1 -Icore/tests -o "$W/mkdng" native/tests/mkdng.c 2>> "$W/cc.log" || die "mkdng: $(tail -3 "$W/cc.log")"

# ==== a library with two tier roots ==============================================================
R=$W/root
DB=$R/state/catalog/okphotos.db
"$BIN" init --root "$R" >/dev/null 2>> "$W/server.log" || die "init failed"
LIB=$(sqlite3 -batch "$DB" "SELECT value FROM settings WHERE key = 'library_id'")
WR=$R/originals/w PR=$R/originals/p BK=$R/backup
mkdir -p "$WR" "$PR"
start "$R"
send PUT /api/storage/roots "{\"working\":\"$WR\",\"picked\":\"$PR\",\"backup\":\"$BK\",\"create_markers\":true}"
expect "roots set" 200 '.roots[0].state == "online"' '.roots[1].state == "online"'
for _p in $(j '.probe_jobs[].job_id'); do wait_job "$_p"; done

# ---- unknown files: adopt in place with and without sidecars ------------------------------------
render 320x240 "$IMG/a.jpg"; render 321x240 "$IMG/b.jpg"; render 322x240 "$IMG/c.jpg"; render 323x240 "$IMG/p.jpg"
render 324x240 "$IMG/n.jpg"; render 325x240 "$IMG/x.jpg"
"$W/mkdng" 64 64 7 "$IMG/x.dng" || die "mkdng failed"
mkdir -p "$WR/2026" "$PR/2026"
cp "$IMG/a.jpg" "$WR/2026/A.JPG"; cp "$IMG/b.jpg" "$WR/2026/B.JPG"; cp "$IMG/c.jpg" "$WR/2026/C.JPG"
cp "$IMG/p.jpg" "$PR/2026/P.JPG"; cp "$IMG/n.jpg" "$WR/2026/N.JPG"
cp "$IMG/x.jpg" "$WR/2026/X.JPG"; cp "$IMG/x.dng" "$WR/2026/X.DNG"
HA=$(sha "$IMG/a.jpg")
sidecar "$WR/2026/A.JPG.okp" "$(printf %s "$HA" | tr a-f A-F)" 4 3 none red '["k1", "K1 ", null, " "]' '{ "exposure" : 0.5,
  "note": "a b" }'
sidecar "$WR/2026/C.JPG.okp" "$(sha "$IMG/b.jpg")" 9 5 pick green '[]' null      # for other bytes
sidecar "$WR/2026/N.JPG.okp" "$(sha "$IMG/n.jpg")" 9 5 none none '[]' null 2     # a newer format
printf 'top' > "$WR/top.JPG"
: > "$WR/2026/E.JPG"
printf 'mac' > "$WR/2026/.DS_Store"
printf '{}' > "$WR/2026/ghost.JPG.okp"
BEFORE=$(snapshot)
verify_both
check "unknown files found" rt '.findings.unknown == 10 and (.findings.missing // 0) == 0 and (.plan_id | type) == "string"'
RPLAN=$(rv .plan_id)
get "/api/storage/plan/items?plan_id=$RPLAN&kind=adopt&limit=50"
expect "adopt items: originals in folders only" 200 '[.items[] | .src.path] | sort == ["2026/A.JPG","2026/B.JPG","2026/C.JPG","2026/N.JPG","2026/P.JPG","2026/X.DNG","2026/X.JPG"]'
check "no repair for the top, an empty file or a sidecar alone" eq "$(q "SELECT group_concat(src, ',') FROM (SELECT src FROM verify_findings WHERE finding = 'unknown' AND repair IS NULL ORDER BY src)")" "2026/E.JPG,2026/ghost.JPG.okp,top.JPG"
check "dot files are not the library's" eq "$(q "SELECT count(*) FROM verify_findings WHERE src LIKE '%DS_Store%'")" 0
apply_kinds "$RPLAN" '["adopt"]'
check "adopt ops done" eq "$(q "SELECT count(*) FROM ops WHERE kind = 'adopt' AND state = 'done' AND asset_id IS NOT NULL")" 7
check "adopted rows" eq "$(q "SELECT count(*) FROM assets")" 7
check "roots untouched by adopt" eq "$(snapshot)" "$BEFORE"
AID=$(q "SELECT id FROM assets WHERE stored_path = '2026/A.JPG'")
check "A: marks of its sidecar (as stored)" eq "$(q "SELECT rating, flag, label, meta_rev, sidecar_rev_stored, tier, want_tier FROM assets WHERE id = $AID")" "3|none|red|4|4|working|working"
check "A: edit compacted, edit_rev kept" eq "$(q "SELECT edit_json, edit_rev FROM assets WHERE id = $AID")" '{"exposure":0.5,"note":"a b"}|2'
check "A: keywords trimmed, folded once" eq "$(q "SELECT group_concat(k.name) FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id WHERE ak.asset_id = $AID")" k1
check "A: edit history from sidecar" eq "$(q "SELECT rev, label FROM edit_history WHERE asset_id = $AID")" "2|From sidecar"
check "A: imported_at from the sidecar in UTC" eq "$(q "SELECT imported_at, local_state, source_path, import_id IS NULL FROM assets WHERE id = $AID")" "2025-03-04T03:06:07Z|none||1"
check "A: identity is the file's SHA-256" eq "$(q "SELECT hex(sha256) FROM assets WHERE id = $AID" | tr A-F a-f)" "$HA"
check "B: defaults without a sidecar" eq "$(q "SELECT rating, flag, label, meta_rev, sidecar_rev_stored FROM assets WHERE stored_path = '2026/B.JPG'")" "0|none|none|0|0"
check "C: a sidecar for other bytes is not used" eq "$(q "SELECT rating, flag, meta_rev FROM assets WHERE stored_path = '2026/C.JPG'")" "0|none|0"
check "N: a newer sidecar format is not used" eq "$(q "SELECT rating, meta_rev FROM assets WHERE stored_path = '2026/N.JPG'")" "0|0"
check "P: in the picked root without a sidecar: pick" eq "$(q "SELECT tier, flag, want_tier, meta_rev, sidecar_rev_stored FROM assets WHERE stored_path = '2026/P.JPG'")" "picked|pick|picked|1|0"
check "RAW+JPEG stacked, RAW on top" eq "$(q "SELECT group_concat(kind || ':' || stack_top, ',') FROM (SELECT kind, stack_top FROM assets WHERE name LIKE 'X.%' AND stack_id IS NOT NULL ORDER BY kind)")" "jpeg:0,raw:1"
check "renditions of an adopted photo" test -s "$R/cache/thumbs/$(printf %s "$HA" | cut -c1-2)/$(printf %s "$HA" | cut -c3-4)/$HA-0.jpg"
check "folder created" eq "$(q "SELECT path FROM folders")" 2026
send POST /api/storage/apply "{\"plan_id\":\"$RPLAN\",\"kinds\":[\"adopt\"]}"; expect "adopt applied once" 409 '.error == "plan_empty"'

# ---- the sidecars of the adopted copies -----------------------------------------------------------
verify_both
check "after adopt: one stale sidecar (other bytes), nothing unknown adopted twice" rt '.findings.sidecar_stale == 1 and .findings.unknown == 3'
check "stale sidecar finding names the sidecar" eq "$(q "SELECT dst_root, dst, detail FROM verify_findings WHERE finding = 'sidecar_stale' AND run_id = (SELECT max(id) FROM verify_runs)")" "working|2026/C.JPG.okp|the sidecar is other_file"
check "stale sidecar: the plan rewrites it" eq "$(q "SELECT sidecar_rev_stored FROM assets WHERE stored_path = '2026/C.JPG'")" 1
check "a newer format is reported and skipped, never rewritten" eq "$(q "SELECT sidecar_rev_stored FROM assets WHERE stored_path = '2026/N.JPG'")" 0
check "verify wrote nothing on a root" eq "$(snapshot)" "$BEFORE"

# ---- a duplicate is never catalogued twice ------------------------------------------------------
cp "$IMG/a.jpg" "$WR/2026/A-copy.JPG"
verify_both
P2=$(rv .plan_id)
apply_kinds "$P2" '["adopt"]'
DOP=$(q "SELECT id FROM ops WHERE kind = 'adopt' AND src = '2026/A-copy.JPG'")
check "duplicate: op done without an asset" eq "$(q "SELECT state, asset_id IS NULL FROM ops WHERE id = $DOP")" "done|1"
check "duplicate: no new row" eq "$(q "SELECT count(*) FROM assets")" 7
check "duplicate: the file stays" eq "$(sha "$WR/2026/A-copy.JPG")" "$HA"
rm "$WR/2026/A-copy.JPG"

# ---- misplaced: same bytes re-pointed; other bytes never; back in place: skipped ------------------
BID=$(q "SELECT id FROM assets WHERE stored_path = '2026/B.JPG'")
mkdir -p "$WR/2027" && mv "$WR/2026/B.JPG" "$WR/2027/B.JPG"
CID=$(q "SELECT id FROM assets WHERE stored_path = '2026/C.JPG'")
mkdir -p "$WR/2028" && mv "$WR/2026/C.JPG" "$WR/2028/C.JPG" && mv "$WR/2026/C.JPG.okp" "$WR/2028/C.JPG.okp"
verify_both
check "misplaced found" rt '.findings.misplaced == 2'
P3=$(rv .plan_id)
mv "$WR/2028/C.JPG" "$WR/2026/C.JPG"    # C is back where the catalog records it before the apply
apply_kinds "$P3" '["adopt"]'
check "B re-pointed (same asset, same bytes)" eq "$(q "SELECT tier, stored_path, id FROM assets WHERE id = $BID")" "working|2027/B.JPG|$BID"
check "B op done" eq "$(q "SELECT state FROM ops WHERE kind = 'adopt' AND asset_id = $BID AND src = '2027/B.JPG'")" done
check "C back in place: skipped, nothing re-pointed" eq "$(q "SELECT o.state || '|' || a.stored_path FROM ops o JOIN assets a ON a.id = o.asset_id WHERE o.kind = 'adopt' AND o.asset_id = $CID ORDER BY o.id DESC LIMIT 1")" "skipped|2026/C.JPG"
mv "$WR/2028/C.JPG.okp" "$WR/2026/C.JPG.okp"
# other bytes with the name and size of a missing asset: never re-pointed to it
NID=$(q "SELECT id FROM assets WHERE stored_path = '2026/N.JPG'")
NSIZE=$(wc -c < "$WR/2026/N.JPG")
rm "$WR/2026/N.JPG" "$WR/2026/N.JPG.okp"
mkdir -p "$WR/2029" && head -c "$NSIZE" /dev/zero | tr '\0' 'z' > "$WR/2029/N.JPG"
verify_both
check "misplaced other bytes found" rt '.findings.misplaced == 1'
P4=$(rv .plan_id)
apply_kinds "$P4" '["adopt"]'
check "other bytes: the missing asset stays where it was" eq "$(q "SELECT stored_path FROM assets WHERE id = $NID")" "2026/N.JPG"
check "other bytes: catalogued as their own asset" eq "$(q "SELECT count(*) FROM assets WHERE stored_path = '2029/N.JPG' AND id <> $NID")" 1
rm "$WR/2029/N.JPG"
stop
q "DELETE FROM assets WHERE stored_path = '2029/N.JPG'; UPDATE assets SET stored_path = '2026/N.JPG' WHERE id = $NID"
cp "$IMG/n.jpg" "$WR/2026/N.JPG"

# ---- interrupted adopt operations replay without a second row ------------------------------------
render 326x240 "$WR/2026/Y.JPG"
TS="'2026-12-16T00:00:00Z'"
q "INSERT INTO ops (kind, src_root, src, step, state, attempts, created_at, updated_at)
     VALUES ('adopt', 'working', '2026/Y.JPG', 'adopt', 'running', 1, $TS, $TS),
            ('adopt', 'working', '2026/Y.JPG', 'adopt', 'running', 1, $TS, $TS),
            ('adopt', 'working', '2026/A.JPG', 'check', 'running', 1, $TS, $TS),
            ('adopt', 'working', '2026/gone.JPG', 'adopt', 'running', 1, $TS, $TS)"
start "$R"
check "replayed ops ended" ops_idle
check "Y catalogued once" eq "$(q "SELECT count(*) FROM assets WHERE stored_path = '2026/Y.JPG'")" 1
check "both replays done, same asset" eq "$(q "SELECT count(DISTINCT asset_id) || ':' || count(*) FROM ops WHERE src = '2026/Y.JPG' AND state = 'done'")" "1:2"
check "a known file: done with its asset" eq "$(q "SELECT state, asset_id FROM ops WHERE src = '2026/A.JPG' AND kind = 'adopt' ORDER BY id DESC LIMIT 1")" "done|$AID"
check "a file that went: failed source_missing" eq "$(q "SELECT state, json_extract(last_error, '\$.error') FROM ops WHERE src = '2026/gone.JPG'")" "failed|source_missing"

# ---- restore reconcile: newer sidecars are taken into the catalog ---------------------------------
stop
NOW=$(date -u +%Y-%m-%dT%H:%M:%SZ)
q "INSERT INTO settings(key, value) VALUES ('restore.reconcile_needed', json_object('snapshot', 'test', 'restored_at', '$NOW',
     'baseline', json_object('ops', (SELECT ifnull(max(id),0) FROM ops), 'imports', 0,
       'verify_runs', (SELECT ifnull(max(id),0) FROM verify_runs), 'assets', (SELECT max(id) FROM assets))))"
q "UPDATE ops SET state = 'failed' WHERE state NOT IN ('done','failed','skipped','cancelled')"
sidecar "$WR/2026/A.JPG.okp" "$HA" 6 5 none blue '["k2"]' '{"exposure":1}'
rm "$WR/top.JPG" "$WR/2026/E.JPG" "$WR/2026/ghost.JPG.okp"   # findings would keep the reconcile held
VB=$(q "SELECT ifnull(max(id), 0) FROM verify_runs")
BEFORE=$(snapshot)
start "$R"
_t=$(($(date +%s) + 60))
while [ "$(q "SELECT count(*) FROM verify_runs WHERE id > $VB AND state IN ('done','failed')")" = 0 ] && [ "$(date +%s)" -le $_t ]; do sleep 0.1; done
check "the reconcile verify ran" eq "$(q "SELECT depth, state, roles FROM verify_runs WHERE id > $VB")" "quick|done|picked,working"
check "A took its newer sidecar" eq "$(q "SELECT rating, label, meta_rev, sidecar_rev_stored, edit_json FROM assets WHERE id = $AID")" '5|blue|6|6|{"exposure":1}'
check "A: keywords replaced" eq "$(q "SELECT group_concat(k.name) FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id WHERE ak.asset_id = $AID")" k2
check "A: edit history grew" eq "$(q "SELECT count(*) FROM edit_history WHERE asset_id = $AID")" 2
check "sidecars_applied reported" grep -q '"sidecars_applied":1' "$W/server.log"
check "reconcile cleared by a clean verify of both roots" eq "$(q "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 0
check "reconcile wrote nothing on a root" eq "$(snapshot)" "$BEFORE"
printf 'top' > "$WR/top.JPG"
: > "$WR/2026/E.JPG"

# ---- rebuild: refusals ------------------------------------------------------------------------------
send POST /api/storage/rebuild '{"working":"/tmp"}';            expect "outside the root" 400 '.error == "root_invalid"' '.reason == "outside_root"' '.param == "working"'
send POST /api/storage/rebuild "{\"working\":\"$WR\",\"picked\":\"$WR\"}"; expect "overlap" 400 '.reason == "overlap"'
mkdir -p "$R/originals/bare" "$R/originals/foreign/.okphotos"
printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"picked","created_at":"2026-01-01T00:00:00Z"}\n' \
  0123456789abcdef0123456789abcdef > "$R/originals/foreign/.okphotos/root.json"
send POST /api/storage/rebuild "{\"picked\":\"$R/originals/bare\"}";    expect "marker_missing" 409 '.roles == ["picked"]'
send POST /api/storage/rebuild "{\"picked\":\"$R/originals/foreign\"}"; expect "root_foreign" 409 '.error == "root_foreign"'
send POST /api/storage/rebuild "{\"picked\":\"$R/originals/none\"}";    expect "offline" 503 '.root == "picked"'
send POST /api/storage/rebuild '{"x":1}';                        expect "unknown field" 400 '.param == "x"'
send POST /api/storage/rebuild/install '{}';                     expect "install needs rebuild_id" 400 '.param == "rebuild_id"'
send POST /api/storage/rebuild/install '{"rebuild_id":"rb_x","replace":true}'; expect "unknown rebuild" 404 '.error == "rebuild_not_found"'
check "refusals created no candidate" test ! -e "$R/state/catalog/rebuild/candidate.db"

# ---- rebuild: the candidate and its report ------------------------------------------------------------
cp "$IMG/p.jpg" "$WR/2026/P.JPG"                 # the same bytes in both tiers: one asset, one duplicate
render 400x300 "$PR/2026/b.jpg"                  # picked, no sidecar
render 401x300 "$PR/2026/x.jpg"                  # clashes with working 2026/X.JPG (case-insensitively): x-2.jpg
# a stale candidate a killed rebuild left: never installable, removed by the next rebuild
mkdir -p "$R/state/catalog/rebuild" && printf 'junk' > "$R/state/catalog/rebuild/candidate.db"
send POST /api/storage/rebuild/install '{"rebuild_id":"rb_x","replace":true}'; expect "an unfinished candidate is not installable" 404
BEFORE=$(snapshot)
ASSETS_BEFORE=$(q "SELECT count(*) || ':' || ifnull(sum(meta_rev), 0) FROM assets")
send POST /api/storage/rebuild '{}';  expect "rebuild" 202
wait_job "$(j .job_id)"
check "rebuild done" eq "$JSTATE" done
RID=$(rv .rebuild_id)
check "rebuild id" eq "$(printf %s "$RID" | grep -cE '^rb_[0-9]{8}T[0-9]{6}\.[0-9]{3}Z$')" 1
RB=$R/state/catalog/rebuild
REP=$RB/report.json
CAND=$RB/candidate.db
check "report written" jt ".rebuild_id == \"$RID\" and .library_id == \"$LIB\"" "$REP"
NFILES=$(cd "$R/originals" && find w p -type f ! -path '*/.okphotos/*' ! -name '.*' ! -iname '*.okp' | wc -l | tr -d ' ')
check "report: counts match the candidate" eq "$(jq -r '[.assets, .by_tier.working, .by_tier.picked] | join(",")' "$REP")" \
  "$(sqlite3 "$CAND" "SELECT count(*) || ',' || sum(tier = 'working') || ',' || sum(tier = 'picked') FROM assets")"
check "report: every file accounted for" eq "$(jq -r '.assets + (.duplicates | length) + (.failed | length) + ([.damaged[] | select(.asset_id == null)] | length)' "$REP")" "$NFILES"
check "report: the duplicate is the working copy (P is in picked without a sidecar)" jt '.duplicates == [{"path":"2026/P.JPG","reason":"same bytes as picked:2026/P.JPG","root":"working"}]' "$REP"
check "report: renamed" jt '.renamed | length == 1 and .[0].reason == "catalogued as x-2.jpg" and .[0].root == "picked"' "$REP"
check "report: failed (top of the root)" jt '[.failed[] | .path] == ["top.JPG"]' "$REP"
check "report: damaged (empty)" jt '[.damaged[] | select(.reason == "empty: not catalogued") | .path] == ["2026/E.JPG"]' "$REP"
check "report: sidecar used and edited" jt '.sidecars_used == 1 and .edited == 1 and .stacks == 1 and .folders == 2' "$REP"
check "report: no_sidecar reasons" jt '[.no_sidecar[] | select(.path == "2026/N.JPG") | .reason] == ["no sidecar"]' "$REP"
check "report: not_recovered" jt '.not_recovered | length == 12' "$REP"
check "candidate: A from its sidecar" eq "$(sqlite3 "$CAND" "SELECT rating, label, meta_rev, sidecar_rev_stored, edit_json FROM assets WHERE stored_path = '2026/A.JPG'")" '5|blue|6|6|{"exposure":1}'
check "candidate: picked without a sidecar is a pick" eq "$(sqlite3 "$CAND" "SELECT tier, flag, want_tier FROM assets WHERE stored_path = '2026/P.JPG'")" "picked|pick|picked"
check "candidate: settings of a rebuilt catalog" eq "$(sqlite3 "$CAND" "SELECT group_concat(key) FROM (SELECT key FROM settings ORDER BY key)")" "library_id,root.backup,root.picked,root.working"
check "candidate: library id" eq "$(sqlite3 "$CAND" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
check "candidate: same schema as the catalog" eq "$(sqlite3 "$CAND" "SELECT type, name, sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' ORDER BY type, name" | sha256sum)" \
  "$(q "SELECT type, name, sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' ORDER BY type, name" | sha256sum)"
check "candidate: migrations recorded" eq "$(sqlite3 "$CAND" "SELECT group_concat(sha256) FROM schema_migrations")" "$(q "SELECT group_concat(sha256) FROM schema_migrations")"
check "candidate: integrity, private" eq "$(sqlite3 "$CAND" 'PRAGMA integrity_check')$(st_mode "$CAND")" ok600
check "candidate: the clash renamed in the catalog, the file kept" eq "$(sqlite3 "$CAND" "SELECT name, stored_path, want_path FROM assets WHERE tier = 'picked' AND stored_path = '2026/x.jpg'")" "x-2.jpg|2026/x.jpg|2026/x-2.jpg"
check "candidate: RAW+JPEG stack" eq "$(sqlite3 "$CAND" "SELECT count(*) FROM assets WHERE stack_id IS NOT NULL")" 2
check "rebuild wrote nothing on a root" eq "$(snapshot)" "$BEFORE"
check "rebuild left the library unchanged" eq "$(q "SELECT count(*) || ':' || ifnull(sum(meta_rev), 0) FROM assets")" "$ASSETS_BEFORE"
check "rebuild.json records the candidate's hash" eq "$(jq -r .sha256 "$RB/rebuild.json")" "$(sha "$CAND")"

# ---- install: refusals over HTTP (this build stages only with the start-up hook) ----------------------
send POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\"}";               expect "library exists" 409 '.error == "library_exists"'
send POST /api/storage/rebuild/install "{\"rebuild_id\":\"$RID\",\"replace\":true}"
expect "install staged (main.c runs the start-up hook)" 202
wait_job "$(j .job_id)"
check "install job staged it" rt ".staged == true and .rebuild_id == \"$RID\""
check "writes refused once staged" sh -c "curl -s -o /dev/null -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data '{\"path\":null}' $URL/api/storage/temp | grep -q 503"
stop
# A restore pending beside the staged install: neither is installed, the daemon does not start.
SNAPD="$R/state/snapshots"; mkdir -p "$SNAPD"; chmod 700 "$SNAPD"
printf '{}' > "$SNAPD/restore.json"
CAT_SHA=$(sha "$R/state/catalog/okphotos.db")
timeout 30 "$BIN" --root "$R" --port 0 > "$W/conflict.out" 2> "$W/conflict.err" &
CPID=$!; CRC=0; wait "$CPID" || CRC=$?
check "restore + rebuild install both pending: the daemon refuses to start" test "$CRC" -ne 0
check "  and says why" grep -q "both a restore" "$W/conflict.err"
check "  nothing installed: catalog unchanged, both journals kept" sh -c "[ \"\$(sha256sum < '$R/state/catalog/okphotos.db' | cut -c1-64)\" = '$CAT_SHA' ] && [ -e '$RB/install.json' ] && [ -e '$SNAPD/restore.json' ]"
rm -f "$SNAPD/restore.json"
# The real start installs the staged candidate (storage_rebuild_recover from main.c); the state
# is put back afterwards for the driven cases below.
rm -rf "$W/catalog.keep"; cp -a "$R/state/catalog" "$W/catalog.keep"
CAND_SHA=$(sha "$CAND")
start "$R"
check "restart installed the rebuilt catalog" sh -c "[ ! -e '$RB/install.json' ] && [ ! -e '$CAND' ] && ls '$R/state/catalog' | grep -q '^okphotos.db.replaced-'"
check "  the installed catalog is the candidate" eq "$(q "SELECT count(*) FROM assets")" "$(sqlite3 "$W/catalog.keep/rebuild/candidate.db" 'SELECT count(*) FROM assets')"
get /api/status; expect "  and serves" 200 ".library.library_id == \"$LIB\""
stop
rm -rf "$R/state/catalog"; cp -a "$W/catalog.keep" "$R/state/catalog"
rm -f "$RB/install.json"   # the driver below stages its own
check "state put back" eq "$(sha "$CAND")" "$CAND_SHA"

# ---- the staged install (storage_rebuild_recover), driven directly ----------------------------------
cat > "$W/drv.c" <<'EOF'
#include "st_rebuild.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    static app a;
    a.root = argv[1];
    snprintf(a.library_id, sizeof a.library_id, "%s", argv[2]);
    return storage_rebuild_recover(&a) ? 1 : 0;
}
EOF
DRV_PLAT=-D_GNU_SOURCE
[ "$(uname -s)" = Darwin ] && DRV_PLAT=-D_DARWIN_C_SOURCE
cc -std=c11 "$DRV_PLAT" -I"$SDK/include" -Icore/include -Inative -o "$W/drv" "$W/drv.c" native/st_rebuild_install.c native/st_util.c \
  -lsqlite3 -pthread 2>> "$W/cc.log" || die "driver: $(tail -5 "$W/cc.log")"
CSHA=$(jq -r .sha256 "$RB/rebuild.json") CSIZE=$(jq -r .size "$RB/rebuild.json") CASSETS=$(jq -r .assets "$RB/rebuild.json")
check "rebuild.json complete" eq "$CSHA:$CSIZE:$CASSETS" "$(sha "$CAND"):$(wc -c < "$CAND" | tr -d ' '):$(jq -r .assets "$REP")"
stage() { # stage PHASE [REPLACED]: the journal the install job writes
  printf '{"format":"okphotos-native-rebuild-install","version":1,"phase":"%s","rebuild_id":"%s","library_id":"%s","sha256":"%s","size":%s,"assets":%s,"replaced":"%s","staged_at":"2026-12-16T00:00:00Z"}\n' \
    "$1" "$RID" "$LIB" "$CSHA" "$CSIZE" "$CASSETS" "${2:-}" > "$RB/install.json"
}
CAT=$R/state/catalog
OLDSUM=$(sha "$CAT/okphotos.db")
check "nothing staged: the driver does nothing" "$W/drv" "$R" "$LIB"
check "nothing staged: catalog unchanged" eq "$(sha "$CAT/okphotos.db")" "$OLDSUM"
# a tampered candidate is never installed
cp -p "$CAND" "$W/cand.keep"
printf x >> "$CAND"
stage staged
check "tampered: start allowed" "$W/drv" "$R" "$LIB"
check "tampered: not installed" eq "$(sha "$CAT/okphotos.db")" "$OLDSUM"
check "tampered: journal rejected" sh -c "ls '$RB' | grep -q '^install.rejected-.*\.json$' && test ! -e '$RB/install.json'"
cp -p "$W/cand.keep" "$CAND"
# a journal that cannot be read stops the start, nothing changes
printf '{"phase":' > "$RB/install.json"
check "unreadable journal: not starting" sh -c "! '$W/drv' '$R' '$LIB' 2> '$W/drv.log'"
check "unreadable journal: said why" grep -q "install.json cannot be read" "$W/drv.log"
check "unreadable journal: catalog unchanged" eq "$(sha "$CAT/okphotos.db")" "$OLDSUM"
# interrupted after the previous catalog was moved aside: completed forward
REPL=okphotos.db.replaced-20261216T000000Z
stage installing "$REPL"
mv "$CAT/okphotos.db" "$CAT/$REPL"
[ -e "$CAT/okphotos.db-wal" ] && mv "$CAT/okphotos.db-wal" "$CAT/$REPL-wal"
[ -e "$CAT/okphotos.db-shm" ] && mv "$CAT/okphotos.db-shm" "$CAT/$REPL-shm"
check "interrupted install: completed" "$W/drv" "$R" "$LIB"
check "interrupted install: the candidate is the catalog" eq "$(sha "$CAT/okphotos.db")" "$(sha "$W/cand.keep")"
check "interrupted install: the previous catalog kept" eq "$(sha "$CAT/$REPL")" "$OLDSUM"
check "interrupted install: journal gone" test ! -e "$RB/install.json" -a ! -e "$CAND"
check "a second run is a no-op" "$W/drv" "$R" "$LIB"
start "$R"
get /api/status; expect "the rebuilt catalog serves" 200
check "the rebuilt catalog's photos" eq "$(q "SELECT count(*) FROM assets")" "$(sqlite3 "$W/cand.keep" 'SELECT count(*) FROM assets')"
get /api/storage/plan; expect "plan after the rebuild" 200 '.kind == "sync"'
stop
# uncertain: neither the catalog nor the candidate is there -> the start stops, nothing is touched
mv "$CAT/okphotos.db" "$W/installed.db"
stage installing "$REPL"
: > "$W/drv.log"
check "uncertain: not starting" sh -c "! '$W/drv' '$R' '$LIB' 2> '$W/drv.log'"
check "uncertain: said why" grep -q "uncertain state (catalog missing, candidate missing" "$W/drv.log"
check "uncertain: nothing renamed" test -e "$CAT/$REPL" -a ! -e "$CAT/okphotos.db" -a -e "$RB/install.json"
mv "$W/installed.db" "$CAT/okphotos.db"
rm -f "$RB/install.json"

check "the daemon and the driver logged no fatal signal or sanitizer error" sh -c "! grep -Eq 'fatal signal|Sanitizer|runtime error' '$W/server.log' '$W/drv.log'"
echo "reconcile.sh: $CHECKS checks, $FAILS failed" >&2
[ "$FAILS" = 0 ]
