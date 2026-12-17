#!/bin/bash
# native/tests/state_media.sh - the core media path of a served Go library (okphotos-native
# --state DIR): GET /img/thumb, /img/preview, /img/embedded, POST /api/assets/duplicate and the
# shared previews build, all made from originals that are NOT on the SSD (app_open_original,
# native/md_original.c), as after a profile swap from okphotosd with a cold CACHE.
#
#   BIN=/abs/build/okphotos-native sh native/tests/state_media.sh      (from the repository root)
#
# OKPHOTOCTL   the core CLI that makes the embedded previews and the JPEGs (default
#              build/okphotoctl, `make core` when missing)
# KEEP=1       keep the scratch directory
#
# No Go: a Go-shaped tree as native/tests/state_storage.sh builds it (config.json as
# json.MarshalIndent writes it, .okphotos/root.json markers, a catalog made by `$BIN init`).
# Originals are real generated images: synthetic DNGs of native/tests/mkdng.c (the core decodes
# and develops them) and JPEGs of the core's synthetic chart; no real photo, nothing outside the
# scratch directory. okdisk:// roots live in the private OKDisk v1 fixture of
# native/tests/okdisk_client.sh (python3, numeric 127.0.0.1 only, in-memory shares).
#
# Checks: renditions of a RAW, a camera JPEG, an inbox asset (tier '') and a duplicate row (its own
# sha256, the file of another: file_sha256) from local tier roots with originals_cap 0 (nothing
# left on the SSD) and > 0 (the verified SSD copy is kept and reused, also while the root is
# offline); a root copy that does not match the catalog is never served or cached; an SSD copy
# of the wrong size is replaced, a symlink in its place is never followed; an offline root is
# 503 unavailable with its role; duplicates stage a verified inbox copy and are stored by the
# storage engine, fail closed (root_offline, a mismatch) with no row and no staged file, and an
# uncommitted staging directory is removed at the next start; the shared previews build renders
# missing renditions from originals; an authorized okdisk:// working root is read over OKDisk
# (verified, then reused from the SSD), an unauthorized one is never contacted. Needs cc, curl,
# jq, sqlite3, sha256sum, python3.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_media.sh: $BIN is not executable" >&2; exit 1; }
for t in cc curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "state_media.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_media.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_media.sh: cannot build $CTL (make core)" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-media.XXXXXX") || exit 1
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

# ---- the OKDisk fixture (numeric 127.0.0.1, ephemeral port) -----------------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.py"
grep -q 'serve_forever' "$S/fixture.py" || { echo "state_media.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_media.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FX="http://127.0.0.1:$OKP/_okdisk/v1"

# ---- an independent reader of the shared previews marker (from state_backup_previews.sh) ------
awk '/^cat >"\$S\/okprev.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/state_backup_previews.sh >"$S/okprev.py"
grep -q 'OKPREV' "$S/okprev.py" || { echo "state_media.sh: cannot extract the OKPREV reader" >&2; exit 1; }
okprev() { python3 -I "$S/okprev.py" "$@" 2>&1; }

# ---- generated originals ----------------------------------------------------------------------
G="$S/gen"
mkdir -p "$G"
cc -std=c11 -O1 -Icore/tests -o "$G/mkdng" native/tests/mkdng.c || { echo "state_media.sh: cannot build mkdng" >&2; exit 1; }
cat >"$G/jpgdim.c" <<'EOF'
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
cc -std=c11 -O1 -o "$G/jpgdim" "$G/jpgdim.c" || { echo "state_media.sh: cannot build jpgdim" >&2; exit 1; }
dim() { "$G/jpgdim" "${1:-$S/body}"; }
dng() { # OUT W H SEED [PREVIEW_EDGE]
  if [ -n "${5:-}" ]; then
    "$G/mkdng" "$2" "$3" "$4" "$G/raw.dng" &&
      "$CTL" export "$G/raw.dng" --out "$1.prev.jpg" --max-width "$5" --quality 85 --metadata none >/dev/null &&
      "$G/mkdng" "$2" "$3" "$4" "$1" "$1.prev.jpg"
  else
    "$G/mkdng" "$2" "$3" "$4" "$1"
  fi || { echo "state_media.sh: mkdng $1" >&2; exit 1; }
}
dng "$G/L1.DNG" 1200 800 1 1024   # embedded 1024 px: too small, the RAW is rendered
dng "$G/L2.DNG" 2400 1600 2 2048  # embedded 2048 px: thumbnails and /img/embedded come from it
dng "$G/I5.DNG" 900 600 5         # an import still in the inbox
"$CTL" export synthetic:800x600 --out "$G/C3.JPG" --quality 85 --metadata none >/dev/null || exit 1
"$CTL" export synthetic:640x480 --out "$G/other.jpg" --quality 85 --metadata none >/dev/null || exit 1
"$CTL" export synthetic:700x500 --out "$G/B4.JPG" --quality 85 --metadata none >/dev/null || exit 1
shaf() { sha256sum "$1" | cut -c1-64; }
sizef() { st_size "$1"; }
SHA1=$(shaf "$G/L1.DNG") SHA2=$(shaf "$G/L2.DNG") SHA3=$(shaf "$G/C3.JPG") SHA4=$(shaf "$G/B4.JPG") SHA5=$(shaf "$G/I5.DNG")
SHA6=$(printf 'okphotos:dup %s' "$SHA1" | sha256sum | cut -c1-64) # a duplicate row: its own rendition key

# ---- a Go tree -------------------------------------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_media.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")
marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}
gofile() { # WORKING PICKED BACKUP PREVIEWS; CAP (originals_cap_bytes) from the environment
  q() { if [ -z "$1" ]; then printf 'null'; else printf '"%s"' "$1"; fi; }
  printf '{\n  "version": 1,\n  "roots": {\n'
  printf '    "working": %s,\n    "picked": %s,\n    "backup": %s,\n    "previews": %s' "$(q "$1")" "$(q "$2")" "$(q "$3")" "$(q "$4")"
  printf '\n  },\n  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n'
  printf '      "idle_minutes": 15\n    },\n    "auto_demote": false,\n    "verify": "hash",\n'
  printf '    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n    "cache": {\n      "originals_cap_bytes": %s,\n' "${CAP:-0}"
  printf '      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n      "proxies_cap_bytes": 1000000000,\n'
  printf '      "inbox_min_free_bytes": 20000000000\n    },\n    "backup": {\n      "schedule": {\n        "mode": "daily",\n'
  printf '        "at": "03:00",\n        "interval_minutes": null,\n        "after_apply": false\n      },\n'
  printf '      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n      }\n    },\n'
  printf '    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
}
T="$S/go"
DB="$T/state/catalog/okphotos.db"
mkdir -p "$T" && chmod 700 "$T"
(umask 077 && mkdir -p "$T/state/catalog" "$T/state/inbox" "$T/state/jobs" "$T/state/snapshots" \
  "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded" "$T/cache/originals" "$T/cache/proxies" "$T/cache/tmp" \
  "$T/working/Trip" "$T/picked/Trip" "$T/backup" "$T/pv")
(umask 077 && : >"$T/state/lock")
cp "$S/tpl/state/catalog/okphotos.db" "$DB" && chmod 600 "$DB"
marker "$T/working" working
marker "$T/picked" picked
marker "$T/backup" backup
marker "$T/pv" previews
setcfg() { gofile "$1" "$T/picked" "$T/backup" "${2-$T/pv}" >"$T/state/config.json"; chmod 600 "$T/state/config.json"; }
setcfg "$T/working"
(umask 077 && cp "$G/L1.DNG" "$T/working/Trip/L1.DNG" && cp "$G/L1.DNG" "$T/working/Trip/L1 copy.DNG" &&
  cp "$G/C3.JPG" "$T/working/Trip/C3.JPG" && cp "$G/other.jpg" "$T/working/Trip/B4.JPG" && cp "$G/L2.DNG" "$T/picked/Trip/L2.DNG" &&
  mkdir -p "$T/state/inbox/i_00005" && cp "$G/I5.DNG" "$T/state/inbox/i_00005/$SHA5.dng") || exit 1
NOW=2026-12-16T10:00:00Z
asset() { # ID NAME KIND REASON SHA SIZE W H EMB_W EMB_H TIER FLAG [FILE_SHA] [IMPORT]
  local r=NULL fs=NULL imp=NULL sp="'Trip/$2'" ls="'none'" wt=working
  [ "${12}" = pick ] && wt=picked
  [ -n "$4" ] && r="'$4'"
  [ -n "${13:-}" ] && fs="X'${13}'"
  [ -n "${14:-}" ] && imp="'${14}'"
  [ -z "${11}" ] && sp="''" ls="'inbox'"
  echo "INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at, width, height,
    develop_reason, orientation, embedded_width, embedded_height, want_path, tier, want_tier, stored_path, local_state, flag,
    file_sha256, import_id) VALUES($1, X'$5', $6, '$3', 1, '$2', lower('$2'), '', '$NOW', $7, $8, $r, 1, $9, ${10},
    'Trip/$2', '${11}', '$wt', $sp, $ls, '${12}', $fs, $imp);"
}
{
  echo "BEGIN;"
  echo "INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES(1, NULL, 'Trip', 'trip', 'Trip', 'trip', '$NOW');"
  asset 1 L1.DNG raw "" "$SHA1" "$(sizef "$G/L1.DNG")" 1200 800 1024 683 working none
  asset 2 L2.DNG raw "" "$SHA2" "$(sizef "$G/L2.DNG")" 2400 1600 2048 1365 picked pick
  asset 3 C3.JPG jpeg jpeg "$SHA3" "$(sizef "$G/C3.JPG")" 800 600 0 0 working none
  asset 4 B4.JPG jpeg jpeg "$SHA4" "$(sizef "$G/B4.JPG")" 700 500 0 0 working none
  asset 5 I5.DNG raw "" "$SHA5" "$(sizef "$G/I5.DNG")" 900 600 0 0 "" none "" i_00005
  asset 6 "L1 copy.DNG" raw "" "$SHA6" "$(sizef "$G/L1.DNG")" 1200 800 1024 683 working none "$SHA1"
  # the inbox asset's store failed for good: recovery does not queue it again, it stays in the inbox
  echo "INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, bytes, created_at, updated_at)
    VALUES(NULL, 'store', 5, 'inbox', 'i_00005/$SHA5.dng', 'working', 'Trip/I5.DNG', 'mkdir', 'failed', 1, '$NOW', '$NOW');"
  echo "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);"
} | sqlite3 "$DB" >/dev/null || { echo "state_media.sh: seed catalog" >&2; exit 1; }

# ---- the daemon --------------------------------------------------------------------------------
URL=
start() { # ARGS...
  : >"$S/d.err"
  "$BIN" "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 100); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $*: no URL: $(tail -5 "$S/d.err")"
  return 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop: exit status" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY] -> $S/body, CODE
  local m=$1 p=$2
  shift 2
  if [ $# -gt 0 ]; then
    CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X "$m" -H 'Content-Type: application/json' -H 'X-OKPhotos: 1' \
      -H "Origin: ${URL%/}" --data-binary "$1" "${URL%/}$p")
  else
    CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X "$m" "${URL%/}$p")
  fi
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
wait_job() { # JOB_ID -> final state; $S/job the job
  local st=
  for _ in $(seq 600); do
    curl -sS "${URL%/}/api/jobs/$1" | jq '.job // .' >"$S/job" 2>/dev/null
    st=$(jq -r '.state // empty' "$S/job")
    case "$st" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
wait_ops() {
  local n=
  for _ in $(seq 300); do
    n=$(curl -sS "${URL%/}/api/storage/ops" | jq -r '.counts.queued + .counts.running + .counts.retrying' 2>/dev/null)
    [ "$n" = 0 ] && return 0
    sleep 0.1
  done
  fail "operations did not settle"
}
db() { sqlite3 "$DB" "$1"; }
fetches() { grep -c "fetched from its $1 root" "$S/d.err"; }
centry() { echo "$T/cache/$1/${2:0:2}/${2:2:2}/$2${3:+-$3}.jpg"; } # KIND SHA [REV]
oentry() { echo "$T/cache/originals/${1:0:2}/${1:2:2}/$1.$2"; }   # SHA EXT
originals() { find "$T/cache/originals" -type f | wc -l; }
leftovers() { find "$T/cache" -name '.md-*' | wc -l; }
dropcache() { rm -rf "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded" && mkdir -p "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded"; }
integrity() {
  eq "$1: integrity_check" "$(db 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(db 'PRAGMA foreign_key_check' | wc -l)" 0
}

# ==== 1. local roots, originals_cap 0, a cold CACHE ===============================================
start --state "$T/state" --cache "$T/cache" || exit 1
req GET "/img/thumb/$SHA1/0"
eq "raw thumb" "$CODE/$(dim)" 200/384x256
cp "$S/body" "$S/thumb1"
eq "raw thumb: fetched from the local working root" "$(fetches local)" 1
eq "raw thumb: cached rendition" "$(dim "$(centry thumbs "$SHA1" 0)")" 384x256
eq "cap 0: no original left on the SSD" "$(originals)/$(leftovers)" 0/0
req GET "/img/preview/$SHA1/0"
eq "raw preview" "$CODE/$(dim)" 200/1200x800
eq "cap 0: fetched again (on demand only)" "$(fetches local)" 2
req GET "/img/embedded/$SHA2"
eq "embedded of a picked RAW" "$CODE/$(cmp -s "$S/body" "$G/L2.DNG.prev.jpg" && echo same)" 200/same
req GET "/img/thumb/$SHA2/0"
eq "picked RAW thumb (its embedded JPEG)" "$CODE/$(dim)" 200/384x256
req GET "/img/thumb/$SHA3/0"
eq "camera JPEG thumb" "$CODE/$(dim)" 200/384x288
# The root's file is not the catalog's (replaced): never decoded, served or cached.
n0=$(fetches local)
req GET "/img/thumb/$SHA4/0"
eq "mismatch: 503 unavailable, its root" "$CODE/$(jqb .error)/$(jqb .root)" 503/unavailable/working
grep -q "Trip/B4.JPG: the root's copy does not match asset 4's size and SHA-256" "$S/d.err" && pass || fail "mismatch not logged"
eq "mismatch: nothing cached" "$([ -e "$(centry thumbs "$SHA4" 0)" ] && echo yes || echo no)/$(originals)/$(leftovers)" no/0/0
eq "mismatch: no successful fetch" "$(fetches local)" "$n0"
# An inbox asset (tier ''): its STATE/inbox copy, no root read.
req GET "/img/thumb/$SHA5/0"
eq "inbox asset thumb" "$CODE/$(dim)" 200/384x256
eq "inbox asset: no root read" "$(fetches local)" "$n0"
# A duplicate row: its own sha256, the bytes of L1 (file_sha256) at its own stored path.
req GET "/img/thumb/$SHA6/0"
eq "duplicate row thumb" "$CODE/$(cmp -s "$S/body" "$S/thumb1" && echo same)" 200/same
eq "duplicate row: its file fetched" "$(grep -c 'working:Trip/L1 copy.DNG fetched from its local root' "$S/d.err")" 1
req GET "/img/embedded/$SHA6"
eq "duplicate row embedded (keyed by the file hash)" "$CODE/$(cmp -s "$S/body" "$G/L1.DNG.prev.jpg" && echo same)" 200/same

# Shared previews: the build renders what CACHE lacks from the originals.
req POST /api/storage/previews/build '{}'
eq "previews build" "$CODE" 202
eq "previews build job" "$(wait_job "$(jqb .job_id)")" done
eq "previews build result" "$(jq -r '.result | [.total, .ensured, .skipped, .failed, .published, .unrendered] | map(tostring) | join(" ")' "$S/job")" \
  "6 5 0 1 10 0"
eq "previews build: the failure is the mismatching asset" "$(jq -r '.result.errors[0].asset_id // .result.errors[0].id // empty' "$S/job")" 4
for i in 1 2 3 5 6; do
  eval "sh=\$SHA$i"
  for k in thumbnails previews; do
    f="$T/pv/$k/${sh:0:2}/$sh.jpg"
    want=thumb
    [ $k = previews ] && want=preview
    eq "shared $k of asset $i" "$(okprev "$f" | cut -d' ' -f2,4,5)" "$want 0 $sh"
  done
done
eq "previews: nothing for the mismatching asset" "$(find "$T/pv" -name "$SHA4.jpg" | wc -l)" 0
eq "previews: raw preview rendered into CACHE" "$(dim "$(centry previews "$SHA2" 0)")" 2048x1365
eq "previews: still no original on the SSD" "$(originals)/$(leftovers)" 0/0
# Cold GET /img/thumb and /img/preview with shared previews populated and working offline:
# served from the shared previews root with zero original fetches.
mv "$T/working/.okphotos/root.json" "$T/working-marker"
dropcache
n0=$(fetches local)
req GET "/img/thumb/$SHA1/0"
eq "cold shared thumb (working offline)" "$CODE/$(cmp -s "$S/body" "$S/thumb1" && echo same)/$(fetches local)" "200/same/$n0"
req GET "/img/preview/$SHA1/0"
eq "cold shared preview (working offline)" "$CODE/$(dim)/$(fetches local)" "200/1200x800/$n0"
mv "$T/working-marker" "$T/working/.okphotos/root.json"
# Cold GET /img/thumb with previews root offline falls back cleanly to original rendering.
mv "$T/pv/.okphotos/root.json" "$T/pv-marker"
dropcache
n0=$(fetches local)
req GET "/img/thumb/$SHA1/0"
eq "cold thumb fallback when previews root offline" "$CODE/$(cmp -s "$S/body" "$S/thumb1" && echo same)/$(($(fetches local) - n0))" "200/same/1"
mv "$T/pv-marker" "$T/pv/.okphotos/root.json"
integrity "cap 0"
stop

# ==== 2. originals_cap > 0: the verified copy is kept and reused (no previews root) ===============
CAP=1000000000 setcfg "$T/working" ""
dropcache
start --state "$T/state" --cache "$T/cache" || exit 1
req GET "/img/preview/$SHA3/0"
eq "cap: JPEG preview" "$CODE/$(dim)" 200/800x600
O3=$(oentry "$SHA3" jpg)
eq "cap: SSD copy kept, verified" "$(shaf "$O3" 2>/dev/null)/$(st_mode "$O3" 2>/dev/null)" "$SHA3/600"
eq "cap: no temp left" "$(leftovers)" 0
n0=$(fetches local)
req GET "/img/thumb/$SHA3/0"
eq "cap: reused, no fetch" "$CODE/$(fetches local)" "200/$n0"
# A virtual copy: the master's file (its file_sha256), from the SSD copy.
req POST /api/assets/virtual-copy '{"ids":[3]}'
eq "virtual copy" "$CODE" 200
VSHA=$(db "SELECT lower(hex(sha256)) FROM assets WHERE copy_of = 3")
req GET "/img/thumb/$VSHA/0"
eq "virtual copy thumb (master's file, no fetch)" "$CODE/$(dim)/$(fetches local)" "200/384x288/$n0"
# The working root goes offline: the SSD copy still serves, an uncached original is 503.
mv "$T/working/.okphotos/root.json" "$T/working-marker"
dropcache
req GET "/img/thumb/$SHA3/0"
eq "offline root: SSD copy serves" "$CODE/$(dim)/$(fetches local)" "200/384x288/$n0"
req GET "/img/thumb/$SHA1/0"
eq "offline root: uncached is 503 with its root" "$CODE/$(jqb .error)/$(jqb .root)" 503/unavailable/working
# A duplicate of an asset whose root is offline (and not on the SSD): 503 root_offline, nothing kept.
req POST /api/assets/duplicate '{"ids":[1]}'
eq "duplicate, root offline" "$CODE/$(jqb .error)/$(jqb .root)" 503/root_offline/working
eq "duplicate, root offline: no row" "$(db 'SELECT count(*) FROM assets')" 7
eq "duplicate, root offline: no staging" "$(ls "$T/state/inbox" | grep -c '^d_')" 0
mv "$T/working-marker" "$T/working/.okphotos/root.json"
# A wrong-size SSD copy is replaced by a verified one; a symlink there is never followed.
O1=$(oentry "$SHA1" dng)
mkdir -p "$(dirname "$O1")" && printf 'truncated' >"$O1"
req GET "/img/thumb/$SHA1/0"
eq "wrong-size SSD copy: refetched" "$CODE/$(shaf "$O1")" "200/$SHA1"
O2=$(oentry "$SHA2" dng)
mkdir -p "$(dirname "$O2")" && printf 'secret' >"$S/outside" && ln -s "$S/outside" "$O2"
req GET "/img/preview/$SHA2/0"
eq "symlink SSD entry: not followed" "$CODE/$(dim)/$(readlink "$O2")/$(cat "$S/outside")" "200/2048x1365/$S/outside/secret"
rm -f "$O2"
eq "cap: no temp left" "$(leftovers)" 0

# ==== 3. duplicates ================================================================================
req POST /api/assets/duplicate '{"ids":[3]}'
eq "duplicate" "$CODE/$(jqb '.assets[0].name')" "200/C3 copy.JPG"
D=$(jqb '.assets[0].id')
eq "duplicate row: inbox, file_sha256 is the source's file" \
  "$(db "SELECT lower(hex(file_sha256)) = '$SHA3' AND lower(hex(sha256)) <> '$SHA3', import_id LIKE 'd\_%' ESCAPE '\\' FROM assets WHERE id = $D")" "1|1"
wait_ops
eq "duplicate stored by the storage engine" "$(db "SELECT tier || ':' || stored_path FROM assets WHERE id = $D")" "working:Trip/C3 copy.JPG"
eq "duplicate file" "$(shaf "$T/working/Trip/C3 copy.JPG")" "$SHA3"
eq "duplicate: inbox drained" "$(find "$T/state/inbox" -path '*/d_*' -type f | wc -l)" 0
DSHA=$(db "SELECT lower(hex(sha256)) FROM assets WHERE id = $D")
req GET "/img/thumb/$DSHA/0"
eq "duplicate thumb" "$CODE/$(dim)" 200/384x288
# A source whose root copy is not the catalog's file: refused before anything is written.
req POST /api/assets/duplicate '{"ids":[4]}'
eq "duplicate of a mismatching file: refused" "$CODE/$(jqb .error)" 500/internal_error
eq "duplicate refused: no row, no staging" "$(db 'SELECT count(*) FROM assets')/$(ls "$T/state/inbox" | grep -c '^d_')" 8/0
req POST /api/assets/duplicate '{"ids":[6]}'
eq "duplicate of a duplicate row" "$CODE/$(jqb '.assets[0].name')" "200/L1 copy copy.DNG"
wait_ops
eq "its file: L1's bytes" "$(shaf "$T/working/Trip/L1 copy copy.DNG")" "$SHA1"
integrity "duplicates"
stop
# An uncommitted staging directory (a crash before the commit) goes at the next start.
(umask 077 && mkdir -p "$T/state/inbox/d_0123456789abcdef" && cp "$G/C3.JPG" "$T/state/inbox/d_0123456789abcdef/$SHA3.jpg" &&
  printf 'x' >"$T/state/inbox/d_0123456789abcdef/.dup-1.part")
start --state "$T/state" --cache "$T/cache" || exit 1
req GET /api/folders
eq "uncommitted staging removed" "$([ -e "$T/state/inbox/d_0123456789abcdef" ] && echo kept || echo gone)" gone
stop

# ==== 4. an okdisk:// working root ================================================================
qe() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"working","created_at":"2026-12-16T10:00:00Z"}' "$LIB" >"$S/m.json"
eq "okdisk marker" "$(curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' --data-binary @"$S/m.json" \
  "$FX/init?path=$(qe .okphotos/root.json)&root=W")" 204
od_put() { # REL FILE
  curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' --data-binary @"$2" \
    "$FX/put?library=$LIB&path=$(qe "$1")&role=working&root=W"
}
eq "okdisk mkdir" "$(curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' \
  "$FX/mkdir?library=$LIB&path=Trip&role=working&root=W")" 204
eq "okdisk put L1" "$(od_put Trip/L1.DNG "$G/L1.DNG")" 204
eq "okdisk put B4 (not the catalog's)" "$(od_put Trip/B4.JPG "$G/other.jpg")" 204
CAP=1000000000 setcfg "$OKD/W" ""
dropcache
rm -rf "$T/cache/originals" && mkdir -p "$T/cache/originals"
seen() { grep -c '"share": "W"' "$S/fix.log"; }
# reads of L1's original (the marker is read with `file` ops too: not counted)
reads() { grep '"share": "W"' "$S/fix.log" | grep '"op": "file"' | grep -c '"rel": "Trip/L1.DNG"'; }
# Not authorized (no --okdisk): offline, never contacted.
w0=$(seen)
start --state "$T/state" --cache "$T/cache" || exit 1
req GET "/img/thumb/$SHA1/0"
eq "unauthorized okdisk: 503" "$CODE/$(jqb .error)/$(jqb .root)" 503/unavailable/working
eq "unauthorized okdisk: never contacted" "$(seen)" "$w0"
stop
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W" || exit 1
r0=$(reads)
req GET "/img/thumb/$SHA1/0"
eq "okdisk thumb" "$CODE/$(cmp -s "$S/body" "$S/thumb1" && echo same)" 200/same
eq "okdisk: one read of the original" "$(($(reads) - r0))/$(fetches okdisk)" 1/1
eq "okdisk: verified SSD copy" "$(shaf "$(oentry "$SHA1" dng)")" "$SHA1"
req GET "/img/preview/$SHA1/0"
eq "okdisk preview from the SSD copy" "$CODE/$(dim)/$(($(reads) - r0))" 200/1200x800/1
req GET "/img/thumb/$SHA4/0"
eq "okdisk mismatch: 503" "$CODE/$(jqb .error)" 503/unavailable
eq "okdisk mismatch: not cached" "$([ -e "$(oentry "$SHA4" jpg)" ] && echo yes || echo no)/$(leftovers)" no/0
req POST /api/assets/duplicate '{"ids":[1]}'
eq "duplicate from okdisk" "$CODE/$(jqb '.assets[0].name')" "200/L1 copy 2.DNG"
integrity "okdisk"
stop

echo "state_media.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
