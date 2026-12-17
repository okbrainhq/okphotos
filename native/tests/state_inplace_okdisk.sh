#!/bin/bash
# native/tests/state_inplace_okdisk.sh - add in place on authorized okdisk:// tier roots of a
# served Go library (okphotos-native --state ... --okdisk URI; POST /api/import/in-place,
# internal/reconcile inplace.go + catalogue.go over fsx's OKDisk volume).
#
#   BIN=/abs/build/okphotos-native sh native/tests/state_inplace_okdisk.sh   (from the repository root;
#                                                                          `make native-check`)
#
# No Go here: the Go tree is written as okphotosd leaves it (as native/tests/state_import.sh). The
# OKDisk v1 fixture of native/tests/okdisk_client.sh (in-memory shares, stdlib python3, numeric
# 127.0.0.1, ephemeral port) serves the working and picked roots; this script adds three test-only
# behaviours to it by file name (corrupt-*: a wrong X-Content-SHA256, gone-*: "offline", slow-*:
# a body trickled over ~20 s). Images are synthetic (build/okphotoctl export, native/tests/mkdng.c).
# Checks:
#  - an unauthorized okdisk root is offline (503 root_offline) and never contacted; a foreign
#    marker on an authorized one is offline too;
#  - both roots (tier null): the working root first as inplace.go sorts (pick rule R4, a newer sidecar not used), the
#    sidecar's marks/keywords/edit (R5), a RAW+JPEG stack, the bytes of an asset known (not
#    catalogued twice), an empty file damaged and not catalogued, a file at the top of the root,
#    a case-folded name conflict (dest_exists), dot and part names ignored, a download whose
#    SHA-256 does not verify is refused (read_error, not catalogued); sha = the file's bytes,
#    tier/stored_path where the file is, renditions in CACHE, no temp copy left;
#  - nothing on the okdisk roots is ever written, renamed or removed (no POST in the fixture's log,
#    every file and its hash unchanged); a rerun finds everything known;
#  - the root going offline mid-run fails the job root_offline, keeps what was committed, a rerun
#    finishes; a cancel during a download ends the job cancelled with nothing catalogued and no
#    temp file; with an originals cap the verified copy becomes the SSD copy (local_state cached);
#    a missing folder is nothing to add; PRAGMA integrity_check and foreign_key_check.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_inplace_okdisk.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 cc; do
  command -v "$t" >/dev/null || { echo "state_inplace_okdisk.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_inplace_okdisk.sh: run from the repository root" >&2; exit 1; }
CTL=${OKPHOTOCTL:-build/okphotoctl}
[ -x "$CTL" ] || make -s core >/dev/null || { echo "state_inplace_okdisk.sh: cannot build $CTL" >&2; exit 1; }
CTL=$(cd "$(dirname "$CTL")" && pwd -P)/$(basename "$CTL")

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-ip-okdisk.XXXXXX") || exit 1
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
ok() { if eval "$2"; then pass; else fail "$1"; fi; }
sha() { sha256sum "$1" | cut -c1-64; }

# ---- the OKDisk fixture, with three test-only file behaviours -----------------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.in"
grep -q 'serve_forever' "$S/fixture.in" && grep -q '^class S(socketserver' "$S/fixture.in" && grep -q 'def store_op' "$S/fixture.in" ||
  { echo "state_inplace_okdisk.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
cat >"$S/patch.py" <<'PYEOF'
_store_op = H.store_op
def _ip_store_op(self, s, sname, op, rel, q, data):
    base = rel.rsplit("/", 1)[-1]
    with LOCK:
        b = s.files.get(rel) if op == "file" else None
    if b is not None and base.startswith("corrupt-"):
        return self.raw(200, [("Content-Length", str(len(b))), ("X-Content-SHA256", "0" * 64)], b)
    if b is not None and base.startswith("gone-"):
        return self.fail(409, "offline")
    if b is not None and base.startswith("slow-"):
        self.wfile.write(("HTTP/1.1 200 X\r\nX-OKDisk-API: 1\r\nContent-Length: %d\r\nX-Content-SHA256: %s\r\n\r\n"
                          % (len(b), sha(b))).encode())
        step = max(1, len(b) // 100)
        try:
            for i in range(0, len(b), step):
                self.wfile.write(b[i:i + step]); self.wfile.flush(); time.sleep(0.2)
        except OSError:
            log(event="slow-aborted", rel=rel)
        self.close_connection = True
        return
    return _store_op(self, s, sname, op, rel, q, data)
H.store_op = _ip_store_op
_handle_op = H.handle_op
def _ip_handle_op(self, method):  # who asked: the daemon's libcurl sends no User-Agent, curl(1) does
    log(ua=self.headers.get("User-Agent", ""), method=method, share=urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).get("root", [""])[0])
    return _handle_op(self, method)
H.handle_op = _ip_handle_op

PYEOF
awk -v p="$S/patch.py" '/^class S\(socketserver/ { while ((getline l < p) > 0) print l } { print }' "$S/fixture.in" >"$S/fixture.py"
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_inplace_okdisk.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FX="http://127.0.0.1:$OKP/_okdisk/v1"

# Requests to the fixture as an OKDisk client sends them (sorted query, X-OKDisk-API): the test's
# own set-up and checks, never the daemon's.
qe() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
fx() { # OP SHARE ROLE REL [FILE] -> http code; body in $S/fx.out
  local args=(-sS --noproxy '*' -o "$S/fx.out" -w '%{http_code}' -H 'X-OKDisk-API: 1' -H 'Expect:')
  case $1 in put | mkdir | remove) args+=(-X POST) ;; esac
  [ -n "${5-}" ] && args+=(--data-binary @"$5")
  curl "${args[@]}" "$FX/$1?library=$LIB&path=$(qe "$4")&role=$3&root=$(qe "$2")"
}
od_init() { # SHARE ROLE [LIBRARY]
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}' "${3:-$LIB}" "$2" >"$S/m.json"
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' --data-binary @"$S/m.json" \
    "$FX/init?path=$(qe .okphotos/root.json)&root=$(qe "$1")"
}
odput() { # SHARE ROLE REL FILE
  local d=${3%/*}
  [ "$d" != "$3" ] && { c=$(fx mkdir "$1" "$2" "$d"); [ "$c" = 204 ] || { echo "mkdir $1:$d: $c" >&2; exit 1; }; }
  c=$(fx put "$1" "$2" "$3" "$4"); [ "$c" = 204 ] || { echo "put $1:$3: $c $(cat "$S/fx.out")" >&2; exit 1; }
}
odrm() { c=$(fx remove "$1" "$2" "$3"); [ "$c" = 204 ] || fail "remove $1:$3: $c"; }
# Every file of a share (marker included) with its size and the server's SHA-256.
od_manifest() { # SHARE ROLE
  fx walk "$1" "$2" "" >/dev/null
  jq -r 'select(.path) | .path' "$S/fx.out" | LC_ALL=C sort | while read -r p; do
    fx hash "$1" "$2" "$p" >/dev/null
    printf '%s %s\n' "$p" "$(jq -r '"\(.size) \(.sha256)"' "$S/fx.out")"
  done
}
writes() { grep "\"share\": \"$1\"" "$S/fix.log" | grep -v '"op": "init"' | grep -c '"method": "POST"'; }
# Requests of the daemon (no User-Agent) to a share: all, and the writing ones (POST).
dreq() { jq -c --arg s "$1" 'select(.ua == "" and .share == $s)' "$S/fix.log" | wc -l; }
dwrites() { jq -c --arg s "$1" 'select(.ua == "" and .share == $s and .method == "POST")' "$S/fix.log" | wc -l; }
seen() { grep -c "\"share\": \"$1\"" "$S/fix.log"; }

# ---- a Go tree (as native/tests/state_import.sh) --------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_inplace_okdisk.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

config() { # T WORKING PICKED
  cat >"$1/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$2",
    "picked": "$3",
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
mkgo() { # T WORKING PICKED
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$2'),
    ('root.picked', '$3'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  mkdir -p "$t/backup/.okphotos"
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"backup","created_at":"2026-12-16T10:00:00Z"}\n' "$LIB" \
    >"$t/backup/.okphotos/root.json"
  config "$t" "$2" "$3"
}

URL=
start() { # ARGS...: serve with $BIN, set URL
  "$BIN" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null &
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
  ST=$(curl -s --noproxy '*' --path-as-is "${args[@]}" "${URL}${2#/}") || ST=000
}
j() { jq -r "$1" "$S/body"; }
wait_job() { # ID: until it ends; JSTATE, $S/job and $S/result
  JSTATE=timeout
  for _ in $(seq 900); do
    req GET "/api/jobs/$1"
    case "$(j '.job.state // empty')" in done | failed | cancelled) JSTATE=$(j .job.state); break ;; esac
    sleep 0.1
  done
  cp "$S/body" "$S/job"
  jq -c '.job.result // ((.job.message // .job.progress.message // "") | fromjson? // null)' "$S/body" >"$S/result"
}
counts() { jq -c '[.added, .known, (.damaged_count // (.damaged | length)), (.failed_count // (.failed | length))]' "$S/result"; }
inplace() { # BODY: a finished add in place
  req POST /api/import/in-place "$1"
  eq "in-place $1: 202" "$ST" 202
  JOB=$(j .job_id)
  wait_job "$JOB"
}
T= DB=
q() { sqlite3 -batch "$DB" "$1"; }
sound() {
  eq "$1: integrity_check" "$(q 'PRAGMA integrity_check')" ok
  eq "$1: foreign_key_check" "$(q 'PRAGMA foreign_key_check' | wc -l)" 0
}
notemp() { eq "$1: no temp copy left in CACHE/tmp" "$(find "$T/cache/tmp" -type f | wc -l)" 0; }

# ---- images -----------------------------------------------------------------------------------------
IMG=$S/img
mkdir -p "$IMG"
cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || { echo "state_inplace_okdisk.sh: cannot build mkdng" >&2; exit 1; }
jpg() { "$CTL" export "synthetic:$1" --out "$2" --quality 90 --metadata none --no-icc >/dev/null || { echo "jpg $2 failed" >&2; exit 1; }; }
jpg 600x400 "$IMG/b.jpg"
jpg 500x500 "$IMG/c.jpg"
jpg 320x240 "$IMG/d.jpg"
jpg 330x240 "$IMG/e.jpg"
jpg 380x240 "$IMG/k.jpg"
jpg 390x240 "$IMG/l.jpg"
jpg 400x240 "$IMG/m.jpg"
jpg 410x240 "$IMG/n.jpg"
jpg 420x240 "$IMG/o.jpg"
jpg 430x240 "$IMG/p.jpg"
jpg 440x240 "$IMG/q.jpg"
"$S/mkdng" 256 192 3 "$S/raw.dng" &&
  "$CTL" export "$S/raw.dng" --out "$S/prev.jpg" --max-width 1024 --quality 85 --metadata none >/dev/null &&
  "$S/mkdng" 256 192 3 "$IMG/r3.dng" "$S/prev.jpg" || { echo "dng failed" >&2; exit 1; }
: >"$IMG/empty"
head -c 2000000 /dev/urandom >"$IMG/slow.bin"

# ---- 1. unauthorized and foreign okdisk roots ---------------------------------------------------
T="$S/go0"
DB="$T/state/catalog/okphotos.db"
mkgo "$T" "$OKD/Unauth" "$OKD/Foreign"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Foreign"
req POST /api/import/in-place '{"folder":"","tier":"working"}'
eq "unauthorized: root_offline" "$ST/$(j .error)/$(j .root)" 503/root_offline/working
req POST /api/import/in-place '{"folder":"","tier":"picked"}'
eq "foreign marker: root_offline" "$ST/$(j .error)/$(j .root)" 503/root_offline/picked
stop
eq "unauthorized: never contacted" "$(seen Unauth)" 0
eq "foreign: only inspected, nothing written" "$(writes Foreign)" 0
eq "foreign: no identity request" "$(grep '"share": "Foreign"' "$S/fix.log" | grep -c "library=$LIB")" 0

# ---- 2. both okdisk roots (tier null) -------------------------------------------------------------
eq "init W" "$(od_init W working)" 204
eq "init Pk" "$(od_init Pk picked)" 204
odput W working Trip/IP/x.jpg "$IMG/p.jpg"
XH=$(sha "$IMG/p.jpg")
cat >"$S/x.okp" <<EOF
{"format":"okphotos-sidecar","version":1,"sha256":"$XH","size":1,"name":"x.jpg","meta_rev":4,
 "marks":{"rating":3,"flag":"none","label":"red"},"keywords":["k1"," Kyoto "],"edit_rev":2,
 "edit":{"exposure": 0.5, "wb":{"temp":5000}},"captured_at":null,"captured_offset":null,
 "imported_at":"2026-01-02T03:04:05+01:00","written_at":"2026-01-02T03:04:05Z","future_field":1}
EOF
odput W working Trip/IP/x.jpg.okp "$S/x.okp"
odput W working Trip/IP/._x.jpg "$IMG/c.jpg"         # dot name: ignored
odput W working Trip/IP/.x.jpg.part-7 "$IMG/c.jpg"   # part name: ignored
odput W working Trip/IP/dup.jpg "$IMG/q.jpg"          # added first: picked P/y.jpg has its bytes, known
odput W working Trip/IP/empty.jpg "$IMG/empty"        # damaged empty: not catalogued
odput W working Trip/IP/s.dng "$IMG/r3.dng"           # a RAW+JPEG pair: one stack
odput W working Trip/IP/s.jpg "$IMG/n.jpg"
odput W working top.jpg "$IMG/c.jpg"                  # top of the root: photos live in folders
odput W working P/q.jpg "$IMG/m.jpg"                 # the working root goes first (inplace.go's sort)
odput W working Trip/IP/corrupt-d.jpg "$IMG/d.jpg"    # the server's SHA-256 does not match: refused
odput Pk picked P/y.jpg "$IMG/q.jpg"                  # the bytes of working Trip/IP/dup.jpg: known
odput Pk picked P/Q.jpg "$IMG/o.jpg"                  # library folder P has q.jpg (working, case-folded): dest_exists
odput Pk picked P/z.jpg "$IMG/k.jpg"                  # picked without a sidecar: flag pick (R4)
odput Pk picked P/bad.jpg "$IMG/l.jpg"
printf '{"format":"okphotos-sidecar","version":2}' >"$S/bad.okp"
odput Pk picked P/bad.jpg.okp "$S/bad.okp"            # newer version: not used
od_manifest W working >"$S/W.before"
od_manifest Pk picked >"$S/Pk.before"

T="$S/go1"
DB="$T/state/catalog/okphotos.db"
mkgo "$T" "$OKD/W" "$OKD/Pk"
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W" --okdisk "$OKD/Pk"
inplace '{"folder":"","tier":null}'
eq "both: done" "$JSTATE" done
eq "both: result" "$(counts)" '[7,1,1,3]'
eq "both: failed" "$(jq -r '[.failed[]? | "\(.root):\(.rel):\(.error)"] | sort | join(" ")' "$S/result")" \
  "picked:P/Q.jpg:dest_exists working:Trip/IP/corrupt-d.jpg:read_error working:top.jpg:bad_request"
eq "both: damaged" "$(jq -c '[.damaged[]? | [.root, .rel, .damaged, .asset_id]]' "$S/result")" '[["working","Trip/IP/empty.jpg","empty",null]]'
eq "both: added where the files are" "$(q "SELECT group_concat(tier || ':' || stored_path, ' ') FROM (SELECT * FROM assets WHERE tier <> '' ORDER BY stored_path)")" \
  "picked:P/bad.jpg working:P/q.jpg picked:P/z.jpg working:Trip/IP/dup.jpg working:Trip/IP/s.dng working:Trip/IP/s.jpg working:Trip/IP/x.jpg"
bad=0
while IFS='|' read -r tier sp hex size; do
  src=
  case "$sp" in P/bad.jpg) src=l ;; P/z.jpg) src=k ;; P/q.jpg) src=m ;; Trip/IP/dup.jpg) src=q ;; Trip/IP/s.jpg) src=n ;; Trip/IP/x.jpg) src=p ;; esac
  f="$IMG/$src.jpg"; [ "$sp" = Trip/IP/s.dng ] && f="$IMG/r3.dng"
  [ "$hex" = "$(sha "$f")" ] && [ "$size" = "$(st_size "$f")" ] || { echo "  $tier:$sp: $hex $size" >&2; bad=1; }
done < <(q "SELECT tier, stored_path, lower(hex(coalesce(file_sha256, sha256))), size FROM assets WHERE tier <> ''")
eq "both: every asset's sha and size are its file's bytes" "$bad" 0
eq "both: verified now, not cached (cap 0), no import" "$(q "SELECT count(*) FROM assets WHERE tier <> '' AND stored_verified_at IS NOT NULL AND local_state = 'none' AND import_id IS NULL AND source_path = ''")" 7
eq "both: the sidecar's metadata (R5)" "$(q "SELECT tier, stored_path, rating, flag, label, meta_rev, sidecar_rev_stored, edit_rev,
    json_extract(edit_json, '$.exposure'), imported_at, want_tier, want_path FROM assets WHERE name = 'x.jpg'")" \
  "working|Trip/IP/x.jpg|3|none|red|4|4|2|0.5|2026-01-02T02:04:05Z|working|Trip/IP/x.jpg"
eq "both: keywords" "$(q "SELECT group_concat(k.name, ',') FROM (SELECT k.name FROM keywords k JOIN asset_keywords ak ON ak.keyword_id = k.id
    JOIN assets a ON a.id = ak.asset_id WHERE a.name = 'x.jpg' ORDER BY k.name) k")" "Kyoto,k1"
eq "both: edit history" "$(q "SELECT rev || ':' || label FROM edit_history WHERE asset_id = (SELECT id FROM assets WHERE name = 'x.jpg')")" "2:From sidecar"
eq "both: picked without a sidecar is a pick" "$(q "SELECT group_concat(tier || '|' || flag || '|' || meta_rev || '|' || sidecar_rev_stored, ' ') FROM assets WHERE name IN ('z.jpg', 'y.jpg', 'Q.jpg')")" "picked|pick|1|0"
eq "both: a newer sidecar is not used" "$(q "SELECT tier, flag, rating, meta_rev FROM assets WHERE name = 'bad.jpg'")" "picked|pick|0|1"
eq "both: stacked pair" "$(q "SELECT group_concat(name || ':' || stack_top, ' ') FROM (SELECT a.* FROM assets a JOIN assets r ON r.name = 's.dng' WHERE a.stack_id = r.id ORDER BY a.name)")" \
  "s.dng:1 s.jpg:0"
eq "both: the corrupt download is not catalogued" "$(q "SELECT count(*) FROM assets WHERE name = 'corrupt-d.jpg' OR lower(hex(sha256)) = '$(sha "$IMG/d.jpg")'")" 0
ok "both: thumbnail in CACHE" "[ -s '$T/cache/thumbs/${XH:0:2}/${XH:2:2}/$XH-0.jpg' ]"
eq "both: no SSD copy (cap 0)" "$(find "$T/cache/originals" -type f | wc -l)" 0
notemp both
grep -q 'add in place: picked:P/Q.jpg: the folder "P" already has another photo named "Q.jpg"' "$S/d.err" && pass ||
  fail "both: dest_exists of Q.jpg: $(grep 'add in place' "$S/d.err" | tail -5)"
grep -q 'the sidecar beside it was not used (newer_version)' "$S/d.err" && pass || fail "both: newer sidecar logged"
eq "both: every request but the marker inspection carries this library's identity" "$(jq -c --arg l "library=$LIB&" 'select(.op and (.share == "W" or .share == "Pk") and .op != "init" and .rel != ".okphotos/root.json" and (.op != "stat" or .rel != "") and (.query | contains($l) | not))' "$S/fix.log" | wc -l)" 0
ok "both: the daemon read W and Pk" "[ $(dreq W) -gt 10 ] && [ $(dreq Pk) -gt 3 ]"
eq "both: the daemon wrote nothing to W or Pk" "$(dwrites W)/$(dwrites Pk)" 0/0
sound both
# a rerun: places are known without reading; y.jpg is read again and known
N0=$(wc -l <"$S/fix.log")
inplace '{"folder":"","tier":null}'
eq "rerun: everything known" "$JSTATE/$(counts)" 'done/[0,8,1,3]'
eq "rerun: known places are not downloaded" "$(tail -n +$((N0 + 1)) "$S/fix.log" | grep -E '"op": "file"' | grep -cE '"rel": "(P/z.jpg|P/bad.jpg|P/q.jpg|Trip/IP/dup.jpg|Trip/IP/x.jpg|Trip/IP/s.dng|Trip/IP/s.jpg)"')" 0
eq "rerun: no new asset" "$(q "SELECT count(*) FROM assets")" 7
inplace '{"folder":"Nope","tier":"working"}'
eq "a missing folder is nothing to add" "$JSTATE/$(jq -c '[.added, .known]' "$S/result")" 'done/[0,0]'
inplace '{"folder":"Trip","tier":"working"}'
eq "a folder of the working root" "$JSTATE/$(counts)" 'done/[0,4,1,1]'

# ---- 3. the root goes offline mid-run; a rerun finishes ----------------------------------------------
odput W working Trip/Off/a.jpg "$IMG/b.jpg"
odput W working Trip/Off/gone-b.jpg "$IMG/e.jpg"
odput W working Trip/Off/zc.jpg "$IMG/c.jpg"
inplace '{"folder":"Trip/Off","tier":"working"}'
eq "offline mid-run: failed root_offline" "$JSTATE/$(jq -r '.job.error.code // .job.error // .job.message' "$S/job" | grep -o root_offline | head -1)" failed/root_offline
eq "offline mid-run: what was committed stays" "$(q "SELECT group_concat(stored_path, ' ') FROM assets WHERE stored_path LIKE 'Trip/Off/%'")" "Trip/Off/a.jpg"
notemp offline
odrm W working Trip/Off/gone-b.jpg
inplace '{"folder":"Trip/Off","tier":"working"}'
eq "offline mid-run: a rerun finishes" "$JSTATE/$(counts)" 'done/[1,1,0,0]'
eq "offline mid-run: rerun added the rest" "$(q "SELECT group_concat(stored_path, ' ') FROM (SELECT stored_path FROM assets WHERE stored_path LIKE 'Trip/Off/%' ORDER BY 1)")" "Trip/Off/a.jpg Trip/Off/zc.jpg"

# ---- 4. a cancel during a download ------------------------------------------------------------------
odput W working Trip/Slow/slow-a.jpg "$IMG/slow.bin"
req POST /api/import/in-place '{"folder":"Trip/Slow","tier":"working"}'
eq "cancel: 202" "$ST" 202
JOB=$(j .job_id)
for _ in $(seq 100); do grep -q '"rel": "Trip/Slow/slow-a.jpg"' "$S/fix.log" && break; sleep 0.1; done
sleep 0.5
req POST /api/import/in-place '{"folder":"","tier":"working"}'
eq "cancel: a second add in place is 409 job_running" "$ST/$(j .error)" 409/job_running
t0=$(date +%s)
req POST "/api/jobs/$JOB/cancel"
case "$ST" in 200 | 202) pass ;; *) fail "cancel: $ST $(cat "$S/body")" ;; esac
wait_job "$JOB"
eq "cancel: cancelled" "$JSTATE" cancelled
ok "cancel: promptly (download aborted, not finished)" "[ $(($(date +%s) - t0)) -le 8 ]"
eq "cancel: nothing catalogued" "$(q "SELECT count(*) FROM assets WHERE stored_path LIKE 'Trip/Slow/%'")" 0
notemp cancel
odrm W working Trip/Slow/slow-a.jpg

# ---- 5. with an originals cap: the verified copy becomes the SSD copy ----------------------------
req PUT /api/settings '{"cache":{"originals_cap_bytes":1000000000}}'
eq "settings: originals cap" "$ST" 200
odput W working Trip/Cap/m.jpg "$IMG/o.jpg"
odput W working Trip/Cap/zero.jpg "$IMG/empty"
inplace '{"folder":"Trip/Cap","tier":"working"}'
eq "cap: added" "$JSTATE/$(counts)" 'done/[1,0,1,0]'
MH=$(sha "$IMG/o.jpg")
eq "cap: cached" "$(q "SELECT local_state FROM assets WHERE stored_path = 'Trip/Cap/m.jpg'")" cached
eq "cap: the SSD copy" "$(sha "$T/cache/originals/${MH:0:2}/${MH:2:2}/$MH.jpg" 2>/dev/null)" "$MH"
eq "cap: one SSD copy" "$(find "$T/cache/originals" -type f | wc -l)" 1
notemp cap
sound "after all"
stop

# ---- 6. the okdisk roots were only read ----------------------------------------------------------
odput W working Trip/Off/gone-b.jpg "$IMG/e.jpg"          # (put back what the test itself removed)
odrm W working Trip/Off/a.jpg; odrm W working Trip/Off/zc.jpg; odrm W working Trip/Off/gone-b.jpg
odrm W working Trip/Cap/m.jpg; odrm W working Trip/Cap/zero.jpg
eq "W: unchanged (every file, size and hash)" "$(od_manifest W working | diff "$S/W.before" - && echo same)" same
eq "Pk: unchanged (every file, size and hash)" "$(od_manifest Pk picked | diff "$S/Pk.before" - && echo same)" same
eq "the daemon never wrote to the okdisk roots (whole run)" "$(dwrites W)/$(dwrites Pk)" 0/0
eq "fixture: no protocol violation" "$(grep -c violation "$S/fix.log")" 0

echo "state_inplace_okdisk.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
