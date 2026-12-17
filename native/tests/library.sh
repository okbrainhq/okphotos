#!/usr/bin/env bash
# native/tests/library.sh - HTTP tests of the native library API (docs/API.md 4 and 5: the 24
# C2 routes of internal/server/routes.go) against a native daemon binary.
#
#   BIN=/path/to/daemon native/tests/library.sh
#
# Makes a fresh synthetic root with `"$BIN" init --root ...` (run from the repository root),
# seeds generated data into its catalog with the sqlite3 CLI
# (no photos, no user state, nothing outside the temporary root), starts
# `"$BIN" --root ROOT --port 0`, reads the URL from its first stdout line and checks answers
# against the contract and against oracle queries on the same catalog. Needs bash, sqlite3, curl,
# jq. TMPDIR chooses where the temporary root goes; KEEP=1 keeps it. Exit status 0 = all passed.
set -euo pipefail
. "$(dirname "$0")/lib/compat.sh"

: "${BIN:?BIN=/path/to/native/daemon is required}"
cd "$(dirname "$0")/../.."
for t in sqlite3 curl jq; do command -v "$t" >/dev/null || { echo "library.sh: $t is required" >&2; exit 2; }; done

W=$(mktemp -d "${TMPDIR:-/tmp}/okp-library-test.XXXXXX")
ROOT="$W/root"
DB="$ROOT/state/catalog/okphotos.db"
PID=
cleanup() {
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        for _ in $(seq 50); do kill -0 "$PID" 2>/dev/null || break; sleep 0.1; done
        kill -KILL "$PID" 2>/dev/null || true
    fi
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $W"; else rm -rf -- "$W"; fi
}
trap cleanup EXIT

"$BIN" init --root "$ROOT" >/dev/null
test -f "$DB" || { echo "library.sh: init made no catalog at $DB" >&2; exit 1; }

PASS=0 FAIL=0
fail() { FAIL=$((FAIL + 1)); echo "FAIL: $*" >&2; }
eq() { # name got want
    if [ "$2" == "$3" ]; then PASS=$((PASS + 1)); else fail "$1: got [$2] want [$3]"; fi
}
sql() { sqlite3 -bail "$DB" "$@"; }

STATUS= URL=
# req METHOD PATH [BODY [extra curl args...]]: sets STATUS, $W/body, $W/head
req() {
    local m=$1 p=$2 body=${3-}
    shift 2
    [ $# -gt 0 ] && shift
    local args=(-s --path-as-is -o "$W/body" -D "$W/head" -w '%{http_code}')
    if [ "$m" = HEAD ]; then args+=(-I); else args+=(-X "$m"); fi
    if [ "$m" != GET ] && [ "$m" != HEAD ]; then args+=(-H 'X-OKPhotos: 1'); fi
    if [ -n "$body" ]; then args+=(-H "Content-Type: ${CT:-application/json}" --data-binary "$body"); fi
    STATUS=$(curl "${args[@]}" "$@" "${URL}${p#/}") || STATUS=000
}
j() { jq -c "$1" "$W/body"; }
hdr() { tr -d '\r' <"$W/head" | awk -v n="$(echo "$1" | tr 'A-Z' 'a-z')" -F': ' 'tolower($1)==n{print $2}'; }
# expect NAME STATUS [ERROR_CODE [PARAM]]
expect() {
    eq "$1 status" "$STATUS" "$2"
    if [ $# -ge 3 ]; then eq "$1 error" "$(j .error)" "\"$3\""; fi
    if [ $# -ge 4 ]; then eq "$1 param" "$(j .param)" "\"$4\""; fi
}
oracle() { sql "SELECT json_group_array(id) FROM ($1)"; }

# ---- start the daemon ----------------------------------------------------------------------
"$BIN" --root "$ROOT" --port 0 >"$W/out" 2>"$W/err" &
PID=$!
for _ in $(seq 100); do
    URL=$(head -n1 "$W/out" 2>/dev/null || true)
    case "$URL" in http://127.0.0.1:*/) break ;; esac
    kill -0 "$PID" 2>/dev/null || { cat "$W/err" >&2; echo "library.sh: daemon exited" >&2; exit 1; }
    sleep 0.1
done
case "$URL" in http://127.0.0.1:*/) ;; *) echo "library.sh: no URL on the first stdout line" >&2; exit 1 ;; esac

# ---- the no_library gate (1.5), routing (1.1) -----------------------------------------------
if [ -z "$(sql "SELECT value FROM settings WHERE key = 'library_id'")" ]; then
    req GET /api/folders; expect "gate before a library" 409 no_library
    sql "INSERT INTO settings(key, value) VALUES('library_id', '00112233445566778899aabbccddeeff')"
fi
req PUT /api/folders '{}'; expect "PUT folders" 405 method_not_allowed
req GET /api/assets/keywords; expect "GET assets/keywords (literal wins)" 405 method_not_allowed
req DELETE /api/assets/5; expect "DELETE assets/{id}" 405 method_not_allowed
req POST /api/assets/ids '{}'; expect "POST assets/ids" 405 method_not_allowed

# ---- generated catalog (synthetic) ------------------------------------------------------------
sql <<'SQL'
BEGIN;
INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
 (1, NULL, '2026', '2026', '2026', '2026', '2026-12-01T00:00:00Z'),
 (2, 1, 'Kyoto', 'kyoto', '2026/Kyoto', '2026/kyoto', '2026-12-01T00:00:00Z'),
 (3, 2, 'day1', 'day1', '2026/Kyoto/day1', '2026/kyoto/day1', '2026-12-01T00:00:00Z'),
 (4, NULL, 'Misc', 'misc', 'Misc', 'misc', '2026-12-01T00:00:00Z'),
 (5, NULL, 'Empty', 'empty', 'Empty', 'empty', '2026-12-01T00:00:00Z');
WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 30),
k AS (SELECT n,
  CASE WHEN n % 10 = 7 THEN 'video' WHEN n % 10 = 8 THEN 'other' WHEN n % 3 = 0 THEN 'jpeg' ELSE 'raw' END AS kind,
  CASE WHEN n <= 10 THEN 2 WHEN n <= 20 THEN 3 WHEN n <= 28 THEN 4 ELSE 1 END AS folder_id,
  CASE n % 5 WHEN 1 THEN 'pick' WHEN 2 THEN 'reject' ELSE 'none' END AS flag,
  CASE WHEN n = 13 THEN 1 ELSE 0 END AS damaged,
  CASE n % 3 WHEN 0 THEN '' WHEN 1 THEN 'working' ELSE 'picked' END AS tier FROM s),
a AS (SELECT k.*, printf('IMG_%04d.%s', n, CASE kind WHEN 'raw' THEN 'DNG' WHEN 'jpeg' THEN 'JPG' WHEN 'video' THEN 'MOV' ELSE 'TIF' END) AS name,
  f.path AS fpath FROM k JOIN folders f ON f.id = k.folder_id)
INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top, captured_at, captured_offset,
  imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation, embedded_width, embedded_height,
  develop_reason, rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json, edit_updated_at, meta_rev, tier,
  stored_path, stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path, trashed_at)
SELECT n, sha3('okp-test-asset-' || n, 256), 1000 + n, kind, folder_id, name, lower(name),
  CASE WHEN n IN (1, 2) THEN 1 END, CASE WHEN n = 2 THEN 0 ELSE 1 END,
  CASE WHEN n % 5 = 0 THEN '' ELSE printf('2026-12-%02dT10:%02d:00', 1 + n % 4, n) END,
  CASE WHEN n = 1 THEN '+09:00' END, '2026-12-10T00:00:00Z', 'TESTMAKE',
  CASE n % 4 WHEN 0 THEN '' WHEN 1 THEN 'LEICA Q2' WHEN 2 THEN 'ILCE-7CM2' ELSE 'A,B\C' END,
  CASE WHEN n % 2 = 1 THEN 'SUMMILUX 28' ELSE '' END,
  CASE n % 4 WHEN 0 THEN 0 WHEN 1 THEN 100 WHEN 2 THEN 200 ELSE 800 END,
  1.0 / n, 1.7, 28 + (n % 3) * 0.25, 6000, 4000, 1 + n % 8,
  CASE WHEN kind = 'raw' THEN 1616 END, CASE WHEN kind = 'raw' THEN 1080 END,
  CASE kind WHEN 'jpeg' THEN 'jpeg' WHEN 'video' THEN 'video' WHEN 'other' THEN CASE WHEN n = 8 THEN 'tiff' ELSE 'other' END END,
  n % 6, flag, CASE n % 6 WHEN 0 THEN 'none' WHEN 1 THEN 'red' WHEN 2 THEN 'yellow' WHEN 3 THEN 'green' WHEN 4 THEN 'blue' ELSE 'purple' END,
  damaged, '/synthetic/card/' || name, CASE WHEN tier = '' THEN 'i_00001' END,
  CASE WHEN n = 4 THEN 2 ELSE 0 END, CASE WHEN n = 4 THEN '{"exposure":0.5}' END, CASE WHEN n = 4 THEN '2026-12-12T00:00:00Z' END,
  n % 4, tier, CASE WHEN tier = '' THEN '' WHEN n = 11 THEN 'old/' || name ELSE fpath || '/' || name END,
  CASE WHEN tier <> '' THEN '2026-12-10T01:00:00Z' END, CASE WHEN n % 7 = 0 THEN 0 ELSE n % 4 END,
  CASE WHEN tier = '' THEN 'inbox' ELSE 'cached' END,
  CASE WHEN flag = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END, fpath || '/' || name,
  CASE WHEN n = 9 THEN '2026-12-11T00:00:00Z' END
FROM a;
INSERT INTO keywords(id, name, name_fold, created_at) VALUES (1, 'temple', 'temple', '2026-12-01T00:00:00Z'), (2, 'Night', 'night', '2026-12-01T00:00:00Z');
INSERT INTO asset_keywords(keyword_id, asset_id) VALUES (1, 1), (1, 2), (1, 3), (2, 4);
INSERT INTO collections(id, name, name_fold, created_at, updated_at) VALUES (1, 'Portfolio', 'portfolio', '2026-12-01T00:00:00Z', '2026-12-01T00:00:00Z');
INSERT INTO collection_assets(collection_id, asset_id, added_at) VALUES (1, 1, '2026-12-01T00:00:00Z'), (1, 5, '2026-12-01T00:00:00Z');
INSERT INTO ops(id, kind, asset_id, step, state, created_at, updated_at) VALUES (1, 'promote', 10, 'copy', 'running', '2026-12-12T00:00:00Z', '2026-12-12T00:00:00Z');
INSERT INTO settings(key, value) VALUES ('config', '{"auto_demote":false}');
COMMIT;
SQL
sha() { sql "SELECT lower(hex(sha256)) FROM assets WHERE id = $1"; }

# ---- folders (4.2) ---------------------------------------------------------------------------
req GET /api/folders
expect "folders" 200
eq "folders: ids by path" "$(j '[.folders[].id]')" "$(oracle "SELECT id FROM folders ORDER BY path")"
eq "folders: total" "$(j .total)" "$(sql "SELECT count(*) FROM assets WHERE trashed_at IS NULL")"
eq "folders: count 2" "$(j '.folders[]|select(.id==2)|.count')" "$(sql "SELECT count(*) FROM assets WHERE folder_id = 2 AND trashed_at IS NULL")"
eq "folders: recursive 1" "$(j '.folders[]|select(.id==1)|.count_recursive')" "$(sql "SELECT count(*) FROM assets WHERE folder_id IN (1,2,3) AND trashed_at IS NULL")"
eq "folders: parent null" "$(j '.folders[]|select(.id==1)|.parent_id')" null
eq "folders: keys" "$(j 'keys')" '["folders","total"]'
req HEAD /api/folders; eq "HEAD folders" "$STATUS" 200
req GET '/api/folders?x=1'; expect "folders unknown query" 400 bad_request x
req POST /api/folders '{"op":"create","parent_id":null,"name":"New"}'
expect "create" 200
eq "create: folder" "$(j '[.folder.path,.folder.parent_id,.affected_assets,.folder.count]')" '["New",null,0,0]'
NEW=$(j .folder.id)
req POST /api/folders '{"op":"create","parent_id":null,"name":"nEW"}'; expect "create dup (case-insensitive)" 409 folder_exists
req POST /api/folders '{"op":"create","parent_id":2,"name":"sub"}'; eq "create below" "$(j .folder.path)" '"2026/Kyoto/sub"'
SUB=$(j .folder.id)
for bad in '""' '"a/b"' '"."' '".x"' '" x"' '"x "' '"a\u0001b"' '"a\u0085b"'; do
    req POST /api/folders "{\"op\":\"create\",\"parent_id\":null,\"name\":$bad}"; expect "name $bad" 400 bad_request name
done
req POST /api/folders '{"op":"create","name":"z"}'; expect "create without parent_id" 400 bad_request parent_id
eq "parent_id message" "$(j .message)" '"parent_id is required with op create (a folder id, or null for the top level)"'
req POST /api/folders '{"op":"create","id":1,"parent_id":null,"name":"z"}'; expect "create with id" 400 bad_request id
req POST /api/folders '{"name":"z"}'; expect "no op" 400 bad_request op
req POST /api/folders '{"op":"explode"}'; expect "bad op" 400 bad_request op
req POST /api/folders '{"op":"create","zzz":1}'; expect "unknown field" 400 bad_request zzz
req POST /api/folders '{"op":"create","parent_id":"x","name":"z"}'; expect "parent_id string" 400 bad_request parent_id
req POST /api/folders '{"op":1}'; expect "op wrong type" 400 bad_request op
req POST /api/folders '{"op":"create","parent_id":999,"name":"z"}'; expect "create under unknown" 404 folder_not_found
req POST /api/folders '{"op":' ; expect "invalid json" 400 invalid_json
req POST /api/folders '[1]'; expect "array body" 400 invalid_json
STATUS=$(curl -s -o "$W/body" -w '%{http_code}' -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' -H 'Content-Length: 0' "${URL}api/folders")
expect "empty body" 400 invalid_json
CT=text/plain req POST /api/folders '{"op":"create"}'; expect "content type" 415 unsupported_media_type
head -c 1100000 /dev/zero | tr '\0' ' ' >"$W/big"
STATUS=$(curl -s -o "$W/body" -w '%{http_code}' -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data-binary @"$W/big" "${URL}api/folders") || true
case "$STATUS" in 413) PASS=$((PASS + 1)) ;; *) fail "body over 1 MiB: got $STATUS want 413" ;; esac
req POST /api/folders '{"op":"rename","id":2,"name":"Osaka"}'
expect "rename" 200
eq "rename: affected (trashed included)" "$(j .affected_assets)" "$(sql "SELECT count(*) FROM assets WHERE folder_id IN (2,3)")"
eq "rename: subtree path" "$(sql "SELECT path || '|' || path_fold FROM folders WHERE id = 3")" "2026/Osaka/day1|2026/osaka/day1"
eq "rename: want_path" "$(sql "SELECT want_path FROM assets WHERE id = 15")" "2026/Osaka/day1/IMG_0015.JPG"
eq "rename: counts" "$(j '[.folder.count,.folder.count_recursive]')" "[$(sql "SELECT count(*) FROM assets WHERE folder_id = 2 AND trashed_at IS NULL"),$(sql "SELECT count(*) FROM assets WHERE folder_id IN (2,3) AND trashed_at IS NULL")]"
req POST /api/folders '{"op":"move","id":3,"parent_id":4}'
expect "move" 200
eq "move: path" "$(j .folder.path)" '"Misc/day1"'
eq "move: want_path" "$(sql "SELECT want_path FROM assets WHERE id = 15")" "Misc/day1/IMG_0015.JPG"
req POST /api/folders '{"op":"move","id":1,"parent_id":2}'; expect "move into descendant" 400 bad_request parent_id
req POST /api/folders '{"op":"move","id":3,"parent_id":3}'; expect "move into itself" 400 bad_request parent_id
req POST /api/folders "{\"op\":\"move\",\"id\":$SUB,\"parent_id\":null}"; eq "move to top" "$(j .folder.path)" '"sub"'
req POST /api/folders '{"op":"rename","id":4,"name":"new"}'; expect "rename to sibling name" 409 folder_exists
req POST /api/folders '{"op":"delete","id":5}'; expect "delete empty" 200; eq "delete: last state" "$(j .folder.name)" '"Empty"'
req POST /api/folders '{"op":"delete","id":4}'; expect "delete non-empty" 409 folder_not_empty
req POST /api/folders '{"op":"delete","id":999}'; expect "delete unknown" 404 folder_not_found
eq "delete: message" "$(j .message)" '"unknown folder 999"'

# ---- asset lists (4.3) -----------------------------------------------------------------------
DEFAULT="SELECT id FROM assets WHERE trashed = 0 AND stack_top = 1"
req GET /api/assets
expect "assets" 200
eq "assets: order" "$(j '[.items[].id]')" "$(oracle "$DEFAULT ORDER BY capture_day, captured_at, id")"
eq "assets: matched/total/next/query" "$(j '[.matched,.total,.next,.query]')" "[$(sql "SELECT count(*) FROM ($DEFAULT)"),$(sql "SELECT count(*) FROM ($DEFAULT)"),null,\"\"]"
eq "assets: keys" "$(j '.items[0]|keys_unsorted')" '["id","sha","kind","name","folder_id","size","captured_at","imported_at","model","lens","iso","shutter","aperture","focal","width","height","orientation","rating","flag","label","damaged","tier","want_tier","local","pending","edited","edit_rev","meta_rev","stack","embedded","develop","trashed_at"]'
req GET '/api/assets?limit=7&sort=name:desc'
ids=$(j '[.items[].id]'); next=$(jq -r .next "$W/body")
eq "page 1 counts" "$(j '[.matched != null, (.items|length)]')" '[true,7]'
all=$ids
while [ "$next" != null ]; do
    req GET "/api/assets?limit=7&sort=name:desc&after=$next"
    eq "page n: counts are null" "$(j '[.matched,.total]')" '[null,null]'
    all=$(jq -c -n --argjson a "$all" --argjson b "$(j '[.items[].id]')" '$a + $b')
    next=$(jq -r .next "$W/body")
done
eq "paging sort=name:desc" "$all" "$(oracle "$DEFAULT ORDER BY name COLLATE NOCASE DESC, id DESC")"
req GET '/api/assets?limit=4'
c1=$(jq -r .next "$W/body")
req GET "/api/assets?limit=4&sort=rating&after=$c1"; expect "cursor of another sort" 400 bad_request after
req GET '/api/assets?after=zz!'; expect "garbage cursor" 400 bad_request after
req GET "/api/assets?limit=4&after=$c1"; eq "cursor captured_at page 2" "$(j '[.items[].id]')" "$(sql "SELECT json_group_array(id) FROM (SELECT id FROM ($DEFAULT ORDER BY capture_day, captured_at, id) LIMIT 4 OFFSET 4)")"
req GET '/api/assets?sort=rating:desc'; eq "sort rating desc" "$(j '[.items[].id]')" "$(oracle "$DEFAULT ORDER BY rating DESC, id DESC")"
req GET '/api/assets?rating=ge%3A3&flag=none,pick'
eq "filter: canonical" "$(j .query)" '"rating=ge:3&flag=pick,none"'
eq "filter: matched" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND rating >= 3 AND flag IN ('pick','none'))")"
req GET '/api/assets?camera=A%5C%2CB%5C%5CC&camera=LEICA+Q2'
eq "camera escapes: query" "$(j .query)" '"camera=A%5C,B%5C%5CC,LEICA+Q2"'
eq "camera escapes: matched" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND model IN ('A,B\\C', 'LEICA Q2'))")"
req GET '/api/assets?camera='; eq "camera empty = no model" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND model = '')")"
req GET '/api/assets?q=IMG_001'; eq "q name" "$(j '[.items[].id]|sort')" "$(oracle "$DEFAULT AND instr(name_fold, 'img_001') > 0 ORDER BY id")"
req GET '/api/assets?q=+misc+'; eq "q folder path" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND folder_id IN (SELECT id FROM folders WHERE instr(path_fold, 'misc') > 0))")"
req GET '/api/assets?trashed=1'; eq "trashed=1" "$(j '[.items[].id]')" '[9]'
req GET '/api/assets?stacks=expand'; eq "stacks=expand total" "$(j .total)" "$(sql "SELECT count(*) FROM assets WHERE trashed = 0")"
req GET '/api/assets?tier=inbox&kind=jpeg'; eq "tier inbox" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND tier = '' AND kind = 'jpeg')")"
req GET '/api/assets?iso=100..200'; eq "iso range" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND iso BETWEEN 100 AND 200)")"
req GET '/api/assets?focal=28.250'; eq "focal canonical" "$(j .query)" '"focal=28.25"'; eq "focal" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND focal = 28.25)")"
req GET '/api/assets?folder=2&recursive=1'; eq "folder recursive" "$(j '[.matched,.total]')" "[$(sql "SELECT count(*) FROM ($DEFAULT AND folder_id IN (2))"),$(sql "SELECT count(*) FROM ($DEFAULT AND folder_id IN (2))")]"
req GET '/api/assets?folder=4&recursive=1&sort=name'; eq "folder recursive order" "$(j '[.items[].id]')" "$(oracle "$DEFAULT AND folder_id IN (3,4) ORDER BY name COLLATE NOCASE, id")"
req GET '/api/assets?keyword=1'; eq "keyword" "$(j '[.items[].id]|sort')" "$(oracle "$DEFAULT AND id IN (SELECT asset_id FROM asset_keywords WHERE keyword_id = 1) ORDER BY id")"
req GET '/api/assets?collection=1&pending=1'; eq "collection+pending" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND pending = 1 AND id IN (1,5))")"
req GET '/api/assets?edited=1'; eq "edited" "$(j '[.items[].id]')" '[4]'
req GET '/api/assets?damaged=1'; eq "damaged" "$(j '[.items[0].id,.items[0].damaged]')" '[13,"truncated"]'
req GET '/api/assets?from=2026-12-02&to=2026-12-03'; eq "dates" "$(j .matched)" "$(sql "SELECT count(*) FROM ($DEFAULT AND capture_day BETWEEN '2026-12-02' AND '2026-12-03')")"
for bad in rating=x flag= flag=pick,,none folder=999 'sort=name&sort=rating' from=2026-02-30 iso=5..1 iso=.. focal=1.2345 keyword=999 'q=%zz' stacks=all; do
    req GET "/api/assets?$bad"; expect "bad filter $bad" 400 bad_filter
done
req GET '/api/assets?from=2026-12-05&to=2026-12-01'; expect "to before from" 400 bad_filter to
req GET '/api/assets?zzz=1'; expect "unknown param" 400 bad_request zzz
req GET '/api/assets?limit=0'; expect "limit 0" 400 bad_request limit
req GET '/api/assets?limit=1001'; expect "limit 1001" 400 bad_request limit
req GET '/api/assets?limit=2&limit=3'; expect "limit twice" 400 bad_request limit
req GET '/api/assets/ids?sort=name'
eq "ids" "$(j .ids)" "$(oracle "$DEFAULT ORDER BY name COLLATE NOCASE, id")"
eq "ids keys" "$(j 'keys_unsorted')" '["ids","matched","total","query"]'
req GET '/api/assets/ids?limit=3'; expect "ids rejects limit" 400 bad_request limit
req POST /api/assets/batch '{"ids":[3,1,999,3]}'; expect "batch" 200; eq "batch order" "$(j '[.items[].id]')" '[3,1,3]'
req POST /api/assets/batch '{}'; expect "batch no ids" 400 bad_request ids
req POST /api/assets/batch '{"ids":[]}'; expect "batch empty" 400 bad_request ids
req POST /api/assets/batch '{"ids":[0]}'; expect "batch zero" 400 bad_request ids
req POST /api/assets/batch '{"ids":["1"]}'; expect "batch string id (element path, as encoding/json)" 400 bad_request ids.0
req POST /api/assets/batch '{"ids":[1.0]}'; expect "batch real id" 400 bad_request ids.0
req POST /api/assets/batch "{\"ids\":[$(seq_csv 1 1001)]}"; expect "batch 1001" 400 bad_request ids

# ---- detail ----------------------------------------------------------------------------------
req GET /api/assets/1
expect "detail" 200
eq "detail: kw/col/stack" "$(j '[.asset.keywords,.asset.collections,.asset.stack_members,.asset.stack]')" '[[{"id":1,"name":"temple"}],[{"id":1,"name":"Portfolio"}],[1,2],{"id":1,"top":true,"count":2}]'
eq "detail: fields" "$(j '[.asset.folder,.asset.captured_offset,.asset.import_id,.asset.sidecar_rev_stored,.asset.develop,.asset.embedded]')" '["2026/Osaka","+09:00",null,1,{"ok":true,"reason":null},{"width":1616,"height":1080}]'
eq "detail: sha" "$(j .asset.sha)" "\"$(sha 1)\""
req GET /api/assets/3; eq "float shutter 1/3" "$(jq -r '.asset.shutter' "$W/body")" 0.3333333333333333
eq "inbox detail" "$(j '[.asset.tier,.asset.stored_path,.asset.pending,.asset.develop]')" '["inbox",null,{"kind":"store","state":"queued","op_id":null},{"ok":false,"reason":"jpeg"}]'
grep -q '"shutter":0.3333333333333333,' "$W/body" && PASS=$((PASS + 1)) || fail "shutter bytes"
req GET /api/assets/10; eq "live op pending" "$(j .asset.pending)" '{"kind":"promote","state":"running","op_id":1}'
req GET /api/assets/11; eq "move pending" "$(j .asset.pending.kind)" '"move"'
req GET /api/assets/999; expect "detail unknown" 404 asset_not_found; eq "detail unknown ids" "$(j .ids)" '[999]'
req GET /api/assets/01; expect "detail id 01" 400 bad_request id

# ---- facets (4.4) ----------------------------------------------------------------------------
req GET /api/assets/facets
expect "facets" 200
eq "facets: keys" "$(j '.facets|keys_unsorted')" '["rating","flag","label","tier","kind","edited","damaged","pending","camera","lens","date","iso"]'
eq "facets: flag" "$(j '.facets.flag')" "$(sql "SELECT json_object('pick', sum(flag='pick'), 'none', sum(flag='none'), 'reject', sum(flag='reject')) FROM ($DEFAULT) d JOIN assets USING (id)")"
eq "facets: camera" "$(j '.facets.camera')" "$(sql "SELECT json_group_array(json_object('value', model, 'count', c)) FROM (SELECT model, count(*) c FROM assets WHERE trashed = 0 AND stack_top = 1 GROUP BY model ORDER BY model)")"
eq "facets: iso" "$(j '.facets.iso')" "$(sql "SELECT json_group_array(json_object('value', iso, 'count', c)) FROM (SELECT iso, count(*) c FROM assets WHERE trashed = 0 AND stack_top = 1 GROUP BY iso ORDER BY iso)")"
eq "facets: date" "$(j '.facets.date')" "$(sql "SELECT json_group_array(json_object('value', CASE WHEN d = '' THEN NULL ELSE d END, 'count', c)) FROM (SELECT capture_day d, count(*) c FROM assets WHERE trashed = 0 AND stack_top = 1 GROUP BY d ORDER BY d)")"
eq "facets: tier zeroes" "$(j '.facets.kind|keys_unsorted')" '["raw","jpeg","video","other"]'
req GET '/api/assets/facets?flag=pick&kind=raw'
eq "facet ignores own: flag" "$(j '.facets.flag')" "$(sql "SELECT json_object('pick', sum(flag='pick'), 'none', sum(flag='none'), 'reject', sum(flag='reject')) FROM assets WHERE trashed = 0 AND stack_top = 1 AND kind = 'raw'")"
eq "facet ignores own: kind.raw" "$(j '.facets.kind.raw')" "$(sql "SELECT count(*) FROM assets WHERE trashed = 0 AND stack_top = 1 AND flag = 'pick' AND kind = 'raw'")"
eq "facets matched" "$(j .matched)" "$(sql "SELECT count(*) FROM assets WHERE trashed = 0 AND stack_top = 1 AND flag = 'pick' AND kind = 'raw'")"
req GET '/api/assets/facets?fields=date,rating&sort=name'; eq "facets fields order" "$(j '.facets|keys_unsorted')" '["rating","date"]'
req GET '/api/assets/facets?fields=bogus'; expect "facets bad field" 400 bad_request fields

# ---- marks (4.5) -----------------------------------------------------------------------------
sql "UPDATE assets SET rating = 0, flag = 'none', want_tier = 'working' WHERE id = 5"
rev5=$(sql "SELECT meta_rev FROM assets WHERE id = 5")
req POST /api/assets/marks '{"ids":[5],"rating":3}'
expect "R1 stars pick" 200
eq "R1" "$(j '[.changed,.assets[0].rating,.assets[0].flag,.assets[0].want_tier,.assets[0].prev]')" '[1,3,"pick","picked",{"rating":0,"flag":"none","label":"purple"}]'
eq "R1 meta_rev" "$(sql "SELECT meta_rev FROM assets WHERE id = 5")" "$((rev5 + 1))"
eq "marks keys" "$(j '.assets[0]|keys_unsorted')" '["id","rating","flag","label","damaged","meta_rev","tier","want_tier","pending","prev"]'
req POST /api/assets/marks '{"ids":[5],"rating":0}'; eq "R2 sticky" "$(j '[.assets[0].rating,.assets[0].flag]')" '[0,"pick"]'
req POST /api/assets/marks '{"ids":[5],"flag":"none"}'; eq "R3 unpick" "$(j '[.assets[0].flag,.assets[0].want_tier]')" '["none","working"]'
req POST /api/assets/marks '{"ids":[5],"flag":"none"}'; eq "unchanged write" "$(j '[.changed,.assets[0].meta_rev]')" "[0,$(sql "SELECT meta_rev FROM assets WHERE id = 5")]"
sql "UPDATE assets SET rating = 4, flag = 'none', want_tier = 'working' WHERE id = 5"
req POST /api/assets/marks '{"ids":[5],"rating_delta":-1}'; eq "[ lowers, no pick" "$(j '[.assets[0].rating,.assets[0].flag]')" '[3,"none"]'
req POST /api/assets/marks '{"ids":[5],"rating_delta":1}'; eq "] raises, picks" "$(j '[.assets[0].rating,.assets[0].flag]')" '[4,"pick"]'
req POST /api/assets/marks '{"items":[{"id":5,"rating":0,"flag":"none"}]}'; eq "undo items" "$(j '[.assets[0].rating,.assets[0].flag,.assets[0].prev.rating]')" '[0,"none",4]'
req POST /api/assets/marks '{"ids":[13],"rating":5}'; eq "damaged never picked tier" "$(j '[.assets[0].flag,.assets[0].want_tier,.assets[0].damaged]')" '["pick","working","truncated"]'
req POST /api/assets/marks '{"ids":[1],"label":"red"}'; eq "with_stack" "$(j '[.assets[].id]')" '[1,2]'
req POST /api/assets/marks '{"ids":[1],"label":"blue","with_stack":false}'; eq "without stack" "$(j '[.assets[].id]')" '[1]'
req POST /api/assets/marks '{"ids":[5],"items":[]}'; expect "ids and items" 400 bad_request items
req POST /api/assets/marks '{}'; expect "neither" 400 bad_request ids
req POST /api/assets/marks '{"ids":[5]}'; expect "no change" 400 bad_request rating
req POST /api/assets/marks '{"ids":[5],"rating":6}'; expect "rating 6" 400 bad_request rating
req POST /api/assets/marks '{"ids":[5],"rating_delta":2}'; expect "delta 2" 400 bad_request rating_delta
req POST /api/assets/marks '{"ids":[5],"rating":1,"rating_delta":1}'; expect "rating+delta" 400 bad_request rating_delta
req POST /api/assets/marks '{"ids":[5],"flag":"maybe"}'; expect "bad flag" 400 bad_request flag
req POST /api/assets/marks '{"items":[{"id":5,"rating_delta":1}]}'; expect "delta in items" 400 bad_request items.rating_delta
req POST /api/assets/marks '{"items":[{"id":5,"x":1}]}'; expect "unknown in item" 400 bad_request items.x
req POST /api/assets/marks '{"items":[{"id":5,"rating":"1"}]}'; expect "item wrong type" 400 bad_request items.rating
req POST /api/assets/marks '{"items":[{"rating":1}]}'; expect "item no id" 400 bad_request items.id
req POST /api/assets/marks '{"items":[{"id":5,"rating":1}],"with_stack":true}'; expect "with_stack in items" 400 bad_request with_stack
req POST /api/assets/marks '{"items":[{"id":5}]}'; expect "item without change" 400 bad_request items
before=$(sql "SELECT group_concat(meta_rev) FROM assets WHERE id IN (5,6)")
req POST /api/assets/marks '{"ids":[5,6,998,999],"rating":2}'; expect "unknown ids" 404 asset_not_found; eq "unknown ids list" "$(j .ids)" '[998,999]'
eq "nothing applied" "$(sql "SELECT group_concat(meta_rev) FROM assets WHERE id IN (5,6)")" "$before"
req POST /api/assets/marks '{"ids":[5,5],"rating":2}'; expect "duplicate ids" 400 bad_request ids

# ---- virtual copies, trash, move, duplicate (4.6) ---------------------------------------------
req POST /api/assets/virtual-copy '{"ids":[10]}'
expect "virtual copy" 200
VC1=$(j '.assets[0].id')
eq "vc 1" "$(j '[.assets[0].copy_of,.assets[0].copy_name,.assets[0].name,.assets[0].pending,.assets[0].tier]')" '[10,"Copy 1","IMG_0010 (Copy 1).DNG",null,"working"]'
eq "vc sha differs" "$(j '.assets[0].sha != "'"$(sha 10)"'"')" true
eq "vc keywords copied, history" "$(sql "SELECT (SELECT count(*) FROM asset_keywords WHERE asset_id = $VC1) || '|' || (SELECT count(*) FROM edit_history WHERE asset_id = $VC1) || '|' || lower(hex(file_sha256)) FROM assets WHERE id = $VC1")" "0|0|$(sha 10)"
req POST /api/assets/virtual-copy "{\"ids\":[$VC1]}"; VC2=$(j '.assets[0].id'); eq "vc of vc -> root master" "$(j '[.assets[0].copy_of,.assets[0].copy_name]')" '[10,"Copy 2"]'
req POST /api/assets/virtual-copy '{"ids":[4]}'; VC4=$(j '.assets[0].id')
eq "vc snapshots edit" "$(sql "SELECT edit_rev || '|' || edit_json || '|' || (SELECT label FROM edit_history WHERE asset_id = $VC4) || '|' || (SELECT count(*) FROM asset_keywords WHERE asset_id = $VC4) FROM assets WHERE id = $VC4")" '1|{"exposure":0.5}|Virtual copy|1'
req POST /api/assets/virtual-copy '{"ids":[9]}'; expect "vc of trashed" 409 trashed
req POST /api/assets/virtual-copy "{\"ids\":[$(seq_csv 1 101)]}"; expect "vc 101 ids" 400 bad_request ids
req GET /api/assets/10; eq "master detail vcs" "$(j '[.asset.virtual_copy_count,.asset.virtual_copies]')" "[2,[$VC1,$VC2]]"
req GET "/api/assets/$VC1"; eq "vc detail" "$(j '[.asset.copy_master_name,.asset.stored_path]')" "[\"IMG_0010.DNG\",$(sql "SELECT json_quote(stored_path) FROM assets WHERE id = 10")]"
req POST /api/assets/trash '{"ids":[10],"trashed":true}'; expect "trash master with copies" 409 has_virtual_copies; eq "surviving ids" "$(j .ids)" "[$VC1,$VC2]"
sql "INSERT INTO asset_keywords(keyword_id, asset_id) VALUES (2, $VC2)"
req POST /api/assets/trash "{\"ids\":[$VC2],\"trashed\":true}"; expect "delete vc" 200
eq "vc deleted" "$(j .assets)" "[{\"id\":$VC2,\"trashed_at\":null,\"meta_rev\":0,\"pending\":null,\"deleted\":true}]"
eq "vc row and links gone" "$(sql "SELECT (SELECT count(*) FROM assets WHERE id = $VC2) + (SELECT count(*) FROM asset_keywords WHERE asset_id = $VC2)")" 0
req POST /api/assets/trash '{"ids":[10],"trashed":true,"with_copies":true}'; expect "trash with copies" 200
eq "trash with copies ids" "$(j '[.assets[].id]')" "[10,$VC1]"
eq "trashed_at set" "$(j '[.assets[].trashed_at != null]')" '[true,true]'
eq "trash pending" "$(j '.assets[0].pending')" '{"kind":"promote","state":"running","op_id":1}'
req POST /api/assets/trash "{\"ids\":[$VC1],\"trashed\":false}"; expect "restore vc before master" 409 conflict
req POST /api/assets/trash '{"ids":[10],"trashed":false}'; eq "restore master restores copies" "$(j '[.assets[]|[.id,.trashed_at]]')" "[[10,null],[$VC1,null]]"
req POST /api/assets/trash '{"ids":[1],"trashed":true}'; eq "trash with stack" "$(j '[.assets[].id]')" '[1,2]'
eq "trash pending kind" "$(j '.assets[0].pending.kind')" '"trash"'
req POST /api/assets/trash '{"ids":[1],"trashed":false}'; eq "restore with stack" "$(j '[.assets[].trashed_at]')" '[null,null]'
req POST /api/assets/trash '{"ids":[1]}'; expect "trash without trashed" 400 bad_request trashed
req POST /api/assets/trash '{"ids":[1],"trashed":"yes"}'; expect "trashed wrong type" 400 bad_request trashed
req POST /api/assets/move "{\"ids\":[12],\"folder_id\":$NEW}"; expect "move" 200
eq "move result" "$(j '.assets[0]|[.id,.folder_id,.name,.want_path,.pending.kind]')" "[12,$NEW,\"IMG_0012.JPG\",\"New/IMG_0012.JPG\",\"store\"]"
sql "INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, imported_at, want_path) VALUES (100, sha3('dup-name', 256), 1, 'raw', $NEW, 'img_0014.dng', 'img_0014.dng', '2026-12-10T00:00:00Z', 'New/img_0014.dng')"
req POST /api/assets/move "{\"ids\":[14],\"folder_id\":$NEW}"; expect "move collision" 409 conflict; eq "collision ids" "$(j .ids)" '[14]'
req POST /api/assets/move '{"ids":[14],"folder_id":999}'; expect "move unknown folder" 404 folder_not_found
req POST /api/assets/move "{\"ids\":[$VC1],\"folder_id\":$NEW}"; expect "move vc alone" 409 virtual_copy
req POST /api/assets/move "{\"ids\":[10],\"folder_id\":$NEW}"; eq "move master moves copies" "$(j '[.assets[]|[.id,.want_path]]')" "[[10,\"New/IMG_0010.DNG\"],[$VC1,\"New/IMG_0010 (Copy 1).DNG\"]]"
req POST /api/assets/move '{"ids":[14]}'; expect "move no folder" 400 bad_request folder_id
# duplicate is implemented (lib_dup.h; files and recovery in media_compat.sh); this root has no
# working root, so the storage side is not ready (Go: storageapi without a session)
req POST /api/assets/duplicate '{"ids":[3]}'; expect "duplicate without a working root" 503 unavailable
req POST /api/assets/duplicate '{"ids":[3,3]}'; expect "duplicate dup ids" 400 bad_request ids

# ---- saved filters (4.7) ---------------------------------------------------------------------
req POST /api/filters '{"name":" Keepers ","query":"flag=pick&rating=ge%3A3"}'
expect "save filter" 200
eq "saved filter" "$(j '.filter|[.name,.query]')" '["Keepers","rating=ge:3&flag=pick"]'
F1=$(j .filter.id)
req POST /api/filters '{"name":"keepers","query":""}'; expect "filter name taken" 409 conflict
req POST /api/filters '{"name":"A","query":"?flag=pick"}'; expect "filter leading ?" 400 bad_filter query
req POST /api/filters '{"name":"A","query":"bogus=1&zz=2"}'; expect "filter unknown" 400 bad_filter bogus
req POST /api/filters '{"name":"A","query":"keyword=999"}'; expect "filter unknown keyword" 400 bad_filter keyword
req POST /api/filters '{"name":"A","query":"a;b"}'; expect "filter semicolon" 400 bad_filter query
req POST /api/filters '{"name":"","query":""}'; expect "filter empty name" 400 bad_request name
req POST /api/filters '{"query":""}'; expect "filter no name" 400 bad_request name
req POST /api/filters "{\"id\":$F1,\"name\":\"Alpha\",\"query\":\"sort=name\"}"; eq "replace filter" "$(j '.filter|[.id,.name,.query]')" "[$F1,\"Alpha\",\"sort=name:asc\"]"
req POST /api/filters '{"id":999,"name":"Z","query":""}'; expect "replace unknown" 404 filter_not_found
req POST /api/filters '{"name":"beta","query":"trashed=0&recursive=0"}'; eq "defaults dropped" "$(j .filter.query)" '""'
req GET /api/filters; eq "filters by name" "$(j '[.filters[].name]')" '["Alpha","beta"]'
eq "filter keys" "$(j '.filters[0]|keys_unsorted')" '["id","name","query","created_at","updated_at"]'
req DELETE "/api/filters/$F1" '{"x":1}'; expect "delete filter body" 400 bad_request x
req DELETE "/api/filters/$F1"; expect "delete filter" 200; eq "deleted" "$(j .)" "{\"deleted\":$F1}"
req DELETE "/api/filters/$F1"; expect "delete again" 404 filter_not_found
req DELETE /api/filters/abc; expect "delete bad id" 400 bad_request id

# ---- keywords and collections (4.8) ----------------------------------------------------------
r3=$(sql "SELECT meta_rev FROM assets WHERE id = 3")
req POST /api/assets/keywords '{"ids":[3,6],"add":["Temple","sunset"]}'
expect "add keywords" 200
eq "keywords result" "$(j '[.keywords[]|[.id,.name,.count]]')" '[[1,"temple",4],[3,"sunset",2]]'
eq "assets result" "$(j '[.assets[].id]')" '[3,6]'
eq "meta_rev bumped" "$(j '.assets[0].meta_rev')" "$((r3 + 1))"
req POST /api/assets/keywords '{"ids":[3],"add":["Temple"]}'; eq "no change, no bump" "$(j '.assets[0].meta_rev')" "$((r3 + 1))"
req POST /api/assets/keywords '{"ids":[3,6],"remove":[3]}'; eq "last removal deletes" "$(j '.keywords')" '[{"id":3,"name":"sunset","count":0}]'
eq "keyword row gone" "$(sql "SELECT count(*) FROM keywords WHERE id = 3")" 0
req POST /api/assets/keywords '{"ids":[3],"add":["temple"],"remove":[1]}'; expect "add and remove" 400 bad_request remove
req POST /api/assets/keywords '{"ids":[3],"remove":[999]}'; expect "remove unknown" 404 keyword_not_found
req POST /api/assets/keywords '{"ids":[3]}'; expect "nothing to do" 400 bad_request add
req POST /api/assets/keywords '{"ids":[3],"add":["  "]}'; expect "blank keyword" 400 bad_request add
req GET /api/keywords; eq "keywords list (Night copied to a virtual copy)" "$(j '[.keywords[]|[.name,.count]]')" '[["Night",2],["temple",4]]'
req POST /api/collections '{"name":"Best"}'; expect "create collection" 200; C2=$(j .collection.id)
eq "collection" "$(j '.collection|[.name,.count]')" '["Best",0]'
eq "collection keys" "$(j '.collection|keys_unsorted')" '["id","name","count","created_at"]'
req POST /api/collections '{"name":"best"}'; expect "collection dup" 409 conflict
req POST /api/collections '{"id":1,"name":"Portfolio 2"}'; eq "rename collection" "$(j '.collection|[.id,.name,.count]')" '[1,"Portfolio 2",2]'
req POST /api/collections '{"id":999,"name":"x"}'; expect "rename unknown collection" 404 collection_not_found
req POST "/api/collections/1/assets" '{"add":[3,4,3],"remove":[5]}'; expect "membership" 200
eq "membership result" "$(j '[.added,.removed,.collection.count]')" '[2,1,3]'
req POST "/api/collections/1/assets" '{"add":[3,999]}'; expect "membership unknown" 404 asset_not_found; eq "membership ids" "$(j .ids)" '[999]'
req POST "/api/collections/1/assets" '{}'; expect "membership empty" 400 bad_request add
req POST "/api/collections/999/assets" '{"add":[3]}'; expect "membership unknown collection" 404 collection_not_found
req GET /api/collections; eq "collections" "$(j '[.collections[]|[.name,.count]]')" '[["Best",0],["Portfolio 2",3]]'
req DELETE "/api/collections/$C2"; eq "delete collection" "$(j .)" "{\"deleted\":$C2}"
req DELETE "/api/collections/$C2"; expect "delete collection again" 404 collection_not_found

# ---- images (5) ------------------------------------------------------------------------------
put() { mkdir -p "$(dirname "$ROOT/cache/$1")"; printf '%s' "$2" >"$ROOT/cache/$1"; }
S1=$(sha 1) S4=$(sha 4) S5=$(sha 5) S10=$(sha 10)
put "thumbs/${S1:0:2}/${S1:2:2}/$S1-0.jpg" "THUMB-1"
put "previews/${S1:0:2}/${S1:2:2}/$S1-0.jpg" "PREVIEW-1"
put "embedded/${S1:0:2}/${S1:2:2}/$S1.jpg" "EMBEDDED-1"
put "thumbs/${S4:0:2}/${S4:2:2}/$S4-1.jpg" "THUMB-4-REV1"
put "outside.jpg" "OUTSIDE"
mkdir -p "$ROOT/cache/thumbs/${S10:0:2}/${S10:2:2}"
ln -s "$ROOT/cache/outside.jpg" "$ROOT/cache/thumbs/${S10:0:2}/${S10:2:2}/$S10-0.jpg"
touch_utc '2020-01-01' "$ROOT/cache/previews/${S1:0:2}/${S1:2:2}/$S1-0.jpg"
req GET "/img/thumb/$S1/0"; expect "thumb" 200
eq "thumb bytes" "$(cat "$W/body")" THUMB-1
eq "thumb headers" "$(hdr Content-Type)|$(hdr ETag)|$(hdr Cache-Control)" "image/jpeg|\"t-$S1-0\"|private, max-age=31536000, immutable"
req GET "/img/thumb/$S1/0" '' -H "If-None-Match: W/\"x\", \"t-$S1-0\""; eq "thumb 304" "$STATUS" 304
req GET "/img/thumb/$S1/7"; eq "thumb rev ahead" "$STATUS|$(hdr Cache-Control)|$(hdr X-OKPhotos-Rev)|$(cat "$W/body")" "200|no-store|0|THUMB-1"
req GET "/img/thumb/$S4/2"; eq "stale thumb" "$STATUS|$(hdr X-OKPhotos-Stale)|$(hdr X-OKPhotos-Rev)|$(hdr ETag)|$(hdr Cache-Control)|$(cat "$W/body")" "200|1|2|\"t-$S4-1\"|no-store|THUMB-4-REV1"
req GET "/img/thumb/$S10/0"; expect "symlinked entry is not served" 503 unavailable; eq "root working" "$(j .root)" '"working"'
req GET "/img/thumb/$(sha 3)/0"; expect "inbox miss" 503 unavailable; eq "root null" "$(j 'has("root"),.root')" "$(printf 'true\nnull')"
req GET "/img/thumb/$(sha 7)/0"; expect "video" 404 no_preview
req GET "/img/thumb/$(sha 8)/0"; expect "tiff scan miss" 503 unavailable
req GET "/img/thumb/$(printf '%s' "$S1" | tr a-f A-F)/0"; expect "uppercase sha" 400 bad_request sha
req GET "/img/thumb/$S1/-1"; expect "negative rev" 400 bad_request rev
req GET "/img/thumb/$(printf 'f%.0s' $(seq 64))/0"; expect "unknown sha" 404 asset_not_found
req GET "/img/thumb/$S1/0?x=1"; expect "image query" 400 bad_request x
req POST "/img/thumb/$S1/0" '{}'; expect "POST thumb" 405 method_not_allowed
req GET "/img/preview/$S1/0"; eq "preview" "$STATUS|$(hdr ETag)|$(cat "$W/body")" "200|\"p-$S1-0\"|PREVIEW-1"
eq "preview LRU touch" "$(test "$(st_mtime "$ROOT/cache/previews/${S1:0:2}/${S1:2:2}/$S1-0.jpg")" -gt 1600000000 && echo yes)" yes
req GET "/img/embedded/$S1"; eq "embedded" "$STATUS|$(hdr ETag)|$(hdr Cache-Control)|$(cat "$W/body")" "200|\"e-$S1\"|private, max-age=31536000, immutable|EMBEDDED-1"
req GET "/img/embedded/$S1" '' -H "If-None-Match: *"; eq "embedded 304" "$STATUS" 304
req GET "/img/embedded/$(sha 3)"; expect "no embedded" 404 no_preview
req GET "/img/embedded/$S5"; expect "embedded evicted" 503 unavailable
req GET "/img/embedded/$(sql "SELECT lower(hex(sha256)) FROM assets WHERE id = $VC1")"; eq "vc embedded = master file" "$STATUS|$(hdr ETag)" "503|"
put "embedded/${S10:0:2}/${S10:2:2}/$S10.jpg" "EMBEDDED-10"
req GET "/img/embedded/$(sql "SELECT lower(hex(sha256)) FROM assets WHERE id = $VC1")"; eq "vc embedded keyed by file sha" "$STATUS|$(hdr ETag)|$(cat "$W/body")" "200|\"e-$S10\"|EMBEDDED-10"

# ---- concurrency and durability --------------------------------------------------------------
pids=()
for i in $(seq 16); do
    if [ $((i % 2)) = 0 ]; then
        curl -s -o /dev/null -w '%{http_code}\n' "${URL}api/assets?limit=5" >"$W/c$i" &
    else
        curl -s -o /dev/null -w '%{http_code}\n' -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' \
            --data-binary "{\"ids\":[$((i + 14))],\"rating_delta\":1}" "${URL}api/assets/marks" >"$W/c$i" &
    fi
    pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
eq "16 concurrent clients" "$(cat "$W"/c* | sort | uniq -c | awk '{print $1"x"$2}')" 16x200
eq "integrity" "$(sql "PRAGMA integrity_check")" ok
eq "foreign keys" "$(sql "PRAGMA foreign_key_check")" ""
eq "want_tier invariant" "$(sql "SELECT count(*) FROM assets WHERE want_tier <> CASE WHEN flag = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END")" 0

kill -TERM "$PID"
for _ in $(seq 50); do kill -0 "$PID" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$PID" 2>/dev/null; then fail "daemon did not stop on SIGTERM"; else wait "$PID" || fail "daemon exit status $?"; fi
PID=
echo "library.sh: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
