#!/bin/bash
# native/tests/state_import.sh - the import module serving an existing Go library in place
# (okphotos-native --state DIR, native/EXISTING.md "Import"): okphotosd's import contract
# (internal/ingest, docs/STORAGE.md 4, 6, 8.1 and 13, docs/API.md 7).
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_import.sh                     (from the repository root;
#                                                           `make native-check` does this)
#
# No Go here: the Go trees are written the way okphotosd leaves them (config.json, markers,
# STATE/inbox, the catalog made by `$BIN init`), as native/tests/state.sh does. Every image is
# synthetic: JPEGs of the core's chart (build/okphotoctl export) and DNGs of native/tests/mkdng.c.
# The sources live in the scratch directory; nothing outside it is read or written (the
# machine's mounts are never listed: GET /api/import/sources runs on HOOKS_BIN with a mountinfo
# file of the test); only 127.0.0.1.
#
# Checks: refusals of sources (inside STATE, CACHE, temp, the backup root; symlinks; missing,
# not a directory, not absolute), /api/import/upload is 404, /api/fs/list and sources as Go;
# a scan (statuses, ignored dot names, skipped symlinks and roots, stacking pairs, space with
# the inbox mark of config.json), an import into STATE/inbox/<id>/<sha>.<ext> with the catalog
# rows, import_files states and queued store operations of Go's ingest/storage, renditions in
# CACHE, sources untouched, duplicates (also the trash rule), collisions, damaged files; crash
# points (HOOKS_BIN, OKPHOTOS_IMPORT_KILL_AT) then a resume by a restart, a stray inbox file
# removed; the inbox high-water mark (no_space, a pause, a cancel that finishes the inbox files,
# a stop that does not end the import); add in place on local tier roots (sidecar, pick rule,
# known files, refusals); then the store operations of the storage engine run end to end (working
# root back online: inbox -> working root, bytes checked, a foreign file at a destination is
# never overwritten and keeps its inbox copy); PRAGMA integrity_check and foreign_key_check after
# every phase. Sections 3-6 hold the stores by taking the working root offline (as okphotosd,
# the import still finishes).
# Needs curl, jq, sqlite3, sha256sum, cc.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_import.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum cc; do
  command -v "$t" >/dev/null || { echo "state_import.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "state_import.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_import.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-import.XXXXXX") || exit 1
S=$(cd "$S" && pwd -P)
chmod 700 "$S"
SERVER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP= OKPHOTOS_IMPORT_KILL_AT=
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }
ok() { if eval "$2"; then pass; else fail "$1"; fi; }

# ---- Go trees (as native/tests/state.sh) --------------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_import.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}

config() { # T [PICKED_PATH]: config.json as okphotosd writes it
  cat >"$1/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$1/working",
    "picked": "${2:-$1/picked}",
    "backup": "$1/backup"
  },
  "settings": {
    "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
    "auto_demote": false,
    "verify": "hash",
    "transfers_per_root": 2,
    "watchdog_seconds": 30,
    "cache": {"originals_cap_bytes": 0, "previews_cap_bytes": 1000000000, "embedded_cap_bytes": 1000000000,
              "proxies_cap_bytes": 1000000000, "inbox_min_free_bytes": 1073741824},
    "backup": {"schedule": {"mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false},
               "retention": {"daily": 7, "weekly": 4, "monthly": 12}},
    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
  }
}
EOF
  chmod 600 "$1/state/config.json"
}

mkgo() { # T [PICKED_PATH]: a tree as okphotosd leaves it after a library was made and served
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" \
    "$t/working" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '${2:-$t/picked}'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  config "$t" "${2:-}"
}

# The storage engine serves the layout too (state_storage.sh), so the store operations an import
# queues run when the working root is online. Sections 3-6 test the import's own state with the
# working root offline (its marker moved aside; roots are checked live): the stores are blocked
# and the import still finishes, as with okphotosd. Section 7 brings the root back and lets them
# run (end to end).
hold_stores() { mv "$1/working/.okphotos/root.json" "$1/working/.okphotos/held-root.json"; }
release_stores() { mv "$1/working/.okphotos/held-root.json" "$1/working/.okphotos/root.json"; }

# Every path below DIR with type, mode, size, mtime and content hash.
manifest() { tree_manifest "$1" mtime; }

URL=
start() { # start [ENV=VALUE...] -- ARGS...: serve with $DAEMON (default $BIN), set URL
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  env ${envs[@]+"${envs[@]}"} "${DAEMON:-$BIN}" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $*: no URL: $(tail -5 "$S/d.err")"
  exit 1
}
stop() {
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop: exit status" "$?" 0
  SERVER=
}
died() { # the daemon was killed by a kill point
  local st
  for _ in $(seq 300); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  { wait "$SERVER"; st=$?; } 2>/dev/null # (no "Killed" job report)
  SERVER=
  eq "$1: killed (SIGKILL)" "$st" 137
}
req() { # METHOD PATH [BODY]: sets ST, $S/body
  local args=(-s -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl -s --path-as-is "${args[@]}" "${URL}${2#/}") || ST=000
}
j() { jq -r "$1" "$S/body"; }
wait_job() { # ID: until it ends; JSTATE and $S/result
  JSTATE=timeout
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    case "$(j '.job.state // empty')" in done | failed | cancelled) JSTATE=$(j .job.state); break ;; esac
    sleep 0.1
  done
  jq -c '.job.result // ((.job.message // .job.progress.message // "") | fromjson? // null)' "$S/body" >"$S/result"
}
r() { jq -r "$1" "$S/result"; }
sha() { sha256sum "$1" | cut -c1-64; }

T= DB=
q() { sqlite3 -batch "$DB" "$1"; }
sound() { # NAME: the catalog is sound
  eq "$1: integrity_check" "$(q 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(q 'PRAGMA foreign_key_check' | wc -l)" 0
}

scan() { # SOURCE DEST: a finished scan, SCAN set
  req POST /api/import/scan "{\"source\":\"$1\",\"dest_folder\":\"$2\"}"
  eq "scan $1: 202" "$ST" 202
  SCAN=$(j .scan_id)
  wait_job "$(j .job_id)"
  eq "scan $1: done" "$JSTATE" done
  req GET "/api/import/scan/$SCAN"
  cp "$S/body" "$S/scan"
}
import() { # [EXCLUDE_JSON]: POST /api/import of SCAN; IMPORT and IJOB set
  req POST /api/import "{\"scan_id\":\"$SCAN\"${1:+,\"exclude\":$1}}"
  eq "import $SCAN: 202" "$ST" 202
  IMPORT=$(j .import_id)
  IJOB=$(j .job_id)
}
import_state() { q "SELECT state FROM imports WHERE import_id = '$1'"; }
wait_import() { # ID: until imports.state is not running (a resumed import runs as a new job)
  for _ in $(seq 600); do
    [ "$(import_state "$1")" != running ] && break
    sleep 0.1
  done
  eq "import $1 finished" "$(import_state "$1")" "${2:-done}"
}

# The inbox and the catalog agree for an import: every imported row (stored) has one inbox file
# STATE/inbox/<id>/<sha>.<ext> with its bytes and exactly one store operation naming it, not run
# yet (queued, or blocked: the working root is held offline);
# no tmp/ is left and no other file is there.
inbox_ext() { # REL: kind.go inboxExt
  local b=${1##*/} e
  case "$b" in *.*) e=${b##*.} ;; *) e= ;; esac
  e=$(printf '%s' "$e" | tr 'A-Z' 'a-z')
  if [ -z "$e" ] || [ ${#e} -gt 16 ] || printf '%s' "$e" | grep -q '[^a-z0-9]'; then e=bin; fi
  printf '%s' "$e"
}
inbox_ok() { # NAME IMPORT_ID
  local name=$1 id=$2 bad=0
  while IFS='|' read -r aid hex rel size want; do
    local ext
    ext=$(inbox_ext "$rel")
    local f="$T/state/inbox/$id/$hex.$ext"
    [ -f "$f" ] && [ "$(st_size "$f")" = "$size" ] && [ "$(sha "$f")" = "$hex" ] || { echo "  inbox file $f wrong" >&2; bad=1; }
    local op
    op=$(q "SELECT count(*) || '|' || group_concat(src_root || ' ' || src || ' ' || dst_root || ' ' || dst || ' ' || step || ' ' || state || ' ' || bytes)
           FROM ops WHERE asset_id = $aid AND kind = 'store'")
    [ "$op" = "1|inbox $id/$hex.$ext working $want mkdir queued $size" ] || [ "$op" = "1|inbox $id/$hex.$ext working $want mkdir blocked $size" ] ||
      { echo "  store op of asset $aid: $(q "SELECT * FROM ops WHERE asset_id = $aid")" >&2; bad=1; }
  done < <(q "SELECT a.id, lower(hex(f.sha)), f.rel, a.size, a.want_path FROM import_files f JOIN assets a ON a.id = f.asset_id
              WHERE f.import_id = '$id' AND f.state = 'stored'")
  [ ! -e "$T/state/inbox/$id/tmp" ] || { echo "  tmp/ left in the inbox of $id" >&2; bad=1; }
  local want have
  want=$(q "SELECT count(*) FROM import_files WHERE import_id = '$id' AND state = 'stored'")
  have=$(find "$T/state/inbox/$id" -type f 2>/dev/null | wc -l)
  [ "$want" = "$have" ] || { echo "  $have inbox files for $want stored rows" >&2; bad=1; }
  eq "$name: inbox and catalog agree" "$bad" 0
}

# ---- images -------------------------------------------------------------------------------------
IMG=$S/img
mkdir -p "$IMG"
cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || { echo "state_import.sh: cannot build mkdng" >&2; exit 1; }
jpg() { "$CTL" export "synthetic:$1" --out "$2" --quality "${3:-90}" --metadata none --no-icc >/dev/null || { echo "jpg $2 failed" >&2; exit 1; }; }
dng() { # W H SEED OUT: a DNG whose embedded preview is its own rendering
  "$S/mkdng" "$1" "$2" "$3" "$S/raw.dng" &&
    "$CTL" export "$S/raw.dng" --out "$S/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$S/mkdng" "$1" "$2" "$3" "$4" "$S/prev.jpg" || { echo "dng $4 failed" >&2; exit 1; }
}
jpg 640x480 "$IMG/a.jpg"
jpg 600x400 "$IMG/b.jpg"
jpg 500x500 "$IMG/c.jpg"
jpg 320x240 "$IMG/d.jpg"
jpg 330x240 "$IMG/e.jpg"
jpg 340x240 "$IMG/f.jpg"
jpg 350x240 "$IMG/g.jpg"
jpg 360x240 "$IMG/h.jpg"
jpg 370x240 "$IMG/i.jpg"
jpg 380x240 "$IMG/k.jpg"
jpg 390x240 "$IMG/l.jpg"
jpg 400x240 "$IMG/m.jpg"
jpg 410x240 "$IMG/n.jpg"
jpg 420x240 "$IMG/o.jpg"
jpg 430x240 "$IMG/p.jpg"
jpg 440x240 "$IMG/q.jpg"
dng 256 192 1 "$IMG/r1.dng"
dng 256 192 2 "$IMG/r2.dng"
dng 256 192 3 "$IMG/r3.dng"
"$S/mkdng" 256 192 9 "$S/full.dng" && head -c $(($(st_size "$S/full.dng") - 20000)) "$S/full.dng" >"$IMG/trunc.dng"

# ---- 1. a Go tree, the source checks ------------------------------------------------------------
T="$S/go1"
DB="$T/state/catalog/okphotos.db"
mkgo "$T"
SRC="$S/src"
mkdir -p "$SRC/day1" "$SRC/day2" "$SRC/.hiddendir"
cp "$IMG/a.jpg" "$SRC/day1/a.jpg"
cp "$IMG/a.jpg" "$SRC/day1/same-as-a.jpg"        # duplicate of an earlier file of the scan
cp "$IMG/r1.dng" "$SRC/day1/L1000.DNG"           # RAW+JPEG pair -> one stack
cp "$IMG/b.jpg" "$SRC/day1/L1000.JPG"
: >"$SRC/day1/empty.jpg"                          # damaged, empty: not imported
cp "$IMG/c.jpg" "$SRC/day1/._a.jpg"               # ignored (AppleDouble)
cp "$IMG/c.jpg" "$SRC/day1/.DS_Store"             # ignored
cp "$IMG/c.jpg" "$SRC/.hiddendir/x.jpg"           # ignored with its directory
ln -s "$SRC/day1/a.jpg" "$SRC/day1/link.jpg"      # a symlink: skipped, never followed
cp "$IMG/trunc.dng" "$SRC/day2/T.DNG"             # damaged, truncated: imported
cp "$IMG/d.jpg" "$SRC/day2/d.jpg"
cp "$IMG/e.jpg" "$SRC/day2/Name.ext-way-too-long-x"  # no usable extension: inbox name <sha>.bin
mkdir -p "$SRC/day2/sub"
cp "$IMG/f.jpg" "$SRC/day2/sub/f.jpg"
touch_utc '2026-11-01 10:00:00' "$SRC"/day1/* "$SRC"/day2/*
SRC_BEFORE=$(manifest "$SRC")


start -- --state "$T/state" --cache "$T/cache"
grep -q "working root $T/working: online" "$S/d.err" && pass || fail "working root online: $(tail -3 "$S/d.err")"
req POST "/api/import/upload?name=x.jpg" '{}'
eq "upload: 404 (no such route in okphotosd)" "$ST/$(j .error)" 404/not_found
req POST /api/import/scan '{}'
eq "scan: source required" "$ST/$(j .param)" 400/source
req POST /api/import/scan '{"source":"relative/dir"}'
eq "scan: not absolute" "$ST/$(j .param)" 400/source
req POST /api/import/scan "{\"source\":\"$SRC/\"}"
eq "scan: not clean" "$ST/$(j .param)" 400/source
req POST /api/import/scan "{\"source\":\"$S/nope\"}"
eq "scan: missing" "$ST/$(j .error)" 404/fs_not_found
req POST /api/import/scan "{\"source\":\"$SRC/day1/a.jpg\"}"
eq "scan: a file" "$ST/$(j .error)" 400/fs_not_dir
ln -s "$SRC" "$S/srclink"
req POST /api/import/scan "{\"source\":\"$S/srclink\"}"
eq "scan: a symlink source is never followed" "$ST/$(j .error)" 403/fs_denied
req POST /api/import/scan "{\"source\":\"$S/srclink/day1\"}"
eq "scan: a symlink in the path" "$ST/$(j .error)" 403/fs_denied
for p in "$T/state" "$T/state/inbox" "$T/cache" "$T/cache/thumbs" "$T/cache/tmp" "$T/backup"; do
  req POST /api/import/scan "{\"source\":\"$p\"}"
  eq "scan: refused inside $p" "$ST/$(j .error)" 409/source_in_state
done
req POST /api/import/scan "{\"source\":\"$SRC\",\"dest_folder\":\"/bad\"}"
eq "scan: dest_folder" "$ST/$(j .param)" 400/dest_folder

# ---- 2. the file browser (fslist.go) --------------------------------------------------------------
req GET "/api/fs/list?path=$SRC/day1&files=1"
eq "fs/list: 200" "$ST" 200
eq "fs/list: entries (dot names left out, symlink listed by its target)" "$(jq -c '[.entries[] | [.name, .dir, .readable]]' "$S/body")" \
  '[["a.jpg",false,true],["empty.jpg",false,true],["L1000.DNG",false,true],["L1000.JPG",false,true],["link.jpg",false,true],["same-as-a.jpg",false,true]]'
eq "fs/list: parent, in_root" "$(jq -c '[.parent, .in_root, .truncated]' "$S/body")" "[\"$SRC\",null,false]"
eq "fs/list: size and whole-second UTC mtime" "$(jq -r '.entries[0] | "\(.size) \(.mtime)"' "$S/body")" "$(st_size "$SRC/day1/a.jpg") 2026-11-01T10:00:00Z"
req GET "/api/fs/list?path=$SRC"
eq "fs/list: directories only by default" "$(jq -c '[.entries[] | .name]' "$S/body")" '["day1","day2"]'
req GET /api/fs/list
eq "fs/list: default is the home directory" "$ST/$(j .path)" "200/$HOME"
mkdir -p "$T/working/Trip/Day"
req GET "/api/fs/list?path=$T/working/Trip/Day"
eq "fs/list: in_root of the working root" "$(jq -c .in_root "$S/body")" '{"role":"working","folder":"Trip/Day"}'
req GET "/api/fs/list?path=$T/backup"
eq "fs/list: in_root of the backup root" "$(jq -c .in_root "$S/body")" '{"role":"backup","folder":""}'
req GET "/api/fs/list?path=/"
eq "fs/list: the top has no parent" "$ST/$(j .parent)" 200/null
req GET "/api/fs/list?path=$S/nope"
eq "fs/list: missing" "$ST/$(j .error)" 404/fs_not_found
req GET "/api/fs/list?path=$SRC/day1/a.jpg"
eq "fs/list: a file" "$ST/$(j .error)" 400/fs_not_dir
req GET "/api/fs/list?path=rel"
eq "fs/list: not absolute" "$ST/$(j .param)" 400/path
rmdir "$T/working/Trip/Day" "$T/working/Trip"
hold_stores "$T"
W_BEFORE=$(manifest "$T/working")

# ---- 3. scan and import ---------------------------------------------------------------------------
scan "$SRC" "Trip"
eq "scan object" "$(jq -c '[.state, .source, .dest_folder, .in_root, .counts, .ignored]' "$S/scan")" \
  "[\"done\",\"$SRC\",\"Trip\",null,{\"total\":9,\"new\":6,\"duplicate\":1,\"damaged\":2,\"collision\":0},3]"
eq "scan space: the inbox mark of config.json" "$(jq -c '[.space.inbox_min_free, .space.fits, (.space.inbox_free > 0)]' "$S/scan")" '[1073741824,true,true]'
eq "scan folders" "$(jq -c '[.folders[] | .rel]' "$S/scan")" '["day1","day2","day2/sub"]'
req GET "/api/import/scan/$SCAN/items?limit=1000"
eq "items: statuses" "$(jq -c '[.items[] | [.rel, .status, .damaged, .import, .dest_name]]' "$S/body")" \
  '[["day1/L1000.DNG","new",null,true,"L1000.DNG"],["day1/L1000.JPG","new",null,true,"L1000.JPG"],["day1/a.jpg","new",null,true,"a.jpg"],["day1/empty.jpg","damaged","empty",false,"empty.jpg"],["day1/same-as-a.jpg","duplicate",null,false,"same-as-a.jpg"],["day2/Name.ext-way-too-long-x","new",null,true,"Name.ext-way-too-long-x"],["day2/T.DNG","damaged","truncated",true,"T.DNG"],["day2/d.jpg","new",null,true,"d.jpg"],["day2/sub/f.jpg","new",null,true,"f.jpg"]]'
eq "items: kinds and previews" "$(jq -c '[.items[] | [.kind, .preview]] | unique' "$S/body")" '[["jpeg",false],["jpeg",true],["other",false],["raw",false],["raw",true]]'
req GET "/img/scan/$SCAN/2"
eq "scan thumbnail of a JPEG" "$ST" 200
req GET "/img/scan/$SCAN/0"
eq "scan thumbnail of a DNG (embedded preview)" "$ST" 200
req GET "/img/scan/$SCAN/3"
eq "no thumbnail of an empty file" "$ST/$(j .error)" 404/no_preview
import
eq "import id as Go allocates it" "$IMPORT" i_00001
wait_job "$IJOB"
eq "import job: done" "$JSTATE" done
eq "import result" "$(jq -c '[.import_id, .imported, .duplicates, .excluded, .collisions, .failed]' "$S/result")" '["i_00001",7,1,0,[],[]]'
eq "import result damaged" "$(jq -c '[.damaged[] | [.rel, .damaged, (.asset_id != null)]]' "$S/result")" '[["day1/empty.jpg","empty",false],["day2/T.DNG","truncated",true]]'
eq "imports row" "$(q "SELECT state, source, dest_folder, finished_at IS NOT NULL FROM imports WHERE import_id = 'i_00001'")" "done|$SRC|Trip|1"
eq "import_files states" "$(q "SELECT group_concat(state, ',') FROM (SELECT state FROM import_files WHERE import_id = 'i_00001' ORDER BY idx)")" \
  "stored,stored,stored,empty,duplicate,stored,stored,stored,stored"
# catalog rows exactly as ingest inserts them (tier '' = in the inbox, STORAGE.md 13 step 4)
eq "assets: inbox state" "$(q "SELECT count(*) FROM assets WHERE tier = '' AND stored_path = '' AND stored_verified_at IS NULL
   AND local_state = 'inbox' AND want_tier = 'working' AND meta_rev = 0 AND sidecar_rev_stored = 0 AND rating = 0 AND flag = 'none'
   AND label = 'none' AND edit_rev = 0 AND edit_json IS NULL AND import_id = 'i_00001' AND file_sha256 IS NULL")" 7
eq "assets: want_path and source_path" "$(q "SELECT want_path || '<' || source_path FROM assets WHERE name = 'f.jpg'")" "Trip/day2/sub/f.jpg<$SRC/day2/sub/f.jpg"
eq "assets: kinds and develop reasons" "$(q "SELECT group_concat(name || ':' || kind || ':' || ifnull(develop_reason, '-') || ':' || damaged, ' ') FROM (SELECT * FROM assets ORDER BY name)")" \
  "L1000.DNG:raw:-:0 L1000.JPG:jpeg:jpeg:0 Name.ext-way-too-long-x:other:other:0 T.DNG:raw:damaged:1 a.jpg:jpeg:jpeg:0 d.jpg:jpeg:jpeg:0 f.jpg:jpeg:jpeg:0"
eq "assets: sha256 is the content hash" "$(q "SELECT lower(hex(sha256)) FROM assets WHERE name = 'a.jpg'")" "$(sha "$IMG/a.jpg")"
eq "assets: RAW+JPEG stack, RAW on top" "$(q "SELECT group_concat(name || ':' || stack_top, ' ') FROM (SELECT a.* FROM assets a JOIN assets r ON r.name = 'L1000.DNG' WHERE a.stack_id = r.id ORDER BY a.name)")" \
  "L1000.DNG:1 L1000.JPG:0"
eq "folders" "$(q "SELECT group_concat(path, ',') FROM (SELECT path FROM folders ORDER BY path)")" "Trip,Trip/day1,Trip/day2,Trip/day2/sub"
inbox_ok "import 1" i_00001
eq "inbox name without a usable extension" "$(ls "$T/state/inbox/i_00001" | grep -c "^$(sha "$IMG/e.jpg").bin$")" 1
eq "inbox file of a DNG" "$(ls "$T/state/inbox/i_00001" | grep -c "^$(sha "$IMG/r1.dng").dng$")" 1
eq "inbox file mode" "$(st_mode "$T/state/inbox/i_00001/$(sha "$IMG/a.jpg").jpg")" 600
H=$(sha "$IMG/a.jpg") R=$(sha "$IMG/r1.dng")
ok "thumbnail in CACHE" "[ -s '$T/cache/thumbs/${H:0:2}/${H:2:2}/$H-0.jpg' ]"
ok "preview in CACHE" "[ -s '$T/cache/previews/${H:0:2}/${H:2:2}/$H-0.jpg' ]"
ok "DNG thumbnail in CACHE" "[ -s '$T/cache/thumbs/${R:0:2}/${R:2:2}/$R-0.jpg' ]"
eq "CACHE and inbox directories are private (0700, as okphotosd makes them)" "$(st_mode "$T/cache/thumbs/${H:0:2}/${H:2:2}" "$T/state/inbox/i_00001")" "700
700"
ok "embedded JPEG of the DNG in CACHE" "[ -s '$T/cache/embedded/${R:0:2}/${R:2:2}/$R.jpg' ]"
eq "embedded dimensions recorded" "$(q "SELECT embedded_width > 0 AND embedded_height > 0 FROM assets WHERE name = 'L1000.DNG'")" 1
eq "no rendition temp left in CACHE/tmp" "$(find "$T/cache/tmp" -type f | wc -l)" 0
eq "the source is untouched" "$(manifest "$SRC")" "$SRC_BEFORE"
eq "the working root is untouched (stores blocked: the root is offline)" "$(manifest "$T/working")" "$W_BEFORE"
sound "import 1"
req GET /api/jobs
# (internal jobs are not listed since the wire registry: this guards the listing only)
eq "no previews_publish job without a previews root" "$(jq '[.jobs[] | select(.kind == "previews_publish")] | length' "$S/body")" 0
req GET "/api/assets?limit=50"
eq "the library lists the imported assets with tier inbox" "$(jq -c '[.items[] | .tier] | unique' "$S/body")" '["inbox"]'

# ---- 4. again: duplicates; a collision; the trash rule ---------------------------------------------
CASE_INSENS=0
: >"$S/.CaseCheck" && [ -e "$S/.casecheck" ] && CASE_INSENS=1
rm -f "$S/.CaseCheck"
scan "$SRC" "Trip"
eq "rescan: everything a duplicate" "$(jq -c .counts "$S/scan")" '{"total":9,"new":0,"duplicate":8,"damaged":1,"collision":0}'
SRC2="$S/src2"
mkdir -p "$SRC2/day1"
if [ "$CASE_INSENS" = 0 ]; then
  cp "$IMG/g.jpg" "$SRC2/day1/a.jpg"        # another file named a.jpg in Trip/day1: a-2.jpg
  cp "$IMG/h.jpg" "$SRC2/day1/A.JPG"        # and one more, case-folded: a-3.jpg... A-3.JPG
  cp "$IMG/r1.dng" "$SRC2/day1/again.dng"   # the bytes of an asset: a duplicate
  scan "$SRC2" "Trip"
  eq "scan 2: collisions" "$(jq -c .counts "$S/scan")" '{"total":3,"new":0,"duplicate":1,"damaged":0,"collision":2}'
  req GET "/api/import/scan/$SCAN/items"
  eq "scan 2: dest names" "$(jq -c '[.items[] | [.rel, .status, .dest_name]]' "$S/body")" \
    '[["day1/A.JPG","collision","A-2.JPG"],["day1/a.jpg","collision","a-3.jpg"],["day1/again.dng","duplicate","again.dng"]]'
  import
  wait_job "$IJOB"
  eq "import 2: done" "$JSTATE/$IMPORT" done/i_00002
  eq "import 2: collisions" "$(jq -c '[.imported, .duplicates, [.collisions[] | [.rel, .dest_name]]]' "$S/result")" '[2,1,[["day1/A.JPG","A-2.JPG"],["day1/a.jpg","a-3.jpg"]]]'
  inbox_ok "import 2" i_00002
  IMP_A3=i_00002
else
  # On a case-insensitive filesystem (default macOS APFS), A.JPG and a.jpg cannot coexist in one
  # source directory; exercise the same case-folded collision sequence across two imports.
  cp "$IMG/h.jpg" "$SRC2/day1/A.JPG"        # collides case-insensitively with a.jpg -> A-2.JPG
  cp "$IMG/r1.dng" "$SRC2/day1/again.dng"   # the bytes of an asset: a duplicate
  scan "$SRC2" "Trip"
  eq "scan 2: collisions" "$(jq -c .counts "$S/scan")" '{"total":2,"new":0,"duplicate":1,"damaged":0,"collision":1}'
  req GET "/api/import/scan/$SCAN/items"
  eq "scan 2: dest names" "$(jq -c '[.items[] | [.rel, .status, .dest_name]]' "$S/body")" \
    '[["day1/A.JPG","collision","A-2.JPG"],["day1/again.dng","duplicate","again.dng"]]'
  import
  wait_job "$IJOB"
  eq "import 2: done" "$JSTATE/$IMPORT" done/i_00002
  eq "import 2: collisions" "$(jq -c '[.imported, .duplicates, [.collisions[] | [.rel, .dest_name]]]' "$S/result")" '[1,1,[["day1/A.JPG","A-2.JPG"]]]'
  inbox_ok "import 2" i_00002
  # Reuse $SRC2 so recent-import sources stay [src5, src4, src3, src2, src].
  rm -f "$SRC2/day1/A.JPG" "$SRC2/day1/again.dng"
  cp "$IMG/g.jpg" "$SRC2/day1/a.jpg"        # collides with a.jpg and A-2.JPG -> a-3.jpg
  scan "$SRC2" "Trip"
  eq "scan 2b: second collision" "$(jq -c .counts "$S/scan")" '{"total":1,"new":0,"duplicate":0,"damaged":0,"collision":1}'
  import
  wait_job "$IJOB"
  eq "import 2b: done" "$JSTATE/$IMPORT" done/i_00003
  eq "import 2b: a-3.jpg" "$(jq -c '[.imported, [.collisions[] | [.rel, .dest_name]]]' "$S/result")" '[1,[["day1/a.jpg","a-3.jpg"]]]'
  inbox_ok "import 2b" i_00003
  IMP_A3=i_00003
fi
# Trash a.jpg: the same bytes import again (independent copy, a derived rendition key), and
# the name is still reserved (Trash keeps names): a collision.
AID=$(q "SELECT id FROM assets WHERE name = 'a.jpg'")
req POST /api/assets/trash "{\"ids\":[$AID],\"trashed\":true}"
eq "trash a.jpg" "$ST" 200
SRC3="$S/src3"
mkdir -p "$SRC3/day1"
cp "$IMG/a.jpg" "$SRC3/day1/a.jpg"
scan "$SRC3" "Trip"
eq "scan 3: only Trash has the bytes: imported, the name is taken" "$(jq -c .counts "$S/scan")" '{"total":1,"new":0,"duplicate":0,"damaged":0,"collision":1}'
import
wait_job "$IJOB"
IMP_TRASH=$IMPORT
eq "import 3: done" "$JSTATE/$(r .imported)" done/1
NEWID=$(q "SELECT id FROM assets WHERE import_id = '$IMP_TRASH'")
eq "re-import of Trash: file_sha256 is the content, sha256 a derived key" \
  "$(q "SELECT lower(hex(file_sha256)) = '$H' AND lower(hex(sha256)) <> '$H' AND name = 'a-4.jpg' FROM assets WHERE id = $NEWID")" 1
DK=$(q "SELECT lower(hex(sha256)) FROM assets WHERE id = $NEWID")
ok "renditions seeded under the derived key" "[ -s '$T/cache/thumbs/${DK:0:2}/${DK:2:2}/$DK-0.jpg' ]"
inbox_ok "import 3" "$IMP_TRASH"
eq "import 3: inbox file named by the content hash" "$(ls "$T/state/inbox/$IMP_TRASH")" "$H.jpg"
sound "duplicates"
stop

# ---- 5. the inbox high-water mark: a pause, a stop (not a cancel), a cancel; no_space --------------
# STATE/inbox holds the files of imports 1-3 (their stores are blocked), so with a mark
# above the free space the next import waits for room.
setting_mark() { # BYTES
  req PUT /api/settings "{\"cache\":{\"inbox_min_free_bytes\":$1}}"
  eq "settings: inbox_min_free_bytes $1" "$ST" 200
}
job_msg() { req GET "/api/jobs/$1"; j '.job.progress.message'; }
wait_paused() { # JOB
  local m=
  for _ in $(seq 200); do
    m=$(job_msg "$1")
    case "$m" in inbox_paused*) break ;; esac
    sleep 0.1
  done
  eq "$2: paused at the inbox mark" "${m%%:*}/$(j .job.state)" inbox_paused/running
}
start -- --state "$T/state" --cache "$T/cache"
setting_mark 1000000000000000
SRC4="$S/src4"
mkdir -p "$SRC4/d"
cp "$IMG/i.jpg" "$SRC4/d/i.jpg"
cp "$IMG/k.jpg" "$SRC4/d/k.jpg"
scan "$SRC4" "Paused"
eq "scan 4: does not fit at once" "$(jq -c .space.fits "$S/scan")" false
import
P_IMPORT=$IMPORT
wait_paused "$IJOB" "import 4"
eq "paused: nothing copied" "$(find "$T/state/inbox/$P_IMPORT" -type f | wc -l)" 0
stop
eq "a stop is not a cancel: the import stays running" "$(import_state "$P_IMPORT")/$(q "SELECT group_concat(state) FROM import_files WHERE import_id = '$P_IMPORT'")" \
  "running/pending,pending"
grep -q "import $P_IMPORT: interrupted by the stop" "$S/d.err" && pass || fail "stop logged"
start -- --state "$T/state" --cache "$T/cache"
grep -q "resuming import $P_IMPORT after a restart" "$S/d.err" && pass || fail "resume logged: $(tail -3 "$S/d.err")"
RJOB=$(curl -s "${URL}api/jobs" | jq -r '[.jobs[] | select(.kind == "import")][0].id')
wait_paused "$RJOB" "resumed import 4"
setting_mark 1073741824
wait_import "$P_IMPORT"
eq "import 4 done after the mark was lowered" "$(q "SELECT group_concat(state) FROM import_files WHERE import_id = '$P_IMPORT'")" "stored,stored"
inbox_ok "import 4" "$P_IMPORT"
# The user's cancel ends it for good: not copied yet -> cancelled (excluded).
setting_mark 1000000000000000
SRC5="$S/src5"
mkdir -p "$SRC5/d"
cp "$IMG/l.jpg" "$SRC5/d/l.jpg"
cp "$IMG/m.jpg" "$SRC5/d/m.jpg"
scan "$SRC5" "Cancelled"
import
wait_paused "$IJOB" "import 5"
req POST "/api/jobs/$IJOB/cancel"
eq "cancel" "${ST:0:1}" 2
wait_job "$IJOB"
eq "cancelled job" "$JSTATE" cancelled
eq "cancelled import" "$(import_state "$IMPORT")/$(q "SELECT group_concat(state) FROM import_files WHERE import_id = '$IMPORT'")" \
  "cancelled/cancelled,cancelled"
eq "cancelled result: excluded" "$(jq -c '[.imported, .excluded]' "$S/result")" '[0,2]'
ok "cancelled: no inbox directory left" "[ ! -e '$T/state/inbox/$IMPORT' ]"
setting_mark 1073741824
sound "inbox mark"
stop
# no_space: an empty inbox cannot fit the file either -> failed, not waiting forever.
T2="$S/go2"
mkgo "$T2"
sed_i 's/"inbox_min_free_bytes": 1073741824/"inbox_min_free_bytes": 1000000000000000/' "$T2/state/config.json"
start -- --state "$T2/state" --cache "$T2/cache"
scan "$SRC4" "Full"
import
wait_job "$IJOB"
eq "no_space: the import ends" "$JSTATE" done
eq "no_space: every file failed" "$(jq -c '[.imported, (.failed_count // (.failed | length))]' "$S/result")" '[0,2]'
eq "no_space: the rows" "$(sqlite3 -batch "$T2/state/catalog/okphotos.db" "SELECT group_concat(state || ':' || error || ':' || message, '|') FROM import_files")" "failed:no_space:$(st_size "$SRC4/d/i.jpg") bytes do not fit under the inbox high-water mark|failed:no_space:$(st_size "$SRC4/d/k.jpg") bytes do not fit under the inbox high-water mark"
stop
DB="$T2/state/catalog/okphotos.db"
sound "no_space"

# ---- 6. crash points and resume ---------------------------------------------------------------
if [ -z "${HOOKS_BIN:-}" ]; then
  echo "state_import.sh: SKIP crash points (HOOKS_BIN is not set; make native-check sets it)" >&2
else
  CSRC="$S/csrc"
  mkdir -p "$CSRC/d"
  cp "$IMG/n.jpg" "$CSRC/d/n0.jpg"
  cp "$IMG/r2.dng" "$CSRC/d/n1.dng"
  cp "$IMG/o.jpg" "$CSRC/d/n2.jpg"
  for point in copy_mid copied renamed inserted handed stored; do
    T="$S/crash-$point"
    DB="$T/state/catalog/okphotos.db"
    mkgo "$T"
    hold_stores "$T"
    DAEMON=$HOOKS_BIN start OKPHOTOS_IMPORT_KILL_AT="$point:1" -- --state "$T/state" --cache "$T/cache"
    scan "$CSRC" "Crash"
    import
    died "$point"
    eq "$point: the import is left running" "$(import_state i_00001)" running
    case $point in
      copy_mid) eq "$point: a part file" "$(ls "$T/state/inbox/i_00001/tmp")" 1.part ;;
      copied) eq "$point: recorded copied, file still in tmp" "$(q "SELECT state FROM import_files WHERE idx = 1")/$(ls "$T/state/inbox/i_00001/tmp")" copied/1.part ;;
      renamed) eq "$point: copied, in the inbox" "$(q "SELECT state FROM import_files WHERE idx = 1")/$(ls "$T/state/inbox/i_00001" | grep -c dng)" copied/1 ;;
      inserted) eq "$point: inserted, no store operation" "$(q "SELECT state FROM import_files WHERE idx = 1")/$(q "SELECT count(*) FROM ops")" inserted/1 ;;
      handed) eq "$point: inserted, its store operation queued" "$(q "SELECT state FROM import_files WHERE idx = 1")/$(q "SELECT count(*) FROM ops")" inserted/2 ;;
      stored) eq "$point: stored" "$(q "SELECT state FROM import_files WHERE idx = 1")/$(q "SELECT count(*) FROM ops")" stored/2 ;;
    esac
    printf 'stray' >"$T/state/inbox/i_00001/$(printf 'f%.0s' $(seq 64)).jpg" # no row accounts for it
    start -- --state "$T/state" --cache "$T/cache"
    wait_import i_00001
    eq "$point: every file imported once" "$(q "SELECT count(*), count(DISTINCT sha256) FROM assets")/$(q "SELECT group_concat(state) FROM import_files")" \
      "3|3/stored,stored,stored"
    eq "$point: one store operation per asset" "$(q "SELECT count(*), count(DISTINCT asset_id) FROM ops WHERE kind = 'store'")" "3|3"
    inbox_ok "$point" i_00001
    ok "$point: the stray inbox file is removed" "[ ! -e '$T/state/inbox/i_00001/$(printf 'f%.0s' $(seq 64)).jpg' ]"
    eq "$point: no tmp part left" "$(find "$T/state/inbox" -name '*.part' | wc -l)" 0
    sound "$point"
    stop
  done
fi

# ---- 7. add in place on local tier roots; then the held stores run --------------------------------
# The working root comes back online; the hooks build holds the storage runner (while
# runner-hold exists) so the add in place sees the store operations still live, then lets them run.
if [ -z "${HOOKS_BIN:-}" ]; then
  echo "state_import.sh: SKIP add in place on go1 and the stores (HOOKS_BIN is not set; make native-check sets it)" >&2
else
T="$S/go1"
DB="$T/state/catalog/okphotos.db"
mkdir -p "$T/working/Trip/IP" "$T/picked/P" "$T/working/Trip/day1"
cp "$IMG/p.jpg" "$T/working/Trip/IP/x.jpg"
XH=$(sha "$T/working/Trip/IP/x.jpg")
cat >"$T/working/Trip/IP/x.jpg.okp" <<EOF
{"format":"okphotos-sidecar","version":1,"sha256":"$XH","size":1,"name":"x.jpg","meta_rev":4,
 "marks":{"rating":3,"flag":"none","label":"red"},"keywords":["k1"," Kyoto "],"edit_rev":2,
 "edit":{"exposure": 0.5, "wb":{"temp":5000}},"captured_at":null,"captured_offset":null,
 "imported_at":"2026-01-02T03:04:05+01:00","written_at":"2026-01-02T03:04:05Z","future_field":1}
EOF
cp "$IMG/c.jpg" "$T/working/Trip/IP/._x.jpg"
cp "$IMG/c.jpg" "$T/working/Trip/IP/.x.jpg.part-7"
cp "$IMG/b.jpg" "$T/working/Trip/IP/dup.jpg"          # the bytes of an asset: known
: >"$T/working/Trip/IP/empty.jpg"
cp "$IMG/r3.dng" "$T/working/Trip/IP/s.dng"          # a RAW+JPEG pair: one stack
cp "$IMG/n.jpg" "$T/working/Trip/IP/s.jpg"
cp "$IMG/c.jpg" "$T/working/top.jpg"                 # top of the root: photos live in folders
cp "$IMG/o.jpg" "$T/working/Trip/day1/a-3.jpg"       # where a queued store operation writes: known
cp "$IMG/o.jpg" "$T/working/Trip/IP/ZZ.jpg"
if [ "$CASE_INSENS" = 0 ]; then
  cp "$IMG/m.jpg" "$T/working/Trip/IP/zz.jpg"           # the folder has ZZ.jpg (case-folded): dest_exists
fi
cp "$IMG/q.jpg" "$T/picked/P/y.jpg"                  # picked without a sidecar: flag pick (R4)
cp "$IMG/k.jpg" "$T/picked/P/k.jpg"                  # the bytes of an asset (import 4): known
cp "$IMG/l.jpg" "$T/picked/P/bad.jpg"
printf '{"format":"okphotos-sidecar","version":2}' >"$T/picked/P/bad.jpg.okp" # newer version: not used
release_stores "$T"
: >"$S/runner-hold"
DAEMON=$HOOKS_BIN start OKPHOTOS_TEST_RUNNER_HOLD="$S/runner-hold" -- --state "$T/state" --cache "$T/cache"
req POST /api/import/in-place '{"folder":"","tier":"bogus"}'
eq "in-place: tier" "$ST/$(j .param)" 400/tier
req POST /api/import/in-place '{"folder":"../x"}'
eq "in-place: folder" "$ST/$(j .param)" 400/folder
req POST /api/import/in-place '{"folder":".hidden"}'
eq "in-place: ignored folder" "$ST/$(j .param)" 400/folder
req POST /api/import/in-place '{"folder":"","tier":null}'
eq "in-place: 202" "$ST" 202
wait_job "$(j .job_id)"
eq "in-place: done" "$JSTATE" done
# (The job result is the progress message, at most 255 bytes: counts only when it is longer.)
if [ "$CASE_INSENS" = 0 ]; then
  eq "in-place: result" "$(jq -c '[.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$S/result")" \
    '[6,3,1,2]'
  grep -q 'add in place: working:Trip/IP/zz.jpg: the folder "Trip/IP" already has another photo named "zz.jpg"' "$S/d.err" && pass ||
    fail "in-place: dest_exists of zz.jpg: $(grep 'add in place' "$S/d.err" | tail -5)"
else
  eq "in-place: result" "$(jq -c '[.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$S/result")" \
    '[6,3,1,1]'
fi
grep -q 'add in place: working:top.jpg: working:top.jpg is at the top of the root; photos live in folders' "$S/d.err" && pass ||
  fail "in-place: top of the root"
eq "in-place: a place a queued store operation writes is known, not added" "$(q "SELECT count(*) FROM assets WHERE stored_path = 'Trip/day1/a-3.jpg'")" 0
eq "in-place: added" "$(q "SELECT group_concat(tier || ':' || stored_path, ' ') FROM (SELECT * FROM assets WHERE tier <> '' ORDER BY stored_path)")" \
  "picked:P/bad.jpg picked:P/y.jpg working:Trip/IP/ZZ.jpg working:Trip/IP/s.dng working:Trip/IP/s.jpg working:Trip/IP/x.jpg"
eq "in-place: the sidecar's metadata (R5)" "$(q "SELECT tier, stored_path, local_state, rating, flag, label, meta_rev, sidecar_rev_stored, edit_rev,
    json_extract(edit_json, '$.exposure'), imported_at, want_tier, want_path, source_path, import_id IS NULL, stored_verified_at IS NOT NULL
    FROM assets WHERE name = 'x.jpg'")" "working|Trip/IP/x.jpg|none|3|none|red|4|4|2|0.5|2026-01-02T02:04:05Z|working|Trip/IP/x.jpg||1|1"
eq "in-place: keywords" "$(q "SELECT group_concat(k.name, ',') FROM (SELECT k.name FROM keywords k JOIN asset_keywords ak ON ak.keyword_id = k.id
    JOIN assets a ON a.id = ak.asset_id WHERE a.name = 'x.jpg' ORDER BY k.name) k")" "Kyoto,k1"
eq "in-place: edit history" "$(q "SELECT rev || ':' || label FROM edit_history WHERE asset_id = (SELECT id FROM assets WHERE name = 'x.jpg')")" "2:From sidecar"
eq "in-place: picked without a sidecar is a pick" "$(q "SELECT tier, flag, meta_rev, sidecar_rev_stored, want_tier FROM assets WHERE name = 'y.jpg'")" "picked|pick|1|0|picked"
eq "in-place: a newer sidecar is not used" "$(q "SELECT tier, flag, rating, meta_rev FROM assets WHERE name = 'bad.jpg'")" "picked|pick|0|1"
eq "in-place: stacked pair" "$(q "SELECT group_concat(name || ':' || stack_top, ' ') FROM (SELECT a.* FROM assets a JOIN assets r ON r.name = 's.dng' WHERE a.stack_id = r.id ORDER BY a.name)")" \
  "s.dng:1 s.jpg:0"
ok "in-place: thumbnail in CACHE" "[ -s '$T/cache/thumbs/${XH:0:2}/${XH:2:2}/$XH-0.jpg' ]"
req POST /api/import/in-place '{"folder":"Trip/IP","tier":"working"}'
wait_job "$(j .job_id)"
if [ "$CASE_INSENS" = 0 ]; then
  eq "in-place again: everything known" "$(jq -c '[.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$S/result")" '[0,5,1,1]'
else
  eq "in-place again: everything known" "$(jq -c '[.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$S/result")" '[0,5,1,0]'
fi
req POST /api/import/in-place '{"folder":"Nope","tier":"working"}'
wait_job "$(j .job_id)"
eq "in-place: a missing folder is nothing to add" "$JSTATE/$(jq -c '[.added, .known]' "$S/result")" 'done/[0,0]'
sound "in place"
eq "stores still held during the add in place" "$(q "SELECT count(*) FROM ops WHERE kind = 'store' AND state IN ('done','failed','skipped')")" 0
# ---- the stores run (end to end): inbox -> working root, as okphotosd's store operation --------
rm -f "$S/runner-hold"
for _ in $(seq 600); do
  [ "$(q "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')")" = 0 ] && break
  sleep 0.1
done
eq "stores: every store operation ended" "$(q "SELECT group_concat(state, ',') FROM (SELECT state FROM ops WHERE kind = 'store' ORDER BY id)")" \
  "done,done,done,done,done,done,done,done,failed,done,done,done"
# a-3.jpg's place holds another file (put there above): the store never overwrites it, fails for
# good, and the inbox copy stays (it may be the only copy).
eq "stores: a foreign file at the destination fails the store" "$(q "SELECT a.name || ':' || o.step || ':' || json_extract(o.last_error, '$.error') FROM ops o JOIN assets a ON a.id = o.asset_id WHERE o.state = 'failed'")" \
  "a-3.jpg:put:dest_exists"
eq "stores: the foreign file is untouched" "$(sha "$T/working/Trip/day1/a-3.jpg")" "$(sha "$IMG/o.jpg")"
eq "stores: that asset stays in the inbox" "$(q "SELECT tier || '|' || local_state FROM assets WHERE name = 'a-3.jpg'")" "|inbox"
eq "stores: its inbox copy is kept" "$(find "$T/state/inbox" -type f | wc -l)/$(sha "$T/state/inbox/$IMP_A3/$(sha "$IMG/g.jpg").jpg")" "1/$(sha "$IMG/g.jpg")"
bad=0
while IFS='|' read -r name tier sp want st hex ls; do
  [ "$tier/$sp/$ls" = "working/$want/none" ] && [ "$st" = 1 ] && [ "$(sha "$T/working/$sp")" = "$hex" ] ||
    { echo "  stored asset $name: $tier $sp $want $st $ls" >&2; bad=1; }
done < <(q "SELECT a.name, a.tier, a.stored_path, a.want_path, a.stored_verified_at IS NOT NULL, lower(hex(coalesce(a.file_sha256, a.sha256))), a.local_state
            FROM assets a JOIN ops o ON o.asset_id = a.id AND o.kind = 'store' AND o.state = 'done'")
eq "stores: 11 originals in the working root with their bytes (tier, stored_path, verified)" "$bad/$(q "SELECT count(*) FROM ops WHERE kind = 'store' AND state = 'done'")" 0/11
eq "stores: the originals cap is 0, so no SSD copy is kept" "$(find "$T/cache/originals" -type f | wc -l)" 0
eq "stores: nothing left in the staging areas" "$(find "$T/state/inbox" -name '*.part' -o -name 'tmp' | wc -l)$(find "$T/working" -name '.*.part-*' ! -name .x.jpg.part-7 | wc -l)" 00
sound "stores"
stop
fi
# An okdisk root that is not authorized is offline: refused before the job; working alone works.
T3="$S/go3"
mkgo "$T3" "okdisk://127.0.0.1:9/Photos"
DB="$T3/state/catalog/okphotos.db"
start -- --state "$T3/state" --cache "$T3/cache"
req POST /api/import/in-place '{"folder":""}'
eq "in-place: both roots must be online" "$ST/$(j .error)/$(j .root)" 503/root_offline/picked
req POST /api/import/in-place '{"folder":"","tier":"working"}'
eq "in-place: the working root alone" "$ST" 202
wait_job "$(j .job_id)"
eq "in-place: nothing there" "$JSTATE/$(jq -c '[.added, .known]' "$S/result")" 'done/[0,0]'
# A scan inside a tier root reports in_root (the UI offers add in place).
mkdir -p "$T3/working/Inside"
cp "$IMG/m.jpg" "$T3/working/Inside/m.jpg"
scan "$T3/working/Inside" "X"
eq "scan in a tier root: in_root" "$(jq -c .in_root "$S/scan")" '{"role":"working","folder":"Inside"}'
# With an originals cap the SSD copy is made while reading (local_state cached).
req PUT /api/settings '{"cache":{"originals_cap_bytes":1000000000}}'
eq "settings: originals cap" "$ST" 200
req POST /api/import/in-place '{"folder":"Inside","tier":"working"}'
wait_job "$(j .job_id)"
eq "in-place with a cap: added" "$JSTATE/$(jq -c '[.added, .known]' "$S/result")" 'done/[1,0]'
MH=$(sha "$IMG/m.jpg")
eq "in-place with a cap: cached" "$(q "SELECT local_state FROM assets WHERE stored_path = 'Inside/m.jpg'")" cached
eq "in-place with a cap: the SSD copy" "$(sha "$T3/cache/originals/${MH:0:2}/${MH:2:2}/$MH.jpg" 2>/dev/null)" "$MH"
eq "in-place with a cap: no temp left" "$(find "$T3/cache/tmp" -type f | wc -l)" 0
stop
sound "okdisk refusal"

# ---- 8. the sources chooser (mounts from a mountinfo file of the test, HOOKS_BIN) -----------------
if [ -n "${HOOKS_BIN:-}" ]; then
  T="$S/go1"
  cat >"$S/mountinfo" <<EOF
22 1 0:21 / / rw,relatime shared:1 - ext4 /dev/sda1 rw
40 22 8:17 / /run/media/me/CARD rw,nosuid shared:2 - exfat /dev/sdb1 rw
41 22 8:33 / /mnt/Back\\040Up ro,relatime shared:3 - ext4 /dev/sdc1 ro
42 22 8:34 / /media/x/$(basename "$T")-working rw - ext4 /dev/sdd1 rw
43 22 0:50 / /home/me rw - ext4 /dev/sde1 rw
EOF
  DAEMON=$HOOKS_BIN start OKPHOTOS_TEST_MOUNTINFO="$S/mountinfo" -- --state "$T/state" --cache "$T/cache"
  req GET /api/import/sources
  eq "sources: mounts below /run/media, /media, /mnt (unescaped), home, recent" \
    "$(jq -c '[.sources[] | [.kind, .path, .fs_type, .read_only]][0:4]' "$S/body")" \
    "[[\"drive\",\"/media/x/go1-working\",\"ext4\",false],[\"drive\",\"/mnt/Back Up\",\"ext4\",true],[\"drive\",\"/run/media/me/CARD\",\"exfat\",false],[\"home\",\"$HOME\",null,false]]"
  eq "sources: the recent imports (newest first, not in a root)" "$(jq -c '[.sources[] | select(.kind == "recent") | [.label, .path]]' "$S/body")" \
    "[[\"src5\",\"$SRC5\"],[\"src4\",\"$SRC4\"],[\"src3\",\"$SRC3\"],[\"src2\",\"$SRC2\"],[\"src\",\"$SRC\"]]"
  stop
fi

# ---- 9. the shared previews follow an import (previews root in config.json; pv_schedule) ----------
T="$S/go4"
DB="$T/state/catalog/okphotos.db"
mkgo "$T"
mkdir -m 700 "$T/pv"
marker "$T/pv" previews
python3 -I -c 'import sys; p,b,pv=sys.argv[1:4]; s=open(p).read().replace(f"    \"backup\": \"{b}\"", f"    \"backup\": \"{b}\",\n    \"previews\": \"{pv}\""); open(p,"w").write(s)' "$T/state/config.json" "$T/backup" "$T/pv"
SRC9="$S/src9"
mkdir -p "$SRC9/d"
cp "$IMG/a.jpg" "$SRC9/d/a.jpg"
start -- --state "$T/state" --cache "$T/cache"
scan "$SRC9" "Shared"
import
wait_job "$IJOB"
eq "previews: import done" "$JSTATE" done
# The publication runs as an internal job: Go has no such job kind, so the wire registry does
# not list it (GET /api/jobs shows contract kinds only); its objects are what is observable.
H9=$(sha "$IMG/a.jpg")
for _ in $(seq 300); do
  [ -s "$T/pv/thumbnails/${H9:0:2}/$H9.jpg" ] && [ -s "$T/pv/previews/${H9:0:2}/$H9.jpg" ] && break
  sleep 0.1
done
req GET /api/jobs
eq "previews: the publication is not a listed job (not a Go job kind)" \
  "$(jq '[.jobs[] | select(.kind == "previews_publish")] | length' "$S/body")" 0
for k in thumbnails previews; do
  f="$T/pv/$k/${H9:0:2}/$H9.jpg"
  ok "previews: $k object at the stable path" "[ -s '$f' ]"
  eq "previews: $k object carries the OKPREV marker" "$(grep -c OKPREV "$f" 2>/dev/null)" 1
done
stop
sound "previews"

# ---- 10. after a reopen with earlier jobs: the import event names the POST's job; live roots ----
# The wire ids continue after the jobs of STATE/jobs (j_N = earlier N + the runner's id), so an
# import event carrying the runner's id names another job (the UI follows the wrong one).
# GET /api/status reports all four roles of config.json with their live states (storageapi).
T="$S/go5"
DB="$T/state/catalog/okphotos.db"
mkgo "$T"
mkdir -m 700 "$T/pv"
marker "$T/pv" previews
python3 -I -c 'import sys; p,b,pv=sys.argv[1:4]; s=open(p).read().replace(f"    \"backup\": \"{b}\"", f"    \"backup\": \"{b}\",\n    \"previews\": \"{pv}\""); open(p,"w").write(s)' "$T/state/config.json" "$T/backup" "$T/pv"
SRC10="$S/src10"
mkdir -p "$SRC10/d" "$SRC10/e"
cp "$IMG/b.jpg" "$SRC10/d/b.jpg"
cp "$IMG/c.jpg" "$SRC10/e/c.jpg"
start -- --state "$T/state" --cache "$T/cache"
scan "$SRC10/d" "Earlier"
import
wait_job "$IJOB"
eq "reopen: earlier import done" "$JSTATE" done
stop
start -- --state "$T/state" --cache "$T/cache"
req GET /api/status
eq "reopen: status roots, all four live" "$(jq -c '[.library.roots[] | [.role, .path, .state]]' "$S/body")" \
  "[[\"working\",\"$T/working\",\"online\"],[\"picked\",\"$T/picked\",\"online\"],[\"backup\",\"$T/backup\",\"online\"],[\"previews\",\"$T/pv\",\"online\"]]"
mv "$T/backup/.okphotos/root.json" "$T/backup/.okphotos/held-root.json"
marker "$T/pv" backup
req GET /api/status
eq "reopen: status roots follow the markers" "$(jq -c '[.library.roots[] | .state]' "$S/body")" '["online","online","offline","foreign"]'
mv "$T/backup/.okphotos/held-root.json" "$T/backup/.okphotos/root.json"
marker "$T/pv" previews
curl -s -N --max-time 60 "${URL}api/events" >"$S/sse10" 2>/dev/null &
SSE=$!
for _ in $(seq 50); do grep -q '^event: hello' "$S/sse10" 2>/dev/null && break; sleep 0.1; done
scan "$SRC10/e" "Later"
import
wait_job "$IJOB"
eq "reopen: import done" "$JSTATE" done
eq "reopen: the job of the POST is this import" "$(jq -r '[.job.kind, .job.refs.import_id] | join(" ")' "$S/body")" "import $IMPORT"
for _ in $(seq 50); do grep -q '"phase":"done"' "$S/sse10" && break; sleep 0.1; done
kill "$SSE" 2>/dev/null
wait "$SSE" 2>/dev/null
sed -n 's/^data: //p' "$S/sse10" | jq -c --arg i "$IMPORT" 'select(.import_id? == $i) | [.job_id, .phase]' >"$S/ev10" 2>/dev/null
eq "reopen: import events name the POST's job id" "$(jq -r '.[0]' "$S/ev10" | sort -u)" "$IJOB"
eq "reopen: the done event was sent" "$(grep -c '"done"\]$' "$S/ev10")" 1
stop
sound "reopen"

echo "state_import.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1
exit 0
