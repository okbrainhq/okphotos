#!/bin/bash
# native/tests/state_backup_previews.sh - catalog backups to an okdisk:// backup root and shared
# previews on a local and an okdisk:// previews root, for a served Go library
# (okphotos-native --state ... --okdisk URI; native/EXISTING.md "Backup" and "Shared previews").
#
#   BIN=/abs/build/okphotos-native HOOKS_BIN=/abs/build/native/okphotos-native-hooks \
#     sh native/tests/state_backup_previews.sh          (from the repository root; `make native-check`)
#
# No Go here: the Go tree is written as okphotosd writes it (as native/tests/go_config.sh), around
# a catalog made by `$BIN init`. The OKDisk v1 fixture of native/tests/okdisk_client.sh (in-memory
# shares, stdlib python3) listens on numeric 127.0.0.1 only; this script reads and writes its
# shares directly with curl to set markers up and to check what the daemon wrote. Checks:
#  - backup to an authorized okdisk root: snapshot put + verified, latest.json (Remove + Put) bytes
#    and hashes, backups rows, GET /api/backup and /api/backup/snapshots (and validate=1) over OKDisk,
#    retention (same-day replacement, a damaged unverified snapshot removed, an older one kept);
#  - restore from the okdisk backup root: the snapshot is fetched over OKDisk, checked against the
#    manifest (a damaged remote copy fails closed, nothing changes) and installed live by the same
#    process; an unauthorized endpoint is refused and never contacted;
#  - an unauthorized okdisk backup root: job fails root_offline, the fixture saw no request for it;
#    authorized without marker or with a foreign marker: root_offline, nothing written;
#  - previews build to a local and an okdisk previews root: APP15 OKPREV markers checked by an
#    independent python reader (sha, kind, edit_rev, version, payload hash, stripped bytes = the
#    cache rendition), a rerun skips current objects, a changed edit_rev republishes, a corrupt
#    shared object is republished, missing cache renditions are reported (never rendered);
#    unset/unauthorized previews roots answer 503 root_offline and are never contacted;
#  - warm: shared thumbnails verified into the local CACHE; request validation;
#  - cancellation of a previews_build job (hooks binary), and 409 job_running.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
HOOKS_BIN=${HOOKS_BIN:-}
[ -x "$BIN" ] || { echo "state_backup_previews.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 gzip; do
  command -v "$t" >/dev/null || { echo "state_backup_previews.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_backup_previews.sh: run from the repository root" >&2; exit 1; }
REPO=$(pwd -P)

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-bkpv-test.XXXXXX") || exit 1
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
grep -q 'serve_forever' "$S/fixture.py" || { echo "state_backup_previews.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
grep -q '"replace"' "$S/fixture.py" && grep -q 'def batch' "$S/fixture.py" ||
  { echo "state_backup_previews.sh: the fixture lacks replace/batch" >&2; exit 1; }
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_backup_previews.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FX="http://127.0.0.1:$OKP/_okdisk/v1"

# Requests to the fixture as an OKDisk client would send them (sorted query, X-OKDisk-API).
qe() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
od_init() { # SHARE ROLE
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}' "$LIB" "$2" >"$S/m.json"
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' --data-binary @"$S/m.json" \
    "$FX/init?path=$(qe .okphotos/root.json)&root=$(qe "$1")"
}
od_get() { # SHARE ROLE REL OUT -> http code
  curl -sS --noproxy '*' -o "$4" -w '%{http_code}' -H 'X-OKDisk-API: 1' \
    "$FX/file?library=$LIB&path=$(qe "$3")&role=$2&root=$(qe "$1")"
}
od_put() { # OP SHARE ROLE REL FILE -> http code (OP put|replace)
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' --data-binary @"$5" \
    "$FX/$1?library=$LIB&path=$(qe "$4")&role=$3&root=$(qe "$2")"
}
od_mkdir() { # SHARE ROLE REL
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' \
    "$FX/mkdir?library=$LIB&path=$(qe "$3")&role=$2&root=$(qe "$1")"
}
od_list() { # SHARE ROLE REL -> paths, one per line
  curl -sS --noproxy '*' -H 'X-OKDisk-API: 1' "$FX/walk?library=$LIB&path=$(qe "$3")&role=$2&root=$(qe "$1")" |
    jq -r 'select(.path) | .path' | sort
}
seen() { grep -c "\"share\": \"$1\"" "$S/fix.log"; }        # requests to a share so far
seen_op() { grep "\"share\": \"$1\"" "$S/fix.log" | grep -c "\"op\": \"$2\""; }
ops() { grep "\"share\": \"$1\"" "$S/fix.log" | grep "\"op\": \"$2\""; }

# ---- an independent reader of the APP15 OKPREV v1 marker (internal/sharedpreview/format.go) ----
cat >"$S/okprev.py" <<'PYEOF'
import hashlib, struct, sys
def inspect(d):
    assert d[:2] == b"\xff\xd8" and d[-2:] == b"\xff\xd9", "SOI/EOI"
    pos, meta, insert, first = 2, None, 2, True
    while True:
        seg = pos
        assert d[pos] == 0xFF, "marker"
        while d[pos] == 0xFF: pos += 1
        mk = d[pos]; pos += 1
        n = struct.unpack(">H", d[pos:pos + 2])[0]
        end = pos + n
        if mk == 0xDA: break
        if first and mk == 0xE0: insert = end
        first = False
        body = d[pos + 2:end]
        if mk == 0xEF and body[:6] == b"OKPREV":
            assert meta is None, "duplicate marker"
            meta = (seg, end, body)
        pos = end
    assert meta, "no OKPREV marker"
    seg, end, body = meta
    assert seg == insert, "marker not right after SOI/APP0"
    assert len(body) == 66, "payload size %d" % len(body)
    ver, kind, flags, rev = struct.unpack(">HBBq", body[6:18])
    clean = d[:seg] + d[end:]
    assert hashlib.sha256(clean).digest()[:16] == body[50:66], "payload hash"
    return ver, kind, flags, rev, body[18:50].hex(), clean
d = open(sys.argv[1], "rb").read()
ver, kind, flags, rev, sha, clean = inspect(d)
if len(sys.argv) > 2:
    open(sys.argv[2], "wb").write(clean)
print(ver, {1: "thumb", 2: "preview"}.get(kind, kind), flags, rev, sha)
PYEOF
okprev() { python3 -I "$S/okprev.py" "$@" 2>&1; }

# ---- a Go tree (as go_config.sh) -----------------------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_backup_previews.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

marker() { # DIR ROLE [LIBRARY_ID]
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "${3:-$LIB}" "$2" >"$1/.okphotos/root.json"
}

gofile() { # WORKING PICKED BACKUP [PREVIEWS]
  local w=$1 p=$2 b=$3 v=${4-}
  q() { if [ -z "$1" ]; then printf 'null'; else printf '"%s"' "$1"; fi; }
  {
    printf '{\n  "version": 1,\n  "roots": {\n'
    printf '    "working": %s,\n    "picked": %s,\n    "backup": %s' "$(q "$w")" "$(q "$p")" "$(q "$b")"
    [ -n "$v" ] && printf ',\n    "previews": %s' "$(q "$v")"
    printf '\n  },\n  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n'
    printf '      "idle_minutes": 15\n    },\n    "auto_demote": false,\n    "verify": "hash",\n'
    printf '    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n    "cache": {\n      "originals_cap_bytes": 0,\n'
    printf '      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n      "proxies_cap_bytes": 1000000000,\n'
    printf '      "inbox_min_free_bytes": 20000000000\n    },\n    "backup": {\n      "schedule": {\n        "mode": "off",\n'
    printf '        "at": "03:00",\n        "interval_minutes": null,\n        "after_apply": false\n      },\n'
    printf '      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n      }\n    },\n'
    printf '    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
  }
}

T="$S/go"
mkdir -p "$T" && chmod 700 "$T"
(umask 077 && mkdir -p "$T/state/catalog" "$T/state/inbox" "$T/state/jobs" "$T/state/snapshots" \
  "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded" "$T/cache/originals" "$T/cache/proxies" "$T/cache/tmp" \
  "$T/working" "$T/picked" "$T/backup" "$T/pv")
(umask 077 && : >"$T/state/lock")
cp "$S/tpl/state/catalog/okphotos.db" "$T/state/catalog/okphotos.db"
chmod 600 "$T/state/catalog/okphotos.db"
DB="$T/state/catalog/okphotos.db"
marker "$T/working" working
marker "$T/picked" picked
marker "$T/backup" backup
marker "$T/pv" previews
setcfg() { gofile "$T/working" "$T/picked" "$1" "${2-}" >"$T/state/config.json"; chmod 600 "$T/state/config.json"; }

# Assets: 1..6 supported (jpeg/raw/tiff), 7 trashed, 8 video, 9 damaged; renditions in CACHE.
JPG_T="$REPO/core/tests/corpus/fuzz_jpegdec/420-r0.jpg"
JPG_P="$REPO/core/tests/corpus/fuzz_jpegdec/444-r3.jpg"
JPG_Q="$REPO/core/tests/corpus/fuzz_jpegdec/422-r0.jpg"
for f in "$JPG_T" "$JPG_P" "$JPG_Q"; do [ -f "$f" ] || { echo "state_backup_previews.sh: missing $f" >&2; exit 1; }; done
shaof() { printf 'okp-asset-%s' "$1" | sha256sum | cut -c1-64; }
{
  echo "INSERT INTO folders(id, name, name_fold, path, path_fold, created_at) VALUES(1, '2026', '2026', '2026', '2026', '2026-12-16T10:00:00Z');"
  for i in 1 2 3 4 5 6 7 8 9; do
    kind=jpeg reason="'jpeg'" trashed=NULL damaged=0
    case $i in 2 | 3) kind=raw reason=NULL ;; 4) kind=other reason="'tiff'" ;; 6) kind=raw reason="'unsupported_raw'" ;;
      7) trashed="'2026-12-16T11:00:00Z'" ;;
      8) kind=video reason="'video'" ;; 9) damaged=1 reason="'damaged'" ;; esac
    echo "INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, imported_at, want_path, develop_reason, damaged, trashed_at)
      VALUES($i, X'$(shaof $i)', 1000, '$kind', 1, 'a$i.jpg', 'a$i.jpg', '2026-12-16T10:00:00Z', '2026/a$i.jpg', $reason, $damaged, $trashed);"
  done
  echo "PRAGMA wal_checkpoint(TRUNCATE);"
} | sqlite3 "$DB" >/dev/null || { echo "state_backup_previews.sh: assets" >&2; exit 1; }
crel() { s_=$(shaof "$2"); echo "$1/$(echo "$s_" | cut -c1-2)/$(echo "$s_" | cut -c3-4)/$s_-${3:-0}.jpg"; }
srel() { s_=$(shaof "$2"); echo "$1/$(echo "$s_" | cut -c1-2)/$s_.jpg"; }
putcache() { # KIND ID REV FILE
  local r; r=$(crel "$1" "$2" "$3")
  mkdir -p "$(dirname "$T/cache/$r")" && cp "$4" "$T/cache/$r"
}
for i in 1 2 3 4 5 7 8 9; do putcache thumbs $i 0 "$JPG_T"; putcache previews $i 0 "$JPG_P"; done
# asset 6: no preview in the cache, and a RAW the core does not develop (develop_reason set) cannot
# have one generated (sharedpreview.CanGenerate): reported as unrendered, never faked. Rendering
# missing renditions from originals is covered by native/tests/state_media.sh.
putcache thumbs 6 0 "$JPG_T"

URL=
start() { # ARGS... (runs $USE_BIN when set, else $BIN)
  "${USE_BIN:-$BIN}" "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 100); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  fail "start $*: no URL: $(cat "$S/d.err")"
  return 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER" 2>/dev/null
  SERVER=
}
CODE=
req() { # METHOD PATH [BODY]
  local m=$1 p=$2
  shift 2
  if [ $# -gt 0 ]; then
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$m" -H 'Content-Type: application/json' \
      -H 'X-OKPhotos: 1' -H "Origin: ${URL%/}" --data-binary "$1" "${URL%/}$p")
  elif [ "$m" = GET ]; then
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' "${URL%/}$p")
  else
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$m" -H 'X-OKPhotos: 1' -H "Origin: ${URL%/}" "${URL%/}$p")
  fi
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
JOB=
wait_job() { # JOB_ID -> state; $S/job = the job object
  local st=
  for _ in $(seq 300); do
    curl -sS --noproxy '*' "${URL%/}/api/jobs/$1" | jq '.job // .' >"$S/job" 2>/dev/null
    st=$(jq -r '.state // empty' "$S/job")
    case "$st" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
jj() { jq -r "$1" "$S/job" 2>/dev/null; }
row() { sqlite3 "$DB" "$1"; }

# =============================== A. backup to an okdisk:// root ===============================
setcfg "$OKD/Bk"
# A1. Not authorized (no --okdisk): offline, never contacted.
start --state "$T/state" --cache "$T/cache" || exit 1
req POST /api/backup/run '{}'
eq "unauthorized run accepted" "$CODE" 202
eq "unauthorized backup fails" "$(wait_job "$(jqb .job_id)")" failed
eq "unauthorized backup error" "$(jj .error.error)" root_offline
case "$(jj .error.message)" in *authorized*) pass ;; *) fail "unauthorized message: $(jj .error.message)" ;; esac
req GET /api/backup
eq "status root unauthorized" "$(jqb '.root.path + " " + .root.state + " " + .error.error')" "$OKD/Bk offline root_offline"
req GET /api/backup/snapshots
eq "snapshots unauthorized" "$CODE/$(jqb .error)" 503/root_offline
eq "unauthorized backup root never contacted" "$(seen Bk)" 0
eq "nothing staged" "$(ls -A "$T/cache/tmp" | wc -l)" 0
stop

# A2. Authorized, no marker / a foreign marker: offline, nothing written.
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" || exit 1
req POST /api/backup/run '{}'
eq "no marker: backup fails" "$(wait_job "$(jqb .job_id)")/$(jj .error.error)" failed/root_offline
eq "no marker: no write" "$(grep '"share": "Bk"' "$S/fix.log" | grep -cE '"op": "(put|replace|mkdir|remove|init)"')" 0
stop
setcfg "$OKD/Foreign"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Foreign" || exit 1
req POST /api/backup/run '{}'
eq "foreign: backup fails" "$(wait_job "$(jqb .job_id)")/$(jj .error.error)" failed/root_offline
eq "foreign: no write" "$(grep '"share": "Foreign"' "$S/fix.log" | grep -cE '"op": "(put|replace|mkdir|remove|init)"')" 0
stop

# A3. Authorized and initialised: a backup over OKDisk.
setcfg "$OKD/Bk"
eq "fixture marker" "$(od_init Bk backup)" 204
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" || exit 1
req POST /api/backup/run '{}'
eq "okdisk backup" "$(wait_job "$(jqb .job_id)")" done
SN1=$(jj .result.snapshot.name)
case "$SN1" in okphotos-[0-9]*T[0-9]*Z.db.gz) pass ;; *) fail "snapshot name [$SN1]: $(cat "$S/job")" ;; esac
eq "result state" "$(jj '.result.snapshot.state + " " + (.result.snapshot.latest|tostring) + " " + (.result.pruned|length|tostring)')" "ok true 0"
eq "root listing" "$(od_list Bk backup catalog | tr '\n' ' ')" "catalog/latest.json catalog/$SN1 "
eq "get snapshot" "$(od_get Bk backup "catalog/$SN1" "$S/snap.gz")" 200
eq "get manifest" "$(od_get Bk backup catalog/latest.json "$S/latest.json")" 200
eq "manifest members" "$(jq -r '[.format, (.version|tostring), .library_id, .snapshot, (.size|tostring)] | join(" ")' "$S/latest.json")" \
  "okphotos-backup 1 $LIB $SN1 $(wc -c <"$S/snap.gz")"
eq "manifest sha256" "$(jq -r .sha256 "$S/latest.json")" "$(sha256sum "$S/snap.gz" | cut -c1-64)"
eq "manifest key order" "$(jq -c keys_unsorted "$S/latest.json")" '["format","version","library_id","snapshot","sha256","size","schema_version","asset_count","created_at"]'
# MarshalIndent bytes: two-space indent, one member per line, final newline.
jq -r '"{\n  \"format\": \"\(.format)\",\n  \"version\": \(.version),\n  \"library_id\": \"\(.library_id)\",\n  \"snapshot\": \"\(.snapshot)\",\n  \"sha256\": \"\(.sha256)\",\n  \"size\": \(.size),\n  \"schema_version\": \(.schema_version),\n  \"asset_count\": \(.asset_count),\n  \"created_at\": \"\(.created_at)\"\n}"' "$S/latest.json" >"$S/latest.want"
cmp -s "$S/latest.json" "$S/latest.want" && pass || fail "latest.json is not MarshalIndent bytes: $(diff "$S/latest.want" "$S/latest.json")"
eq "manifest schema/assets" "$(jq -r '"\(.schema_version) \(.asset_count)"' "$S/latest.json")" "$(row 'SELECT max(version) FROM schema_migrations') 9"
gzip -dc "$S/snap.gz" >"$S/snap.db" && pass || fail "snapshot is not gzip"
eq "snapshot integrity" "$(sqlite3 "$S/snap.db" 'PRAGMA integrity_check')" ok
eq "snapshot library_id" "$(sqlite3 "$S/snap.db" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
eq "backups row" "$(row "SELECT state || ' [' || path || '] ' || sha256 || ' ' || size FROM backups WHERE name = '$SN1'")" \
  "ok [] $(sha256sum "$S/snap.gz" | cut -c1-64) $(wc -c <"$S/snap.gz")"
eq "no local rows" "$(row "SELECT count(*) FROM backups WHERE state = 'local'")" 0
eq "put + verify by hash" "$(seen_op Bk put)/$(seen_op Bk hash)" "2/3"
eq "latest.json written as remove + put" "$(grep '"share": "Bk"' "$S/fix.log" | grep '"op": "remove"' | grep -c 'latest.json')" 1
eq "STATE/snapshots untouched" "$(ls -A "$T/state/snapshots" | wc -l)" 0
eq "staging cleaned" "$(find "$T/cache/tmp" -type f | wc -l)" 0
req GET /api/backup
eq "status" "$(jqb '.state + " " + .root.path + " " + .root.state + " " + .last.name + " " + (.last.latest|tostring)')" "idle $OKD/Bk online $SN1 true"
req GET /api/backup/snapshots
eq "snapshots over okdisk" "$CODE/$(jqb '.root + " " + .library_id')" "200/$OKD/Bk $LIB"
eq "snapshot listed" "$(jqb '.snapshots[] | .name + " " + .state + " " + (.latest|tostring) + " " + .sha256')" \
  "$SN1 ok true $(sha256sum "$S/snap.gz" | cut -c1-64)"
req GET "/api/backup/snapshots?validate=1"
eq "validate over okdisk" "$CODE/$(jqb '.snapshots[0] | (.valid|tostring) + " " + (.latest|tostring) + " " + (.assets|tostring)')" "200/true true 9"
req GET "/api/backup/snapshots?root=$(qe "$OKD/Bk")"
eq "root= the configured uri" "$CODE" 200
req GET "/api/backup/snapshots?root=$(qe "$OKD/Other")"
eq "root= another uri" "$CODE/$(jqb .param)" 400/root

# A3b. Restore from the okdisk backup root: fetched over OKDisk, installed live by this process.
restore_od() { # [JSON MEMBERS]: POST a restore (a 409 job_running of a reconcile verify is tried again)
  for _ in $(seq 200); do
    req POST /api/backup/restore "{\"replace\":true${1:-}}"
    [ "$CODE/$(jqb .error)" = 409/job_running ] || break
    sleep 0.1
  done
}
od_rm() { # SHARE ROLE REL -> http code
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' "$FX/remove?library=$LIB&path=$(qe "$3")&role=$2&root=$(qe "$1")"
}
req POST /api/assets/marks '{"ids":[1],"rating":5}'
eq "an edit after the snapshot" "$CODE/$(row 'SELECT rating FROM assets WHERE id = 1')" 200/5
PID0=$SERVER GETS0=$(seen_op Bk file)
restore_od ",\"snapshot\":\"$SN1\""
eq "okdisk restore accepted" "$CODE" 202
RJ=$(jqb .job_id)
eq "okdisk restore job" "$(wait_job "$RJ")/$(jj '.error // "none"')" done/none
eq "okdisk restore result" "$(jj '.result | [.snapshot.name, .snapshot.sha256, .library_id, (.assets|tostring)] | join(" ")')" \
  "$SN1 $(sha256sum "$S/snap.gz" | cut -c1-64) $LIB 9"
kill -0 "$PID0" 2>/dev/null && pass || fail "okdisk restore: the daemon did not stay"
[ "$(seen_op Bk file)" -gt "$GETS0" ] && pass || fail "okdisk restore: the snapshot was not read from the root"
eq "okdisk restore: the snapshot's catalog, served by the same process" "$(row 'SELECT rating FROM assets WHERE id = 1')" 0
req GET /api/status
eq "okdisk restore: status" "$CODE/$(jqb .library.library_id)/$(row 'SELECT count(*) FROM assets')" "200/$LIB/9"
req GET /api/backup
eq "okdisk restore: last_restore" "$(jqb '[.last_restore.state, .last_restore.snapshot, (.restore_pending|tostring)] | join(" ")')" \
  "installed $SN1 null"
eq "okdisk restore: journal and staging gone" "$(ls -A "$T/state/snapshots" | grep -c 'restore')" 0
eq "okdisk restore: previous catalog kept" "$(ls "$T/state/catalog" | grep -c '^okphotos.db.replaced-')" 1
eq "okdisk restore: backups row" "$(row "SELECT state || ' ' || sha256 FROM backups WHERE name = '$SN1'")" "ok $(sha256sum "$S/snap.gz" | cut -c1-64)"
eq "okdisk restore: nothing written to the root" "$(od_list Bk backup catalog | tr '\n' ' ')" "catalog/latest.json catalog/$SN1 "
req POST /api/assets/marks '{"ids":[2],"rating":3}'
eq "okdisk restore: an edit by the same process afterwards" "$CODE/$(row 'SELECT rating FROM assets WHERE id = 2')" 200/3
# A remote snapshot that is not the one the manifest records is refused; nothing changes.
python3 -I -c 'import sys; b = bytearray(open(sys.argv[1], "rb").read()); b[len(b) // 2] ^= 0x55; open(sys.argv[2], "wb").write(bytes(b))' "$S/snap.gz" "$S/snap.bad"
eq "damage the remote snapshot" "$(od_rm Bk backup "catalog/$SN1")/$(od_put put Bk backup "catalog/$SN1" "$S/snap.bad")" 204/204
restore_od ",\"snapshot\":\"$SN1\""
eq "damaged remote snapshot: accepted" "$CODE" 202
eq "damaged remote snapshot: the job fails closed" "$(wait_job "$(jqb .job_id)")/$(jj .error.error)/$(jj '.result|tostring')" failed/snapshot_invalid/null
case "$(jj .error.message)" in *"hash mismatch"*) pass ;; *) fail "damaged remote snapshot: $(jj .error.message)" ;; esac
kill -0 "$PID0" 2>/dev/null && pass || fail "damaged remote snapshot: the daemon did not stay"
eq "damaged remote snapshot: catalog unchanged" "$(row 'SELECT rating FROM assets WHERE id = 2')/$(ls "$T/state/catalog" | grep -c '^okphotos.db.replaced-')" 3/1
eq "damaged remote snapshot: nothing staged" "$(ls -A "$T/state/snapshots" | grep -c 'restore')" 0
req POST /api/assets/marks '{"ids":[2],"rating":4}'
eq "damaged remote snapshot: writes served" "$CODE" 200
restore_od
eq "damaged remote snapshot: newest valid is asked for too" "$CODE" 202
eq "damaged remote snapshot: no other candidate" "$(wait_job "$(jqb .job_id)")/$(jj .error.error)" failed/snapshot_invalid
eq "damaged remote snapshot: still the same catalog" "$(row 'SELECT rating FROM assets WHERE id = 2')" 4
eq "put the remote snapshot back" "$(od_rm Bk backup "catalog/$SN1")/$(od_put put Bk backup "catalog/$SN1" "$S/snap.gz")" 204/204
restore_od
eq "restore of the newest valid snapshot over okdisk" "$CODE" 202
eq "... done" "$(wait_job "$(jqb .job_id)")/$(jj .result.snapshot.name)/$(jj '.result.snapshot.latest|tostring')" "done/$SN1/true"
eq "... the snapshot's catalog again" "$(row 'SELECT rating FROM assets WHERE id = 2')" 0
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations during the restores: $(grep violation "$S/fix.log" | head -3)" || pass
# (the reconcile a restore asks for is storage's own test, native/tests/backup.sh: put aside here
# so that the cases below run on a library without it)
for _ in $(seq 100); do
  req GET "/api/jobs?state=queued,running"
  [ "$(jqb '.jobs | length')" = 0 ] && break
  sleep 0.1
done
stop
row "DELETE FROM settings WHERE key = 'restore.reconcile_needed'"
# An okdisk backup root whose endpoint is not authorized: refused, never contacted.
SEEN0=$(seen Bk)
start --state "$T/state" --cache "$T/cache" || exit 1
req POST /api/backup/restore "{\"snapshot\":\"$SN1\",\"replace\":true}"
eq "restore from an unauthorized okdisk root" "$CODE/$(jqb .error)" 503/root_offline
eq "unauthorized okdisk root never contacted by a restore" "$(seen Bk)" "$SEEN0"
stop
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" || exit 1

# A4. A second backup the same UTC day replaces the first (retention keeps the newest of a day).
sleep 1
req POST /api/backup/run
eq "second backup" "$(wait_job "$(jqb .job_id)")" done
SN2=$(jj .result.snapshot.name)
[ "$SN2" != "$SN1" ] && [ "$SN2" \> "$SN1" ] && pass || fail "second snapshot [$SN2] after [$SN1]"
# (a job result longer than 255 bytes is summarised: pruned is then a count)
eq "same day pruned" "$(jj '.result.pruned | if type == "array" then length else . end')" 1
eq "root after retention" "$(od_list Bk backup catalog | tr '\n' ' ')" "catalog/latest.json catalog/$SN2 "
eq "rows after retention" "$(row "SELECT name || ':' || state FROM backups ORDER BY name")" "$SN2:ok"
od_get Bk backup catalog/latest.json "$S/latest.json" >/dev/null
eq "manifest names the new one" "$(jq -r .snapshot "$S/latest.json")" "$SN2"

# A5. Older snapshots on the root: an intact unverified one is kept (another day), a damaged one is
# read through gzip and removed; leftovers of the past are listed as unverified.
printf 'not a catalog, but a whole gzip stream\n' | gzip -c >"$S/old.gz"
printf 'garbage, not gzip at all' >"$S/bad.gz"
eq "plant old" "$(od_put put Bk backup catalog/okphotos-20200101T000000Z.db.gz "$S/old.gz")" 204
eq "plant damaged" "$(od_put put Bk backup catalog/okphotos-20200102T000000Z.db.gz "$S/bad.gz")" 204
req GET /api/backup/snapshots
eq "unverified listed" "$(jqb '[.snapshots[] | .name[9:17] + ":" + .state + ":" + (.sha256|tostring)] | join(" ")')" \
  "$(echo "$SN2" | cut -c10-17):ok:$(row "SELECT sha256 FROM backups WHERE name = '$SN2'") 20200102:unverified:null 20200101:unverified:null"
req GET "/api/backup/snapshots?validate=1"
eq "validate flags the planted ones" "$(jqb '[.snapshots[] | (.valid|tostring)] | join(" ")')" "true false false"
case "$(jqb '.snapshots[1].error')" in *gzip*) pass ;; *) fail "damaged error: $(jqb '.snapshots[1].error')" ;; esac
sleep 1
req POST /api/backup/run
eq "third backup" "$(wait_job "$(jqb .job_id)")" done
SN3=$(jj .result.snapshot.name)
eq "pruned: same day and damaged" "$(jj '.result.pruned | if type == "array" then length else . end')" 2
eq "root keeps the old intact one" "$(od_list Bk backup catalog | tr '\n' ' ')" \
  "catalog/latest.json catalog/okphotos-20200101T000000Z.db.gz catalog/$SN3 "
# A bad manifest is repaired (removed, then written again by the run).
printf '{"format":"nope"}' >"$S/badm.json"
eq "remove manifest" "$(curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' "$FX/remove?library=$LIB&path=$(qe catalog/latest.json)&role=backup&root=Bk")" 204
eq "plant bad manifest" "$(od_put put Bk backup catalog/latest.json "$S/badm.json")" 204
sleep 1
req POST /api/backup/run
eq "backup over a bad manifest" "$(wait_job "$(jqb .job_id)")" done
SN4=$(jj .result.snapshot.name)
od_get Bk backup catalog/latest.json "$S/latest.json" >/dev/null
eq "manifest repaired" "$(jq -r '.format + " " + .snapshot' "$S/latest.json")" "okphotos-backup $SN4"
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations: $(grep violation "$S/fix.log" | head -3)" || pass
stop

# =============================== B. shared previews =========================================
# B1. Unset previews root: build 503 root_offline, warm a no-op.
start --state "$T/state" --cache "$T/cache" || exit 1
req POST /api/storage/previews/build '{}'
eq "build unset" "$CODE/$(jqb '.error + " " + .root')" "503/root_offline previews"
req POST /api/storage/previews/warm '{"ids":[1,2]}'
eq "warm unset" "$CODE/$(jqb .ok)" 200/true
req POST /api/storage/previews/build '{"x":1}'
eq "build unknown field" "$CODE/$(jqb '.error + " " + .param')" "400/bad_request x"
req POST "/api/storage/previews/build?y=1" '{}'
eq "build unknown query" "$CODE/$(jqb '.error + " " + .param')" "400/bad_request y"
req POST /api/storage/previews/build '[]'
eq "build not an object" "$CODE/$(jqb .error)" 400/invalid_json
req GET /api/storage/previews/build
eq "build GET" "$CODE/$(jqb .error)" 405/method_not_allowed
req POST /api/storage/previews/warm '{}'
eq "warm without ids" "$CODE/$(jqb '.error + " " + .param')" "400/bad_request ids"
req POST /api/storage/previews/warm '{"ids":"1"}'
eq "warm ids type" "$CODE/$(jqb .param)" 400/ids
req POST /api/storage/previews/warm '{"ids":[1.5]}'
eq "warm ids float" "$CODE/$(jqb .param)" 400/ids
req POST /api/storage/previews/warm '{"ids":[0]}'
eq "warm ids zero" "$CODE/$(jqb .param)" 400/ids
req POST /api/storage/previews/warm "{\"ids\":[$(seq_csv 1 65)]}"
eq "warm 65 ids" "$CODE/$(jqb .param)" 400/ids
req POST /api/storage/previews/warm '{"ids":[1],"z":2}'
eq "warm unknown field" "$CODE/$(jqb .param)" 400/z
req POST /api/storage/previews/warm
eq "warm without body" "$CODE/$(jqb .error)" 400/invalid_json
stop

# B2. Unauthorized okdisk previews root: 503, never contacted.
setcfg "$OKD/Bk" "$OKD/Pv"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" || exit 1
req POST /api/storage/previews/build '{}'
eq "build unauthorized" "$CODE/$(jqb .error)" 503/root_offline
req POST /api/storage/previews/warm '{"ids":[1]}'
eq "warm unauthorized" "$CODE" 200
eq "unauthorized previews root never contacted" "$(seen Pv)" 0
stop

# B3. A local previews root.
setcfg "$OKD/Bk" "$T/pv"
start --state "$T/state" --cache "$T/cache" || exit 1
req POST /api/storage/previews/build '{}'
eq "build local" "$CODE" 202
eq "build local job" "$(wait_job "$(jqb .job_id)")" done
eq "build local kind" "$(jj .kind)" previews_build
eq "build local result" "$(jj '.result | [.total, .processed, .ensured, .skipped, .failed, .published, .current, .unrendered] | map(tostring) | join(" ")')" \
  "6 6 5 1 0 11 0 1"
check_obj() { # LABEL FILE KIND ID REV CACHEFILE
  local got
  got=$(okprev "$2" "$S/clean.jpg")
  eq "$1 marker" "$got" "1 $3 0 $5 $(shaof "$4")"
  cmp -s "$S/clean.jpg" "$6" && pass || fail "$1: stripped bytes differ from the cache rendition"
}
for i in 1 2 3 4 5; do
  check_obj "local thumb $i" "$T/pv/$(srel thumbnails $i)" thumb $i 0 "$JPG_T"
  check_obj "local preview $i" "$T/pv/$(srel previews $i)" preview $i 0 "$JPG_P"
done
check_obj "local thumb 6" "$T/pv/$(srel thumbnails 6)" thumb 6 0 "$JPG_T"
[ ! -e "$T/pv/$(srel previews 6)" ] && pass || fail "a preview without a cache rendition was published"
for i in 7 8 9; do [ ! -e "$T/pv/$(srel thumbnails $i)" ] && pass || fail "asset $i (trashed/unsupported) was published"; done
eq "local modes" "$(st_mode "$T/pv/$(srel thumbnails 1)" "$(dirname "$T/pv/$(srel thumbnails 1)")" | sort -u | tr '\n' ' ')" "600 700 " # okphotosd runs with umask 077 too
eq "no temp files left" "$(find "$T/pv" -name '*.part-*' | wc -l)" 0
eq "only the stable paths" "$(find "$T/pv" -type f ! -path '*/.okphotos/*' | sed "s|$T/pv/||" | grep -cvE '^(thumbnails|previews)/[0-9a-f]{2}/[0-9a-f]{64}\.jpg$')" 0
# Rerun: everything current, nothing rewritten.
INO=$(st_ino "$T/pv/$(srel thumbnails 1)")
req POST /api/storage/previews/build
eq "rerun" "$(wait_job "$(jqb .job_id)")" done
eq "rerun result" "$(jj '.result | [.ensured, .skipped, .published, .current, .unrendered] | map(tostring) | join(" ")')" "5 1 0 11 1"
eq "rerun keeps files" "$(st_ino "$T/pv/$(srel thumbnails 1)")" "$INO"
# A corrupt shared object (payload hash) and a stale one (another kind's bytes) are republished.
python3 -I - "$T/pv/$(srel thumbnails 2)" <<'PYEOF'
import sys
p = sys.argv[1]; d = bytearray(open(p, "rb").read()); d[-10] ^= 0xFF; open(p, "wb").write(bytes(d))
PYEOF
cp "$T/pv/$(srel previews 3)" "$T/pv/$(srel thumbnails 3)"
req POST /api/storage/previews/build
eq "repair run" "$(wait_job "$(jqb .job_id)")" done
eq "repair result" "$(jj '.result | [.published, .current] | map(tostring) | join(" ")')" "2 9"
check_obj "repaired thumb 2" "$T/pv/$(srel thumbnails 2)" thumb 2 0 "$JPG_T"
check_obj "repaired thumb 3" "$T/pv/$(srel thumbnails 3)" thumb 3 0 "$JPG_T"
stop
# edit_rev changes: the asset is republished from its new renditions.
row "UPDATE assets SET edit_rev = 3 WHERE id = 1; PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
putcache thumbs 1 3 "$JPG_Q"
putcache previews 1 3 "$JPG_Q"
start --state "$T/state" --cache "$T/cache" || exit 1
req POST /api/storage/previews/build '{}'
eq "edit_rev run" "$(wait_job "$(jqb .job_id)")" done
eq "edit_rev result" "$(jj '.result | [.published, .current] | map(tostring) | join(" ")')" "2 9"
check_obj "rev 3 thumb" "$T/pv/$(srel thumbnails 1)" thumb 1 3 "$JPG_Q"
check_obj "rev 3 preview" "$T/pv/$(srel previews 1)" preview 1 3 "$JPG_Q"
# Warm from the local root: a thumbnail missing from the cache comes back verified and clean.
rm -f "$T/cache/$(crel thumbs 4 0)"
req POST /api/storage/previews/warm '{"ids":[4, 4, 7, 999]}'
eq "warm local" "$CODE/$(jqb .ok)" 200/true
cmp -s "$T/cache/$(crel thumbs 4 0)" "$JPG_T" && pass || fail "warm local: cache entry missing or not the clean bytes"
eq "warm cache mode" "$(st_mode "$T/cache/$(crel thumbs 4 0)")" 600
# A marker check: a previews root that went away fails the build with root_offline.
mv "$T/pv" "$T/pv.away"
req POST /api/storage/previews/build '{}'
eq "build offline local" "$CODE/$(jqb .error)" 503/root_offline
mv "$T/pv.away" "$T/pv"
stop

# B4. An okdisk previews root.
eq "fixture previews marker" "$(od_init Pv previews)" 204
setcfg "$OKD/Bk" "$OKD/Pv"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" --okdisk "$OKD/Pv" || exit 1
req POST /api/storage/previews/build '{}'
eq "build okdisk" "$CODE" 202
eq "build okdisk job" "$(wait_job "$(jqb .job_id)")" done
eq "build okdisk result" "$(jj '.result | [.total, .ensured, .skipped, .failed, .published, .current, .unrendered] | map(tostring) | join(" ")')" \
  "6 5 1 0 11 0 1"
eq "okdisk writes are replace" "$(($(seen_op Pv replace) - $(seen_op Pv mkdir)))/$(seen_op Pv put)" "11/0"
eq "okdisk reads are batches" "$(seen_op Pv batch)" 6
for i in 2 3 4 5; do
  eq "okdisk get thumb $i" "$(od_get Pv previews "$(srel thumbnails $i)" "$S/o.jpg")" 200
  check_obj "okdisk thumb $i" "$S/o.jpg" thumb $i 0 "$JPG_T"
  eq "okdisk get preview $i" "$(od_get Pv previews "$(srel previews $i)" "$S/o.jpg")" 200
  check_obj "okdisk preview $i" "$S/o.jpg" preview $i 0 "$JPG_P"
done
od_get Pv previews "$(srel thumbnails 1)" "$S/o.jpg" >/dev/null
check_obj "okdisk thumb rev 3" "$S/o.jpg" thumb 1 3 "$JPG_Q"
R0=$(seen_op Pv replace)
req POST /api/storage/previews/build '{}'
eq "okdisk rerun" "$(wait_job "$(jqb .job_id)")" done
eq "okdisk rerun skips current" "$(jj '.result.published')/$(jj '.result.current')/$(($(seen_op Pv replace) - R0))" "0/11/0"
# A corrupt object on the share is republished.
od_get Pv previews "$(srel previews 5)" "$S/o.jpg" >/dev/null
printf 'xx' >>"$S/o.jpg"
eq "plant corrupt" "$(od_put replace Pv previews "$(srel previews 5)" "$S/o.jpg")" 204
req POST /api/storage/previews/build '{}'
eq "okdisk repair" "$(wait_job "$(jqb .job_id)")" done
eq "okdisk repair published" "$(jj '.result.published')" 1
od_get Pv previews "$(srel previews 5)" "$S/o.jpg" >/dev/null
check_obj "okdisk repaired preview 5" "$S/o.jpg" preview 5 0 "$JPG_P"
# Warm over OKDisk: one batch, thumbnails only, verified; a stale shared thumbnail is not cached.
rm -f "$T/cache/$(crel thumbs 2 0)" "$T/cache/$(crel thumbs 3 0)" "$T/cache/$(crel thumbs 5 0)"
od_get Pv previews "$(srel previews 3)" "$S/o.jpg" >/dev/null
eq "plant stale thumb 3" "$(od_put replace Pv previews "$(srel thumbnails 3)" "$S/o.jpg")" 204
B0=$(seen_op Pv batch) F0=$(ops Pv file | grep -vc root.json)
req POST /api/storage/previews/warm '{"ids":[2,3,5,8]}'
eq "warm okdisk" "$CODE/$(jqb .ok)" 200/true
eq "warm okdisk one batch, no single reads" "$(($(seen_op Pv batch) - B0))/$(($(ops Pv file | grep -vc root.json) - F0))" 1/0
cmp -s "$T/cache/$(crel thumbs 2 0)" "$JPG_T" && pass || fail "warm okdisk: thumb 2 not cached clean"
cmp -s "$T/cache/$(crel thumbs 5 0)" "$JPG_T" && pass || fail "warm okdisk: thumb 5 not cached clean"
[ ! -e "$T/cache/$(crel thumbs 3 0)" ] && pass || fail "warm cached a stale shared thumbnail"
[ -z "$(find "$T/cache/previews" -newer "$S/o.jpg" -type f)" ] && pass || fail "warm wrote previews"
eq "warm leaves no temp" "$(find "$T/cache/tmp" -type f | wc -l)" 0
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations: $(grep violation "$S/fix.log" | head -3)" || pass
stop

# B5. Foreign previews share (authorized): 503, nothing written.
setcfg "$OKD/Bk" "$OKD/Foreign"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Foreign" || exit 1
req POST /api/storage/previews/build '{}'
eq "build foreign" "$CODE/$(jqb .error)" 503/root_offline
eq "foreign: no previews write" "$(grep '"share": "Foreign"' "$S/fix.log" | grep -cE '"op": "(put|replace|mkdir)"')" 0
stop

# B6. Cancellation (hooks build: a delay per asset) and one build at a time.
if [ -n "$HOOKS_BIN" ] && [ -x "$HOOKS_BIN" ]; then
  setcfg "$OKD/Bk" "$T/pv"
  rm -rf "$T/pv/thumbnails" "$T/pv/previews"
  putcache thumbs 3 0 "$JPG_T" # (warm above did not cache asset 3's stale shared thumbnail)
  export PV_TEST_DELAY_MS=300
  USE_BIN=$HOOKS_BIN
  start --state "$T/state" --cache "$T/cache" || exit 1
  req POST /api/storage/previews/build '{}'
  J=$(jqb .job_id)
  eq "slow build" "$CODE" 202
  req POST /api/storage/previews/build '{}'
  eq "second build refused" "$CODE/$(jqb '.error + " " + .job_id')" "409/job_running $J"
  sleep 0.5
  req POST "/api/jobs/$J/cancel"
  case "$CODE" in 200 | 202) pass ;; *) fail "cancel: $CODE $(cat "$S/body")" ;; esac
  eq "cancelled" "$(wait_job "$J")" cancelled
  N=$(find "$T/pv" -name '*.jpg' | wc -l)
  [ "$N" -lt 11 ] && pass || fail "a cancelled build published everything ($N)"
  eq "cancel leaves no temp" "$(find "$T/pv" -name '*.part-*' | wc -l)" 0
  req POST /api/storage/previews/build '{}'
  eq "rerun after cancel" "$(wait_job "$(jqb .job_id)")" done
  eq "rerun completes" "$(jj '.result.published + .result.current')" 11
  stop
  unset PV_TEST_DELAY_MS USE_BIN
else
  echo "state_backup_previews.sh: HOOKS_BIN not set; cancellation checks skipped" >&2
fi

# B7. Cold GET /img/thumb & /img/preview via okdisk previews, cache-first warm, coalescing,
# freshness/corruption rejection, stale fallback, unauthorized isolation, and warm+GET joining.
setcfg "$OKD/Bk" "$OKD/Pv"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" --okdisk "$OKD/Pv" || exit 1
# B7.1: All-cached warm hint makes zero OKDisk requests (no marker, no batch, no file).
putcache thumbs 2 0 "$JPG_T"
putcache thumbs 4 0 "$JPG_T"
putcache thumbs 5 0 "$JPG_T"
P0=$(seen Pv)
req POST /api/storage/previews/warm '{"ids":[2,4,5]}'
eq "warm all-cached ok" "$CODE/$(jqb .ok)" 200/true
eq "warm all-cached zero OKDisk requests" "$(($(seen Pv) - P0))" 0
# B7.2: Direct cold GET /img/thumb and /img/preview with originals absent -> served from OKDisk Pv.
rm -f "$T/cache/$(crel thumbs 2 0)" "$T/cache/$(crel previews 2 0)"
B0=$(seen_op Pv batch) F0=$(ops Pv file | grep -vc root.json)
req GET "/img/thumb/$(shaof 2)/0"
eq "cold shared okdisk thumb" "$CODE/$(cmp -s "$S/body" "$JPG_T" && echo same)" 200/same
eq "cold shared okdisk thumb cached mode" "$(st_mode "$T/cache/$(crel thumbs 2 0)")" 600
eq "cold shared okdisk thumb used batch" "$(($(seen_op Pv batch) - B0))/$(($(ops Pv file | grep -vc root.json) - F0))" 1/0
req GET "/img/preview/$(shaof 2)/0"
eq "cold shared okdisk preview" "$CODE/$(cmp -s "$S/body" "$JPG_P" && echo same)" 200/same
# 304 Not Modified on cached thumb makes zero OKDisk requests.
P0=$(seen Pv)
C304=$(curl -sS -o /dev/null -w '%{http_code}' -H "If-None-Match: \"t-$(shaof 2)-0\"" "${URL%/}/img/thumb/$(shaof 2)/0")
eq "shared thumb 304 zero requests" "$C304/$(($(seen Pv) - P0))" 304/0
# B7.3: Concurrent cold GET /img/thumb coalesces into shared batch reads.
rm -f "$T/cache/$(crel thumbs 2 0)" "$T/cache/$(crel thumbs 4 0)" "$T/cache/$(crel thumbs 5 0)"
B0=$(seen_op Pv batch) F0=$(ops Pv file | grep -vc root.json)
curl -sS -o "$S/c2" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 2)/0" >"$S/c2.code" & p2=$!
curl -sS -o "$S/c4" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 4)/0" >"$S/c4.code" & p4=$!
curl -sS -o "$S/c5" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 5)/0" >"$S/c5.code" & p5=$!
wait "$p2" "$p4" "$p5"
eq "concurrent cold GET codes" "$(cat "$S/c2.code")/$(cat "$S/c4.code")/$(cat "$S/c5.code")" 200/200/200
cmp -s "$S/c2" "$JPG_T" && cmp -s "$S/c4" "$JPG_T" && cmp -s "$S/c5" "$JPG_T" && pass || fail "concurrent cold GET bytes mismatch"
NB=$(( $(seen_op Pv batch) - B0 ))
[ "$NB" -ge 1 ] && [ "$NB" -le 3 ] && pass || fail "concurrent cold GET batch count=$NB"
eq "concurrent cold GET no single-file reads" "$(($(ops Pv file | grep -vc root.json) - F0))" 0
# B7.4: Wrong-kind / corrupt shared thumb is rejected (never cached) and falls back cleanly.
# Asset 3 still has preview bytes at thumbnails/<ab>/<sha3>.jpg from B4 (wrong kind).
rm -f "$T/cache/$(crel thumbs 3 0)"
req GET "/img/thumb/$(shaof 3)/0"
eq "wrong-kind shared thumb rejected (503 no original)" "$CODE/$(jqb .error)" 503/unavailable
[ ! -e "$T/cache/$(crel thumbs 3 0)" ] && pass || fail "wrong-kind shared thumb was cached"
# Asset 1 (edit_rev=3): plant corrupt shared thumb and older local rev 2 -> serves stale rev 2!
rm -f "$T/cache/$(crel thumbs 1 3)"
putcache thumbs 1 2 "$JPG_T"
od_get Pv previews "$(srel thumbnails 1)" "$S/o1.jpg" >/dev/null
printf 'corrupt' >>"$S/o1.jpg"
eq "plant corrupt thumb 1" "$(od_put replace Pv previews "$(srel thumbnails 1)" "$S/o1.jpg")" 204
H1="$S/h1.hdr"
C1=$(curl -sS -D "$H1" -o "$S/b1" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 1)/3")
eq "corrupt shared thumb falls back to stale local rev" "$C1/$(grep -ci '^X-OKPhotos-Stale: 1' "$H1")/$(cmp -s "$S/b1" "$JPG_T" && echo same)" 200/1/same
[ ! -e "$T/cache/$(crel thumbs 1 3)" ] && pass || fail "corrupt shared thumb published rev 3"
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations in B7: $(grep violation "$S/fix.log" | head -3)" || pass
stop

# B7.5: Concurrent delayed warm + immediate cold GET joins the single warm batch (hooks build).
if [ -n "$HOOKS_BIN" ] && [ -x "$HOOKS_BIN" ]; then
  setcfg "$OKD/Bk" "$OKD/Pv"
  rm -f "$T/cache/$(crel thumbs 2 0)" "$T/cache/$(crel thumbs 4 0)" "$T/cache/$(crel thumbs 5 0)"
  export PV_TEST_WARM_DELAY_MS=250
  USE_BIN=$HOOKS_BIN
  start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Bk" --okdisk "$OKD/Pv" || exit 1
  B0=$(seen_op Pv batch) F0=$(ops Pv file | grep -vc root.json)
  curl -sS -o "$S/wjoin" -w '%{http_code}' -X POST -H 'Content-Type: application/json' -H 'X-OKPhotos: 1' \
    -H "Origin: ${URL%/}" --data-binary '{"ids":[2,4,5]}' "${URL%/}/api/storage/previews/warm" >"$S/wjoin.code" & pw=$!
  sleep 0.06
  curl -sS -o "$S/j2" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 2)/0" >"$S/j2.code" & p2=$!
  curl -sS -o "$S/j4" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 4)/0" >"$S/j4.code" & p4=$!
  curl -sS -o "$S/j5" -w '%{http_code}' "${URL%/}/img/thumb/$(shaof 5)/0" >"$S/j5.code" & p5=$!
  wait "$pw" "$p2" "$p4" "$p5"
  eq "warm+GET join codes" "$(cat "$S/wjoin.code")/$(cat "$S/j2.code")/$(cat "$S/j4.code")/$(cat "$S/j5.code")" 200/200/200/200
  cmp -s "$S/j2" "$JPG_T" && cmp -s "$S/j4" "$JPG_T" && cmp -s "$S/j5" "$JPG_T" && pass || fail "warm+GET join bytes mismatch"
  eq "warm+GET join single batch, zero single-file reads" "$(($(seen_op Pv batch) - B0))/$(($(ops Pv file | grep -vc root.json) - F0))" 1/0
  grep -q violation "$S/fix.log" && fail "fixture saw protocol violations in B7.5: $(grep violation "$S/fix.log" | head -3)" || pass
  stop
  unset PV_TEST_WARM_DELAY_MS USE_BIN
fi

# B7.6: Unauthorized okdisk previews root on cold GET is never contacted.
setcfg "$OKD/Bk" "$OKD/Pv"
rm -f "$T/cache/$(crel thumbs 2 0)"
P0=$(seen Pv)
start --state "$T/state" --cache "$T/cache" || exit 1
req GET "/img/thumb/$(shaof 2)/0"
eq "unauthorized previews cold GET: 503" "$CODE/$(jqb .error)" 503/unavailable
eq "unauthorized previews cold GET: zero requests" "$(($(seen Pv) - P0))" 0
stop

eq "only 127.0.0.1 in the fixture log" "$(jq -r '.peer // empty' "$S/fix.log" | sort -u | grep -vc '^127\.0\.0\.1$')" 0
echo "state_backup_previews.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
