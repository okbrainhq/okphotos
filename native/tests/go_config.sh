#!/bin/bash
# native/tests/go_config.sh - config.json as the authority for roots and settings of a served Go
# library (okphotos-native --state ... [--okdisk URI], native/EXISTING.md "Roots and settings").
#
#   BIN=/abs/build/okphotos-native sh native/tests/go_config.sh   (from the repository root;
#                                                                 `make native-check` does this)
#
# No Go here: the Go tree is written as okphotosd writes it (as native/tests/state.sh), around a
# catalog made by `$BIN init`. A private OKDisk v1 fixture (the stdlib python3 server of
# native/tests/okdisk_client.sh, in-memory shares) listens on numeric 127.0.0.1 only. Checks:
# GET/PUT /api/settings write config.json byte for byte as json.MarshalIndent and mirror the
# catalog copies; invalid or unknown settings and damaged files change nothing; roots are
# checked live by marker (online, offline, foreign); PUT /api/storage/roots validates, refuses
# foreign/missing markers, writes markers only with create_markers; okdisk:// roots are used only
# when the operator authorized the endpoint (--okdisk) and then by marker over OKDisk; probes of
# a local and an okdisk root; restart keeps everything; native --root is untouched by --okdisk.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "go_config.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "go_config.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "go_config.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-goconfig-test.XXXXXX") || exit 1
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
grep -q 'serve_forever' "$S/fixture.py" || { echo "go_config.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "go_config.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac
OKD="okdisk://127.0.0.1:$OKP"

# ---- a Go tree (as state.sh) --------------------------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "go_config.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

marker() { # DIR ROLE [LIBRARY_ID]
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "${3:-$LIB}" "$2" >"$1/.okphotos/root.json"
}

# config.json exactly as json.MarshalIndent(config.File, "", "  ") + "\n" writes it.
# gofile T WORKING PICKED BACKUP [PREVIEWS] with SETTINGS_VERIFY/SETTINGS_IDLE overrides.
gofile() {
  local w=$2 p=$3 b=$4 v=${5-}
  q() { if [ -z "$1" ]; then printf 'null'; else printf '"%s"' "$1"; fi; }
  {
    printf '{\n  "version": 1,\n  "roots": {\n'
    printf '    "working": %s,\n    "picked": %s,\n    "backup": %s' "$(q "$w")" "$(q "$p")" "$(q "$b")"
    [ -n "$v" ] && printf ',\n    "previews": %s' "$(q "$v")"
    printf '\n  },\n  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n'
    printf '      "idle_minutes": %s\n    },\n    "auto_demote": false,\n    "verify": "%s",\n' "${SETTINGS_IDLE:-15}" "${SETTINGS_VERIFY:-hash}"
    printf '    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n    "cache": {\n      "originals_cap_bytes": 0,\n'
    printf '      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n      "proxies_cap_bytes": 1000000000,\n'
    printf '      "inbox_min_free_bytes": 20000000000\n    },\n    "backup": {\n      "schedule": {\n        "mode": "daily",\n'
    printf '        "at": "03:00",\n        "interval_minutes": null,\n        "after_apply": false\n      },\n'
    printf '      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n      }\n    },\n'
    printf '    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
  }
}

mkgo() { # T
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" \
    "$t/working" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '$t/picked'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  gofile "$t" "$t/working" "$t/picked" "$t/backup" >"$t/state/config.json"
  chmod 600 "$t/state/config.json"
}

URL=
start() { # ARGS...
  "$BIN" "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null &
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
req() { # METHOD PATH [BODY] -> $S/body, CODE
  local m=$1 p=$2
  shift 2
  if [ $# -gt 0 ]; then
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$m" -H 'Content-Type: application/json' \
      -H 'X-OKPhotos: 1' -H "Origin: ${URL%/}" --data-binary "$1" "${URL%/}$p")
  else
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$m" -H "Origin: ${URL%/}" "${URL%/}$p")
  fi
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
wait_job() { # JOB_ID -> state
  local st=
  for _ in $(seq 150); do
    st=$(curl -sS --noproxy '*' "${URL%/}/api/jobs/$1" | jq -r '.job.state // .state // empty' 2>/dev/null)
    case "$st" in done | failed | cancelled | succeeded | error) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
setting() { sqlite3 "$T/state/catalog/okphotos.db" "SELECT value FROM settings WHERE key = '$1'"; }

T="$S/go"
mkgo "$T"
ORIG_CFG=$(cat "$T/state/config.json")

# ---- settings -----------------------------------------------------------------------------------
start --state "$T/state" --cache "$T/cache" || exit 1
req GET /api/settings
eq "GET settings status" "$CODE" 200
eq "GET settings verify" "$(jqb .verify)" hash
eq "GET settings key order" "$(jq -c 'keys_unsorted' "$S/body")" '["apply","auto_demote","verify","transfers_per_root","watchdog_seconds","cache","backup","deep_verify"]'
eq "config untouched by reads" "$(cat "$T/state/config.json")" "$ORIG_CFG"

req PUT /api/settings '{"verify":"bogus"}'
eq "PUT bad verify" "$CODE" 400
eq "PUT bad verify param" "$(jqb .param)" verify
req PUT /api/settings '{"nope":1}'
eq "PUT unknown key" "$CODE/$(jqb .param)" 400/nope
req PUT /api/settings '{"apply":5}'
eq "PUT object as scalar" "$CODE/$(jqb .param)" 400/apply
req PUT /api/settings '{"apply":{"idle_minutes":0}}'
eq "PUT out of range" "$CODE/$(jqb .param)" 400/apply.idle_minutes
req PUT /api/settings '{"backup":{"schedule":{"mode":"interval"}}}'
eq "PUT interval without minutes" "$CODE/$(jqb .param)" 400/backup.schedule.interval_minutes
eq "refused PUTs leave config.json" "$(cat "$T/state/config.json")" "$ORIG_CFG"
eq "refused PUTs leave the catalog" "$(setting config)" ""

req PUT /api/settings '{"verify":"size","apply":{"idle_minutes":30}}'
eq "PUT settings" "$CODE" 200
eq "PUT settings body" "$(jqb '.verify + "/" + (.apply.idle_minutes|tostring) + "/" + .apply.policy')" size/30/manual
SETTINGS_VERIFY=size SETTINGS_IDLE=30 gofile "$T" "$T/working" "$T/picked" "$T/backup" >"$S/want.json"
cmp -s "$T/state/config.json" "$S/want.json" && pass || fail "config.json is not MarshalIndent bytes: $(diff "$S/want.json" "$T/state/config.json" | head -8)"
eq "config.json mode" "$(st_mode "$T/state/config.json")" 600
eq "no temp file left" "$(find "$T/state" -maxdepth 1 -name '.config.json.tmp-*' | wc -l)" 0
eq "catalog copy of settings" "$(setting config)" "$(jq -c . "$S/body")"
eq "catalog copy of root.working" "$(setting root.working)" "$T/working"
req GET /api/settings
eq "GET after PUT" "$(jqb .verify)" size

# ---- roots: GET ---------------------------------------------------------------------------------
req GET /api/storage/roots
eq "GET roots" "$CODE" 200
eq "GET roots library" "$(jqb .library_id)" "$LIB"
eq "GET roots states" "$(jqb '[.roots[].state] | join(",")')" online,online,online,unset
eq "GET roots marker" "$(jqb '.roots[0].marker.library_id')" "$LIB"
eq "GET roots free hint" "$(jqb '.roots[0].free_bytes_hint | type')" number

# ---- roots: PUT (local) -------------------------------------------------------------------------
B0=$(cat "$T/state/config.json")
mkdir -p "$T/w2" "$T/foreign"
marker "$T/foreign" working ffffffffffffffffffffffffffffffff
req PUT /api/storage/roots "{\"working\":\"$T/foreign\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT foreign" "$CODE/$(jqb '.error + ":" + (.roles|join(","))')" 409/root_foreign:working
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT missing marker" "$CODE/$(jqb '.error + ":" + (.roles|join(","))')" 409/marker_missing:working
[ ! -e "$T/w2/.okphotos" ] && pass || fail "a refused PUT wrote a marker"
req PUT /api/storage/roots "{\"working\":\"$T/nowhere\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT not found" "$CODE/$(jqb .reason)" 400/not_found
req PUT /api/storage/roots "{\"working\":\"$T/state/x\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT inside STATE" "$CODE/$(jqb .error)" 400/root_invalid
req PUT /api/storage/roots "{\"working\":\"$T/picked\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT overlapping roots" "$CODE/$(jqb .error)" 400/root_invalid
req PUT /api/storage/roots "{\"working\":\"relative\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT relative" "$CODE/$(jqb .reason)" 400/not_absolute
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"config_only\":true}"
eq "PUT config_only" "$CODE/$(jqb .error)" 409/library_exists
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\"}"
eq "PUT without backup" "$CODE/$(jqb .param)" 400/backup
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"x\":1}"
eq "PUT unknown field" "$CODE/$(jqb .param)" 400/x
eq "refused root PUTs leave config.json" "$(cat "$T/state/config.json")" "$B0"

req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"create_markers\":true}"
eq "PUT create_markers" "$CODE" 200
eq "PUT create_markers state" "$(jqb '.roots[0].state + ":" + .roots[0].path')" "online:$T/w2"
eq "new marker" "$(jq -r '.format + " " + .library_id + " " + .role' "$T/w2/.okphotos/root.json")" "okphotos-root $LIB working"
eq "old working marker untouched" "$(jq -r .library_id "$T/working/.okphotos/root.json")" "$LIB"
eq "config.json working" "$(jq -r .roots.working "$T/state/config.json")" "$T/w2"
eq "config.json settings kept" "$(jq -r .settings.verify "$T/state/config.json")" size
SETTINGS_VERIFY=size SETTINGS_IDLE=30 gofile "$T" "$T/w2" "$T/picked" "$T/backup" >"$S/want.json"
cmp -s "$T/state/config.json" "$S/want.json" && pass || fail "roots: config.json bytes: $(diff "$S/want.json" "$T/state/config.json" | head -6)"
eq "catalog root.working" "$(setting root.working)" "$T/w2"
PJ=$(jqb '.probe_jobs[0].job_id')
eq "probe job started" "$(jqb '.probe_jobs[0].role')" working
eq "local probe ok" "$(wait_job "$PJ")" done
req GET /api/storage/roots
eq "probe result" "$(jqb '.roots[0].probe.ok')" true
eq "probe steps" "$(jqb '[.roots[0].probe.steps[] | select(.ok) | .name] | join(",")')" mkdir,put_small,put_large,fetch_small,fetch_large,rename,remove,free_space
eq "probe left nothing" "$(find "$T/w2/.okphotos" -name 'probe-*' | wc -l)" 0

# Unsetting previews keeps it unset; a root that goes offline is reported live.
mv "$T/picked" "$T/picked.away"
req GET /api/storage/roots
eq "offline live" "$(jqb '.roots[1].state + ":" + .roots[1].error')" "offline:not found"
req POST /api/storage/roots/probe '{"role":"picked"}'
eq "probe offline" "$CODE/$(jqb .error)" 503/root_offline
mv "$T/picked.away" "$T/picked"
req POST /api/storage/roots/probe '{"role":"nope"}'
eq "probe bad role" "$CODE/$(jqb .param)" 400/role

# ---- okdisk: not authorized ---------------------------------------------------------------------
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Prev\"}"
eq "okdisk without --okdisk" "$CODE/$(jqb .reason)" 400/not_authorized
eq "nothing sent to the fixture" "$(grep -c Prev "$S/fix.log")" 0
stop

# A config.json that already names an okdisk root: served, reported offline, never contacted.
jq --arg u "$OKD/Prev" '.roots.previews = $u' "$T/state/config.json" >"$S/c.json"
# (rewrite as MarshalIndent: previews after backup)
SETTINGS_VERIFY=size SETTINGS_IDLE=30 gofile "$T" "$T/w2" "$T/picked" "$T/backup" "$OKD/Prev" >"$T/state/config.json"
start --state "$T/state" --cache "$T/cache" || exit 1
req GET /api/storage/roots
eq "unauthorized okdisk offline" "$(jqb '.roots[3].state')" offline
case "$(jqb '.roots[3].error')" in *authorized*) pass ;; *) fail "unauthorized okdisk error: $(jqb '.roots[3].error')" ;; esac
eq "unauthorized okdisk not contacted" "$(grep -c Prev "$S/fix.log")" 0
stop

# ---- okdisk: authorized -------------------------------------------------------------------------
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Prev" || exit 1
req GET /api/storage/roots
eq "authorized okdisk without marker" "$(jqb '.roots[3].state + ":" + .roots[3].error')" "offline:marker missing"
# Re-saving unchanged roots does not touch the okdisk marker.
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":null}"
eq "unset previews" "$CODE/$(jqb '.roots[3].state')" 200/unset
eq "config.json without previews" "$(jq -r '.roots | has("previews")' "$T/state/config.json")" false
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Prev\"}"
eq "okdisk missing marker" "$CODE/$(jqb '.error')" 409/marker_missing
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Other\"}"
eq "okdisk other share" "$CODE/$(jqb .reason)" 400/not_authorized
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Foreign\"}"
eq "okdisk foreign (unauthorized share)" "$CODE/$(jqb .reason)" 400/not_authorized
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Prev\",\"create_markers\":true}"
eq "okdisk create marker" "$CODE/$(jqb '.roots[3].state')" 200/online
eq "okdisk marker identity" "$(jqb '.roots[3].marker.library_id + " " + .roots[3].marker.role')" "$LIB previews"
PJ=$(jqb '.probe_jobs[] | select(.role == "previews") | .job_id')
eq "okdisk probe" "$(wait_job "$PJ")" done
req GET /api/storage/roots
eq "okdisk probe result" "$(jqb '.roots[3].probe.ok')" true
eq "config.json previews" "$(jq -r .roots.previews "$T/state/config.json")" "$OKD/Prev"
grep -q violation "$S/fix.log" && fail "fixture saw protocol violations: $(grep violation "$S/fix.log" | head -3)" || pass
stop

# A foreign marker on an authorized share is reported, never replaced.
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Foreign" --okdisk "$OKD/Prev" || exit 1
req PUT /api/storage/roots "{\"working\":\"$T/w2\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$OKD/Foreign\",\"create_markers\":true}"
eq "okdisk foreign" "$CODE/$(jqb '.error')" 409/root_foreign
eq "okdisk foreign keeps config" "$(jq -r .roots.previews "$T/state/config.json")" "$OKD/Prev"
stop

# ---- backup to the config.json backup root ------------------------------------------------------
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Prev" || exit 1
SNAP0=$(ls -A "$T/state/snapshots" | wc -l)
req POST /api/backup/run '{}'
eq "backup run" "$CODE" 202
eq "backup job" "$(wait_job "$(jqb .job_id)")" done
SN=$(ls "$T/backup/catalog" | grep -E '^okphotos-[0-9]{8}T[0-9]{6}Z\.db\.gz$' | head -1)
[ -n "$SN" ] && pass || fail "no snapshot in the backup root: $(ls -la "$T/backup/catalog" 2>&1)"
eq "manifest" "$(jq -r '.format + " " + .library_id + " " + .snapshot' "$T/backup/catalog/latest.json")" "okphotos-backup $LIB $SN"
eq "manifest sha256" "$(jq -r .sha256 "$T/backup/catalog/latest.json")" "$(sha256sum "$T/backup/catalog/$SN" | cut -c1-64)"
gunzip -c "$T/backup/catalog/$SN" >"$S/snap.db"
eq "snapshot library_id" "$(sqlite3 "$S/snap.db" "SELECT value FROM settings WHERE key = 'library_id'")" "$LIB"
eq "snapshot integrity" "$(sqlite3 "$S/snap.db" 'PRAGMA integrity_check')" ok
eq "snapshot carries config.json settings" "$(sqlite3 "$S/snap.db" "SELECT value FROM settings WHERE key = 'config'" | jq -r .verify)" size
eq "backups row" "$(setting library_id >/dev/null; sqlite3 "$T/state/catalog/okphotos.db" "SELECT state FROM backups WHERE name = '$SN'")" ok
eq "STATE/snapshots untouched" "$(ls -A "$T/state/snapshots" | wc -l)" "$SNAP0"
req GET /api/backup/snapshots
eq "snapshots list" "$CODE" 200
grep -q "$SN" "$S/body" && pass || fail "snapshot not listed: $(head -c 300 "$S/body")"
req POST /api/backup/restore "{\"snapshot\":\"$SN\"}"
eq "restore of a Go library needs replace" "$CODE/$(jqb .error)" 409/library_exists
mv "$T/backup" "$T/backup.away"
req POST /api/backup/run '{}'
J=$(jqb .job_id)
[ "$CODE" = 202 ] && eq "backup root offline" "$(wait_job "$J")" failed || eq "backup root offline (refused)" "$CODE" 503
mv "$T/backup.away" "$T/backup"
stop

# ---- restart, damage, flags ---------------------------------------------------------------------
start --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Prev" || exit 1
req GET /api/settings
eq "settings after restart" "$(jqb .verify)/$(jqb .apply.idle_minutes)" size/30
req GET /api/storage/roots
eq "roots after restart" "$(jqb '[.roots[].state] | join(",")')" online,online,online,online
stop
cp "$T/state/config.json" "$S/good.json"
jq '.settings.verify = "md5"' "$S/good.json" >"$T/state/config.json"
before=$(sha256sum <"$T/state/config.json")
timeout 20 "$BIN" --state "$T/state" --cache "$T/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
eq "damaged config refused" "$?" 1
eq "damaged config untouched" "$(sha256sum <"$T/state/config.json")" "$before"
cp "$S/good.json" "$T/state/config.json"
timeout 5 "$BIN" --state "$T/state" --cache "$T/cache" --okdisk "okdisk://example.org/Share" --port 0 >/dev/null 2>"$S/r.err" </dev/null
eq "--okdisk DNS name refused" "$?" 1
grep -q numeric "$S/r.err" && pass || fail "--okdisk DNS message: $(cat "$S/r.err")"
timeout 5 "$BIN" --root "$S/tpl" --okdisk "$OKD/Prev" --port 0 >/dev/null 2>"$S/r.err" </dev/null
eq "--okdisk with --root" "$?" 2
eq "only 127.0.0.1 in the fixture log" "$(jq -r '.peer // empty' "$S/fix.log" | sort -u | grep -vc '^127\.0\.0\.1$')" 0

echo "go_config.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
