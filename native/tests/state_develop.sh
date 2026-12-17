#!/bin/bash
# native/tests/state_develop.sh - Develop, edits, presets and export for a served Go library
# (okphotos-native --state ...; native/EXISTING.md "Develop").
#
#   BIN=/abs/build/okphotos-native sh native/tests/state_develop.sh   (from the repository root;
#                                                                      `make native-check` does this)
#
# No Go here: the Go tree is written as okphotosd writes it (as native/tests/state_import.sh),
# around a catalog made by `$BIN init`; the photos are imported by the native daemon itself
# (okphotosd's import contract, state_import.sh) from DNGs of native/tests/mkdng.c. The real
# okphotosd round trip is native/compat/state/develop.sh (opt-in). Checks:
#  - originals are read where okphotosd reads them: the working root (stored assets), the inbox
#    (STATE/inbox/<import_id>/<sha>.<ext>, not stored yet); an offline root is 503 root_offline;
#  - a saved edit: catalog row and history as catalog.PutEdit, the `assets` and `plan` events, the
#    sidecar plan (sidecar_put, applied to the .okp sidecar), shared previews republished
#    (pv_schedule), paste, presets and export presets in the catalog;
#  - export to a directory outside the library (Go's rule): created folders and files with the
#    start umask, suffix/skip never clobber, STATE/CACHE/temp/roots refused (also through a
#    symlink), a symlink to an ordinary directory is followed as okphotosd does;
#  - the library is otherwise untouched: nothing written into STATE but the catalog and jobs.
# Everything below a scratch directory in TMPDIR with HOME inside it; only 127.0.0.1. Needs curl,
# jq, sqlite3, sha256sum, cc and okphotoctl (OKPHOTOCTL, default build/okphotoctl, built when missing).
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_develop.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum stat; do
  command -v "$t" >/dev/null || { echo "state_develop.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "state_develop.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_develop.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-develop.XXXXXX") || exit 1
chmod 700 "$S"
S=$(cd "$S" && pwd -P)
SERVER= EVP= FAILS=0 PASSES=0
cleanup() {
  [ -n "$EVP" ] && kill "$EVP" 2>/dev/null
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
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
ok() { if eval "$2"; then pass; else fail "$1"; fi; }

# ---- a Go tree (as state_import.sh), with a shared previews root --------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_develop.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")
marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}
T="$S/go"
DB="$T/state/catalog/okphotos.db"
mkdir -p "$T" && chmod 700 "$T"
(umask 077 && mkdir -p "$T/state/catalog" "$T/state/inbox" "$T/state/jobs" "$T/state/snapshots" \
  "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded" "$T/cache/originals" "$T/cache/proxies" "$T/cache/tmp" \
  "$T/working" "$T/picked" "$T/backup" "$T/pv")
(umask 077 && : >"$T/state/lock")
cp "$S/tpl/state/catalog/okphotos.db" "$DB" && chmod 600 "$DB"
sqlite3 "$DB" "INSERT INTO settings(key, value) VALUES('root.working', '$T/working'),
  ('root.picked', '$T/picked'), ('root.backup', '$T/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
for r in working picked backup; do marker "$T/$r" "$r"; done
marker "$T/pv" previews
cat >"$T/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$T/working",
    "picked": "$T/picked",
    "backup": "$T/backup",
    "previews": "$T/pv"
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
chmod 600 "$T/state/config.json"
hold_stores() { mv "$T/working/.okphotos/root.json" "$T/working/.okphotos/held-root.json"; }
release_stores() { mv "$T/working/.okphotos/held-root.json" "$T/working/.okphotos/root.json"; }

IMG="$S/img"
mkdir -p "$IMG/src1/d" "$IMG/src2/d"
command -v cc >/dev/null || { echo "state_develop.sh: cc not found" >&2; exit 1; }
cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || { echo "state_develop.sh: cannot build mkdng" >&2; exit 1; }
jpg() { "$CTL" export "synthetic:$1" --out "$2" --quality 90 --metadata none --no-icc >/dev/null || { echo "jpg $2 failed" >&2; exit 1; }; }
dng() { # W H SEED OUT: a developable RAW (camera JPEGs are not developed) with its own preview
  "$S/mkdng" "$1" "$2" "$3" "$S/raw.dng" &&
    "$CTL" export "$S/raw.dng" --out "$S/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
    "$S/mkdng" "$1" "$2" "$3" "$4" "$S/prev.jpg" || { echo "dng $4 failed" >&2; exit 1; }
}
dng 320 240 11 "$IMG/src1/d/a.dng"
dng 300 200 12 "$IMG/src1/d/b.dng"
dng 240 240 13 "$IMG/src2/d/c.dng"
jpg 200x100 "$IMG/r1.jpg" # stand-ins for the rev-1 renditions (rendering is the library's)

URL=
start() { # ARGS...: serve with umask 022 (the user's: exports get it), set URL
  (umask 022 && exec "$BIN" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null) &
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
req() { # METHOD PATH [BODY]: sets ST, $S/body
  local args=(-s -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl -s "${args[@]}" "${URL}${2#/}") || ST=000
}
j() { jq -r "$@" "$S/body"; }
wait_job() { # ID: JSTATE, $S/result
  JSTATE=timeout
  for _ in $(seq 600); do
    req GET "/api/jobs/$1"
    case "$(j '.job.state // empty')" in done | failed | cancelled) JSTATE=$(j .job.state); break ;; esac
    sleep 0.1
  done
  jq -c '.job.result // null' "$S/body" >"$S/result"
}
q() { sqlite3 -batch "$DB" "$1"; }
until_q() { # DESC SQL WANT
  local got=
  for _ in $(seq 300); do
    got=$(q "$2" 2>/dev/null)
    [ "$got" = "$3" ] && break
    sleep 0.1
  done
  eq "$1" "$got" "$3"
}
sound() {
  eq "$1: integrity_check" "$(q 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(q 'PRAGMA foreign_key_check' | wc -l)" 0
}
import_src() { # SRC FOLDER: imports, waits for the job
  req POST /api/import/scan "{\"source\":\"$1\",\"dest_folder\":\"$2\"}"
  eq "scan $1" "$ST" 202
  local scan
  scan=$(j .scan_id)
  wait_job "$(j .job_id)"
  req POST /api/import "{\"scan_id\":\"$scan\"}"
  eq "import $1" "$ST" 202
  wait_job "$(j .job_id)"
  eq "import $1: done" "$JSTATE" done
}
open_ready() { # ID: SID, OPENST (the base state), $S/open
  OPENST=
  for _ in $(seq 300); do
    req POST /api/develop/open "{\"id\": $1}"
    cp "$S/body" "$S/open"
    SID=$(j '.session // empty')
    OPENST=$(j '.base.state // empty')
    [ "$ST" != 200 ] && break
    [ "$OPENST" = ready ] || [ "$OPENST" = failed ] && break
    sleep 0.1
  done
}
VIEW='"view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 80, "out_h": 60}'
render_ok() { # NAME SID
  req POST /api/develop/render "{\"session\": \"$2\", \"seq\": $((RSEQ += 1)), \"fmt\": \"jpeg\", $VIEW}"
  eq "$1: render" "$ST/$(od -An -N2 -tx1 "$S/body" | tr -d ' ')" 200/ffd8
}
RSEQ=0
crel() { echo "$1/${2:0:2}/${2:2:2}/$2-$3.jpg"; }
mode() { st_mode "$1" 2>/dev/null; }
state_snap() {
  python3 -I -c '
import os, stat, sys
root = sys.argv[1]
out = []
for dp, dns, fns in os.walk(root):
    if dp == root:
        dns[:] = [d for d in dns if d not in ("catalog", "jobs")]
        fns = [f for f in fns if f != "lock"]
    dns.sort(); fns.sort()
    rel = os.path.relpath(dp, root)
    items = ([""] if rel == "." else []) + sorted(dns + fns)
    for nm in items:
        full = dp if nm == "" else os.path.join(dp, nm)
        r = "." if nm == "" else ("./" + (nm if rel == "." else rel + "/" + nm))
        st = os.lstat(full)
        out.append(f"{r} {stat.S_IMODE(st.st_mode):o} {st.st_size} {int(st.st_mtime)}")
print("\n".join(sorted(out)))
' "$1"
}

# ---- 1. import (stored on the working root), develop from the root --------------------------
start --state "$T/state" --cache "$T/cache"
import_src "$IMG/src1" "Trip"
until_q "stored on the working root" "SELECT count(*) FROM assets WHERE tier = 'working'" 2
A=$(q "SELECT id FROM assets WHERE name = 'a.dng'")
B=$(q "SELECT id FROM assets WHERE name = 'b.dng'")
SHA_A=$(q "SELECT lower(hex(sha256)) FROM assets WHERE id = $A")
for _ in $(seq 300); do [ -s "$T/pv/thumbnails/${SHA_A:0:2}/$SHA_A.jpg" ] && break; sleep 0.1; done
ok "the import published A's shared thumbnail" "[ -s '$T/pv/thumbnails/${SHA_A:0:2}/$SHA_A.jpg' ]"
PV0=$(sha256sum "$T/pv/thumbnails/${SHA_A:0:2}/$SHA_A.jpg" | cut -c1-64)
STATE0=$(state_snap "$T/state")

req GET "/api/assets/$A/edit"
eq "get edit (none)" "$ST/$(j .edit_rev)/$(j .params)" 200/0/null
open_ready "$A"
eq "open A (working root)" "$ST/$OPENST/$(jq -c '.size.width > 0' "$S/open")" '200/ready/true'
render_ok "A" "$SID"
SA=$SID

# ---- 2. a saved edit: catalog, history, events, sidecar plan, shared previews ---------------
# The rev-1 renditions as the library would render them (the shared previews publish from CACHE).
for k in thumbs previews; do mkdir -p "$(dirname "$T/cache/$(crel $k "$SHA_A" 1)")"; cp "$IMG/r1.jpg" "$T/cache/$(crel $k "$SHA_A" 1)"; done
curl -s -N "${URL}api/events" >"$S/events" 2>/dev/null &
EVP=$!
sleep 0.5
req PUT "/api/assets/$A/edit" '{"params": {"v": 1, "exposure": 0.5}, "label": "Exposure"}'
eq "put edit" "$ST/$(j .edit_rev)/$(j .meta_rev)/$(j -c .params)" '200/1/1/{"v":1,"exposure":0.5}'
eq "catalog: the edit" "$(q "SELECT edit_rev || '|' || meta_rev || '|' || edit_json || '|' || (edit_updated_at <> '') FROM assets WHERE id = $A")" \
  '1|1|{"v":1,"exposure":0.5}|1'
eq "catalog: history" "$(q "SELECT rev || '|' || label || '|' || params FROM edit_history WHERE asset_id = $A")" '1|Exposure|{"v":1,"exposure":0.5}'
req PUT "/api/assets/$A/edit" '{"params": {"v": 1, "exposure": 0.5}}'
eq "unchanged edit: no new revision" "$ST/$(j .edit_rev)/$(q "SELECT count(*) FROM edit_history WHERE asset_id = $A")" 200/1/1
req PUT "/api/assets/$A/edit" '{"params": {"v": 1, "exposure": 1}, "base_rev": 0}'
eq "stale base_rev" "$ST/$(j .error)" 409/edit_conflict
for _ in $(seq 100); do
  PV1=$(sha256sum "$T/pv/thumbnails/${SHA_A:0:2}/$SHA_A.jpg" 2>/dev/null | cut -c1-64)
  [ "$PV1" != "$PV0" ] && grep -q '"plan"\|event: plan' "$S/events" && break
  sleep 0.1
done
ok "the saved edit republished A's shared thumbnail (pv_schedule)" "[ '$PV1' != '$PV0' ]"
eq "the shared thumbnail carries the OKPREV marker" "$(grep -c OKPREV "$T/pv/thumbnails/${SHA_A:0:2}/$SHA_A.jpg")" 1
kill "$EVP" 2>/dev/null; wait "$EVP" 2>/dev/null; EVP=
ok "assets event (reason edit)" "grep -q '\"reason\":\"edit\"' '$S/events'"
ok "plan event after the saved edit" "grep -q 'event: plan' '$S/events'"
req GET /api/storage/plan
eq "sidecar plan: A's sidecar is due" "$(jq -c '[.groups[] | select(.kind == "sidecar_put") | .count]' "$S/body")" '[1]'
PID=$(j .plan_id)
req POST /api/storage/apply "{\"plan_id\":\"$PID\",\"kinds\":[\"sidecar_put\"]}"
eq "apply sidecar_put" "$ST" 202
wait_job "$(j .job_id)"
eq "apply sidecar_put: done" "$JSTATE" done
SP_A=$(q "SELECT stored_path FROM assets WHERE id = $A")
until_q "sidecar written (meta_rev stored)" "SELECT meta_rev = sidecar_rev_stored FROM assets WHERE id = $A" 1
eq "sidecar: the edit" "$(jq -c '[.edit_rev, .edit]' "$T/working/$SP_A.okp" 2>/dev/null)" '[1,{"v":1,"exposure":0.5}]'

# paste A -> B, presets, export presets
req POST /api/edits/paste "{\"from\": $A, \"to\": [$B], \"groups\": [\"all\"]}"
eq "paste" "$ST/$(j -c '[.updated[].id]')" "200/[$B]"
eq "paste: B's edit" "$(q "SELECT edit_rev || '|' || json_extract(edit_json, '$.exposure') FROM assets WHERE id = $B")" '1|0.5'
req POST /api/presets '{"name": "Bright", "groups": ["all"], "params": {"v": 1, "exposure": 1}}'
eq "preset saved" "$ST" 200
eq "preset row" "$(q "SELECT name || '|' || groups || '|' || params FROM presets")" 'Bright|["all"]|{"v":1,"exposure":1}'
req POST /api/export/presets "{\"name\": \"Web\", \"dest\": \"$S/out/web\", \"long_edge\": 64}"
eq "export preset saved" "$ST" 200
eq "export preset in the catalog" "$(q "SELECT json_extract(value, '$.presets[0].dest') FROM settings WHERE key = 'export.presets'")" "$S/out/web"
req POST /api/export/presets "{\"name\": \"Bad\", \"dest\": \"$T/state/x\"}"
eq "export preset into STATE" "$ST/$(j .param)" 400/dest
ok "export preset: nothing created" "[ ! -e '$S/out/web' ] && [ ! -e '$T/state/x' ]"

# ---- 3. export to a directory outside the library ------------------------------------------
OUT="$S/out/trip/day1"
req POST /api/export "{\"ids\": [$A, $B], \"dest\": \"$OUT\", \"long_edge\": 64}"
eq "export" "$ST" 202
wait_job "$(j .job_id)"
eq "export: done" "$JSTATE/$(jq -c '[.exported, .files]' "$S/result")" 'done/[2,["a.jpg","b.jpg"]]'
for f in a.jpg b.jpg; do
  eq "export: $f is a JPEG" "$(od -An -N2 -tx1 "$OUT/$f" 2>/dev/null | tr -d ' ')" ffd8
  eq "export: $f mode (start umask 022)" "$(mode "$OUT/$f")" 644
done
eq "export: created folders get 0777 &^ umask" "$(mode "$S/out")/$(mode "$S/out/trip")/$(mode "$OUT")" 755/755/755
eq "export: no temporary file left" "$(find "$OUT" -name '.okp-export-*' | wc -l)" 0
H_A=$(sha256sum "$OUT/a.jpg" | cut -c1-64)
req POST /api/export "{\"ids\": [$A], \"dest\": \"$OUT\", \"long_edge\": 32}"
wait_job "$(j .job_id)"
eq "export again (suffix): a new name, the first file untouched" "$(jq -c .files "$S/result")/$(sha256sum "$OUT/a.jpg" | cut -c1-64)" "[\"a-2.jpg\"]/$H_A"
req POST /api/export "{\"ids\": [$A], \"dest\": \"$OUT\", \"on_conflict\": \"skip\"}"
wait_job "$(j .job_id)"
eq "export skip" "$(jq -c '[.exported, .skipped[0].reason]' "$S/result")/$(ls "$OUT" | wc -l)" '[0,"dest_exists"]/3'
# Excluded: STATE, CACHE, temp, every local root (Go's message), directly and through a symlink.
ln -s "$T/state" "$S/to-state"
ln -s "$T/working" "$S/to-working"
mkdir -p "$S/elsewhere"
ln -s "$S/elsewhere" "$S/to-elsewhere"
for d in "$T/state/x" "$T/cache" "$T/cache/tmp/x" "$T/working/out" "$T/picked" "$T/backup/x" "$T/pv/x"; do
  req POST /api/export "{\"ids\": [$A], \"dest\": \"$d\"}"
  eq "export into $d" "$ST/$(j .param)/$(j .message)" "400/dest/dest must not be inside a storage root, the state or the cache directory"
done
for d in "$S/to-state/x/y" "$S/to-working" "$S/to-working/sub"; do
  req POST /api/export "{\"ids\": [$A], \"dest\": \"$d\"}"
  eq "export through a symlink into the library ($d)" "$ST/$(j .param)" 400/dest
done
ok "nothing created in STATE or the working root" "[ ! -e '$T/state/x' ] && [ ! -e '$T/working/sub' ] && [ ! -e '$T/working/out' ]"
req POST /api/export "{\"ids\": [$A], \"dest\": \"$S/to-elsewhere/x\", \"long_edge\": 32}"
eq "export through a symlink to an ordinary folder (followed, as okphotosd)" "$ST" 202
wait_job "$(j .job_id)"
ok "export: written there" "[ -f '$S/elsewhere/x/a.jpg' ]"
: >"$S/afile"
req POST /api/export "{\"ids\": [$A], \"dest\": \"$S/afile/x\"}"
eq "export below a file" "$ST/$(j .error)" 400/fs_not_dir
req POST /api/export "{\"ids\": [$A], \"dest\": \"relative/x\"}"
eq "export relative dest" "$ST/$(j .param)" 400/dest

# ---- 4. the inbox (not stored yet) and an offline root -------------------------------------
req POST /api/develop/close "{\"session\": \"$SA\"}"
hold_stores
import_src "$IMG/src2" "Inbox"
C=$(q "SELECT id FROM assets WHERE name = 'c.dng'")
eq "C waits in the inbox" "$(q "SELECT tier || '|' || local_state FROM assets WHERE id = $C")" '|inbox'
open_ready "$C"
eq "open C (from STATE/inbox)" "$ST/$OPENST/$(jq -c '.size.width > 0' "$S/open")" '200/ready/true'
render_ok "C" "$SID"
req POST /api/develop/close "{\"session\": \"$SID\"}"
sleep 0.3
# B was never opened (A's base may still be cached, as in okphotosd): its original is on the
# working root only (originals cap 0), which is now offline.
req POST /api/develop/open "{\"id\": $B}"
OPENST=$(j '.base.state // empty')
for _ in $(seq 100); do
  [ "$ST" != 200 ] || [ "$OPENST" = failed ] && break
  sleep 0.1
  req POST /api/develop/open "{\"id\": $B}"
  OPENST=$(j '.base.state // empty')
done
if [ "$ST" = 503 ]; then
  eq "open B (working root offline)" "$ST/$(j .error)/$(j .root)" 503/root_offline/working
else
  eq "open B (working root offline): base failed" "$OPENST/$(j -c .base)" failed/root_offline
fi
req PUT "/api/assets/$A/edit" '{"params": {"v": 1, "exposure": 0.25}}'
eq "edits are catalog only: saved with the root offline" "$ST/$(j .edit_rev)" 200/2
release_stores
stop

# ---- 5. reopened: everything persisted; nothing else written into STATE -------------------
start --state "$T/state" --cache "$T/cache"
req GET "/api/assets/$A/edit"
eq "after restart: A's edit" "$(j -c '[.edit_rev, .params]')" '[2,{"v":1,"exposure":0.25}]'
req GET "/api/assets/$A/edit/history"
eq "after restart: A's history" "$(j -c '[.items[] | [.rev, .label]]')" '[[2,"Edit"],[1,"Exposure"]]'
req GET /api/presets
eq "after restart: presets" "$(j -c '[.presets[].name]')" '["Bright"]'
req GET /api/export/presets
eq "after restart: export presets" "$(j -c '[.presets[] | [.name, .dest]]')" "[[\"Web\",\"$S/out/web\"]]"
open_ready "$A"
eq "open A (root back)" "$ST/$OPENST/$(j .edit_rev)" 200/ready/2
stop
sound "develop"
STATE1=$(state_snap "$T/state")
eq "STATE: only the catalog, jobs and the inbox import changed" \
  "$(diff <(echo "$STATE0") <(echo "$STATE1") | grep '^[<>]' | grep -v ' \./inbox' | grep -cv ' \.$')" 0

echo "state_develop.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1
exit 0
