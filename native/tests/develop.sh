#!/bin/sh
# HTTP integration test of the native Develop module (native/develop.c): the 18 C3 endpoints of
# docs/API.md section 6 over real HTTP, against a fresh root with generated originals.
#
#   BIN=build/okphotos-native sh native/tests/develop.sh        (from the repository root)
#
# BIN          the native host; started as "$BIN" --root ROOT --port 0, first stdout line = URL
# OKPHOTOCTL   the core CLI that generates the camera JPEG (default build/okphotoctl, made with
#              `make core` when missing)
# KEEP=1       keep the scratch directory
#
# The root is created fresh by "$BIN" init; assets are added to its catalog with the sqlite3 CLI
# before the host starts. Their originals are real files in the working tier root
# (ROOT/originals/working/<stored_path>, app.h "Tier files"): synthetic DNGs written by
# native/tests/mkdng.c (the core's own test builder; no real photo) and a JPEG of the core's
# synthetic chart. Nothing outside the scratch directory is read or written. Needs cc, curl, jq,
# sqlite3, sha256sum, od.
set -eu
. "$(dirname "$0")/lib/compat.sh"

die() { echo "develop.sh: $*" >&2; exit 2; }
[ -n "${BIN:-}" ] || die "set BIN to the native host binary"
[ -x "$BIN" ] || die "$BIN is not executable"
CTL=${OKPHOTOCTL:-build/okphotoctl}
for c in cc curl jq sqlite3 sha256sum od; do command -v $c >/dev/null || die "$c not found"; done
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-develop.XXXXXX") || die "mktemp failed"
ROOT=$WORK/root
T=$WORK/t
mkdir -p "$T"
WORK=$(cd "$WORK" && pwd -P)
ROOT=$WORK/root
T=$WORK/t
PID=
cleanup() {
  if [ -n "$PID" ]; then kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi
  [ "${KEEP:-0}" = 1 ] || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# ---- a fresh root ------------------------------------------------------------------------
rmdir "$ROOT" 2>/dev/null || true
"$BIN" init --root "$ROOT" >/dev/null || die "init --root $ROOT failed"
DB=$ROOT/state/catalog/okphotos.db
[ -f "$DB" ] || die "init made no catalog at $DB"
# The working tier root (what PUT /api/storage/roots records), and the folder of the originals.
W=$ROOT/originals/working
mkdir -p "$W/Develop test" && chmod -R go-rwx "$W" || die "mkdir $W"
sqlite3 "$DB" "INSERT INTO settings(key, value) VALUES('root.working', '$W')" || die "root.working"
cc -std=c11 -O1 -Icore/tests -o "$T/mkdng" native/tests/mkdng.c || die "cannot build mkdng"

sha_of() { sha256sum "$1" | cut -c1-64; }
sha_str() { printf '%s' "$1" | sha256sum | cut -c1-64; }
NOW=2026-12-01T09:00:00Z

# The originals: synthetic DNGs the core decodes and develops, a JPEG of the synthetic chart (a
# camera JPEG: not developable), and the same bytes as a "RAW" whose file the core cannot open
# (decode_failed). Each lies at ROOT/originals/working/Develop test/<name>.
original() { # NAME FILE: install FILE as the original of NAME, print its sha256
  cp "$2" "$W/Develop test/$1" && chmod 600 "$W/Develop test/$1" || die "cp $2"
  sha_of "$W/Develop test/$1"
}
dng() { # NAME W H SEED
  "$T/mkdng" "$2" "$3" "$4" "$T/$1" || die "mkdng $1"
  original "$1" "$T/$1"
}
SHA1=$(dng L1000001.DNG 1200 800 1) SHA2=$(dng L1000002.DNG 900 600 2) SHA4=$(dng L1000004.DNG 4400 2900 4)
SHA5=$(dng L1000005.DNG 1000 1000 5) SHA6=$(dng L1000006.DNG 800 600 6)
"$CTL" export synthetic:640x480 --out "$T/chart.jpg" --quality 85 --metadata none >/dev/null || die "okphotoctl export"
JPG_SHA=$(original DSCF0003.JPG "$T/chart.jpg")
printf 'not a raw file' >> "$T/chart.jpg"
BAD_SHA=$(original BROKEN.DNG "$T/chart.jpg")

asset() { # NAME KIND W H REASON SHA CAPTURED
  r=NULL; [ -n "$5" ] && r="'$5'"
  fold=$(printf %s "$1" | tr 'A-Z' 'a-z')
  size=$(wc -c < "$W/Develop test/$1" | tr -d ' ')
  echo "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at, width, height,
    develop_reason, want_path, tier, want_tier, stored_path) VALUES(X'$6', $size, '$2', @F, '$1', '$fold', '$7', '$NOW',
    $3, $4, $r, 'Develop test/$1', 'working', 'working', 'Develop test/$1');"
}
{
  echo "BEGIN;"
  echo "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at)
        VALUES(NULL, 'Develop test', 'develop test', 'Develop test', 'develop test', '$NOW');"
  echo "CREATE TEMP TABLE f AS SELECT last_insert_rowid() AS id;"
  asset L1000001.DNG raw 1200 800 "" "$SHA1" 2026-11-02T10:00:00
  asset L1000002.DNG raw 900 600 "" "$SHA2" ""
  asset DSCF0003.JPG jpeg 640 480 jpeg "$JPG_SHA" ""
  asset L1000004.DNG raw 4400 2900 "" "$SHA4" ""
  asset L1000005.DNG raw 1000 1000 "" "$SHA5" ""
  asset L1000006.DNG raw 800 600 "" "$SHA6" ""
  asset BROKEN.DNG raw 640 480 "" "$BAD_SHA" ""
  echo "COMMIT;"
} | sed 's/@F/(SELECT id FROM f)/' | sqlite3 "$DB"
id_of() { sqlite3 "$DB" "SELECT id FROM assets WHERE name = '$1'"; }
A1=$(id_of L1000001.DNG) A2=$(id_of L1000002.DNG) A3=$(id_of DSCF0003.JPG) A4=$(id_of L1000004.DNG)
A5=$(id_of L1000005.DNG) A6=$(id_of L1000006.DNG) A7=$(id_of BROKEN.DNG)

# ---- the host ----------------------------------------------------------------------------
"$BIN" --root "$ROOT" --port 0 > "$T/host.out" 2> "$T/host.err" &
PID=$!
URL=
i=0
while [ $i -lt 100 ]; do
  URL=$(head -n 1 "$T/host.out" 2>/dev/null || true)
  case $URL in http://*) break;; esac
  kill -0 "$PID" 2>/dev/null || { cat "$T/host.err" >&2; die "the host exited"; }
  sleep 0.1; i=$((i + 1))
done
case $URL in http://*) URL=${URL%/};; *) die "no URL from the host";; esac

# ---- helpers -----------------------------------------------------------------------------
PASS=0 FAIL=0
ok() { PASS=$((PASS + 1)); }
bad() { FAIL=$((FAIL + 1)); echo "FAIL: $*" >&2; [ -f "$T/body" ] && head -c 400 "$T/body" >&2 && echo >&2; }
# req METHOD PATH [JSON]: sets CODE; body in $T/body, headers in $T/hdr
req() {
  if [ $# -ge 3 ]; then
    CODE=$(curl -sS -o "$T/body" -D "$T/hdr" -w '%{http_code}' -X "$1" -H 'X-OKPhotos: 1' \
      -H 'Content-Type: application/json' --data-binary "$3" "$URL$2")
  else
    CODE=$(curl -sS -o "$T/body" -D "$T/hdr" -w '%{http_code}' -X "$1" -H 'X-OKPhotos: 1' "$URL$2")
  fi
}
# expect DESC STATUS [JQ...]: the last response has STATUS and every jq expression is true
expect() {
  d=$1 st=$2; shift 2
  if [ "$CODE" != "$st" ]; then bad "$d: status $CODE, want $st"; return; fi
  for e in "$@"; do
    if ! jq -e "$e" "$T/body" >/dev/null 2>&1; then bad "$d: $e"; return; fi
  done
  ok
}
hdr() { tr -d '\r' < "$T/hdr" | awk -v k="$(echo "$1" | tr 'A-Z' 'a-z')" -F': ' 'tolower($1)==k {print $2}'; }
size() { wc -c < "$T/body" | tr -d ' '; }
mean() { od -An -v -tu1 "$T/body" | awk '{for(i=1;i<=NF;i++){s+=$i;n++}} END {printf "%d", s/n}'; }
db() { sqlite3 "$DB" "$1"; }

# Opens a session and waits for base.state ready (30 s); sets SID.
open_ready() {
  n=0
  while :; do
    req POST /api/develop/open "{\"id\": $1}"
    SID=$(jq -r .session "$T/body")
    st=$(jq -r .base.state "$T/body")
    [ "$st" = ready ] || [ "$st" = failed ] && break
    n=$((n + 1)); [ $n -lt 300 ] || break
    sleep 0.1
  done
}

# Polls GET /api/jobs/{id} until the job ends (60 s); sets JOB_STATE and JOB_RESULT (the
# final progress message, which carries the job result object).
wait_job() {
  n=0
  while :; do
    req GET "/api/jobs/$1"
    JOB_STATE=$(jq -r '.job.state // empty' "$T/body")
    case $JOB_STATE in done|failed|cancelled) break;; esac
    n=$((n + 1)); [ $n -lt 600 ] || break
    sleep 0.1
  done
  jq -r '.job.result // .job.progress.message // empty' "$T/body" > "$T/result"
  JOB_RESULT=$T/result
}

# ---- 6.1 stored edits ---------------------------------------------------------------------
req GET "/api/assets/$A1/edit"
expect "get edit (none)" 200 ".id == $A1" '.edit_rev == 0' '.params == null' '.updated_at == null' '.meta_rev == 0'
req GET /api/assets/999999/edit
expect "get edit unknown" 404 '.error == "asset_not_found"' '.ids == [999999]'
# Go writes error objects with extra members as a map: every key in byte order.
[ "$(cat "$T/body")" = '{"error":"asset_not_found","ids":[999999],"message":"no such asset"}' ] && ok ||
  bad "asset_not_found key order: $(cat "$T/body")"
req GET /api/assets/abc/edit
expect "get edit bad id" 400 '.error == "bad_request"' '.param == "id"'
req GET "/api/assets/$A1/edit?x=1"
expect "get edit unknown query" 400 '.param == "x"'
req POST "/api/assets/$A1/edit" '{}'
expect "edit wrong method" 405 '.error == "method_not_allowed"'

req PUT "/api/assets/$A1/edit" '{"params": {"v": 1, "exposure": 0.5, "contrast": 0}, "label": "Exposure"}'
expect "put edit" 200 '.edit_rev == 1' '.meta_rev == 1' '.params == {"v":1,"exposure":0.5}' '.updated_at | test("^20[0-9-]{8}T[0-9:]{8}Z$")'
req PUT "/api/assets/$A1/edit" '{"params": {"exposure": 0.5}, "base_rev": 1}'
expect "put same edit: unchanged" 200 '.edit_rev == 1'
req PUT "/api/assets/$A1/edit" '{"params": {"v": 1, "exposure": 1}, "base_rev": 0}'
expect "put edit conflict" 409 '.error == "edit_conflict"' '.edit_rev == 1' '.params == {"v":1,"exposure":0.5}'
req PUT "/api/assets/$A1/edit" '{"params": {"v": 1, "exposure": 9}}'
expect "put bad params" 400 '.error == "bad_params"' '.field == "exposure"'
req PUT "/api/assets/$A1/edit" '{"params": {"v": 1}, "bogus": 1}'
expect "put unknown field" 400 '.error == "bad_request"' '.param == "bogus"'
req PUT "/api/assets/$A1/edit" '{"label": "x"}'
expect "put without params" 400 '.param == "params"'
req PUT "/api/assets/$A1/edit" '{"params": {"v": 1}, "base_rev": 1.5}'
expect "put base_rev wrong type" 400 '.param == "base_rev"'
req PUT "/api/assets/$A1/edit" '{"params": {"v": 1}, "label": "0123456789012345678901234567890123456789012345678901234567890"}'
expect "put long label" 400 '.param == "label"'
req PUT "/api/assets/$A1/edit" '{"params": [1]}'
expect "put params not an object" 400 '.param == "params"'
req PUT "/api/assets/$A1/edit" 'not json'
expect "put invalid json" 400 '.error == "invalid_json"'
req PUT "/api/assets/$A1/edit" '{"params": null}'
expect "reset edit" 200 '.edit_rev == 2' '.params == null' '.updated_at == null'
req GET "/api/assets/$A1/edit/history"
expect "history" 200 '.items | length == 2' '.items[0].rev == 2' '.items[0].params == null' '.items[0].label == "Edit"' \
  '.items[1].rev == 1' '.items[1].label == "Exposure"' '.items[1].params == {"v":1,"exposure":0.5}'
req GET "/api/assets/$A1/edit/history?limit=1"
expect "history limit" 200 '.items | length == 1'
req GET "/api/assets/$A1/edit/history?limit=0"
expect "history bad limit" 400 '.param == "limit"'
req GET /api/assets/999999/edit/history
expect "history unknown asset" 404 '.error == "asset_not_found"'
[ "$(db "SELECT edit_rev || ',' || meta_rev || ',' || ifnull(edit_json, 'NULL') FROM assets WHERE id = $A1")" = "2,2,NULL" ] && ok || bad "catalog row after reset"
[ "$(db "SELECT count(*) FROM edit_history WHERE asset_id = $A1")" = 2 ] && ok || bad "edit_history rows"
req PUT "/api/assets/$A3/edit" '{"params": {"v": 1}}'
expect "put on a camera JPEG" 409 '.error == "unsupported_file"' '.reason == "jpeg"'
req PUT /api/assets/999999/edit '{"params": {"v": 1}}'
expect "put unknown asset" 404 '.error == "asset_not_found"'

# ---- 6.2 sessions -------------------------------------------------------------------------
req POST /api/develop/open "{\"id\": $A3}"
expect "open camera JPEG" 200 '.session == null' '.capabilities.develop == false' '.capabilities.reason == "jpeg"' \
  '.defaults == null' '.size == null' '.base == null' '.capabilities.full_res == false'
req POST /api/develop/open '{"id": 999999}'
expect "open unknown" 404 '.error == "asset_not_found"'
req POST /api/develop/open '{}'
expect "open without id" 400 '.param == "id"'
req GET /api/develop/open
expect "open wrong method" 405

req PUT "/api/assets/$A1/edit" '{"params": {"v": 1, "exposure": 1.25, "contrast": 20, "wb": {"mode": "custom", "temp": 6500, "tint": 5}}}'
expect "edit before open" 200 '.edit_rev == 3'
open_ready "$A1"
S1=$SID
expect "open" 200 '.session | test("^s_[0-9a-f]{16}$")' ".id == $A1" '.sha | test("^[0-9a-f]{64}$")' '.edit_rev == 3' \
  '.params.exposure == 1.25' '.defaults.v == 1' '.defaults.sharpen.amount == 40' '.size == {"width":1200,"height":800}' \
  '.full == {"width":1200,"height":800}' '.base.scale == 1' '.base.width == 1200' '.base.state == "ready"' \
  '.capabilities.develop == true' '.capabilities.reason == null' '.capabilities.lens.distortion == false' \
  '.capabilities.full_res == true'
req POST /api/develop/open "{\"id\": $A1}"
expect "open again: same session" 200 ".session == \"$S1\""
# openJSON member order (render.go): session first.
[ "$(jq -r 'keys_unsorted | join(",")' "$T/body")" = "session,id,sha,edit_rev,params,defaults,size,full,base,capabilities" ] && ok ||
  bad "open key order: $(jq -r 'keys_unsorted | join(",")' "$T/body")"

# ---- 6.3 render ---------------------------------------------------------------------------
# OkCore 0.3 allows 4 X- headers per response: Width, Height, Format and Scale are sent, Seq is
# not (native/README.md "Gaps"); the check pins that down.
VIEW='"view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 120, "out_h": 80}'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 1, $VIEW}"
# X-OKPhotos-Seq: the request's seq (render.go) when the SDK has room for a 5th X- header (OkCore
# 0.4); OkCore 0.3 allows four, so it is absent there (media_compat.sh checks the same).
if [ "$CODE" = 200 ] && [ "$(size)" = 38400 ] && [ "$(hdr X-OKPhotos-Width)" = 120 ] && [ "$(hdr X-OKPhotos-Height)" = 80 ] &&
   [ "$(hdr X-OKPhotos-Format)" = rgba8 ] && { [ -z "$(hdr X-OKPhotos-Seq)" ] || [ "$(hdr X-OKPhotos-Seq)" = 1 ]; } &&
   [ "$(hdr X-OKPhotos-Scale)" = 1 ] &&
   [ "$(hdr Content-Type)" = application/octet-stream ]; then ok; else bad "render rgba8 ($CODE, $(size) bytes)"; fi
STORED=$(mean)
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 2, \"params\": {\"v\": 1, \"exposure\": 2}, $VIEW}"
BRIGHT=$(mean)
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 3, \"params\": {\"v\": 1, \"exposure\": -2}, $VIEW}"
DARK=$(mean)
[ "$BRIGHT" -gt "$STORED" ] && [ "$STORED" -gt "$DARK" ] && ok || bad "exposure changes the frame: $DARK < $STORED < $BRIGHT"
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 4, \"fmt\": \"jpeg\", \"quality\": 80, $VIEW}"
if [ "$CODE" = 200 ] && [ "$(hdr Content-Type)" = image/jpeg ] && [ "$(hdr X-OKPhotos-Format)" = jpeg ] &&
   [ "$(od -An -N2 -tx1 "$T/body" | tr -d ' ')" = ffd8 ]; then ok; else bad "render jpeg"; fi
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 3, $VIEW}"
expect "render with an older seq" 409 '.error == "superseded"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 5, \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 1200, \"out_h\": 800}}"
[ "$CODE" = 200 ] && [ "$(size)" = 3840000 ] && [ "$(hdr X-OKPhotos-Scale)" = 1 ] && ok || bad "render a 3.8 MB frame at 1:1 ($CODE $(size))"
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 6, \"view\": {\"x\": 0.5, \"y\": 0.5, \"w\": 0.5, \"h\": 0.5, \"out_w\": 300, \"out_h\": 200, \"flags\": [\"no_crop\"]}}"
[ "$CODE" = 200 ] && [ "$(size)" = 240000 ] && ok || bad "render a no_crop quarter ($CODE)"
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 0, \"out_h\": 80}}"
expect "render out_w 0" 400 '.param == "view.out_w"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"view\": {\"x\": 1, \"w\": 1, \"h\": 1, \"out_w\": 10, \"out_h\": 10}}"
expect "render x 1" 400 '.param == "view.x"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"view\": {\"x\": 0.5, \"w\": 0.6, \"h\": 1, \"out_w\": 10, \"out_h\": 10}}"
expect "render x + w > 1" 400 '.param == "view.w"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"view\": {\"w\": 1, \"h\": 1, \"out_w\": 10, \"out_h\": 10, \"zoom\": 2}}"
expect "render unknown view field" 400 '.param == "view.zoom"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"view\": {\"w\": 1, \"h\": 1, \"out_w\": 10, \"out_h\": 10, \"flags\": [\"x\"]}}"
expect "render bad flag" 400 '.param == "view.flags"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"params\": {\"v\": 1, \"rotate\": 45}, $VIEW}"
expect "render bad params" 400 '.error == "bad_params"' '.field == "rotate"'
req POST /api/develop/render "{\"session\": \"$S1\", $VIEW}"
expect "render without seq" 400 '.param == "seq"'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 7, \"fmt\": \"png\", $VIEW}"
expect "render bad fmt" 400 '.param == "fmt"'
req POST /api/develop/render "{\"session\": \"s_0000000000000000\", \"seq\": 1, $VIEW}"
expect "render unknown session" 404 '.error == "session_gone"'

# Latest wins: a newer request cancels the one in flight (or it already finished).
BIGV='"view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 8192, "out_h": 5461}'
curl -sS -o "$T/big" -w '%{http_code}' -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' \
  --data-binary "{\"session\": \"$S1\", \"seq\": 20, \"params\": {\"v\": 1, \"clarity\": 50}, $BIGV}" "$URL/api/develop/render" > "$T/big.code" &
BIGPID=$!
sleep 0.15
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 21, $VIEW}"
NEWER=$CODE
wait "$BIGPID" || true
case "$(cat "$T/big.code"):$NEWER" in 409:200|200:200) ok;; *) bad "latest wins: old $(cat "$T/big.code"), new $NEWER";; esac
[ "$(cat "$T/big.code")" = 409 ] && jq -e '.error == "superseded"' "$T/big" >/dev/null && echo "  (the 8192 px render was superseded)" >&2 || true

# Rotation and crop change the developed size; the stored params are used when params is null.
req PUT "/api/assets/$A2/edit" '{"params": {"v": 1, "rotate": 90, "crop": {"x": 0, "y": 0, "w": 0.5, "h": 1}}}'
expect "edit with crop and rotate" 200 '.edit_rev == 1'
open_ready "$A2"
S2=$SID
expect "open rotated" 200 '.size == {"width":600,"height":450}' '.full == {"width":600,"height":900}'

# ---- 6.4 histogram and picker -------------------------------------------------------------
req POST /api/develop/histogram "{\"session\": \"$S1\", \"seq\": 1, \"params\": null}"
expect "histogram" 200 '.seq == 1' '.bins == 256' '(.r | length) == 256' '(.luma | length) == 256' \
  '.pixels > 0' '([.luma[]] | add) == .pixels' '([.r[]] | add) == .pixels'
[ "$(jq -r 'keys_unsorted | join(",")' "$T/body")" = "b,bins,g,luma,pixels,r,seq" ] && ok ||
  bad "histogram key order (a Go map): $(jq -r 'keys_unsorted | join(",")' "$T/body")"
req POST /api/develop/histogram "{\"session\": \"$S1\", \"seq\": 0}"
expect "histogram older seq" 409 '.error == "superseded"'
req POST /api/develop/histogram "{\"session\": \"$S1\", \"seq\": 2, \"params\": {\"v\": 1, \"exposure\": 6}}"
expect "histogram bad params" 400 '.error == "bad_params"' '.field == "exposure"'
[ "$(jq -r 'keys_unsorted | join(",")' "$T/body")" = "error,field,message" ] && ok || bad "bad_params key order: $(cat "$T/body")"
req POST /api/develop/wb-pick "{\"session\": \"$S1\", \"params\": {\"v\": 1}, \"x\": 0.5, \"y\": 0.5}"
expect "wb-pick" 200 '(.wb == null and (.reason == "clipped" or .reason == "too_dark")) or (.wb.mode == "custom" and .reason == null and .wb.temp >= 2000 and .wb.temp <= 50000)'
if jq -e '.wb != null' "$T/body" >/dev/null; then
  PICK=$(jq -c .wb "$T/body")
  req POST /api/develop/wb-pick "{\"session\": \"$S1\", \"params\": {\"v\": 1, \"wb\": $PICK}, \"x\": 0.5, \"y\": 0.5}"
  expect "wb-pick is independent of the params' white balance" 200 ".wb == $PICK"
fi
req POST /api/develop/wb-pick "{\"session\": \"$S1\", \"x\": 2, \"y\": 0.5}"
expect "wb-pick x out of range" 400 '.param == "x"'
req POST /api/develop/wb-pick "{\"session\": \"$S1\", \"x\": 0.5, \"y\": 0.5, \"flags\": [\"other\"]}"
expect "wb-pick bad flag" 400 '.param == "flags"'
req POST /api/develop/wb-pick "{\"session\": \"$S1\", \"seq\": 1, \"x\": 0.5, \"y\": 0.5}"
expect "wb-pick has no seq" 400 '.param == "seq"'

# A RAW whose file the core cannot read: the session fails, renders answer decode_failed.
open_ready "$A7"
expect "open undecodable" 200 '.base.state == "failed"' '.session != null'
req POST /api/develop/render "{\"session\": \"$SID\", \"seq\": 1, $VIEW}"
expect "render undecodable" 422 '.error == "decode_failed"' '.message | length > 0'

# A larger photo: preview scale 2; a 1:1 view builds the scale-1 base on demand.
open_ready "$A4"
S4=$SID
expect "open 4400 px" 200 '.base.scale == 2' '.base.width == 2200' '.base.height == 1450' '.base.state == "ready"'
req POST /api/develop/render "{\"session\": \"$S4\", \"seq\": 0, \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 1100, \"out_h\": 725}}"
[ "$CODE" = 200 ] && [ "$(hdr X-OKPhotos-Scale)" = 2 ] && ok || bad "a fit view renders from the preview base ($CODE $(hdr X-OKPhotos-Scale))"
req POST /api/develop/render "{\"session\": \"$S4\", \"seq\": 1, \"view\": {\"x\": 0.25, \"y\": 0.25, \"w\": 0.1, \"h\": 0.1, \"out_w\": 440, \"out_h\": 290}}"
[ "$CODE" = 200 ] && [ "$(hdr X-OKPhotos-Scale)" = 1 ] && ok || bad "1:1 render from the scale-1 base ($CODE $(hdr X-OKPhotos-Scale))"

# ---- 6.5 paste and presets ----------------------------------------------------------------
req POST /api/edits/paste "{\"from\": $A1, \"to\": [$A5, $A3, $A5], \"groups\": [\"tone\"]}"
expect "paste tone" 200 ".updated == [{\"id\":$A5,\"edit_rev\":1,\"meta_rev\":1}]" ".skipped == [{\"id\":$A3,\"reason\":\"unsupported_file\"}]"
req GET "/api/assets/$A5/edit"
expect "pasted edit" 200 '.params == {"v":1,"exposure":1.25,"contrast":20}'
req POST /api/edits/paste "{\"from\": $A1, \"to\": [$A5], \"groups\": [\"tone\"]}"
expect "paste again: unchanged" 200 '.updated == []' ".skipped == [{\"id\":$A5,\"reason\":\"unchanged\"}]"
req POST /api/edits/paste "{\"params\": {\"v\": 1, \"wb\": {\"mode\": \"daylight\"}, \"exposure\": -1}, \"to\": [$A5], \"groups\": [\"wb\"]}"
expect "paste params wb" 200 ".updated[0].id == $A5"
req GET "/api/assets/$A5/edit"
expect "paste kept the other groups" 200 '.params == {"v":1,"wb":{"mode":"daylight","temp":5500,"tint":0},"exposure":1.25,"contrast":20}'
req GET "/api/assets/$A5/edit/history"
expect "paste history label" 200 '.items[0].label == "Paste"'
REV5=$(db "SELECT edit_rev FROM assets WHERE id = $A5")
req POST /api/edits/paste "{\"from\": $A1, \"to\": [$A5, 999999], \"groups\": [\"all\"]}"
expect "paste with an unknown target" 404 '.error == "asset_not_found"' '.ids == [999999]'
[ "$(db "SELECT edit_rev FROM assets WHERE id = $A5")" = "$REV5" ] && ok || bad "paste is all or nothing"
req POST /api/edits/paste "{\"from\": $A1, \"to\": [$A5], \"groups\": [\"layers\"]}"
expect "paste layers group" 400 '.param == "groups"'
req POST /api/edits/paste "{\"from\": $A1, \"params\": {\"v\": 1}, \"to\": [$A5], \"groups\": [\"all\"]}"
expect "paste from and params" 400 '.param == "from"'
req POST /api/edits/paste "{\"from\": $A1, \"to\": [], \"groups\": [\"all\"]}"
expect "paste no targets" 400 '.param == "to"'
req POST /api/edits/paste "{\"params\": {\"v\": 1, \"hsl\": {\"h\": [1]}}, \"to\": [$A5], \"groups\": [\"all\"]}"
expect "paste bad params" 400 '.error == "bad_params"'
req POST /api/edits/paste "{\"from\": $A6, \"to\": [$A5], \"groups\": [\"crop\"]}"
expect "paste from image defaults" 200 ".skipped == [{\"id\":$A5,\"reason\":\"unchanged\"}]"

req POST /api/presets '{"name": "Warm contrast", "groups": ["wb", "tone"], "params": {"v": 1, "wb": {"mode": "cloudy"}, "contrast": 30, "saturation": 10}}'
expect "save preset" 200 '.preset.id > 0' '.preset.name == "Warm contrast"' '.preset.groups == ["wb","tone"]' \
  '.preset.params == {"v":1,"wb":{"mode":"cloudy","temp":5500,"tint":0},"contrast":30}' '.preset.created_at | endswith("Z")'
P1=$(jq .preset.id "$T/body")
req POST /api/presets '{"name": "Bright", "groups": ["all"], "params": {"v": 1, "exposure": 1}}'
expect "save preset all" 200 '.preset.groups == ["all"]'
P2=$(jq .preset.id "$T/body")
req POST /api/presets '{"name": "WARM CONTRAST", "groups": ["tone"], "params": {"v": 1}}'
expect "preset name taken (case-insensitive)" 409 '.error == "conflict"'
req POST /api/presets "{\"id\": $P1, \"name\": \"Warm\", \"groups\": [\"tone\", \"wb\"], \"params\": {\"v\": 1, \"exposure\": 0.3}}"
expect "replace preset" 200 ".preset.id == $P1" '.preset.name == "Warm"' '.preset.params == {"v":1,"exposure":0.3}'
req POST /api/presets '{"id": 999999, "name": "X", "groups": ["tone"], "params": {"v": 1}}'
expect "replace unknown preset" 404 '.error == "preset_not_found"'
req POST /api/presets '{"name": "", "groups": ["tone"], "params": {"v": 1}}'
expect "preset empty name" 400 '.param == "name"'
req POST /api/presets '{"name": "Y", "groups": [], "params": {"v": 1}}'
expect "preset no groups" 400 '.param == "groups"'
req POST /api/presets '{"name": "Y", "groups": ["tone"]}'
expect "preset without params" 400 '.param == "params"'
req GET /api/presets
expect "list presets" 200 '[.presets[].name] == ["Bright","Warm"]'
req DELETE "/api/presets/$P2"
expect "delete preset" 200 '.deleted == 1'
req DELETE "/api/presets/$P2"
expect "delete preset again" 404 '.error == "preset_not_found"'
req GET "/api/presets/$P1"
expect "preset id GET" 405

# ---- sessions: limit, close, prefetch -----------------------------------------------------
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 30, $VIEW}"
expect "touch S1" 200
open_ready "$A5"
open_ready "$A6"
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 31, $VIEW}"
expect "more than four sessions: the most recently used stay" 200
req POST /api/develop/render "{\"session\": \"$S2\", \"seq\": 1, $VIEW}"
expect "evicted session" 404 '.error == "session_gone"'
req POST /api/develop/close "{\"session\": \"$S1\"}"
expect "close" 200 '.closed == true'
req POST /api/develop/close '{"session": "s_unknown"}'
expect "close unknown" 200 '.closed == true'
req POST /api/develop/render "{\"session\": \"$S1\", \"seq\": 32, $VIEW}"
expect "render after close" 404 '.error == "session_gone"'
req POST /api/develop/prefetch "{\"asset_ids\": [$A1, $A2]}"
case $CODE in 204) ok;; 200) jq -e '. == {}' "$T/body" >/dev/null && ok || bad "prefetch body";; *) bad "prefetch $CODE";; esac
# 204 (developapi WriteHeader): no body and no Content-Type (OkCore 0.4 ok_res_empty).
[ "$CODE" != 204 ] || { [ "$(size)" = 0 ] && [ -z "$(hdr Content-Type)" ]; } && ok || bad "prefetch 204 carries a body or a type"
req POST /api/develop/prefetch "{\"asset_ids\": [$A1, $A1]}"
expect "prefetch duplicate ids" 400 '.param == "asset_ids"'
req POST /api/develop/prefetch '{"asset_ids": []}'
expect "prefetch empty" 400 '.param == "asset_ids"'

# ---- 6.6 export ---------------------------------------------------------------------------
req GET /api/export/gpu
expect "gpu probe" 200 '.available | type == "boolean"'
OUT=$ROOT/export/kyoto
req POST /api/export "{\"ids\": [$A1, $A3, $A6, $A1], \"dest\": \"$ROOT/export//kyoto/../kyoto/\", \"long_edge\": 400, \"quality\": 85}"
expect "start export" 202 '.job_id | test("^j_[0-9]+$")'
JOB=$(jq -r .job_id "$T/body")
wait_job "$JOB"
[ "$JOB_STATE" = done ] && ok || bad "export job state $JOB_STATE"
for f in L1000001.jpg L1000006.jpg; do
  [ "$(od -An -N2 -tx1 "$OUT/$f" 2>/dev/null | tr -d ' ')" = ffd8 ] && ok || bad "exported $f"
done
[ ! -e "$OUT/DSCF0003.jpg" ] && ok || bad "a camera JPEG asset is skipped"
[ -z "$(find "$OUT" -name '.okp-export-*')" ] && ok || bad "no temporary files left"
if jq -e . "$JOB_RESULT" >/dev/null 2>&1; then
  jq -e ".exported == 2 and .skipped == [{\"id\":$A3,\"reason\":\"unsupported_file\"}] and .failed == [] and .dest == \"$OUT\" and .files == [\"L1000001.jpg\",\"L1000006.jpg\"]" "$JOB_RESULT" >/dev/null && ok || bad "export result $(cat "$JOB_RESULT")"
fi
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"long_edge\": 200}"
wait_job "$(jq -r .job_id "$T/body")"
[ -f "$OUT/L1000001-2.jpg" ] && ok || bad "on_conflict suffix"
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"long_edge\": 200, \"on_conflict\": \"skip\"}"
wait_job "$(jq -r .job_id "$T/body")"
[ ! -e "$OUT/L1000001-3.jpg" ] && ok || bad "on_conflict skip"
req POST /api/export "{\"ids\": [$A6], \"dest\": \"$ROOT/export/tiff\", \"format\": \"tiff16\", \"long_edge\": 64, \"metadata\": \"none\", \"sharpen\": \"none\"}"
wait_job "$(jq -r .job_id "$T/body")"
case "$(od -An -N2 -c "$ROOT/export/tiff/L1000006.tif" 2>/dev/null | tr -d ' ')" in II|MM) ok;; *) bad "tiff16 export";; esac
req POST /api/export "{\"ids\": [$A1, $A6], \"dest\": \"$ROOT/export/named\", \"long_edge\": 64, \"naming\": {\"template\": \"{custom}_{date:YYYYMMDD}_{seq:4}\", \"custom_text\": \"trip\", \"seq_start\": 7}}"
wait_job "$(jq -r .job_id "$T/body")"
[ -f "$ROOT/export/named/trip_20261102_0007.jpg" ] && [ -f "$ROOT/export/named/trip_20261201_0008.jpg" ] && ok || bad "export naming: $(ls "$ROOT/export/named" 2>&1)"
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$WORK/outside\"}"
expect "export outside the root" 400 '.param == "dest"'
[ ! -e "$WORK/outside" ] && ok || bad "nothing created outside the root"
# develop.Register exclude: a dest in a storage root, the state or the cache directory gets Go's
# message (before the native root's own export-directory rule).
for d in "$W/out" "$ROOT/state/x" "$ROOT/cache"; do
  req POST /api/export "{\"ids\": [$A1], \"dest\": \"$d\"}"
  expect "export into an excluded directory ($d)" 400 '.param == "dest"' \
    '.message == "dest must not be inside a storage root, the state or the cache directory"'
done
[ ! -e "$W/out" ] && [ ! -e "$ROOT/state/x" ] && ok || bad "an excluded export created its directory"
req POST /api/export "{\"ids\": [$A1], \"dest\": \"relative/path\"}"
expect "export relative dest" 400 '.param == "dest"'
req POST /api/export "{\"ids\": [999999], \"dest\": \"$OUT\"}"
expect "export unknown asset" 404 '.error == "asset_not_found"' '.ids == [999999]'
# export by filter (export.go): the library's filter language, the ids of GET /api/assets/ids
req GET "/api/assets/ids?q=L1000001"
FIDS=$(jq -c .ids "$T/body")
req POST /api/export "{\"filter\": \"q=L1000001\", \"dest\": \"$ROOT/export/byfilter\", \"long_edge\": 64}"
expect "export by filter" 202 '.job_id | test("^j_[0-9]{5,}$")'
wait_job "$(jq -r .job_id "$T/body")"
[ "$JOB_STATE" = done ] && [ "$FIDS" = "[$A1]" ] && ok || bad "export by filter job $JOB_STATE ids $FIDS"
[ "$(ls "$ROOT/export/byfilter" 2>&1 | tr '\n' ' ')" = "L1000001.jpg " ] && ok || bad "export by filter files: $(ls "$ROOT/export/byfilter" 2>&1)"
jq -e '.exported == 1 and .failed == []' "$JOB_RESULT" >/dev/null && ok || bad "export by filter result $(cat "$JOB_RESULT")"
req POST /api/export "{\"filter\": \"q=nothing-matches-this\", \"dest\": \"$ROOT/export/byfilter0\"}"
expect "export by filter, no match" 202 '.job_id != null'
wait_job "$(jq -r .job_id "$T/body")"
[ "$JOB_STATE" = done ] && jq -e '.exported == 0' "$JOB_RESULT" >/dev/null && ok || bad "empty filter export $JOB_STATE $(cat "$JOB_RESULT")"
req POST /api/export "{\"filter\": \"rating=3&nope=1\", \"dest\": \"$OUT\"}"
expect "export by filter, unknown parameter" 400 '.error == "bad_filter"' '.param == "nope"'
req POST /api/export "{\"filter\": \"?rating=3\", \"dest\": \"$OUT\"}"
expect "export by filter, leading ?" 400 '.error == "bad_filter"' '.param == "query"'
req POST /api/export "{\"filter\": \"rating=9\", \"dest\": \"$OUT\"}"
expect "export by filter, bad value" 400 '.error == "bad_filter"' '.param == "rating"'
req POST /api/export "{\"filter\": \"folder=999999\", \"dest\": \"$OUT\"}"
expect "export by filter, unknown folder" 400 '.error == "bad_filter"' '.param == "folder"'
req POST /api/export "{\"filter\": 3, \"dest\": \"$OUT\"}"
expect "export by filter, wrong type" 400 '.error == "bad_request"'
req POST /api/export "{\"ids\": [$A1], \"filter\": \"x\", \"dest\": \"$OUT\"}"
expect "export ids and filter" 400 '.param == "ids"'
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"format\": \"png\"}"
expect "export bad format" 400 '.param == "format"'
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"long_edge\": 8}"
expect "export bad long_edge" 400 '.param == "long_edge"'
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"naming\": {\"template\": \"{nope}\"}}"
expect "export bad naming" 400 '.param == "naming"'
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$OUT\", \"naming\": {\"template\": \"{custom}\"}}"
expect "export empty custom name" 400 '.param == "custom_text"'
: > "$ROOT/export/afile"
req POST /api/export "{\"ids\": [$A1], \"dest\": \"$ROOT/export/afile/x\"}"
expect "export dest under a file" 400 '.error == "fs_not_dir"'

req POST /api/export/presets "{\"name\": \"Web\", \"dest\": \"$OUT\", \"long_edge\": 2048, \"quality\": 80}"
expect "save export preset" 200 '.preset.id == 1' '.preset.name == "Web"' ".preset.dest == \"$OUT\"" '.preset.ask_dest == false' \
  '.preset.format == "jpeg"' '.preset.gpu == true' '.preset.reencode == false' '.preset.quality == 80' \
  '.preset.subsampling == "420"' '.preset.long_edge == 2048' '.preset.sharpen == "screen"' '.preset.metadata == "all"' \
  '.preset.on_conflict == "suffix"' '.preset.naming == {"template":"{original}","custom_text":"","seq_start":1,"seq_pad":3}'
req POST /api/export/presets '{"name": "ask", "ask_dest": true, "dest": "/ignored", "format": "tiff8"}'
expect "export preset ask_dest" 200 '.preset.id == 2' '.preset.dest == ""' '.preset.format == "tiff8"'
req POST /api/export/presets '{"name": "web", "ask_dest": true}'
expect "export preset name taken" 409 '.error == "conflict"'
req POST /api/export/presets '{"name": "Out", "dest": "/etc"}'
expect "export preset dest outside the root" 400 '.param == "dest"'
req POST /api/export/presets '{"id": 1, "name": "Web small", "ask_dest": true, "long_edge": 1024}'
expect "replace export preset" 200 '.preset.id == 1' '.preset.long_edge == 1024'
req GET /api/export/presets
expect "list export presets" 200 '[.presets[].name] == ["ask","Web small"]'
req DELETE /api/export/presets/2
expect "delete export preset" 200 '.deleted == 1'
req DELETE /api/export/presets/2
expect "delete export preset again" 404 '.error == "preset_not_found"'
[ "$(db "SELECT json_extract(value, '\$.next_id') FROM settings WHERE key = 'export.presets'")" = 3 ] && ok || bad "export presets store"

# ---- the host survived --------------------------------------------------------------------
kill -0 "$PID" 2>/dev/null && ok || bad "the host is still running"
if grep -q "ERROR: AddressSanitizer\|WARNING: ThreadSanitizer\|runtime error:" "$T/host.err"; then bad "sanitizer report"; cat "$T/host.err" >&2; fi

echo "develop.sh: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
