#!/bin/bash
# native/tests/state_verify_okdisk.sh - regression test for remote sidecar reads during verify
# (st_verify.c:check_sidecar -> st_sc_read_root -> st_t_read_small -> od_get_mem) on authorized
# okdisk:// tier roots of a served Go library.
#
#   BIN=/abs/build/okphotos-native sh native/tests/state_verify_okdisk.sh   (from the repo root;
#                                                                          `make native-check`)
#
# Uses the private in-memory OKDisk v1 fixture extracted from native/tests/okdisk_client.sh on
# numeric 127.0.0.1 only, with isolated HOME and disposable scratch under TMPDIR. Covers:
#  - deep verify with valid sidecars on okdisk:// working and picked roots (complete:true,
#    unreadable:0, identity-guarded file fetch, no EBADF);
#  - missing sidecar on non-default metadata (sidecar_stale, complete:true, repaired by apply);
#  - invalid JSON sidecar, wrong-SHA sidecar (other_file), stale meta_rev, newer_version (skipped);
#  - transport SHA-256 mismatch (X-Content-SHA256 corrupt -> unreadable/stale, never trusted);
#  - oversized sidecar > 4 MiB (unreadable/stale, complete:true);
#  - IO error ("io"), truncated body (short read), and identity rejection ("offline") on sidecar
#    read (complete:false, unreadable:1, NOT reported sidecar_stale, catalog rev untouched);
#  - after-restore reconcile taking over a newer valid sidecar from okdisk:// and clearing hold.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state_verify_okdisk.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "state_verify_okdisk.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "state_verify_okdisk.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-verify-okdisk.XXXXXX") || exit 1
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

# ---- OKDisk v1 fixture with per-file fault injection on sidecar GETs ----------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.in"
grep -q 'serve_forever' "$S/fixture.in" && grep -q '^class S(socketserver' "$S/fixture.in" && grep -q 'def store_op' "$S/fixture.in" ||
  { echo "state_verify_okdisk.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
cat >"$S/patch.py" <<'PYEOF'
_store_op = H.store_op
def _v_store_op(self, s, sname, op, rel, q, data):
    if op == "file" and rel.endswith(".okp"):
        with LOCK:
            b = s.files.get(rel)
        if b is not None:
            if b == b"__FAULT_IO__":
                return self.fail(500, "io")
            if b == b"__FAULT_OFFLINE__":
                return self.fail(409, "offline")
            if b == b"__FAULT_SHORT__":
                self.raw(200, [("Content-Length", "100"), ("X-Content-SHA256", "a" * 64)], b"short", close=True)
                return
            if b == b"__FAULT_BADSHA__":
                body = b'{"format":"okphotos-sidecar","version":1}'
                return self.raw(200, [("Content-Length", str(len(body))), ("X-Content-SHA256", "0" * 64)], body)
            if b == b"__FAULT_BIG__":
                big = b"{" + b" " * ((4 << 20) + 16) + b"}"
                return self.raw(200, [("Content-Length", str(len(big))), ("X-Content-SHA256", sha(big))], big)
    return _store_op(self, s, sname, op, rel, q, data)
H.store_op = _v_store_op

PYEOF
awk -v p="$S/patch.py" '/^class S\(socketserver/ { while ((getline l < p) > 0) print l } { print }' "$S/fixture.in" >"$S/fixture.py"
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "state_verify_okdisk.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"
FURL="http://127.0.0.1:$OKP/_okdisk/v1"

"$BIN" init --root "$S/tpl" >/dev/null || { echo "state_verify_okdisk.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

qe() { python3 -I -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
okd_marker() { # SHARE ROLE
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-16T10:00:00Z"}' "$LIB" "$2" |
    curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @- \
      "$FURL/init?path=.okphotos%2Froot.json&root=$1"
}
okd_put() { # SHARE ROLE REL CONTENT
  printf '%s' "$4" | curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' -H 'Content-Type:' --data-binary @- \
    "$FURL/put?library=$LIB&path=$(qe "$3")&role=$2&root=$1"
}
okd_rm() { # SHARE ROLE REL
  curl -sS --noproxy '*' -o /dev/null -w '%{http_code}' -X POST -H 'X-OKDisk-API: 1' \
    "$FURL/remove?library=$LIB&path=$(qe "$3")&role=$2&root=$1"
}
okd_replace() { # SHARE ROLE REL CONTENT
  okd_rm "$1" "$2" "$3" >/dev/null
  okd_put "$1" "$2" "$3" "$4"
}
okd_get() { # SHARE ROLE REL
  curl -sS --noproxy '*' -H 'X-OKDisk-API: 1' "$FURL/file?library=$LIB&path=$(qe "$3")&role=$2&root=$1"
}

T="$S/lib"
mkdir -p "$T" && chmod 700 "$T"
(umask 077 && mkdir -p "$T/state/catalog" "$T/state/inbox" "$T/state/jobs" "$T/state/snapshots" \
  "$T/cache/thumbs" "$T/cache/previews" "$T/cache/embedded" "$T/cache/originals" "$T/cache/proxies" "$T/backup")
(umask 077 && : >"$T/state/lock")
mkdir -p "$T/backup/.okphotos"
printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"backup","created_at":"2026-12-16T10:00:00Z"}\n' "$LIB" >"$T/backup/.okphotos/root.json"
cp "$S/tpl/state/catalog/okphotos.db" "$T/state/catalog/okphotos.db"
chmod 600 "$T/state/catalog/okphotos.db"
DB="$T/state/catalog/okphotos.db"
db() { sqlite3 -bail "$DB" "$@"; }
db "INSERT INTO settings(key, value) VALUES('root.working', '$OKD/W1'), ('root.picked', '$OKD/P1'), ('root.backup', '$T/backup');
  INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
    (1, NULL, 'Trip', 'trip', 'Trip', 'trip', '2026-12-16T10:00:00Z');
  PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
cat >"$T/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$OKD/W1",
    "picked": "$OKD/P1",
    "backup": "$T/backup"
  },
  "settings": {
    "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
    "auto_demote": false,
    "verify": "hash",
    "transfers_per_root": 2,
    "watchdog_seconds": 30,
    "cache": {
      "originals_cap_bytes": 0,
      "previews_cap_bytes": 1000000000,
      "embedded_cap_bytes": 0,
      "proxies_cap_bytes": 1000000000,
      "inbox_min_free_bytes": 20000000000
    },
    "backup": {
      "schedule": {"mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false},
      "retention": {"daily": 7, "weekly": 4, "monthly": 12}
    },
    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
  }
}
EOF
eq "init W1" "$(okd_marker W1 working)" 204
eq "init P1" "$(okd_marker P1 picked)" 204

addasset() { # NAME CONTENT -> id
  local name=$1 body=$2 sha sz ext
  sha=$(printf '%s' "$body" | sha256sum | cut -c1-64)
  sz=${#body}
  ext=jpg
  mkdir -p "$T/state/inbox/i_00001"
  printf '%s' "$body" >"$T/state/inbox/i_00001/$sha.$ext"
  db "INSERT INTO assets (sha256, file_sha256, size, kind, folder_id, name, name_fold, tier, stored_path, want_tier, want_path,
        local_state, import_id, imported_at)
      VALUES (x'$sha', x'$sha', $sz, 'jpeg', 1, '$name', lower('$name'), '', '', 'working', 'Trip/$name',
        'inbox', 'i_00001', '2026-12-16T10:00:00Z');
      SELECT last_insert_rowid();"
}

A=$(addasset a.jpg 'alpha-okdisk-verify-bytes')
B=$(addasset b.jpg 'beta-okdisk-verify-bytes')
SHAA=$(printf '%s' 'alpha-okdisk-verify-bytes' | sha256sum | cut -c1-64)
SHAB=$(printf '%s' 'beta-okdisk-verify-bytes' | sha256sum | cut -c1-64)

URL= CODE=
start() {
  : >"$S/d.out"; : >"$S/d.err"
  "$BIN" --state "$T/state" --cache "$T/cache" --okdisk "$OKD/W1" --okdisk "$OKD/P1" --port 0 >"$S/d.out" 2>"$S/d.err" &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  echo "state_verify_okdisk.sh: server did not start: $(cat "$S/d.err")" >&2; exit 1
}
stop() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop exit" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]
  local args=(-sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  CODE=$(curl "${args[@]}" "${URL}${2#/}") || CODE=000
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
wait_job() {
  local s=
  for _ in $(seq 400); do
    req GET "/api/jobs/$1"
    s=$(jqb '.job.state // empty')
    case "$s" in done | failed | cancelled) break ;; esac
    sleep 0.05
  done
  echo "$s"
}
wait_ops() {
  local n=
  for _ in $(seq 400); do
    req GET /api/storage/ops
    n=$(jqb '.counts.queued + .counts.running + .counts.retrying + .counts.blocked')
    [ "$n" = 0 ] && return 0
    sleep 0.05
  done
  fail "ops did not settle"
}
apply() {
  req GET /api/storage/plan
  local pid
  pid=$(jqb .plan_id)
  if [ "$1" = - ]; then req POST /api/storage/apply "{\"plan_id\":\"$pid\"}"; else req POST /api/storage/apply "{\"plan_id\":\"$pid\",\"kinds\":$1}"; fi
  eq "apply $1" "$CODE" 202
  eq "apply $1 job" "$(wait_job "$(jqb .job_id)")" done
  wait_ops
}
verify() { # depth
  req POST /api/storage/verify "{\"depth\":\"$1\"}"
  eq "verify $1 start" "$CODE" 202
  eq "verify $1 state" "$(wait_job "$(jqb .job_id)")" done
}
last_detail() { db "SELECT detail FROM verify_findings WHERE run_id = (SELECT max(id) FROM verify_runs) AND finding = 'sidecar_stale' LIMIT 1"; }

start
wait_ops
# Promote A to picked (writes picked/Trip/a.jpg.okp) and label B on working (writes working/Trip/b.jpg.okp)
req POST /api/assets/marks "{\"ids\":[$A],\"flag\":\"pick\"}"
eq "pick A" "$CODE" 200
req POST /api/assets/marks "{\"ids\":[$B],\"label\":\"red\"}"
eq "mark B" "$CODE" 200
apply -
eq "A on picked" "$(db "SELECT tier || ':' || meta_rev || ':' || sidecar_rev_stored FROM assets WHERE id = $A")" "picked:1:1"
eq "B on working" "$(db "SELECT tier || ':' || meta_rev || ':' || sidecar_rev_stored FROM assets WHERE id = $B")" "working:1:1"

# ---- 1. Clean deep verify with valid sidecars on both okdisk:// tiers ---------------------------
verify deep
eq "clean deep: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,0'
eq "clean deep: hashed both" "$(jqb '.job.result.bytes_hashed > 0')" true
grep -q "Bad file descriptor" "$S/d.err" && fail "EBADF logged during verify" || pass
grep -q '"op": "file".*"share": "P1".*"rel": "Trip/a.jpg.okp".*library='"$LIB" "$S/fix.log" && pass || fail "picked sidecar not read with identity"
grep -q '"op": "file".*"share": "W1".*"rel": "Trip/b.jpg.okp".*library='"$LIB" "$S/fix.log" && pass || fail "working sidecar not read with identity"

# ---- 2. Missing sidecar on non-default asset -> sidecar_stale, complete:true --------------------
eq "remove picked sidecar" "$(okd_rm P1 picked Trip/a.jpg.okp)" 204
verify quick
eq "missing sidecar: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "missing sidecar: detail" "$(last_detail)" "no sidecar beside the original"
eq "missing sidecar: rev marked stale" "$(db "SELECT sidecar_rev_stored FROM assets WHERE id = $A")" 0
apply '["sidecar_put"]'
verify deep
eq "after repair: clean & complete" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,0'

# ---- 3. Invalid JSON sidecar -> sidecar_stale (invalid), complete:true --------------------------
eq "put invalid json" "$(okd_replace P1 picked Trip/a.jpg.okp '{broken')" 204
verify quick
eq "invalid json: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "invalid json: detail" "$(last_detail)" "the sidecar is invalid"
apply '["sidecar_put"]'

# ---- 4. Sidecar with wrong asset SHA-256 -> sidecar_stale (other_file), complete:true -----------
OTHER_SC="{\"format\":\"okphotos-sidecar\",\"version\":1,\"sha256\":\"$SHAB\",\"size\":25,\"name\":\"a.jpg\",\"meta_rev\":1,\"marks\":{\"rating\":0,\"flag\":\"pick\",\"label\":\"none\"},\"keywords\":[],\"edit_rev\":0,\"edit\":null,\"imported_at\":\"2026-12-16T10:00:00Z\",\"written_at\":\"2026-12-16T10:00:00Z\"}"
eq "put other_file sidecar" "$(okd_replace P1 picked Trip/a.jpg.okp "$OTHER_SC")" 204
verify quick
eq "other_file: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "other_file: detail" "$(last_detail)" "the sidecar is other_file"
apply '["sidecar_put"]'

# ---- 5. Stale meta_rev in valid sidecar -> sidecar_stale, complete:true -------------------------
OLDREV_SC="{\"format\":\"okphotos-sidecar\",\"version\":1,\"sha256\":\"$SHAA\",\"size\":25,\"name\":\"a.jpg\",\"meta_rev\":99,\"marks\":{\"rating\":0,\"flag\":\"pick\",\"label\":\"none\"},\"keywords\":[],\"edit_rev\":0,\"edit\":null,\"imported_at\":\"2026-12-16T10:00:00Z\",\"written_at\":\"2026-12-16T10:00:00Z\"}"
eq "put stale rev sidecar" "$(okd_replace P1 picked Trip/a.jpg.okp "$OLDREV_SC")" 204
verify quick
eq "stale rev: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "stale rev: detail" "$(last_detail)" "the sidecar has revision 99, the catalog 1"
apply '["sidecar_put"]'

# ---- 6. Newer sidecar format (version 2) -> skipped, never rewritten ----------------------------
eq "put v2 sidecar" "$(okd_replace W1 working Trip/b.jpg.okp '{"format":"okphotos-sidecar","version":2}')" 204
verify quick
eq "newer version: skipped & complete" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,0'
eq "newer version: rev untouched" "$(db "SELECT sidecar_rev_stored FROM assets WHERE id = $B")" 1
# restore valid sidecar on B
db "UPDATE assets SET sidecar_rev_stored = 0 WHERE id = $B;" >/dev/null
apply '["sidecar_put"]'

# ---- 7. Transport SHA-256 mismatch (bad X-Content-SHA256) -> unreadable/stale, never trusted ----
eq "put badsha trigger" "$(okd_replace P1 picked Trip/a.jpg.okp '__FAULT_BADSHA__')" 204
verify quick
eq "bad transport sha: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "bad transport sha: detail" "$(last_detail)" "the sidecar is unreadable"
apply '["sidecar_put"]'

# ---- 8. Oversized sidecar (> 4 MiB) -> unreadable/stale, complete:true --------------------------
eq "put big trigger" "$(okd_replace P1 picked Trip/a.jpg.okp '__FAULT_BIG__')" 204
verify quick
eq "oversized: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1'
eq "oversized: detail" "$(last_detail)" "the sidecar is unreadable"
apply '["sidecar_put"]'

# ---- 9. IO error, truncated body, and offline/identity error -> unreadable:1, complete:false ----
for kind in __FAULT_IO__ __FAULT_SHORT__ __FAULT_OFFLINE__; do
  eq "put $kind trigger" "$(okd_replace P1 picked Trip/a.jpg.okp "$kind")" 204
  verify quick
  eq "$kind: complete/unreadable/stale" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.findings.sidecar_stale] | @csv')" 'false,1,0'
  eq "$kind: rev untouched (not marked stale)" "$(db "SELECT sidecar_rev_stored FROM assets WHERE id = $A")" 1
done
# Restore valid sidecar for A (put back matching JSON)
GOOD_A="{\"format\":\"okphotos-sidecar\",\"version\":1,\"sha256\":\"$SHAA\",\"size\":25,\"name\":\"a.jpg\",\"meta_rev\":1,\"marks\":{\"rating\":0,\"flag\":\"pick\",\"label\":\"none\"},\"keywords\":[],\"edit_rev\":0,\"edit\":null,\"imported_at\":\"2026-12-16T10:00:00Z\",\"written_at\":\"2026-12-16T10:00:00Z\"}"
eq "restore A sidecar" "$(okd_replace P1 picked Trip/a.jpg.okp "$GOOD_A")" 204

# ---- 10. After-restore reconcile takes newer sidecar from okdisk:// and clears hold -------------
NEWER_B="{\"format\":\"okphotos-sidecar\",\"version\":1,\"sha256\":\"$SHAB\",\"size\":24,\"name\":\"b.jpg\",\"meta_rev\":7,\"marks\":{\"rating\":5,\"flag\":\"none\",\"label\":\"green\"},\"keywords\":[\"Kyoto\"],\"edit_rev\":0,\"edit\":null,\"imported_at\":\"2026-12-16T10:00:00Z\",\"written_at\":\"2026-12-16T10:00:00Z\"}"
eq "put newer B sidecar" "$(okd_replace W1 working Trip/b.jpg.okp "$NEWER_B")" 204
LASTRUN=$(db "SELECT ifnull(max(id), 0) FROM verify_runs")
db "INSERT OR REPLACE INTO settings(key, value) VALUES('restore.reconcile_needed', json_object('snapshot','s1','restored_at','2026-12-16T10:00:00Z','baseline',json_object('ops',(SELECT ifnull(max(id),0) FROM ops),'imports',0,'verify_runs',$LASTRUN,'assets',(SELECT ifnull(max(id),0) FROM assets))));" >/dev/null
verify deep
eq "restore reconcile: complete/unreadable/applied" "$(jqb '[.job.result.complete, .job.result.unreadable, .job.result.sidecars_applied, .job.result.findings.sidecar_stale] | @csv')" 'true,0,1,0'
eq "restore reconcile: B updated from okdisk sidecar" "$(db "SELECT rating || ':' || label || ':' || meta_rev || ':' || sidecar_rev_stored FROM assets WHERE id = $B")" "5:green:7:7"
eq "restore reconcile: keyword applied" "$(db "SELECT k.name FROM keywords k JOIN asset_keywords ak ON ak.keyword_id = k.id WHERE ak.asset_id = $B")" "Kyoto"
eq "restore reconcile: hold cleared" "$(db "SELECT count(*) FROM settings WHERE key = 'restore.reconcile_needed'")" 0

stop
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations: $(grep violation "$S/fix.log" | head -3)" || pass
eq "integrity_check" "$(db 'PRAGMA integrity_check')" ok
eq "foreign_key_check" "$(db 'PRAGMA foreign_key_check' | wc -l)" 0

echo "state_verify_okdisk.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || { [ "${KEEP:-0}" = 1 ] || tail -30 "$S/d.err" >&2; exit 1; }
exit 0
