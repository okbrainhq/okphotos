#!/bin/bash
# native/compat/state/import.sh - OPT-IN interop harness: imports shared by okphotosd and the
# native daemon on one Go library (native/EXISTING.md "Import"). Not part of `make native-check`
# (which never runs Go); run it from the repository root:
#
#   BIN=$PWD/build/okphotos-native HOOKS_BIN=$PWD/build/native/okphotos-native-hooks \
#     [OKPHOTOSD=$PWD/build/okphotosd] bash native/compat/state/import.sh
#
# Without OKPHOTOSD, build/okphotosd is used, built first when missing with
# `make daemon GO=/home/azero/.local/go/bin/go` (GOPROXY=off GOTOOLCHAIN=local, GOCACHE and
# GOPATH under build/; override GO=...).
#
# Everything is synthetic and private: a fresh tree under build/compat-state/ (mode 700; KEEP=1
# keeps it), HOME and TMPDIR inside it, JPEGs made with Python/Pillow and DNGs of
# native/tests/mkdng.c, both daemons on 127.0.0.1 port 0 with an empty environment. Steps:
#   1. okphotosd makes the library (roots and markers); stop.
#   2. with the working root offline (native's storage engine would store them itself), native
#      imports A (complete) and B, killed at a crash point (HOOKS_BIN,
#      OKPHOTOS_IMPORT_KILL_AT=inserted:1): its files are in STATE/inbox, store operations live.
#   3. okphotosd: its storage engine runs native's store operations (files in the working root,
#      tier working, the inbox drained) and it resumes and finishes import B; stop.
#   4. okphotosd with the working root offline: import C copies to the inbox (its store operations
#      wait for the root); with a high inbox mark import D pauses; okphotosd is killed (SIGKILL).
#   5. native resumes Go's import D (paused at the same mark), the mark is lowered through
#      native's PUT /api/settings, D finishes (rows stored, store operations queued); stop.
#   6. native with the root back: its storage engine runs the store operations okphotosd queued
#      (C) and its own (D): every asset of A-D is stored on the working root with its bytes, the
#      inbox is empty; then okphotosd reopens the library and sees the same (no live operation);
#      integrity_check and foreign_key_check pass.
# Needs curl, jq, sqlite3, sha256sum, python3 with PIL, cc.
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
HOOKS_BIN=${HOOKS_BIN:?set HOOKS_BIN to the absolute path of okphotos-native-hooks}
case "$BIN" in /*) ;; *) BIN=$PWD/$BIN ;; esac
case "$HOOKS_BIN" in /*) ;; *) HOOKS_BIN=$PWD/$HOOKS_BIN ;; esac
[ -d internal/catalog/migrations ] || { echo "import.sh: run from the repository root" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 cc; do
  command -v "$t" >/dev/null || { echo "import.sh: $t not found" >&2; exit 1; }
done
python3 -I -c 'import PIL' 2>/dev/null || { echo "import.sh: python3 PIL (Pillow) not found" >&2; exit 1; }
GOD=${OKPHOTOSD:-$PWD/build/okphotosd}
if [ ! -x "$GOD" ]; then
  [ -z "${OKPHOTOSD:-}" ] || { echo "import.sh: $GOD is not executable" >&2; exit 1; }
  echo "import.sh: building build/okphotosd (offline)"
  mkdir -p build/gocache build/gopath
  GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=readonly GOCACHE=$PWD/build/gocache GOPATH=$PWD/build/gopath \
    make daemon GO="${GO:-/home/azero/.local/go/bin/go}" >/dev/null || exit 1
fi

mkdir -p build/compat-state && chmod 700 build/compat-state
W=$(mktemp -d "$PWD/build/compat-state/im.XXXXXX") || exit 1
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
mkdir -m 700 "$W/home" "$W/tmp" "$WK" "$PK" "$BK"
for s in A B C D; do mkdir -p "$W/src$s/d"; done
python3 -I - "$W" <<'EOF'
import sys
from PIL import Image
w = sys.argv[1]
for k, s in enumerate("ABCD"):
    for i in range(3):
        Image.new("RGB", (64 + i + 8 * k, 48), (40 * i + 20 * k, 120, 200 - 30 * i)).save(f"{w}/src{s}/d/img{i}.jpg", quality=90)
EOF
cc -std=c11 -O1 -Icore/tests -o "$W/mkdng" native/tests/mkdng.c || exit 1
"$W/mkdng" 128 96 41 "$W/srcA/d/raw0.dng" && "$W/mkdng" 128 96 42 "$W/srcB/d/img1b.dng" || exit 1
ENVV=(env -i PATH=/usr/bin:/bin HOME="$W/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)

URL=
start() { # start KIND [ENV=V...] -- ARGS...: KIND go|native; sets URL, SERVER
  local kind=$1 envs=()
  shift
  while [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  "${ENVV[@]}" "${envs[@]}" "$@" --port 0 >"$W/d.out" 2>>"$W/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$W/d.out" 2>/dev/null)
    else URL=$(head -n1 "$W/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $kind: no URL: $(tail -5 "$W/d.err")"
  exit 1
}
stop() {
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "$1: stop exit status" "$?" 0
  SERVER=
}
killed() {
  for _ in $(seq 300); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.1; done
  { wait "$SERVER"; st=$?; } 2>/dev/null
  SERVER=
  eq "$1: killed" "$st" 137
}
req() { # METHOD PATH [BODY]: sets ST_, $W/body
  local args=(-s -o "$W/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST_=$(curl "${args[@]}" "${URL}${2#/}") || ST_=000
}
waitjob() { # ID [STATE]
  local s=
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    s=$(jq -r .job.state "$W/body")
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  eq "job $1" "$s" "${2:-done}"
}
sql() { sqlite3 -bail "$DB" "$@"; }
until_sql() { # DESC SQL WANT: poll the catalog
  local got=
  for _ in $(seq 600); do
    got=$(sql "$2" 2>/dev/null)
    [ "$got" = "$3" ] && break
    sleep 0.1
  done
  eq "$1" "$got" "$3"
}
scan_import() { # SRC DEST: sets IMPORT, IJOB
  req POST /api/import/scan "{\"source\":\"$1\",\"dest_folder\":\"$2\"}"
  eq "scan $1" "$ST_" 202
  local scan
  scan=$(jq -r .scan_id "$W/body")
  waitjob "$(jq -r .job_id "$W/body")"
  req POST /api/import "{\"scan_id\":\"$scan\"}"
  eq "import $1" "$ST_" 202
  IMPORT=$(jq -r .import_id "$W/body")
  IJOB=$(jq -r .job_id "$W/body")
}
sound() {
  eq "$1: integrity_check" "$(sql 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(sql 'PRAGMA foreign_key_check' | wc -l)" 0
}
stored_ok() { # NAME IMPORT_ID: every asset of the import is stored on the working root with its bytes
  local bad=0 n=0
  while IFS='|' read -r id sp sum tier; do
    n=$((n + 1))
    [ "$tier" = working ] && [ "$(sha256sum "$WK/$sp" 2>/dev/null | cut -c1-64)" = "$sum" ] || { echo "  asset $id ($tier $sp) is not stored" >&2; bad=1; }
  done < <(sql "SELECT id, stored_path, lower(hex(coalesce(file_sha256, sha256))), tier FROM assets WHERE import_id = '$2' ORDER BY id")
  eq "$1: assets stored on the working root ($n)" "$bad" 0
}
NATIVE=(--state "$ST" --cache "$CA")
GO=("$GOD" --state "$ST" --cache "$CA")

# ---- 1. okphotosd makes the library ------------------------------------------------------------------
start go -- "${GO[@]}"
req PUT /api/storage/roots "{\"working\":\"$WK\",\"picked\":\"$PK\",\"backup\":\"$BK\",\"create_markers\":true}"
eq "go: roots" "$ST_" 200
for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
stop go

# ---- 2. native imports A, and B until a crash point (working root offline) --------------------------
mv "$WK" "$WK.off"
start native -- "$BIN" "${NATIVE[@]}"
scan_import "$W/srcA" "Trip/A"
waitjob "$IJOB"
eq "native A: id as Go allocates it" "$IMPORT" i_00001
eq "native A: rows" "$(sql "SELECT group_concat(state) FROM import_files WHERE import_id = 'i_00001'")" "stored,stored,stored,stored"
eq "native A: assets wait in the inbox" "$(sql "SELECT count(*) FROM assets WHERE tier = '' AND local_state = 'inbox'")" 4
eq "native A: store operations live (the root is offline)" "$(sql "SELECT count(*) FROM ops WHERE kind = 'store' AND state IN ('queued', 'blocked')")" 4
stop native
start native OKPHOTOS_IMPORT_KILL_AT=inserted:1 -- "$HOOKS_BIN" "${NATIVE[@]}"
scan_import "$W/srcB" "Trip/B"
killed "native B at inserted:1"
eq "native B: interrupted" "$(sql "SELECT state FROM imports WHERE import_id = 'i_00002'")|$(sql "SELECT group_concat(state) FROM import_files WHERE import_id = 'i_00002'")" \
  "running|stored,inserted,pending,pending"
sound "after native"
mv "$WK.off" "$WK"

# ---- 3. okphotosd stores native's files and finishes import B -----------------------------------------
start go -- "${GO[@]}"
until_sql "go: import B finished" "SELECT state FROM imports WHERE import_id = 'i_00002'" done
until_sql "go: every asset stored" "SELECT count(*) FROM assets WHERE tier = 'working'" 8
eq "go: B rows" "$(sql "SELECT group_concat(state) FROM import_files WHERE import_id = 'i_00002'")" "stored,stored,stored,stored"
until_sql "go: store operations done" "SELECT count(*) FROM ops WHERE kind = 'store' AND state <> 'done'" 0
stored_ok "go A (native's import)" i_00001
stored_ok "go B (resumed by Go)" i_00002
until_sql "go: the inbox drained" "SELECT count(*) FROM assets WHERE local_state = 'inbox'" 0
eq "go: no inbox file left" "$(find "$ST/inbox" -type f | wc -l)" 0
req GET "/api/assets?limit=50"
eq "go: lists them" "$(jq -c '[.items[] | .tier] | unique' "$W/body")/$(jq '.items | length' "$W/body")" '["working"]/8'
req GET "/img/thumb/$(sql "SELECT lower(hex(sha256)) FROM assets WHERE name = 'img0.jpg' AND import_id = 'i_00001'")/0"
eq "go: serves native's thumbnail" "$ST_" 200
stop go
sound "after go"

# ---- 4. okphotosd: root offline, import C waits in the inbox, import D pauses, SIGKILL -----------------
mv "$WK" "$WK.off"
start go -- "${GO[@]}"
scan_import "$W/srcC" "Trip/C"
waitjob "$IJOB" # the hand-off only queues the store operations: they wait for the root
until_sql "go C: copied to the inbox, store operations queued" \
  "SELECT count(*) FROM import_files WHERE import_id = 'i_00003' AND state = 'stored'" 3
req PUT /api/settings '{"cache":{"inbox_min_free_bytes":1000000000000000}}'
eq "go: a high inbox mark" "$ST_" 200
scan_import "$W/srcD" "Trip/D"
D_JOB=$IJOB
for _ in $(seq 100); do
  req GET "/api/jobs/$D_JOB"
  [ "$(jq -r .job.state "$W/body")" = running ] && break
  sleep 0.1
done
sleep 1
eq "go D: waiting at the mark" "$(sql "SELECT group_concat(state) FROM import_files WHERE import_id = 'i_00004'")" "pending,pending,pending"
kill -KILL "$SERVER"
killed "go D"
mv "$WK.off" "$WK.off2" # (stays offline for native too)

# ---- 5. native resumes Go's import D -----------------------------------------------------------------
start native -- "$BIN" "${NATIVE[@]}"
grep -q "resuming import i_00004 after a restart" "$W/d.err" && pass || fail "native: resumes D: $(tail -5 "$W/d.err")"
for _ in $(seq 100); do grep -q "import i_00004: inbox at its high-water mark" "$W/d.err" && break; sleep 0.1; done
grep -q "import i_00004: inbox at its high-water mark" "$W/d.err" && pass || fail "native: D paused: $(tail -5 "$W/d.err")"
req PUT /api/settings '{"cache":{"inbox_min_free_bytes":1073741824}}'
eq "native: the mark lowered" "$ST_" 200
until_sql "native: Go's import D finished" "SELECT state FROM imports WHERE import_id = 'i_00004'" done
eq "native D: rows" "$(sql "SELECT group_concat(state) FROM import_files WHERE import_id = 'i_00004'")" "stored,stored,stored"
eq "native D: store operations queued once" "$(sql "SELECT count(*), count(DISTINCT asset_id) FROM ops o JOIN assets a ON a.id = o.asset_id WHERE a.import_id = 'i_00004' AND o.kind = 'store'")" "3|3"
for f in $(sql "SELECT lower(hex(f.sha)) || '.jpg' FROM import_files f WHERE import_id = 'i_00004'"); do
  [ -f "$ST/inbox/i_00004/$f" ] && pass || fail "native D: inbox file $f"
done
stop native
sound "after native resumed Go"

# ---- 6. native stores everything (okphotosd's queued C, its own D); okphotosd sees it ------------------
mv "$WK.off2" "$WK"
eq "native: C waits for the root" "$(sql "SELECT state FROM imports WHERE import_id = 'i_00003'")/$(sql "SELECT count(*) FROM ops o JOIN assets a ON a.id = o.asset_id WHERE a.import_id = 'i_00003' AND o.kind = 'store' AND o.state <> 'done'")" done/3
start native -- "$BIN" "${NATIVE[@]}"
until_sql "native: every asset stored" "SELECT count(*) FROM assets WHERE tier = 'working'" 14
until_sql "native: store operations done" "SELECT count(*) FROM ops WHERE kind = 'store' AND state <> 'done'" 0
for i in i_00003 i_00004; do stored_ok "native stored $i" "$i"; done
until_sql "native: the inbox drained" "SELECT count(*) FROM assets WHERE local_state = 'inbox'" 0
eq "native: no inbox file left" "$(find "$ST/inbox" -type f | wc -l)" 0
stop native
sound "after native stored"
start go -- "${GO[@]}"
for i in i_00001 i_00002 i_00003 i_00004; do stored_ok "final $i" "$i"; done
eq "go: no live operation" "$(sql "SELECT count(*) FROM ops WHERE state NOT IN ('done', 'skipped', 'cancelled')")" 0
req GET /api/status
eq "go: status" "$ST_/$(jq -r .library.assets "$W/body")" 200/14
stop go
sound "final"
eq "no duplicate asset" "$(sql "SELECT count(*) = count(DISTINCT coalesce(file_sha256, sha256)) FROM assets")" 1

# ---- 7. differential: the same files imported by each daemon into its own new library ---------------
# (working roots offline, so the rows stay as the import wrote them). Every column the import
# decides, the import_files rows and the store operations must be the same.
SE="$W/srcE"
mkdir -p "$SE/d1" "$SE/d2"
python3 -I - "$SE" <<'EOF'
import sys
from PIL import Image
w = sys.argv[1]
im = Image.new("RGB", (120, 80), (10, 200, 30))
ex = Image.Exif()
ex[0x010F] = "OKCam"; ex[0x0110] = "Model One"; ex[0x0112] = 6
ex.get_ifd(0x8769)[0x9003] = "2026:11:02 09:08:07"
ex.get_ifd(0x8769)[0x9011] = "+09:00"
ex.get_ifd(0x8769)[0x8827] = 400
im.save(f"{w}/d1/exif.jpg", quality=88, exif=ex)
Image.new("RGB", (90, 60), (200, 10, 30)).save(f"{w}/d1/pair.jpg", quality=80)
Image.new("RGB", (91, 60), (20, 10, 230)).save(f"{w}/d2/plain.JPG", quality=80)
EOF
"$W/mkdng" 128 96 51 "$W/e.dng" &&
  "$(pwd)/build/okphotoctl" export "$W/e.dng" --out "$W/e.jpg" --max-width 100 --quality 85 --metadata none >/dev/null &&
  "$W/mkdng" 128 96 51 "$SE/d1/pair.dng" "$W/e.jpg" &&
  "$W/mkdng" 128 96 52 "$W/f.dng" && head -c 9000 "$W/f.dng" >"$SE/d2/cut.dng" || exit 1
printf 'not a photo' >"$SE/d2/notes.txt"
printf 'movie' >"$SE/d2/clip.MOV"
: >"$SE/d2/empty.jpg"
rows_of() { # DB: the decided columns
  sqlite3 -bail "$1" "SELECT a.name, lower(hex(a.sha256)), a.file_sha256 IS NULL, a.size, a.kind, f.path, a.name_fold, a.captured_at,
      ifnull(a.captured_offset, '-'), a.make, a.model, a.lens, a.iso, a.shutter, a.aperture, a.focal, a.width, a.height, a.orientation,
      ifnull(a.embedded_width, '-'), ifnull(a.embedded_height, '-'), ifnull(a.develop_reason, '-'), a.rating, a.flag, a.label,
      a.damaged, a.source_path, a.import_id, a.edit_rev, ifnull(a.edit_json, '-'), ifnull(a.edit_updated_at, '-'), a.meta_rev, a.tier,
      a.stored_path, ifnull(a.stored_verified_at, '-'), a.sidecar_rev_stored, a.local_state, a.want_tier, a.want_path,
      ifnull((SELECT s.name FROM assets s WHERE s.id = a.stack_id), '-'), a.stack_top, a.copy_of IS NULL, a.trashed_at IS NULL
    FROM assets a JOIN folders f ON f.id = a.folder_id ORDER BY a.name;
    SELECT idx, rel, size, format, folder, dest_name, status, ifnull(damaged, '-'), scan_sha IS NOT NULL, lower(hex(sha)), state,
      (SELECT name FROM assets WHERE id = asset_id), ifnull(dup_of, '-'), ifnull(error, '-') FROM import_files ORDER BY idx;
    SELECT o.kind, ifnull(o.batch_id, '-'), a.name, o.src_root, o.src, o.dst_root, o.dst, o.step,
      CASE WHEN o.state IN ('queued', 'blocked') THEN 'live' ELSE o.state END, o.bytes, ifnull(o.detail, '-') -- (Go's engine blocks them: root offline)
      FROM ops o JOIN assets a ON a.id = o.asset_id ORDER BY a.name;
    SELECT import_id, seq, source, dest_folder, state FROM imports;
    SELECT path, name FROM folders ORDER BY path;"
}
for who in go native; do
  X="$W/diff-$who"
  mkdir -m 700 -p "$X/home" "$X/working" "$X/picked" "$X/backup"
  ENVV=(env -i PATH=/usr/bin:/bin HOME="$X/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)
  start go -- "$GOD" --state "$X/state" --cache "$X/cache"
  req PUT /api/storage/roots "{\"working\":\"$X/working\",\"picked\":\"$X/picked\",\"backup\":\"$X/backup\",\"create_markers\":true}"
  eq "$who: new library" "$ST_" 200
  for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
  if [ "$who" = native ]; then stop go; mv "$X/working" "$X/working.off"; start native -- "$BIN" --state "$X/state" --cache "$X/cache";
  else mv "$X/working" "$X/working.off"; fi
  scan_import "$SE" "E"
  waitjob "$IJOB"
  stop "$who"
  DB="$X/state/catalog/okphotos.db"
  sound "differential $who"
done
GO_ROWS=$(rows_of "$W/diff-go/state/catalog/okphotos.db" | sed "s#$W/diff-go/#X/#g")
NA_ROWS=$(rows_of "$W/diff-native/state/catalog/okphotos.db" | sed "s#$W/diff-native/#X/#g")
eq "differential: assets, import_files, ops, imports, folders as okphotosd writes them" "$NA_ROWS" "$GO_ROWS"
[ "$NA_ROWS" = "$GO_ROWS" ] || diff <(echo "$GO_ROWS") <(echo "$NA_ROWS") >&2
eq "differential: inbox files" "$(cd "$W/diff-native/state/inbox" && find . -type f | sort)" "$(cd "$W/diff-go/state/inbox" && find . -type f | sort)"
eq "differential: thumbnails" "$(cd "$W/diff-native/cache/thumbs" && find . -type f | sort)" "$(cd "$W/diff-go/cache/thumbs" && find . -type f | sort)"

# ---- 8. differential: add in place of the same tier-root files by each daemon --------------------------
IPS="$W/ipsrc"
mkdir -p "$IPS/working/IP" "$IPS/picked/P"
python3 -I - "$IPS" <<'EOF'
import sys
from PIL import Image
w = sys.argv[1]
Image.new("RGB", (70, 50), (1, 2, 3)).save(f"{w}/working/IP/a.jpg", quality=85)
Image.new("RGB", (71, 50), (4, 5, 6)).save(f"{w}/working/IP/raw.jpg", quality=85)
Image.new("RGB", (72, 50), (7, 8, 9)).save(f"{w}/working/top.jpg", quality=85)
Image.new("RGB", (73, 50), (9, 8, 7)).save(f"{w}/picked/P/p.jpg", quality=85)
EOF
"$W/mkdng" 128 96 61 "$W/g.dng" &&
  "$(pwd)/build/okphotoctl" export "$W/g.dng" --out "$W/g.jpg" --max-width 100 --quality 85 --metadata none >/dev/null &&
  "$W/mkdng" 128 96 61 "$IPS/working/IP/raw.dng" "$W/g.jpg" || exit 1
: >"$IPS/working/IP/empty.jpg"
cat >"$IPS/working/IP/a.jpg.okp" <<EOF
{"format":"okphotos-sidecar","version":1,"sha256":"$(sha256sum "$IPS/working/IP/a.jpg" | cut -c1-64)","size":1,"name":"a.jpg",
 "meta_rev":5,"marks":{"rating":2,"flag":"reject","label":"blue"},"keywords":["temple","night"],"edit_rev":3,
 "edit":{"exposure":0.25},"captured_at":"2026-10-01T08:00:00","captured_offset":"+02:00",
 "imported_at":"2026-10-02T10:11:12Z","written_at":"2026-10-02T10:11:12Z"}
EOF
ip_rows() { # DB
  sqlite3 -bail "$1" "SELECT a.name, lower(hex(a.sha256)), a.size, a.kind, f.path, a.captured_at, ifnull(a.captured_offset, '-'), a.make,
      a.model, a.width, a.height, a.orientation, ifnull(a.embedded_width, '-'), ifnull(a.develop_reason, '-'), a.rating, a.flag, a.label,
      a.damaged, a.source_path, ifnull(a.import_id, '-'), a.edit_rev, ifnull(a.edit_json, '-'), a.edit_updated_at IS NULL, a.meta_rev,
      a.tier, a.stored_path, a.stored_verified_at IS NULL, a.sidecar_rev_stored, a.local_state, a.want_tier, a.want_path,
      ifnull((SELECT s.name FROM assets s WHERE s.id = a.stack_id), '-'), a.stack_top,
      CASE WHEN a.meta_rev > 1 THEN a.imported_at ELSE 'now' END
    FROM assets a JOIN folders f ON f.id = a.folder_id ORDER BY a.name;
    SELECT a.name, k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id JOIN assets a ON a.id = ak.asset_id ORDER BY 1, 2;
    SELECT a.name, h.rev, h.label, h.params FROM edit_history h JOIN assets a ON a.id = h.asset_id ORDER BY 1;
    SELECT path FROM folders ORDER BY path;"
}
for who in go native; do
  X="$W/ip-$who"
  mkdir -m 700 -p "$X/home"
  cp -a "$IPS/working" "$IPS/picked" "$X/"
  mkdir -m 700 "$X/backup"
  ENVV=(env -i PATH=/usr/bin:/bin HOME="$X/home" TMPDIR="$W/tmp" GOPROXY=off GOTOOLCHAIN=local LANG=C)
  start go -- "$GOD" --state "$X/state" --cache "$X/cache"
  req PUT /api/storage/roots "{\"working\":\"$X/working\",\"picked\":\"$X/picked\",\"backup\":\"$X/backup\",\"create_markers\":true}"
  eq "in place $who: new library" "$ST_" 200
  for j in $(jq -r '.probe_jobs[].job_id' "$W/body"); do waitjob "$j"; done
  req PUT /api/settings '{"apply":{"policy":"manual"},"cache":{"originals_cap_bytes":1000000000}}'
  eq "in place $who: manual apply, an originals cap" "$ST_" 200
  if [ "$who" = native ]; then stop go; start native -- "$BIN" --state "$X/state" --cache "$X/cache"; fi
  req POST /api/import/in-place '{"folder":"","tier":null}'
  eq "in place $who: started" "$ST_" 202
  waitjob "$(jq -r .job_id "$W/body")"
  jq -c '.job.result | [.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$W/body" >"$W/ip-$who.res"
  stop "$who"
  DB="$X/state/catalog/okphotos.db"
  sound "in place $who"
done
eq "in place: counts as okphotosd's" "$(cat "$W/ip-native.res")" "$(cat "$W/ip-go.res")"
GO_IP=$(ip_rows "$W/ip-go/state/catalog/okphotos.db")
NA_IP=$(ip_rows "$W/ip-native/state/catalog/okphotos.db")
eq "in place: assets, keywords, edit history, folders as okphotosd writes them" "$NA_IP" "$GO_IP"
[ "$NA_IP" = "$GO_IP" ] || diff <(echo "$GO_IP") <(echo "$NA_IP") >&2
eq "in place: SSD copies" "$(cd "$W/ip-native/cache/originals" && find . -type f | sort)" "$(cd "$W/ip-go/cache/originals" && find . -type f | sort)"

echo "compat import.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
