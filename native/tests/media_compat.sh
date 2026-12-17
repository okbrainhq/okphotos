#!/bin/sh
# Media compatibility tests of the native daemon against the Go daemon's behaviour: renditions
# made on demand (GET /img/thumb, /img/preview, /img/embedded when the cache misses them, Go's
# libraryapi Renditions hook = develop.Renditions), the headers of POST /api/develop/render, and
# POST /api/assets/duplicate (Go: storageapi DuplicateAssets; files, rows, errors, crash recovery).
#
#   BIN=build/okphotos-native sh native/tests/media_compat.sh        (from the repository root)
#
# BIN          the native host; started as "$BIN" --root ROOT --port 0, first stdout line = URL
# HOOKS_BIN    the host built with APP_TEST_HOOKS (crash points of the duplicate section)
# OKPHOTOCTL   the core CLI that makes the embedded previews, the JPEG and the TIFF (default
#              build/okphotoctl, made with `make core` when missing)
# KEEP=1       keep the scratch directory
#
# A fresh root made by "$BIN" init; assets are added to its catalog with the sqlite3 CLI before
# the host starts. Originals are synthetic files in the working tier root: DNGs written by
# native/tests/mkdng.c (no real photo), a JPEG and a TIFF of the core's synthetic chart. Nothing
# outside the scratch directory is read or written; no network but 127.0.0.1. Needs cc, curl,
# jq, sqlite3, sha256sum.
#
# Sections are shell functions run in order at the end; add a new one as another function.
set -eu
. "$(dirname "$0")/lib/compat.sh"

die() { echo "media_compat.sh: $*" >&2; exit 2; }
[ -n "${BIN:-}" ] || die "set BIN to the native host binary"
[ -x "$BIN" ] || die "$BIN is not executable"
CTL=${OKPHOTOCTL:-build/okphotoctl}
for c in cc curl jq sqlite3 sha256sum; do command -v $c >/dev/null || die "$c not found"; done
[ -x "$CTL" ] || make -s core >/dev/null || die "cannot build $CTL (make core)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-media.XXXXXX") || die "mktemp failed"
WORK=$(cd "$WORK" && pwd -P)
ROOT=$WORK/root
T=$WORK/t
mkdir -p "$T"
PID= DPID=
cleanup() {
  if [ -n "$PID" ]; then kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi
  if [ -n "$DPID" ]; then kill "$DPID" 2>/dev/null || true; wait "$DPID" 2>/dev/null || true; fi
  [ "${KEEP:-0}" = 1 ] && echo "kept $WORK" || rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# ---- a fresh root ------------------------------------------------------------------------
"$BIN" init --root "$ROOT" >/dev/null || die "init --root $ROOT failed"
DB=$ROOT/state/catalog/okphotos.db
[ -f "$DB" ] || die "init made no catalog at $DB"
W=$ROOT/originals/working
F="Media test"
mkdir -p "$W/$F" && chmod -R go-rwx "$W" || die "mkdir $W"
sqlite3 "$DB" "INSERT INTO settings(key, value) VALUES('root.working', '$W')" || die "root.working"
cc -std=c11 -O1 -Icore/tests -o "$T/mkdng" native/tests/mkdng.c || die "cannot build mkdng"
# jpgdim FILE: "WxH" of a JPEG's frame (its SOF marker), "-" when it is not a JPEG.
cat > "$T/jpgdim.c" <<'EOF'
#include <stdio.h>
int main(int argc, char **argv) {
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    int c, m;
    if (!f || fgetc(f) != 0xFF || fgetc(f) != 0xD8) { puts("-"); return 0; }
    for (;;) {
        while ((c = fgetc(f)) != 0xFF) if (c == EOF) { puts("-"); return 0; }
        while ((m = fgetc(f)) == 0xFF) {}
        if (m == EOF || m == 0xD9 || m == 0xDA) { puts("-"); return 0; }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
        int len = fgetc(f) << 8; len |= fgetc(f);
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            fgetc(f);
            int h = fgetc(f) << 8; h |= fgetc(f);
            int w = fgetc(f) << 8; w |= fgetc(f);
            printf("%dx%d\n", w, h);
            return 0;
        }
        if (len < 2 || fseek(f, len - 2, SEEK_CUR) != 0) { puts("-"); return 0; }
    }
}
EOF
cc -std=c11 -O1 -o "$T/jpgdim" "$T/jpgdim.c" || die "cannot build jpgdim"

sha_of() { sha256sum "$1" | cut -c1-64; }
sha_str() { printf '%s' "$1" | sha256sum | cut -c1-64; }
NOW=2026-12-01T09:00:00Z

original() { # NAME FILE: install FILE as the original of NAME, print its sha256
  cp "$2" "$W/$F/$1" && chmod 600 "$W/$F/$1" || die "cp $2"
  sha_of "$W/$F/$1"
}
dng() { # NAME W H SEED [PREVIEW_EDGE]: a DNG, with its own rendering embedded when PREVIEW_EDGE
  if [ -n "${5:-}" ]; then
    "$T/mkdng" "$2" "$3" "$4" "$T/raw.dng" &&
      "$CTL" export "$T/raw.dng" --out "$T/$1.prev.jpg" --max-width "$5" --quality 85 --metadata none >/dev/null &&
      "$T/mkdng" "$2" "$3" "$4" "$T/$1" "$T/$1.prev.jpg" || die "mkdng $1"
  else
    "$T/mkdng" "$2" "$3" "$4" "$T/$1" || die "mkdng $1"
  fi
  original "$1" "$T/$1"
}
SHA1=$(dng L1000001.DNG 1200 800 1 1024)   # embedded 1024 px: too small, the RAW is rendered
SHA2=$(dng L1000002.DNG 2400 1600 2 2048)  # embedded 2048 px: thumbnails come from it
"$CTL" export synthetic:800x600 --out "$T/chart.jpg" --quality 85 --metadata none >/dev/null || die "okphotoctl export"
SHA3=$(original DSCF0003.JPG "$T/chart.jpg")
"$CTL" export synthetic:600x400 --out "$T/scan.tif" --format tiff8 --metadata none --no-icc >/dev/null || die "tiff export"
SHA4=$(original SCAN0004.TIF "$T/scan.tif")
printf 'not a video' > "$T/v.mov"; SHA5=$(original CLIP0005.MOV "$T/v.mov")
printf 'not a heic' > "$T/h.heic"; SHA6=$(original IMG0006.HEIC "$T/h.heic")
cat "$T/chart.jpg" > "$T/broken"; printf 'not a raw file' >> "$T/broken"
SHA7=$(original BROKEN.DNG "$T/broken")
SHA8=$(sha_str missing-original-8)   # its original is nowhere
SHA9=$(sha_str inbox-asset-9)        # tier '' (still in the inbox): no root
SHA10=$(sha_str duplicate-of-1)      # a duplicate: its own sha256, the file of L1000001.DNG
cp "$T/L1000001.DNG" "$W/$F/L1000001-2.DNG" && chmod 600 "$W/$F/L1000001-2.DNG"

asset() { # NAME KIND W H REASON SHA ORIENTATION EMB_W EMB_H TIER [FILE_SHA]
  r=NULL; [ -n "$5" ] && r="'$5'"
  t="'${10}'" sp="'$F/$1'"; [ -n "${10}" ] || sp="''"
  fs=NULL; [ -n "${11:-}" ] && fs="X'${11}'"
  fold=$(printf %s "$1" | tr 'A-Z' 'a-z')
  echo "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at, width, height,
    develop_reason, orientation, embedded_width, embedded_height, want_path, tier, want_tier, stored_path, file_sha256)
    VALUES(X'$6', 1000, '$2', @F, '$1', '$fold', '', '$NOW', $3, $4, $r, $7, $8, $9, '$F/$1', $t, 'working', $sp, $fs);"
}
{
  echo "BEGIN;"
  echo "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at)
        VALUES(NULL, '$F', 'media test', '$F', 'media test', '$NOW');"
  echo "CREATE TEMP TABLE f AS SELECT last_insert_rowid() AS id;"
  asset L1000001.DNG raw 1200 800 "" "$SHA1" 1 1024 683 working
  asset L1000002.DNG raw 2400 1600 "" "$SHA2" 1 2048 1365 working
  asset DSCF0003.JPG jpeg 800 600 jpeg "$SHA3" 6 0 0 working
  asset SCAN0004.TIF other 600 400 tiff "$SHA4" 1 0 0 working
  asset CLIP0005.MOV video 0 0 video "$SHA5" 1 0 0 working
  asset IMG0006.HEIC other 0 0 other "$SHA6" 1 0 0 working
  asset BROKEN.DNG raw 640 480 "" "$SHA7" 1 640 480 working
  asset L1000008.DNG raw 1200 800 "" "$SHA8" 1 1024 683 working
  asset L1000009.DNG raw 1200 800 "" "$SHA9" 1 1024 683 ""
  asset L1000001-2.DNG raw 1200 800 "" "$SHA10" 1 1024 683 working "$SHA1"
  echo "COMMIT;"
} | sed 's/@F/(SELECT id FROM f)/' | sqlite3 "$DB" || die "seed catalog"
sqlite3 "$DB" "INSERT INTO settings(key, value) VALUES('library_id', '00112233445566778899aabbccddeeff')
  ON CONFLICT(key) DO NOTHING" || die "library_id"
id_of() { sqlite3 "$DB" "SELECT id FROM assets WHERE name = '$1'"; }
A1=$(id_of L1000001.DNG) A2=$(id_of L1000002.DNG) A3=$(id_of DSCF0003.JPG) A8=$(id_of L1000008.DNG)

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
bad() { FAIL=$((FAIL + 1)); echo "FAIL: $*" >&2; }
# check DESC GOT WANT
check() { if [ "$2" = "$3" ]; then ok; else bad "$1: got [$2] want [$3]"; fi; }
# req METHOD PATH [JSON]: sets CODE; body in $T/body, headers in $T/hdr
req() {
  m="-X $1"; [ "$1" = HEAD ] && m=-I
  if [ $# -ge 3 ]; then
    CODE=$(curl -sS -o "$T/body" -D "$T/hdr" -w '%{http_code}' $m -H 'X-OKPhotos: 1' \
      -H 'Content-Type: application/json' --data-binary "$3" "$URL$2") || CODE=000
  else
    CODE=$(curl -sS -o "$T/body" -D "$T/hdr" -w '%{http_code}' $m -H 'X-OKPhotos: 1' "$URL$2") || CODE=000
  fi
}
hdr() { tr -d '\r' < "$T/hdr" | awk -v k="$(echo "$1" | tr 'A-Z' 'a-z')" -F': ' 'tolower($1)==k {print $2}'; }
j() { jq -c "$1" "$T/body" 2>/dev/null || echo "(not json)"; }
dim() { "$T/jpgdim" "${1:-$T/body}"; }
entry() { # KIND SHA [REV]: the cache path of an entry
  if [ -n "${3:-}" ]; then echo "$ROOT/cache/$1/$(echo "$2" | cut -c1-2)/$(echo "$2" | cut -c3-4)/$2-$3.jpg"
  else echo "$ROOT/cache/$1/$(echo "$2" | cut -c1-2)/$(echo "$2" | cut -c3-4)/$2.jpg"; fi
}
IMM='private, max-age=31536000, immutable'
# served KIND_LETTER SHA REV DIM: 200, image/jpeg, immutable, ETag K-SHA-REV, not stale, DIM
# Go's serveFile copies the entry (io.Copy): Content-Length, no Accept-Ranges.
served() {
  check "$1 $2 $3: answer" "$CODE|$(hdr Content-Type)|$(hdr Cache-Control)|$(hdr ETag)|$(hdr X-OKPhotos-Stale)|$(dim)" \
    "200|image/jpeg|$IMM|\"$1-$2-$3\"||$4"
  check "$1 $2 $3: length, no ranges" "$(hdr Content-Length)|$(hdr Accept-Ranges)" "$(wc -c < "$T/body" | tr -d ' ')|"
}
no_temps() { # DESC: no temporary or partial file anywhere under ROOT/cache
  check "$1: no temporary files" "$(find "$ROOT/cache" -name '.*' -type f | wc -l | tr -d ' ')" 0
}

# ---- renditions --------------------------------------------------------------------------
# Go: libraryapi getRendition/getEmbedded with develop.Renditions behind the Renditions hook.
renditions() {
  rm -rf "$ROOT/cache/thumbs" "$ROOT/cache/previews" "$ROOT/cache/embedded"

  # An unedited RAW whose embedded JPEG is smaller than a preview: rendered from the RAW.
  req GET "/img/thumb/$SHA1/0"; served t "$SHA1" 0 384x256
  E=$(entry thumbs "$SHA1" 0)
  check "thumb written where it is served" "$(cmp -s "$E" "$T/body" && echo same)" same
  check "thumb entry private" "$(st_mode "$E")|$(st_mode "$(dirname "$E")")" "600|700"
  req GET "/img/thumb/$SHA1/0"
  check "second request: the cached entry" "$CODE|$(cmp -s "$E" "$T/body" && echo same)" "200|same"
  CODE=$(curl -sS -o "$T/body" -D "$T/hdr" -w '%{http_code}' -H 'X-OKPhotos: 1' -H 'Range: bytes=0-9' "$URL/img/thumb/$SHA1/0") || CODE=000
  check "a Range request gets the whole entry (Go: no ranges)" "$CODE|$(hdr Content-Range)|$(cmp -s "$E" "$T/body" && echo same)" "200||same"
  req GET "/img/preview/$SHA1/0"; served p "$SHA1" 0 1200x800
  P0=$(sha_of "$T/body")
  req GET "/img/thumb/$SHA1/0" && cp "$T/body" "$T/thumb1-rev0"

  # The embedded JPEG: the camera's bytes, unchanged, keyed by the file's content hash.
  req GET "/img/embedded/$SHA1"
  check "embedded regenerated" "$CODE|$(hdr Content-Type)|$(hdr Cache-Control)|$(hdr ETag)" "200|image/jpeg|$IMM|\"e-$SHA1\""
  check "embedded = the file's JPEG" "$(cmp -s "$T/body" "$T/L1000001.DNG.prev.jpg" && echo same)" same
  check "embedded entry" "$(cmp -s "$(entry embedded "$SHA1")" "$T/body" && echo same)|$(st_mode "$(entry embedded "$SHA1")")" "same|600"

  # An unedited RAW with a preview-sized embedded JPEG: renditions from it.
  req GET "/img/preview/$SHA2/0"; served p "$SHA2" 0 2048x1365
  req GET "/img/thumb/$SHA2/0"; served t "$SHA2" 0 384x256
  # ... from the cached embedded copy even when the original is not there (tryCachedEmbedded).
  req GET "/img/embedded/$SHA2"; check "embedded 2" "$CODE" 200
  rm -f "$(entry thumbs "$SHA2" 0)"
  mv "$W/$F/L1000002.DNG" "$T/L1000002.aside"
  req GET "/img/thumb/$SHA2/0"; served t "$SHA2" 0 384x256
  rm -f "$(entry previews "$SHA2" 0)"
  req GET "/img/preview/$SHA2/0"; served p "$SHA2" 0 2048x1365
  rm -f "$(entry embedded "$SHA2")"
  req GET "/img/embedded/$SHA2"
  check "embedded, original offline" "$CODE|$(j .error)|$(j .root)" '503|"unavailable"|"working"'
  mv "$T/L1000002.aside" "$W/$F/L1000002.DNG"

  # A JPEG original: decoded as at import, turned upright with the catalog's orientation (6).
  req GET "/img/thumb/$SHA3/0"; served t "$SHA3" 0 288x384
  req GET "/img/preview/$SHA3/0"; served p "$SHA3" 0 600x800

  # A TIFF scan the core does not develop: exported (okp_export), as Go does.
  req GET "/img/thumb/$SHA4/0"; served t "$SHA4" 0 384x256
  req GET "/img/preview/$SHA4/0"; served p "$SHA4" 0 600x400

  # An edit: the rendition at the new rev shows it (crop to the left half: 600 x 800).
  req PUT "/api/assets/$A1/edit" '{"params": {"v": 1, "crop": {"x": 0, "y": 0, "w": 0.5, "h": 1}}}'
  check "edit saved" "$CODE|$(j .edit_rev)" "200|1"
  req GET "/img/thumb/$SHA1/1"; served t "$SHA1" 1 288x384
  check "new rev is not the stale one" "$(cmp -s "$T/body" "$T/thumb1-rev0" && echo same || echo differs)" differs
  check "older revision removed (dropOlderRevs)" "$(test -e "$(entry thumbs "$SHA1" 0)" && echo kept || echo gone)" gone
  req GET "/img/preview/$SHA1/1"; served p "$SHA1" 1 600x800
  check "preview changed" "$(test "$(sha_of "$T/body")" != "$P0" && echo yes)" yes
  req GET "/img/thumb/$SHA1/0"
  check "old URL: the current one, not cacheable" "$CODE|$(hdr Cache-Control)|$(hdr X-OKPhotos-Rev)|$(hdr ETag)|$(dim)" \
    "200|no-store|1|\"t-$SHA1-1\"|288x384"
  # An edit of the RAW with a large embedded JPEG renders the RAW, not the camera's picture.
  req PUT "/api/assets/$A2/edit" '{"params": {"v": 1, "crop": {"x": 0, "y": 0, "w": 0.5, "h": 1}}}'
  req GET "/img/thumb/$SHA2/1"; served t "$SHA2" 1 288x384
  # A reset is a new revision as well; back to the unedited picture.
  req PUT "/api/assets/$A1/edit" '{"params": null}'
  check "reset" "$CODE|$(j .edit_rev)" "200|2"
  req GET "/img/thumb/$SHA1/2"; served t "$SHA1" 2 384x256
  req HEAD "/img/preview/$SHA1/2"
  check "HEAD generates as GET" "$CODE|$(hdr ETag)|$(test -s "$(entry previews "$SHA1" 2)" && echo cached)" "200|\"p-$SHA1-2\"|cached"

  # Virtual copies use the master's file; their renditions are their own (sha, edit).
  req POST /api/assets/virtual-copy "{\"ids\":[$A1]}"
  VC=$(j '.assets[0].id')
  VSHA=$(sqlite3 "$DB" "SELECT lower(hex(sha256)) FROM assets WHERE id = $VC")
  req PUT "/api/assets/$VC/edit" '{"params": {"v": 1, "crop": {"x": 0, "y": 0, "w": 1, "h": 0.5}}}'
  VREV=$(j .edit_rev)
  req GET "/img/thumb/$VSHA/$VREV"; served t "$VSHA" "$VREV" 384x128
  rm -f "$(entry embedded "$SHA1")"
  req GET "/img/embedded/$VSHA"
  check "virtual copy embedded: the master file's" "$CODE|$(hdr ETag)|$(cmp -s "$T/body" "$T/L1000001.DNG.prev.jpg" && echo same)" \
    "200|\"e-$SHA1\"|same"

  # A duplicate (file_sha256 != sha256): its own key, its file's pixels and embedded JPEG.
  req GET "/img/thumb/$SHA10/0"; served t "$SHA10" 0 384x256
  check "duplicate thumb under its own sha" "$(test -s "$(entry thumbs "$SHA10" 0)" && echo yes)" yes
  rm -f "$(entry embedded "$SHA1")"
  req GET "/img/embedded/$SHA10"
  check "duplicate embedded keyed by the file" "$CODE|$(hdr ETag)|$(test -s "$(entry embedded "$SHA1")" && echo yes)" \
    "200|\"e-$SHA1\"|yes"

  # Kinds without renditions.
  req GET "/img/thumb/$SHA5/0"; check "video thumb" "$CODE|$(j .error)" '404|"no_preview"'
  req GET "/img/preview/$SHA6/0"; check "heic preview" "$CODE|$(j .error)" '404|"no_preview"'
  req GET "/img/embedded/$SHA3"; check "jpeg has no embedded" "$CODE|$(j .error)" '404|"no_preview"'

  # A failed generation: 503 unavailable with the root, and nothing left behind.
  req GET "/img/thumb/$SHA7/0"
  check "undecodable original" "$CODE|$(j .error)|$(j .root)" '503|"unavailable"|"working"'
  req GET "/img/preview/$SHA7/0"; check "undecodable preview" "$CODE" 503
  req GET "/img/embedded/$SHA7"; check "undecodable embedded" "$CODE" 503
  check "no partial entries" "$(find "$ROOT/cache" -name "$SHA7*" | wc -l | tr -d ' ')" 0
  req GET "/img/thumb/$SHA8/0"
  check "missing original" "$CODE|$(j .error)|$(j .root)" '503|"unavailable"|"working"'
  req GET "/img/thumb/$SHA9/0"
  check "inbox asset: root null" "$CODE|$(j .error)|$(j 'has("root"),.root' | tr '\n' ' ')" '503|"unavailable"|true null '
  # Generation comes first, then an older revision, flagged stale.
  mkdir -p "$(dirname "$(entry thumbs "$SHA8" 0)")"
  printf 'STALE-8' > "$(entry thumbs "$SHA8" 0)"
  sqlite3 "$DB" "UPDATE assets SET edit_rev = 1, edit_json = '{\"v\":1}' WHERE id = $A8"
  req GET "/img/thumb/$SHA8/1"
  check "stale after a failed generation" "$CODE|$(hdr X-OKPhotos-Stale)|$(hdr X-OKPhotos-Rev)|$(hdr ETag)|$(hdr Cache-Control)|$(cat "$T/body")" \
    "200|1|1|\"t-$SHA8-0\"|no-store|STALE-8"
  check "stale kept" "$(cat "$(entry thumbs "$SHA8" 0)")" STALE-8
  # ... while a generation that works wins over a stale entry.
  mkdir -p "$(dirname "$(entry thumbs "$SHA3" 0)")"
  sqlite3 "$DB" "UPDATE assets SET edit_rev = 3 WHERE id = $A3"
  req GET "/img/thumb/$SHA3/3"; served t "$SHA3" 3 288x384

  # Concurrent requests for one entry: one complete file, the same bytes for everyone.
  rm -f "$(entry previews "$SHA1" 2)"
  n=0 pids=
  while [ $n -lt 8 ]; do
    curl -sS -o "$T/par$n" -w '%{http_code}\n' "$URL/img/preview/$SHA1/2" > "$T/par$n.code" &
    pids="$pids $!"
    n=$((n + 1))
  done
  for p in $pids; do wait "$p" || true; done
  codes=$(cat "$T"/par*.code | sort -u | tr '\n' ' ')
  sums=$(for f in "$T"/par[0-9]; do sha_of "$f"; done | sort -u | wc -l | tr -d ' ')
  check "concurrent: all 200" "$codes" "200 "
  check "concurrent: same bytes" "$sums" 1
  check "concurrent: the entry" "$(cmp -s "$T/par0" "$(entry previews "$SHA1" 2)" && echo same)" same
  no_temps "after the renditions"
}

# ---- develop render headers --------------------------------------------------------------
# POST /api/develop/render: X-OKPhotos-Width/Height/Format/Scale always; X-OKPhotos-Seq (Go
# render.go) only when the SDK allows a fifth X- header (OkCore 0.3 allows 4), then equal to
# the request's seq.
render_headers() {
  n=0
  while :; do
    req POST /api/develop/open "{\"id\": $A1}"
    SID=$(jq -r .session "$T/body" 2>/dev/null || true)
    st=$(jq -r .base.state "$T/body" 2>/dev/null || true)
    [ "$st" = ready ] || [ "$st" = failed ] && break
    n=$((n + 1)); [ $n -lt 300 ] || break
    sleep 0.1
  done
  check "open for render" "$CODE|$st" "200|ready"
  req POST /api/develop/render "{\"session\": \"$SID\", \"seq\": 7, \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 120, \"out_h\": 80}}"
  check "render headers" "$CODE|$(hdr X-OKPhotos-Width)|$(hdr X-OKPhotos-Height)|$(hdr X-OKPhotos-Format)|$(test -n "$(hdr X-OKPhotos-Scale)" && echo scale)" \
    "200|120|80|rgba8|scale"
  seq=$(hdr X-OKPhotos-Seq)
  case $seq in "" | 7) ok ;; *) bad "X-OKPhotos-Seq: got [$seq], want absent or 7" ;; esac
  req POST /api/develop/render "{\"session\": \"$SID\", \"seq\": 8, \"fmt\": \"jpeg\", \"view\": {\"x\": 0, \"y\": 0, \"w\": 1, \"h\": 1, \"out_w\": 120, \"out_h\": 80}}"
  check "render jpeg headers" "$CODE|$(hdr Content-Type)|$(hdr X-OKPhotos-Format)|$(dim)" "200|image/jpeg|jpeg|120x80"
  seq=$(hdr X-OKPhotos-Seq)
  case $seq in "" | 8) ok ;; *) bad "X-OKPhotos-Seq (jpeg): got [$seq], want absent or 8" ;; esac
}

# ---- duplicate (POST /api/assets/duplicate) -------------------------------------------------
# Own root and daemons: files in the working root, rows, all-or-nothing errors, crash recovery.
# HOOKS_BIN (built with APP_TEST_HOOKS) runs the crash points OKPHOTOS_DUP_KILL_AT=linked|committed;
# without it they are skipped. Scratch below $WORK/dup (removed by cleanup).
dup_section() {
  local DW=$WORK/dup
  local DR=$DW/root DT=$DW/t DURL=
  mkdir -p "$DT"
  "$BIN" init --root "$DR" >/dev/null || { echo "dup: init failed" >&2; return 2; }
  local DDB=$DR/state/catalog/okphotos.db WR=$DR/originals/working PR=$DR/originals/picked
  mkdir -p "$WR/Dup test" "$PR" && chmod -R go-rwx "$DR/originals"
  cc -std=c11 -O1 -Icore/tests -o "$DT/mkdng" native/tests/mkdng.c || { echo "dup: mkdng" >&2; return 2; }
  dsha() { sha256sum "$1" | cut -c1-64; }
  dng1() { "$DT/mkdng" "$2" "$3" "$4" "$WR/Dup test/$1" && chmod 600 "$WR/Dup test/$1" && dsha "$WR/Dup test/$1"; }
  local S1 S2 S3 S5 NOW=2026-12-01T09:00:00Z
  S1=$(dng1 D1.DNG 320 200 11) S2=$(dng1 D2.DNG 300 200 12) S3=$(dng1 D3.DNG 200 300 13) S5=$(dng1 D5.DNG 256 256 15)
  drow() { # NAME SHA TIER EXTRA_COLS EXTRA_VALS
    local size=0
    [ -f "$WR/Dup test/$1" ] && size=$(wc -c < "$WR/Dup test/$1" | tr -d ' ')
    [ "$1" = D9.DNG ] && size=1234
    echo "INSERT INTO assets(sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at, width, height,
      want_path, tier, want_tier, stored_path $4) VALUES(X'$2', $size, 'raw', (SELECT id FROM f), '$1', lower('$1'),
      '2026-11-02T10:00:00', '$NOW', 320, 200, 'Dup test/$1', '$3', '${6:-$3}', 'Dup test/$1' $5);"
  }
  {
    echo "BEGIN;"
    echo "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at)
          VALUES(NULL, 'Dup test', 'dup test', 'Dup test', 'dup test', '$NOW');"
    echo "CREATE TEMP TABLE f AS SELECT last_insert_rowid() AS id;"
    drow D1.DNG "$S1" working ", rating, flag, label, edit_rev, edit_json, edit_updated_at, meta_rev" \
      ", 4, 'pick', 'red', 2, '{\"exposure\":0.5}', '$NOW', 3" picked
    drow D2.DNG "$S2" working "" ""
    drow D3.DNG "$S3" working "" ""
    drow D5.DNG "$S5" working "" ""
    drow D9.DNG "$(printf 'D9 missing' | sha256sum | cut -c1-64)" picked "" "" working
    echo "INSERT INTO keywords(name, name_fold, created_at) VALUES('dupkw', 'dupkw', '$NOW');"
    echo "INSERT INTO asset_keywords(keyword_id, asset_id) SELECT last_insert_rowid(), id FROM assets WHERE name = 'D1.DNG';"
    echo "COMMIT;"
  } | sqlite3 -bail "$DDB" || { echo "dup: seed failed" >&2; return 2; }
  did() { sqlite3 "$DDB" "SELECT id FROM assets WHERE name = '$1'"; }
  local I1 I2 I3 I5 I9
  I1=$(did D1.DNG) I2=$(did D2.DNG) I3=$(did D3.DNG) I5=$(did D5.DNG) I9=$(did D9.DNG)

  dstart() { # [ENV=VALUE] BINARY
    "$@" --root "$DR" --port 0 > "$DT/host.out" 2>> "$DT/host.err" &
    DPID=$!
    DURL=
    local n=0
    while [ $n -lt 100 ]; do
      DURL=$(head -n 1 "$DT/host.out" 2>/dev/null || true)
      case $DURL in http://*) DURL=${DURL%/}; return 0;; esac
      kill -0 "$DPID" 2>/dev/null || break
      sleep 0.1; n=$((n + 1))
    done
    echo "dup: the host did not start" >&2; cat "$DT/host.err" >&2; return 1
  }
  # A crash point ends the hooks daemon; never wait for one that did not (10 s).
  dwait_dead() {
    local n=0
    while kill -0 "$DPID" 2>/dev/null && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
    kill -0 "$DPID" 2>/dev/null && { bad "dup: the crash point did not fire"; kill -9 "$DPID"; }
    wait "$DPID" 2>/dev/null || true; DPID=
  }
  dstop() { if [ -n "$DPID" ]; then kill "$DPID" 2>/dev/null || true; wait "$DPID" 2>/dev/null || true; DPID=; fi; }
  dreq() { # METHOD PATH [JSON]
    if [ $# -ge 3 ]; then
      CODE=$(curl -sS -o "$DT/body" -w '%{http_code}' -X "$1" -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' \
        --data-binary "$3" "$DURL$2" 2>/dev/null) || CODE=000
    else
      CODE=$(curl -sS -o "$DT/body" -w '%{http_code}' -X "$1" -H 'X-OKPhotos: 1' "$DURL$2" 2>/dev/null) || CODE=000
    fi
  }
  dexpect() { # DESC STATUS [JQ...]
    local d=$1 st=$2; shift 2
    if [ "$CODE" != "$st" ]; then bad "$d: status $CODE, want $st: $(head -c 300 "$DT/body")"; return; fi
    for e in "$@"; do jq -e "$e" "$DT/body" >/dev/null 2>&1 || { bad "$d: $e: $(head -c 300 "$DT/body")"; return; }; done
    ok
  }
  dq() { sqlite3 "$DDB" "$1"; }
  dcheck() { [ "$2" = "$3" ] && ok || bad "$1: got [$2] want [$3]"; }
  nostage() { [ -z "$(ls "$DR/temp" | grep '^dup-' || true)" ] && ok || bad "$1: staging left: $(ls "$DR/temp")"; }

  dstart "$BIN" || return 1
  dreq POST /api/assets/duplicate "{\"ids\":[$I1]}"
  dexpect "duplicate before the roots are set" 503 '.error == "unavailable"'
  dreq PUT /api/storage/roots "{\"working\":\"$WR\",\"picked\":\"$PR\",\"backup\":\"$DR/backup\",\"create_markers\":true}"
  dexpect "set the tier roots" 200

  # one batch: rows and files
  local ROWS0 FILES0
  ROWS0=$(dq "SELECT count(*) FROM assets")
  dreq POST /api/assets/duplicate "{\"ids\":[$I1,$I2]}"
  dexpect "duplicate two" 200 '.assets | length == 2' \
    '.assets[0].name == "D1 copy.DNG" and .assets[1].name == "D2 copy.DNG"' \
    '.assets[0].rating == 4 and .assets[0].flag == "pick" and .assets[0].label == "red"' \
    '.assets[0].edit_rev == 1 and .assets[1].edit_rev == 0' \
    '[.assets[].tier] == ["working","working"]' '[.assets[].copy_of] == [null,null]'
  local N1 N2
  N1=$(jq -r '.assets[0].id' "$DT/body") N2=$(jq -r '.assets[1].id' "$DT/body")
  dcheck "duplicate file 1 bytes" "$(dsha "$WR/Dup test/D1 copy.DNG" 2>&1)" "$S1"
  dcheck "duplicate file 2 bytes" "$(dsha "$WR/Dup test/D2 copy.DNG" 2>&1)" "$S2"
  dcheck "duplicate is its own file" "$(st_nlink "$WR/Dup test/D1 copy.DNG")" 1
  dcheck "duplicate row" "$(dq "SELECT hex(file_sha256) = upper('$S1'), hex(sha256) != upper('$S1'), tier, stored_path, want_tier,
    want_path, import_id LIKE 'd\_%' ESCAPE '\\', meta_rev, edit_json, stored_verified_at IS NOT NULL, local_state, copy_of IS NULL
    FROM assets WHERE id = $N1")" "1|1|working|Dup test/D1 copy.DNG|picked|Dup test/D1 copy.DNG|1|1|{\"exposure\":0.5}|1|none|1"
  dcheck "duplicate row 2 meta_rev" "$(dq "SELECT meta_rev, edit_json IS NULL, want_tier FROM assets WHERE id = $N2")" "0|1|working"
  dcheck "duplicate history" "$(dq "SELECT rev, label FROM edit_history WHERE asset_id = $N1")" "1|Duplicate"
  dcheck "duplicate keywords" "$(dq "SELECT count(*) FROM asset_keywords WHERE asset_id = $N1")" 1
  dcheck "duplicate rows" "$(dq "SELECT count(*) FROM assets")" $((ROWS0 + 2))
  nostage "duplicate two"
  dreq GET "/api/assets/$N1"
  dexpect "duplicate readable" 200 ".asset.id == $N1" '.asset.name == "D1 copy.DNG"'

  # names: " copy 2"; a virtual copy duplicates its master's file
  dreq POST /api/assets/duplicate "{\"ids\":[$I1]}"
  dexpect "duplicate again" 200 '.assets[0].name == "D1 copy 2.DNG"'
  dcheck "duplicate again bytes" "$(dsha "$WR/Dup test/D1 copy 2.DNG" 2>&1)" "$S1"
  dreq POST /api/assets/virtual-copy "{\"ids\":[$I3]}"
  local VC
  VC=$(jq -r '.assets[0].id' "$DT/body")
  dreq POST /api/assets/duplicate "{\"ids\":[$VC]}"
  dexpect "duplicate a virtual copy" 200 '.assets[0].name == "D3 copy.DNG"' '.assets[0].copy_of == null'
  dcheck "virtual copy duplicate bytes" "$(dsha "$WR/Dup test/D3 copy.DNG" 2>&1)" "$S3"

  # errors leave nothing behind (the root probe job's own scratch, .okphotos/probe-*, may come
  # and go meanwhile: it is not ours)
  ROWS0=$(dq "SELECT count(*) FROM assets")
  FILES0=$(find "$WR" -path "$WR/.okphotos/probe-*" -prune -o -type f -print | sort | tr '\n' ' ')
  dreq POST /api/assets/duplicate "{\"ids\":[$I2,999999,999998]}"
  dexpect "duplicate unknown" 404 '.error == "asset_not_found"' '.ids == [999999,999998]'
  dreq POST /api/assets/duplicate '{"ids":[]}'
  dexpect "duplicate no ids" 400 '.param == "ids"'
  dreq POST /api/assets/duplicate "{\"ids\":[$I2,$I2]}"
  dexpect "duplicate repeated id" 400 '.param == "ids"'
  dreq POST /api/assets/duplicate "{\"ids\":[$I2,$I9]}"
  dexpect "duplicate, source missing from an online root" 500 '.error == "internal_error"'
  mv "$PR/.okphotos" "$PR/.okphotos.off"
  dreq POST /api/assets/duplicate "{\"ids\":[$I2,$I9]}"
  dexpect "duplicate, source root offline" 503 '.error == "root_offline"' '.root == "picked"'
  mv "$PR/.okphotos.off" "$PR/.okphotos"
  printf 'x' >> "$WR/Dup test/D2.DNG"
  dreq POST /api/assets/duplicate "{\"ids\":[$I5,$I2]}"
  dexpect "duplicate of a changed original fails closed" 500 '.error == "internal_error"'
  truncate -s -1 "$WR/Dup test/D2.DNG"
  : > "$WR/Dup test/D5 copy.DNG"
  dreq POST /api/assets/duplicate "{\"ids\":[$I2,$I5]}"
  dexpect "duplicate onto a stray file" 409 '.error == "dest_exists"' ".ids == [$I5]"
  rm -f "$WR/Dup test/D5 copy.DNG"
  dreq POST /api/assets/trash "{\"ids\":[$I5],\"trashed\":true}"
  dexpect "trash" 200
  dreq POST /api/assets/duplicate "{\"ids\":[$I5]}"
  dexpect "duplicate trashed" 409 '.error == "trashed"' ".ids == [$I5]"
  mv "$WR/.okphotos" "$WR/.okphotos.off"
  dreq POST /api/assets/duplicate "{\"ids\":[$I2]}"
  dexpect "duplicate, working root offline" 503 '.error == "root_offline"' '.root == "working"'
  mv "$WR/.okphotos.off" "$WR/.okphotos"
  dcheck "failed duplicates add no row" "$(dq "SELECT count(*) FROM assets")" "$ROWS0"
  dcheck "failed duplicates add no file" "$(find "$WR" -path "$WR/.okphotos/probe-*" -prune -o -type f -print | sort | tr '\n' ' ')" "$FILES0"
  nostage "failed duplicates"
  dstop

  # crash after the links, before the commit: the next start removes the files
  if [ -n "${HOOKS_BIN:-}" ] && [ -x "$HOOKS_BIN" ]; then
    dstart env OKPHOTOS_DUP_KILL_AT=linked "$HOOKS_BIN" || return 1
    dreq POST /api/assets/duplicate "{\"ids\":[$I2]}"
    dwait_dead
    dcheck "killed before commit: link was made" "$(ls "$WR/Dup test" | grep -c 'D2 copy 2.DNG')" 1
    dstart "$BIN" || return 1
    dreq GET /api/folders
    dcheck "killed before commit: file removed" "$(ls "$WR/Dup test" | grep -c 'D2 copy 2.DNG')" 0
    dcheck "killed before commit: no row" "$(dq "SELECT count(*) FROM assets")" "$ROWS0"
    nostage "recovery (uncommitted)"
    dstop
    dstart env OKPHOTOS_DUP_KILL_AT=committed "$HOOKS_BIN" || return 1
    dreq POST /api/assets/duplicate "{\"ids\":[$I2]}"
    dwait_dead
    dstart "$BIN" || return 1
    dreq GET /api/folders
    dcheck "killed after commit: file kept" "$(dsha "$WR/Dup test/D2 copy 2.DNG" 2>&1)" "$S2"
    dcheck "killed after commit: row" "$(dq "SELECT count(*) FROM assets WHERE name = 'D2 copy 2.DNG' AND tier = 'working'")" 1
    nostage "recovery (committed)"
    grep -q "duplicate staging dup-.* recovered" "$DT/host.err" && ok || bad "recovery logged"
    dstop
  fi
  if grep -q "ERROR: AddressSanitizer\|runtime error:" "$DT/host.err"; then bad "dup: sanitizer report"; fi
}

renditions
render_headers
dup_section

kill -0 "$PID" 2>/dev/null || bad "the host died"
if grep -q 'fatal signal\|AddressSanitizer\|runtime error' "$T/host.err"; then bad "host log: $(grep -m1 'fatal signal\|AddressSanitizer\|runtime error' "$T/host.err")"; fi
echo "media_compat.sh: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
