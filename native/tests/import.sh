#!/bin/sh
# native/tests/import.sh - focused HTTP tests of the native import module (native/import.c,
# native/im_*.c): GET /api/fs/list, GET /api/import/sources, the import scan, its items and
# thumbnails, POST /api/import, POST /api/import/in-place, POST /api/import/upload, plus crash
# recovery and cancellation of an import.
#
#   BIN=build/okphotos-native sh native/tests/import.sh     (run from the repository root)
#
# Every library root is fresh and synthetic: made by `make native-init ROOT=...` (or by
# $NATIVE_INIT ROOT when set) under a scratch directory that is removed at the end. Every image
# is rendered by the C core (okphotoctl export of its synthetic chart). Nothing outside the
# scratch directory is read or written; no network beyond 127.0.0.1.
# Needs: curl, jq, sqlite3 (CLI), sha256sum, file, and build/okphotoctl (made with `make core`
# when missing). The server must print its URL as the first line of stdout and stop on SIGTERM.
set -u

die() { echo "import.sh: $*" >&2; exit 2; }
[ -n "${BIN:-}" ] || die "set BIN to the native daemon binary"
[ -x "$BIN" ] || die "$BIN is not executable"
for c in curl jq sqlite3 sha256sum file; do command -v $c >/dev/null || die "$c not found"; done
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"

SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-import-test.XXXXXX") || die "mktemp failed"
SCRATCH=$(cd "$SCRATCH" && pwd -P)
PID=
cleanup() {
  [ -n "$PID" ] && kill "$PID" 2>/dev/null
  [ -n "$PID" ] && wait "$PID" 2>/dev/null
  rm -rf "$SCRATCH"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

FAILS=0 CHECKS=0
ok() { CHECKS=$((CHECKS + 1)); }
bad() { CHECKS=$((CHECKS + 1)); FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
check() { # check DESC COMMAND...
  d=$1; shift
  if "$@"; then ok; else bad "$d"; fi
}

init_root() { # init_root DIR
  if [ -n "${NATIVE_INIT:-}" ]; then $NATIVE_INIT "$1" >/dev/null || die "NATIVE_INIT $1 failed"
  else make -s native-init ROOT="$1" >/dev/null || die "make native-init ROOT=$1 failed"; fi
  [ -f "$1/state/catalog/okphotos.db" ] || die "no catalog in $1"
  for d in inbox originals temp cache; do mkdir -p "$1/$d"; done
}

start() { # start ROOT [ENV=VALUE...]: runs the daemon, sets URL
  r=$1; shift
  : > "$SCRATCH/url"
  env "$@" "$BIN" --root "$r" --port 0 > "$SCRATCH/url" 2>> "$SCRATCH/server.log" &
  PID=$!
  i=0
  while [ ! -s "$SCRATCH/url" ]; do
    i=$((i + 1)); [ $i -gt 200 ] && die "the daemon printed no URL (see $SCRATCH/server.log)"
    kill -0 "$PID" 2>/dev/null || die "the daemon exited: $(tail -5 "$SCRATCH/server.log")"
    sleep 0.05
  done
  URL=$(head -1 "$SCRATCH/url"); URL=${URL%/}
}

stop() {
  [ -n "$PID" ] || return 0
  kill "$PID" 2>/dev/null; wait "$PID" 2>/dev/null; PID=
}

# req METHOD PATH [curl args]: sets ST (HTTP status); the body is in $SCRATCH/body.
req() {
  m=$1 p=$2; shift 2
  ST=$(curl -s --path-as-is -o "$SCRATCH/body" -w '%{http_code}' -X "$m" -H 'X-OKPhotos: 1' "$@" "$URL$p") || ST=000
}
get() { req GET "$@"; }
post() { req POST "$1" -H 'Content-Type: application/json' --data-binary "$2"; }
upload() { req POST "/api/import/upload?name=$1" -H 'Content-Type: application/octet-stream' --data-binary "@$2"; }
j() { jq -r "$1" "$SCRATCH/body"; }
status_is() { [ "$ST" = "$1" ] || { echo "  got HTTP $ST: $(head -c 300 "$SCRATCH/body")" >&2; return 1; }; }
err_is() { status_is "$1" && [ "$(j .error)" = "$2" ] || { echo "  error: $(head -c 300 "$SCRATCH/body")" >&2; return 1; }; }
param_is() { err_is 400 bad_request && [ "$(j .param)" = "$1" ]; }
eq() { [ "$1" = "$2" ] || { echo "  want [$2] got [$1]" >&2; return 1; }; }

# wait_job ID: polls GET /api/jobs/ID until it ends; sets JSTATE and RESULT (a file).
wait_job() {
  i=0
  while :; do
    get "/api/jobs/$1"
    JSTATE=$(j '.job.state // empty')
    case $JSTATE in done|failed|cancelled) break;; esac
    i=$((i + 1)); [ $i -gt 1200 ] && { JSTATE=timeout; break; }
    sleep 0.05
  done
  jq -c '.job.result // (.job.progress.message | fromjson? // null)' "$SCRATCH/body" > "$SCRATCH/result"
}
r() { jq -r "$1" "$SCRATCH/result"; }

sha() { sha256sum "$1" | cut -c1-64; }
q() { sqlite3 -batch "$ROOT/state/catalog/okphotos.db" "$1"; }
jpeg_dims() { file -b "$1" | grep -q '^JPEG image data' && file -b "$1" | grep -o '[0-9]*x[0-9]*,' | tail -1 | tr -d ,; }

# The catalog and originals agree: every stored asset is a file with its bytes, every file in
# originals (but the names given) is an asset, no part file is left, the database is sound.
consistent() {
  bad_n=0
  q "SELECT stored_path || '|' || size || '|' || lower(hex(coalesce(file_sha256, sha256))) FROM assets WHERE tier = 'working'" |
  while IFS='|' read -r p s h; do
    f="$ROOT/originals/$p"
    [ -f "$f" ] && [ "$(wc -c < "$f")" -eq "$s" ] && [ "$(sha "$f")" = "$h" ] || { echo "  asset file $p is wrong" >&2; exit 1; }
  done || bad_n=1
  (cd "$ROOT/originals" && find . -type f ! -name '.*' | sed 's|^\./||' | sort) > "$SCRATCH/files"
  q "SELECT stored_path FROM assets WHERE tier = 'working' ORDER BY 1" | sort > "$SCRATCH/stored"
  extra=$(comm -23 "$SCRATCH/files" "$SCRATCH/stored" | grep -v -x -F -f "$SCRATCH/unmanaged" 2>/dev/null)
  [ -z "$extra" ] || { echo "  files without an asset: $extra" >&2; bad_n=1; }
  [ -z "$(find "$ROOT/temp" -name '*.part')" ] || { echo "  part files left in temp" >&2; bad_n=1; }
  [ "$(q 'PRAGMA integrity_check')" = ok ] || bad_n=1
  [ -z "$(q 'PRAGMA foreign_key_check')" ] || { echo "  foreign key problems" >&2; bad_n=1; }
  return $bad_n
}
: > "$SCRATCH/unmanaged"

# ---- generated images ---------------------------------------------------------------------------
IMG=$SCRATCH/img; mkdir -p "$IMG"
render() { "$CTL" export "synthetic:$1" --out "$2" --quality "${3:-90}" --metadata none --no-icc >/dev/null || die "okphotoctl export failed"; }
render 1200x800 "$IMG/a.jpg"
render 900x600 "$IMG/b.jpg"
render 640x480 "$IMG/c.jpg"
render 800x800 "$IMG/d.jpg"
"$CTL" export synthetic:600x400 --out "$IMG/t.tif" --format tiff8 --metadata none --no-icc >/dev/null || die "tiff export failed"
# o6.jpg: a.jpg with EXIF orientation 6 (an APP1 right after SOI): its thumbnail must be upright.
{ head -c 2 "$IMG/a.jpg"
  printf '\377\341\000\042Exif\000\000II*\000\010\000\000\000\001\000\022\001\003\000\001\000\000\000\006\000\000\000\000\000\000\000'
  tail -c +3 "$IMG/a.jpg"; } > "$IMG/o6.jpg"
printf '\377\330\377\340 not really a jpeg' > "$IMG/broken.jpg"
# Distinct bytes, same picture: data after EOI is ignored by decoders.
variant() { { cat "$1"; printf 'variant %s' "$2"; } > "$3"; }

ROOT=$SCRATCH/lib1
init_root "$ROOT"
ROOT=$(cd "$ROOT" && pwd -P)
start "$ROOT"
INBOX=$ROOT/inbox

# ---- POST /api/import/upload --------------------------------------------------------------------
upload A.JPG "$IMG/a.jpg"
check "upload stores the body" status_is 200
check "upload reports the sha" eq "$(j .sha256)" "$(sha "$IMG/a.jpg")"
check "upload names the inbox path" eq "$(j .path)" "$INBOX/A.JPG"
check "uploaded bytes are identical" eq "$(sha "$INBOX/A.JPG")" "$(sha "$IMG/a.jpg")"
upload A.JPG "$IMG/b.jpg"
check "upload never replaces a file" err_is 409 dest_exists
check "the first upload is unchanged" eq "$(sha "$INBOX/A.JPG")" "$(sha "$IMG/a.jpg")"
upload .hidden.jpg "$IMG/a.jpg";      check "upload refuses dot names" param_is name
upload 'sub%2FX.JPG' "$IMG/a.jpg";    check "upload refuses a path" param_is name
upload '..' "$IMG/a.jpg";             check "upload refuses .." param_is name
upload notes.txt "$IMG/a.jpg";        check "upload refuses non-images" param_is name
upload X.JPG "$IMG/t.tif";            check "upload checks the bytes" param_is body
req POST "/api/import/upload?name=Y.JPG" -H 'Content-Type: application/octet-stream' --data-binary ''
check "upload refuses an empty body" param_is body
req POST "/api/import/upload?name=Y.JPG" -H 'Content-Type: text/plain' --data-binary "@$IMG/a.jpg"
check "upload checks the media type" err_is 415 unsupported_media_type
req POST "/api/import/upload?name=Y.JPG&x=1" -H 'Content-Type: image/jpeg' --data-binary "@$IMG/a.jpg"
check "upload refuses unknown query parameters" param_is x
get "/api/import/upload?name=Y.JPG"; check "upload is POST only" err_is 405 method_not_allowed
check "refused uploads leave nothing" eq "$(ls "$INBOX" | tr '\n' ' ')" "A.JPG "
check "no part files after uploads" eq "$(ls "$ROOT/temp" | grep -c part)" 0

# ---- the inbox tree for the scans ----------------------------------------------------------------
D=$INBOX/card/DCIM
mkdir -p "$D/100TEST" "$D/101TEST" "$D/.Trashes" "$INBOX/outside-target"
cp "$IMG/b.jpg" "$D/100TEST/B.JPG"
cp "$IMG/b.jpg" "$D/100TEST/B_COPY.JPG"          # same bytes as B.JPG: duplicate in the scan
cp "$IMG/o6.jpg" "$D/100TEST/O6.JPG"
cp "$IMG/t.tif" "$D/100TEST/SCAN.TIF"
cp "$IMG/broken.jpg" "$D/100TEST/BROKEN.JPG"
: > "$D/100TEST/EMPTY.JPG"
cp "$IMG/a.jpg" "$D/100TEST/._B.JPG"             # AppleDouble companion: ignored
cp "$IMG/a.jpg" "$D/.Trashes/X.JPG"              # inside an ignored directory
cp "$IMG/c.jpg" "$D/101TEST/C.JPG"
cp "$IMG/c.jpg" "$INBOX/outside-target/LINKED.JPG"
ln -s "$INBOX/outside-target/LINKED.JPG" "$D/101TEST/LINK.JPG"   # symlinks are skipped
ln -s "$INBOX/outside-target" "$D/101TEST/LINKDIR"
ln -s /etc "$INBOX/etc-link"

# ---- GET /api/fs/list ----------------------------------------------------------------------------
get "/api/fs/list"
check "fs/list defaults to the inbox" eq "$(j .path)" "$INBOX"
check "the inbox top has no parent" eq "$(j .parent)" null
check "fs/list lists directories only by default" eq "$(j '[.entries[].name] | join(",")')" "card,outside-target"
get "/api/fs/list?path=$INBOX&files=1"
check "fs/list files=1 adds files, directories first" eq "$(j '[.entries[].name] | join(",")')" "card,outside-target,A.JPG"
check "fs/list file entry" eq "$(j '.entries[2] | "\(.dir) \(.size) \(.readable)"')" "false $(wc -c < "$IMG/a.jpg") true"
check "fs/list directory size is null" eq "$(j '.entries[0].size')" null
check "fs/list mtime is RFC 3339" sh -c "jq -r '.entries[0].mtime' '$SCRATCH/body' | grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}Z$'"
get "/api/fs/list?path=$D/101TEST&files=1"
check "fs/list never lists symlinks" eq "$(j '[.entries[].name] | join(",")')" "C.JPG"
check "fs/list parent" eq "$(j .parent)" "$D"
get "/api/fs/list?path=$INBOX/etc-link";            check "fs/list refuses a symlink" err_is 403 fs_denied
get "/api/fs/list?path=$D/101TEST/LINKDIR";         check "fs/list refuses a symlinked directory" err_is 403 fs_denied
get "/api/fs/list?path=/etc";                       check "fs/list refuses paths outside the library" err_is 403 fs_denied
get "/api/fs/list?path=$ROOT/state";                check "fs/list refuses the state directory" err_is 403 fs_denied
get "/api/fs/list?path=$INBOX/card/../card";        check "fs/list wants a clean path" param_is path
get "/api/fs/list?path=inbox";                      check "fs/list wants an absolute path" param_is path
get "/api/fs/list?path=$INBOX/nope";                check "fs/list missing" err_is 404 fs_not_found
get "/api/fs/list?path=$INBOX/A.JPG";               check "fs/list on a file" err_is 400 fs_not_dir
get "/api/fs/list?files=2";                         check "fs/list files must be 0 or 1" param_is files
get "/api/fs/list?path=$INBOX&path=$INBOX";         check "fs/list path once" param_is path
get "/api/fs/list?bogus=1";                         check "fs/list unknown parameter" param_is bogus
get "/api/fs/list?path=$ROOT/originals"
check "fs/list in originals has in_root" eq "$(j '.in_root | "\(.role):\(.folder)"')" "working:"
req POST "/api/fs/list";                            check "fs/list is GET only" err_is 405 method_not_allowed

# ---- GET /api/import/sources ---------------------------------------------------------------------
get "/api/import/sources"
check "sources lists the inbox" eq "$(j '.sources[0] | "\(.kind) \(.path) \(.read_only)"')" "home $INBOX false"
check "sources never lists originals" eq "$(j "[.sources[] | select(.path == \"$ROOT/originals\")] | length")" 0

# ---- POST /api/import/scan: errors ---------------------------------------------------------------
post /api/import/scan '{"dest_folder":"x"}';                       check "scan needs source" param_is source
post /api/import/scan "{\"source\":\"$D\",\"bogus\":1}";           check "scan unknown field" param_is bogus
post /api/import/scan "{\"source\":\"$D/../DCIM\"}";               check "scan clean source" param_is source
post /api/import/scan "{\"source\":\"$D\",\"dest_folder\":\"/x\"}"; check "scan dest_folder shape" param_is dest_folder
post /api/import/scan "{\"source\":\"$D\",\"dest_folder\":\"a/.b\"}"; check "scan dest_folder dot segment" param_is dest_folder
post /api/import/scan '{"source":"/etc"}';                         check "scan outside the library" err_is 403 fs_denied
post /api/import/scan "{\"source\":\"$ROOT/state\"}";              check "scan of state" err_is 409 source_in_state
post /api/import/scan "{\"source\":\"$ROOT/cache\"}";              check "scan of cache" err_is 409 source_in_state
post /api/import/scan "{\"source\":\"$INBOX/nope\"}";              check "scan of a missing directory" err_is 404 fs_not_found
post /api/import/scan "{\"source\":\"$INBOX/A.JPG\"}";             check "scan of a file" err_is 400 fs_not_dir
post /api/import/scan "{\"source\":\"$INBOX/etc-link\"}";          check "scan of a symlink" err_is 403 fs_denied
post /api/import/scan '[1]';                                       check "scan body must be an object" err_is 400 invalid_json
post /api/import/scan '{"source":';                                check "scan malformed body" err_is 400 invalid_json
req POST /api/import/scan -H 'Content-Type: text/plain' --data-binary "{\"source\":\"$D\"}"
check "scan media type" err_is 415 unsupported_media_type
get /api/import/scan;                                              check "scan is POST only" err_is 405 method_not_allowed
get /api/import/scan/sc_9999;                                      check "unknown scan" err_is 404 scan_not_found
get "/api/import/scan/bad%20id";                                   check "invalid scan id" err_is 404 scan_not_found

# ---- a scan of the card -------------------------------------------------------------------------
post /api/import/scan "{\"source\":\"$D\",\"dest_folder\":\"2026/Kyoto\"}"
check "scan starts a job" status_is 202
SCAN=$(j .scan_id) JOB=$(j .job_id)
check "scan id shape" sh -c "echo '$SCAN' | grep -Eq '^[A-Za-z0-9_-]{1,64}$'"
wait_job "$JOB"
check "scan job done" eq "$JSTATE" done
get "/api/import/scan/$SCAN"
check "scan state" eq "$(j .state)" done
check "scan source and dest" eq "$(j '"\(.source)|\(.dest_folder)|\(.in_root)"')" "$D|2026/Kyoto|null"
# 100TEST: B, B_COPY (duplicate of B), BROKEN, EMPTY (damaged), O6, SCAN.TIF; 101TEST: C
check "scan counts" eq "$(j '.counts | "\(.total) \(.new) \(.duplicate) \(.damaged) \(.collision)"')" "7 5 1 1 0"
check "scan ignored names" eq "$(j .ignored)" 2
SIZES=$(( $(wc -c < "$IMG/b.jpg") * 2 + $(wc -c < "$IMG/o6.jpg") + $(wc -c < "$IMG/t.tif") + $(wc -c < "$IMG/broken.jpg") + $(wc -c < "$IMG/c.jpg") ))
TOIMP=$(( SIZES - $(wc -c < "$IMG/b.jpg") ))
check "scan bytes" eq "$(j '.bytes | "\(.total) \(.to_import)"')" "$SIZES $TOIMP"
check "scan folders" eq "$(j '[.folders[] | "\(.rel):\(.new)/\(.duplicate)/\(.damaged)"] | join(" ")')" "100TEST:4/1/1 101TEST:1/0/0"
check "scan space" eq "$(j '.space.fits')" true
get "/api/import/scan/$SCAN/items"
check "items in rel order" eq "$(j '[.items[].rel] | join(",")')" \
  "100TEST/B.JPG,100TEST/BROKEN.JPG,100TEST/B_COPY.JPG,100TEST/EMPTY.JPG,100TEST/O6.JPG,100TEST/SCAN.TIF,101TEST/C.JPG"
check "item indexes" eq "$(j '[.items[].index] | join(",")')" "0,1,2,3,4,5,6"
check "duplicate in the scan" eq "$(j '.items[2] | "\(.status) \(.import) \(.duplicate_of)"')" "duplicate false null"
check "empty file" eq "$(j '.items[3] | "\(.status) \(.damaged) \(.import)"')" "damaged empty false"
check "kinds" eq "$(j '[.items[].kind] | join(",")')" "jpeg,jpeg,jpeg,jpeg,jpeg,other,jpeg"
check "previews" eq "$(j '[.items[].preview] | join(",")')" "true,true,true,false,true,false,true"
check "item mtime" eq "$(j '.items[0].mtime | test("^[0-9-]{10}T[0-9:]{8}(\\.[0-9]+)?Z$")')" true
get "/api/import/scan/$SCAN/items?limit=3"
check "items page 1" eq "$(j '"\([.items[].index] | join(",")) \(.next)"')" "0,1,2 i3"
get "/api/import/scan/$SCAN/items?limit=3&after=i3"
check "items page 2" eq "$(j '"\([.items[].index] | join(",")) \(.next)"')" "3,4,5 i6"
get "/api/import/scan/$SCAN/items?status=duplicate,damaged"
check "items status filter" eq "$(j '[.items[].index] | join(",")')" "2,3"
get "/api/import/scan/$SCAN/items?folder=101TEST"
check "items folder filter" eq "$(j '[.items[].rel] | join(",")')" "101TEST/C.JPG"
get "/api/import/scan/$SCAN/items?limit=0";        check "items limit range" param_is limit
get "/api/import/scan/$SCAN/items?limit=1001";     check "items limit max" param_is limit
get "/api/import/scan/$SCAN/items?after=x";        check "items bad cursor" param_is after
get "/api/import/scan/$SCAN/items?status=old";     check "items bad status" param_is status
get "/api/import/scan/$SCAN/items?sort=rel";       check "items unknown parameter" param_is sort

# ---- GET /img/scan --------------------------------------------------------------------------------
get "/img/scan/$SCAN/0"
cp "$SCRATCH/body" "$SCRATCH/t0.jpg"
check "scan thumbnail" status_is 200
check "scan thumbnail is a 384 px JPEG" eq "$(jpeg_dims "$SCRATCH/t0.jpg")" "384x256"
get "/img/scan/$SCAN/4"
cp "$SCRATCH/body" "$SCRATCH/t4.jpg"
check "scan thumbnail is upright (EXIF orientation 6)" eq "$(jpeg_dims "$SCRATCH/t4.jpg")" "256x384"
get "/img/scan/$SCAN/5";      check "no thumbnail for a TIFF without a preview" err_is 404 no_preview
get "/img/scan/$SCAN/1";      check "no thumbnail for a broken JPEG" err_is 404 no_preview
get "/img/scan/$SCAN/3";      check "no thumbnail for an empty file" err_is 404 no_preview
get "/img/scan/$SCAN/99";     check "no thumbnail past the end" err_is 404 no_preview
get "/img/scan/$SCAN/x";      check "no thumbnail for a bad index" err_is 404 no_preview
get "/img/scan/sc_9999/0";    check "thumbnail of an unknown scan" err_is 404 scan_not_found

# ---- POST /api/import ----------------------------------------------------------------------------
post /api/import '{}';                                                   check "import needs scan_id" param_is scan_id
post /api/import '{"scan_id":"sc_9999"}';                                check "import of an unknown scan" err_is 404 scan_not_found
post /api/import "{\"scan_id\":\"$SCAN\",\"exclude\":[\"nope.jpg\"]}";  check "import exclude must name scan files" param_is exclude
post /api/import "{\"scan_id\":\"$SCAN\",\"exclude\":\"x\"}";           check "import exclude must be a list" param_is exclude
post /api/import "{\"scan_id\":\"$SCAN\",\"x\":1}";                     check "import unknown field" param_is x
post /api/import "{\"scan_id\":\"$SCAN\",\"exclude\":[\"100TEST/SCAN.TIF\"]}"
check "import starts" status_is 202
IMPORT=$(j .import_id) JOB=$(j .job_id)
check "import id" eq "$IMPORT" i_00001
wait_job "$JOB"
check "import job done" eq "$JSTATE" done
check "import result" eq "$(r '"\(.import_id) \(.imported) \(.duplicates) \(.excluded) \(.failed | length)"')" "i_00001 4 1 1 0"
check "import result damaged" eq "$(r '[.damaged[] | "\(.rel):\(.damaged):\(.asset_id)"] | join(",")')" "100TEST/EMPTY.JPG:empty:null"
check "dest_folder_id" eq "$(r .dest_folder_id)" "$(q "SELECT id FROM folders WHERE path = '2026/Kyoto'")"
K=$ROOT/originals/2026/Kyoto
check "imported files keep their bytes" eq "$(sha "$K/100TEST/B.JPG") $(sha "$K/101TEST/C.JPG")" "$(sha "$IMG/b.jpg") $(sha "$IMG/c.jpg")"
check "duplicates and excluded files are not copied" eq "$(ls "$K/100TEST" | tr '\n' ' ')" "B.JPG BROKEN.JPG O6.JPG "
check "the source is unchanged" eq "$(ls -A "$D/100TEST" | wc -l) $(sha "$D/100TEST/B.JPG")" "7 $(sha "$IMG/b.jpg")"
check "assets" eq "$(q "SELECT group_concat(want_path || ':' || kind || ':' || tier || ':' || local_state || ':' || (want_path = stored_path) || ':' || sync_pending, ' ') FROM (SELECT * FROM assets ORDER BY want_path)")" \
  "2026/Kyoto/100TEST/B.JPG:jpeg:working:none:1:0 2026/Kyoto/100TEST/BROKEN.JPG:jpeg:working:none:1:0 2026/Kyoto/100TEST/O6.JPG:jpeg:working:none:1:0 2026/Kyoto/101TEST/C.JPG:jpeg:working:none:1:0"
check "asset metadata" eq "$(q "SELECT width || 'x' || height || ' o' || orientation || ' ' || import_id || ' ' || develop_reason FROM assets WHERE name = 'O6.JPG'")" "1200x800 o6 i_00001 jpeg"
check "asset source_path" eq "$(q "SELECT source_path FROM assets WHERE name = 'C.JPG'")" "$D/101TEST/C.JPG"
check "plan rows" eq "$(q "SELECT group_concat(state, ',') FROM (SELECT state FROM import_files WHERE import_id = 'i_00001' ORDER BY idx)")" \
  "stored,stored,duplicate,empty,stored,excluded,stored"
check "import is done" eq "$(q "SELECT state FROM imports")" done
for n in B C O6; do
  s=$(q "SELECT lower(hex(sha256)) FROM assets WHERE name = '$n.JPG'")
  t=$ROOT/cache/thumbs/$(echo "$s" | cut -c1-2)/$(echo "$s" | cut -c3-4)/$s-0.jpg
  p=$ROOT/cache/previews/$(echo "$s" | cut -c1-2)/$(echo "$s" | cut -c3-4)/$s-0.jpg
  check "thumbnail of $n is a JPEG within 384 px" sh -c "d=\$(file -b '$t'); echo \"\$d\" | grep -q '^JPEG' && echo \"\$d\" | grep -Eq '(384x[0-9]+|[0-9]+x384),'"
  check "preview of $n is a JPEG" sh -c "file -b '$p' | grep -q '^JPEG'"
done
s=$(q "SELECT lower(hex(sha256)) FROM assets WHERE name = 'O6.JPG'")
check "asset thumbnail is upright" eq "$(jpeg_dims "$ROOT/cache/thumbs/$(echo "$s" | cut -c1-2)/$(echo "$s" | cut -c3-4)/$s-0.jpg")" "256x384"
check "no renditions for a broken JPEG" eq "$(find "$ROOT/cache" -name "$(q "SELECT lower(hex(sha256)) FROM assets WHERE name = 'BROKEN.JPG'")*" | wc -l)" 0
get "/api/import/scan/$SCAN";  check "an imported scan is gone" err_is 404 scan_not_found
check "catalog and originals agree" consistent

# ---- a second scan: duplicates by content, collisions by name ------------------------------------
post /api/import/scan "{\"source\":\"$D\",\"dest_folder\":\"2026/Kyoto\"}"; wait_job "$(j .job_id)"
SCAN=$(jq -r .scan_id "$SCRATCH/result")
get "/api/import/scan/$SCAN"
check "a re-scan finds duplicates" eq "$(j '.counts | "\(.new) \(.duplicate) \(.damaged)"')" "1 5 1"
get "/api/import/scan/$SCAN/items?status=duplicate"
check "duplicate_of names the asset" eq "$(j '[.items[] | select(.rel == "101TEST/C.JPG") | .duplicate_of][0]')" "$(q "SELECT id FROM assets WHERE name = 'C.JPG'")"
mkdir -p "$INBOX/second/100TEST"
variant "$IMG/a.jpg" 1 "$INBOX/second/100TEST/b.jpg"      # new bytes, name clash (case-insensitive)
variant "$IMG/a.jpg" 2 "$INBOX/second/100TEST/B-2.JPG"    # takes the name the clash would get
variant "$IMG/a.jpg" 3 "$INBOX/second/100TEST/NEW.JPG"
variant "$IMG/a.jpg" 4 "$INBOX/second/TOP.JPG"
post /api/import/scan "{\"source\":\"$INBOX/second\",\"dest_folder\":\"2026/Kyoto\"}"; wait_job "$(j .job_id)"
SCAN2=$(jq -r .scan_id "$SCRATCH/result")
get "/api/import/scan/$SCAN2/items"
check "collision statuses" eq "$(j '[.items[] | "\(.rel)>\(.status)>\(.dest_name)"] | join(" ")')" \
  "100TEST/B-2.JPG>new>B-2.JPG 100TEST/NEW.JPG>new>NEW.JPG 100TEST/b.jpg>collision>b-3.jpg TOP.JPG>new>TOP.JPG"
post /api/import "{\"scan_id\":\"$SCAN2\"}"; wait_job "$(j .job_id)"
check "collision import" eq "$(r '"\(.imported) \([.collisions[] | "\(.rel)>\(.dest_name)"] | join(","))"')" "4 100TEST/b.jpg>b-3.jpg"
check "collision file" eq "$(sha "$K/100TEST/b-3.jpg")" "$(sha "$INBOX/second/100TEST/b.jpg")"
check "the earlier file is untouched" eq "$(sha "$K/100TEST/B.JPG")" "$(sha "$IMG/b.jpg")"
check "TOP.JPG lands in the destination folder" test -f "$K/TOP.JPG"
check "catalog and originals agree after collisions" consistent

# dest_folder "" with files at the top of the source
mkdir -p "$INBOX/third"; variant "$IMG/c.jpg" 5 "$INBOX/third/TOP3.JPG"
post /api/import/scan "{\"source\":\"$INBOX/third\"}"; wait_job "$(j .job_id)"
S3=$(jq -r .scan_id "$SCRATCH/result")
post /api/import "{\"scan_id\":\"$S3\"}";      check "top-level files need a destination folder" param_is dest_folder
post /api/import "{\"scan_id\":\"$S3\",\"exclude\":[\"TOP3.JPG\"]}"; wait_job "$(j .job_id)"
check "excluding them imports nothing" eq "$(r '"\(.imported) \(.excluded)"')" "0 1"

# A destination name taken by a file nobody catalogued gets the next suffix.
variant "$IMG/d.jpg" 6 "$IMG/d6.jpg"
mkdir -p "$K/101TEST"; cp "$IMG/d6.jpg" "$K/101TEST/D.JPG"; echo "2026/Kyoto/101TEST/D.JPG" >> "$SCRATCH/unmanaged"
mkdir -p "$INBOX/fourth/101TEST"; variant "$IMG/d.jpg" 7 "$INBOX/fourth/101TEST/D.JPG"
post /api/import/scan "{\"source\":\"$INBOX/fourth\",\"dest_folder\":\"2026/Kyoto\"}"; wait_job "$(j .job_id)"
S4=$(jq -r .scan_id "$SCRATCH/result")
get "/api/import/scan/$S4/items"
check "a file on disk takes the name" eq "$(j '.items[0] | "\(.status) \(.dest_name)"')" "collision D-2.JPG"
post /api/import "{\"scan_id\":\"$S4\"}"; wait_job "$(j .job_id)"
check "the uncatalogued file is never replaced" eq "$(sha "$K/101TEST/D.JPG")" "$(sha "$IMG/d6.jpg")"
check "the import is stored beside it" eq "$(sha "$K/101TEST/D-2.JPG")" "$(sha "$INBOX/fourth/101TEST/D.JPG")"
check "catalog and originals agree with an uncatalogued file" consistent

# ---- recent sources ---------------------------------------------------------------------------------
get "/api/import/sources"
check "sources lists recent imports" eq "$(j '[.sources[] | select(.kind == "recent") | .path] | join(",")')" "$INBOX/fourth,$INBOX/third,$INBOX/second,$D"

# ---- POST /api/import/in-place ---------------------------------------------------------------------
post /api/import/in-place '{}';                                   check "in-place needs folder" param_is folder
post /api/import/in-place '{"folder":"/x"}';                      check "in-place folder shape" param_is folder
post /api/import/in-place '{"folder":"","tier":"x"}';             check "in-place tier" param_is tier
post /api/import/in-place '{"folder":"","tier":"picked"}'
check "in-place without a picked root" err_is 503 root_offline
check "root_offline names the root" eq "$(j .root)" picked
M=$ROOT/originals/Manual/Day1
mkdir -p "$M"
variant "$IMG/c.jpg" 8 "$M/IMG_1.JPG"
cp "$IMG/b.jpg" "$M/SAME_AS_B.JPG"           # the bytes of an asset: known, not catalogued twice
: > "$M/EMPTY.JPG"
echo 'sidecar' > "$M/IMG_1.JPG.okp"
cp "$IMG/a.jpg" "$M/.hidden.jpg"
variant "$IMG/a.jpg" 9 "$ROOT/originals/ROOTFILE.JPG"
ln -s "$M/IMG_1.JPG" "$M/LINK.JPG"
printf '%s\n' Manual/Day1/SAME_AS_B.JPG Manual/Day1/EMPTY.JPG Manual/Day1/IMG_1.JPG.okp ROOTFILE.JPG >> "$SCRATCH/unmanaged"
# Known: every asset at its place, and SAME_AS_B by its bytes. Added: IMG_1.JPG and the
# uncatalogued 2026/Kyoto/101TEST/D.JPG.
ASSETS=$(q "SELECT count(*) FROM assets")
post /api/import/in-place '{"folder":"","tier":null}'
check "in-place starts" status_is 202
wait_job "$(j .job_id)"
check "in-place job done" eq "$JSTATE" done
check "in-place result" eq "$(r '"\(.added) \(.known)"')" "2 $((ASSETS + 1))"
check "in-place damaged" eq "$(r '[.damaged[] | "\(.rel):\(.root):\(.damaged)"] | join(",")')" "Manual/Day1/EMPTY.JPG:working:empty"
check "in-place failed" eq "$(r '[.failed[] | "\(.rel):\(.error)"] | join(",")')" "ROOTFILE.JPG:bad_request"
check "in-place asset" eq "$(q "SELECT stored_path || ' ' || want_path || ' ' || tier || ' ' || ifnull(import_id, 'null') FROM assets WHERE name = 'IMG_1.JPG'")" \
  "Manual/Day1/IMG_1.JPG Manual/Day1/IMG_1.JPG working null"
s=$(q "SELECT lower(hex(sha256)) FROM assets WHERE name = 'IMG_1.JPG'")
check "in-place thumbnail" sh -c "file -b '$ROOT/cache/thumbs/$(echo "$s" | cut -c1-2)/$(echo "$s" | cut -c3-4)/$s-0.jpg' | grep -q '^JPEG'"
post /api/import/in-place '{"folder":"Manual"}'; wait_job "$(j .job_id)"
check "in-place again adds nothing" eq "$(r '"\(.added) \(.known)"')" "0 2"
check "catalog and originals agree after add in place" consistent

stop

# ---- crash recovery ---------------------------------------------------------------------------------
# Kill the daemon at each step of a file's import; the next start resumes the import as a new job
# and finishes it with one asset per file and no orphan.
for point in copied inserted linked; do
  ROOT=$SCRATCH/crash-$point
  init_root "$ROOT"; ROOT=$(cd "$ROOT" && pwd -P); : > "$SCRATCH/unmanaged"
  mkdir -p "$ROOT/inbox/src"
  for n in 1 2 3; do variant "$IMG/a.jpg" "$point$n" "$ROOT/inbox/src/P$n.JPG"; done
  start "$ROOT" OKPHOTOS_IMPORT_KILL_AT="$point:1"
  post /api/import/scan "{\"source\":\"$ROOT/inbox/src\",\"dest_folder\":\"Crash\"}"; wait_job "$(j .job_id)"
  post /api/import "{\"scan_id\":\"$(jq -r .scan_id "$SCRATCH/result")\"}"
  i=0; while kill -0 "$PID" 2>/dev/null && [ "$(ps -o stat= -p "$PID" | cut -c1)" != Z ] && [ $i -lt 400 ]; do i=$((i + 1)); sleep 0.05; done
  wait "$PID" 2>/dev/null; PID=
  check "killed at $point: the import is unfinished" eq "$(q "SELECT state FROM imports")" running
  start "$ROOT"
  get "/api/import/sources"   # any request of the module resumes the import
  i=0; while [ "$(q "SELECT state FROM imports")" = running ] && [ $i -lt 400 ]; do i=$((i + 1)); sleep 0.05; done
  check "killed at $point: resumed and done" eq "$(q "SELECT state FROM imports")" done
  check "killed at $point: one asset per file" eq "$(q "SELECT count(*) || ' ' || count(DISTINCT sha256) FROM assets")" "3 3"
  check "killed at $point: every row stored" eq "$(q "SELECT group_concat(state) FROM import_files")" "stored,stored,stored"
  check "killed at $point: files" eq "$(ls "$ROOT/originals/Crash" | tr '\n' ' ')" "P1.JPG P2.JPG P3.JPG "
  check "killed at $point: thumbnails" eq "$(find "$ROOT/cache/thumbs" -name '*.jpg' | wc -l)" 3
  check "killed at $point: catalog and originals agree" consistent
  check "killed at $point: no import temp directory left" eq "$(ls "$ROOT/temp" | wc -l)" 0
  stop
done

# ---- cancelling an import -------------------------------------------------------------------------------
ROOT=$SCRATCH/cancel
init_root "$ROOT"; ROOT=$(cd "$ROOT" && pwd -P); : > "$SCRATCH/unmanaged"
render 4000x3000 "$IMG/big.jpg" 97
mkdir -p "$ROOT/inbox/many"
n=0; while [ $n -lt 40 ]; do n=$((n + 1)); variant "$IMG/big.jpg" "$n" "$ROOT/inbox/many/F$n.JPG"; done
start "$ROOT"
post /api/import/scan "{\"source\":\"$ROOT/inbox/many\",\"dest_folder\":\"Many\"}"; wait_job "$(j .job_id)"
post /api/import "{\"scan_id\":\"$(jq -r .scan_id "$SCRATCH/result")\"}"
JOB=$(j .job_id)
post /api/import "{\"scan_id\":\"sc_0001\"}"
check "one import at a time" sh -c "[ '$ST' = 409 ] || [ '$ST' = 404 ]"
req POST "/api/jobs/$JOB/cancel" -H 'Content-Type: application/json' --data-binary '{}'
wait_job "$JOB"
if [ "$JSTATE" = cancelled ]; then
  ok
  check "a cancelled import ends for good" eq "$(q "SELECT state FROM imports")" cancelled
  check "cancelled rows" eq "$(q "SELECT count(*) FROM import_files WHERE state NOT IN ('stored', 'cancelled')")" 0
  IMPORTED=$(q "SELECT count(*) FROM import_files WHERE state = 'stored'")
  check "the partial result counts the rest as excluded" eq "$(r '"\(.imported) \(.excluded)"')" "$IMPORTED $((40 - IMPORTED))"
  check "every copied file is catalogued" eq "$(ls -A "$ROOT/originals/Many" 2>/dev/null | wc -l)" "$IMPORTED"
else
  echo "note: the import finished before the cancel arrived ($JSTATE)" >&2
  check "import done" eq "$JSTATE" done
fi
check "catalog and originals agree after a cancel" consistent
stop

check "the daemon reported no sanitizer error" sh -c "! grep -Eq 'Sanitizer|runtime error' '$SCRATCH/server.log'"
[ "$FAILS" -eq 0 ] || { echo "--- daemon log (tail)" >&2; tail -40 "$SCRATCH/server.log" >&2; }
echo "import.sh: $CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ]
