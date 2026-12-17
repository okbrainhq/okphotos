#!/bin/bash
# native/tests/go_strict.sh - config.json of a served Go library is read as strictly as
# okphotosd's config.Open, and the temp directory is checked as config.CheckTempDir.
#
#   BIN=/abs/build/okphotos-native [OKPHOTOSD=/abs/okphotosd] bash native/tests/go_strict.sh
#
# Fresh isolated trees under a private temp directory; the OKDisk v1 fixture of
# native/tests/okdisk_client.sh listens on numeric 127.0.0.1 only. Checks:
#   - integers outside int64 and strings with an escaped NUL (\u0000) are refused, never clamped
#     or cut; okdisk:// roots overlap by decoded endpoint (lowercase host / canonical IP, default
#     port 8773) and by whole share components, not by text; an invalid okdisk host is refused.
#     A refused file is left byte for byte (and the catalog too).
#   - PUT /api/storage/roots and PUT /api/settings refuse the same, and change nothing.
#   - config.json temp_dir that is missing or not writable is not used and never created (the
#     default CACHE/tmp serves); a configured temp directory removed later is not re-created
#     by a backup.
# With OKPHOTOSD (a real okphotosd), every config variant is also given to okphotosd, which must
# accept or refuse it the same, and okphotosd reopens the library after the native daemon wrote
# config.json.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
GOD=${OKPHOTOSD:-}
[ -x "$BIN" ] || { echo "go_strict.sh: $BIN is not executable" >&2; exit 1; }
[ -z "$GOD" ] || [ -x "$GOD" ] || { echo "go_strict.sh: $GOD is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "go_strict.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/okdisk_client.sh ] || { echo "go_strict.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-gostrict-test.XXXXXX") || exit 1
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
export no_proxy='*' NO_PROXY='*' http_proxy= HTTP_PROXY= https_proxy= HTTPS_PROXY= all_proxy= ALL_PROXY=
export GOPROXY=off GOTOOLCHAIN=local
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

# ---- the OKDisk fixture (numeric 127.0.0.1, ephemeral port) -----------------------------------
awk '/^cat > "\$W\/fixture.py" <<.PYEOF.$/ {on=1; next} /^PYEOF$/ {if (on) exit} on' native/tests/okdisk_client.sh >"$S/fixture.py"
grep -q 'serve_forever' "$S/fixture.py" || { echo "go_strict.sh: cannot extract the OKDisk fixture" >&2; exit 1; }
: >"$S/fix.log"
python3 -I "$S/fixture.py" "$S/fix.log" >"$S/fix.port" 2>"$S/fix.err" &
FIX=$!
for _ in $(seq 200); do [ -s "$S/fix.port" ] && break; sleep 0.05; done
OKP=$(head -1 "$S/fix.port")
case "$OKP" in [0-9]*) ;; *) echo "go_strict.sh: fixture did not start: $(cat "$S/fix.err")" >&2; exit 1 ;; esac

# ---- a Go tree, written as okphotosd writes it (as go_config.sh) -------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "go_strict.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")
marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "${LIBID:-$LIB}" "$2" >"$1/.okphotos/root.json"
}
gofile() { # WORKING PICKED BACKUP (json.MarshalIndent(config.File) + "\n")
  printf '{\n  "version": 1,\n  "roots": {\n    "working": "%s",\n    "picked": "%s",\n    "backup": "%s"\n  },\n' "$1" "$2" "$3"
  printf '  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n      "idle_minutes": 15\n    },\n'
  printf '    "auto_demote": false,\n    "verify": "hash",\n    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n'
  printf '    "cache": {\n      "originals_cap_bytes": 0,\n      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n'
  printf '      "proxies_cap_bytes": 1000000000,\n      "inbox_min_free_bytes": 20000000000\n    },\n'
  printf '    "backup": {\n      "schedule": {\n        "mode": "daily",\n        "at": "03:00",\n        "interval_minutes": null,\n'
  printf '        "after_apply": false\n      },\n      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n'
  printf '      }\n    },\n    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
}
mkgo() { # T
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" \
    "$t/working" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '$t/picked'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  gofile "$t/working" "$t/picked" "$t/backup" >"$t/state/config.json"
  chmod 600 "$t/state/config.json"
}

URL=
start() { # KIND ARGS... (KIND native|go)
  local kind=$1
  shift
  "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 200); do
    if [ "$kind" = go ]; then URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$S/d.out" "$S/d.err" 2>/dev/null | head -1)
    else URL=$(head -n1 "$S/d.out" 2>/dev/null); fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  wait "$SERVER" 2>/dev/null
  SERVER=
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
  else
    CODE=$(curl -sS --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$m" -H "Origin: ${URL%/}" "${URL%/}$p")
  fi
}
jqb() { jq -r "$1" "$S/body" 2>/dev/null; }
wait_job() { # ID -> state
  local st=
  for _ in $(seq 300); do
    st=$(curl -sS --noproxy '*' "${URL%/}/api/jobs/$1" | jq -r '.job.state // .state // empty' 2>/dev/null)
    case "$st" in done | failed | cancelled) break ;; esac
    sleep 0.1
  done
  echo "$st"
}
sums() { sha256sum "$1/state/config.json" "$1/state/catalog/okphotos.db" | cut -c1-64 | tr '\n' ' '; }

# A config variant: python3 edits the text of config.json (replace FROM by TO once; TO may
# carry JSON escapes such as \u0000 literally).
variant() { # T FROM TO
  python3 -I - "$1/state/config.json" "$2" "$3" <<'EOF'
import sys
p, a, b = sys.argv[1:4]
s = open(p).read()
assert a in s, a
open(p, "w").write(s.replace(a, b, 1))
EOF
}

# try KIND T -> "ok" (served) or "refused" (exited); a served daemon is stopped again.
try() {
  local kind=$1 t=$2
  if [ "$kind" = go ]; then start go "$GOD" --state "$t/state" --cache "$t/cache"
  else start native "$BIN" --state "$t/state" --cache "$t/cache"; fi
  if [ -n "$SERVER" ]; then stop; echo ok; else echo refused; fi
}

# ---- 1. config variants: native (and okphotosd) accept or refuse -------------------------------
# name | from | to [| from2 | to2] | expected
T0="$S/t0"
mkgo "$T0"
cp "$T0/state/config.json" "$S/base.json"
P="\"picked\": \"$T0/picked\""
B="\"backup\": \"$T0/backup\""
VARIANTS=(
  "int64 max|\"originals_cap_bytes\": 0|\"originals_cap_bytes\": 9223372036854775807|ok"
  "int64 overflow|\"originals_cap_bytes\": 0|\"originals_cap_bytes\": 9223372036854775808|refused"
  "huge integer|\"previews_cap_bytes\": 1000000000|\"previews_cap_bytes\": 100000000000000000000000|refused"
  "int64 underflow|\"embedded_cap_bytes\": 0|\"embedded_cap_bytes\": -9223372036854775809|refused"
  "fraction|\"idle_minutes\": 15|\"idle_minutes\": 15.0|refused"
  "exponent|\"idle_minutes\": 15|\"idle_minutes\": 1e1|refused"
  "NUL in policy|\"policy\": \"manual\"|\"policy\": \"manual\\u0000x\"|refused"
  "NUL in at|\"at\": \"02:00\"|\"at\": \"02:00\\u0000\"|refused"
  "NUL in working|\"working\": \"$T0/working\"|\"working\": \"$T0/working\\u0000/x\"|refused"
  "NUL in temp_dir|\"settings\": {|\"temp_dir\": \"$S/tmpx\\u0000\", \"settings\": {|refused"
  "okdisk default port overlap|$P|\"picked\": \"okdisk://127.0.0.1/Ph\"|$B|\"backup\": \"okdisk://127.0.0.1:8773/Ph/sub\"|refused"
  "okdisk escaped share equal|$P|\"picked\": \"okdisk://127.0.0.1:9/Ph\"|$B|\"backup\": \"okdisk://127.0.0.1:9/P%68\"|refused"
  "okdisk port leading zero|$P|\"picked\": \"okdisk://127.0.0.1:9/Ph\"|$B|\"backup\": \"okdisk://127.0.0.1:0009/Ph\"|refused"
  "okdisk IPv6 canonical|$P|\"picked\": \"okdisk://[::1]/A\"|$B|\"backup\": \"okdisk://[0:0:0:0:0:0:0:1]:8773/A/b\"|refused"
  "okdisk IPv4-mapped|$P|\"picked\": \"okdisk://[::ffff:127.0.0.1]/A\"|$B|\"backup\": \"okdisk://127.0.0.1/A\"|refused"
  "okdisk share prefix only|$P|\"picked\": \"okdisk://127.0.0.1/Ph\"|$B|\"backup\": \"okdisk://127.0.0.1/PhX\"|ok"
  "okdisk other port|$P|\"picked\": \"okdisk://127.0.0.1:1/Ph\"|$B|\"backup\": \"okdisk://127.0.0.1:2/Ph\"|ok"
  "okdisk bad host label|$P|\"picked\": \"okdisk://-bad/Ph\"|refused"
  "okdisk port 0|$P|\"picked\": \"okdisk://127.0.0.1:0/Ph\"|refused"
)
for v in "${VARIANTS[@]}"; do
  IFS='|' read -r name from to f2 t2 want <<<"$v"
  [ -z "$want" ] && { want=$f2; f2=; }
  cp "$S/base.json" "$T0/state/config.json"
  variant "$T0" "$from" "$to"
  [ -n "$f2" ] && variant "$T0" "$f2" "$t2"
  before=$(sums "$T0")
  got=$(try native "$T0")
  eq "native: $name" "$got" "$want"
  if [ "$want" = refused ]; then
    eq "native: $name leaves config.json and the catalog" "$(sums "$T0")" "$before"
    grep -q 'config.json' "$S/d.err" && pass || fail "native: $name: no config.json message: $(tail -2 "$S/d.err")"
  fi
  if [ -n "$GOD" ]; then
    rm -rf "$T0/cache/tmp"
    got=$(try go "$T0")
    eq "okphotosd: $name" "$got" "$want"
    [ "$want" = refused ] && eq "okphotosd: $name leaves config.json" "$(sha256sum <"$T0/state/config.json" | cut -c1-64)" "${before%% *}"
  fi
done

# ---- 2. the API refuses the same and changes nothing -------------------------------------------
T="$S/t1"
mkgo "$T"
OKD="okdisk://127.0.0.1:$OKP"
start native "$BIN" --state "$T/state" --cache "$T/cache" --okdisk "$OKD/Ph" || fail "start native: $(cat "$S/d.err")"
before=$(sums "$T")
req PUT /api/storage/roots "{\"working\":\"$T/working\\u0000/x\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT roots NUL" "$CODE/$(jqb '.error + ":" + .param + ":" + .reason')" 400/root_invalid:working:not_absolute
req PUT /api/storage/roots "{\"working\":\"$T/working\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\",\"previews\":\"$T/x\\u0000\"}"
eq "PUT roots NUL previews" "$CODE/$(jqb '.param + ":" + .reason')" 400/previews:not_absolute
req PUT /api/storage/roots "{\"working\\u0000\":\"$T/working\",\"picked\":\"$T/picked\",\"backup\":\"$T/backup\"}"
eq "PUT roots NUL key" "$CODE/$(jqb .error)" 400/bad_request
# Same share, written two ways (escaped, leading-zero port): an overlap, before any marker check.
req PUT /api/storage/roots "{\"working\":\"$T/working\",\"picked\":\"$OKD/Ph\",\"backup\":\"okdisk://127.0.0.1:0$OKP/P%68\"}"
eq "PUT roots okdisk same share" "$CODE/$(jqb '.error + ":" + .param + ":" + .reason')" 400/root_invalid:backup:overlap
req PUT /api/storage/roots "{\"working\":\"$T/working\",\"picked\":\"$OKD/Ph\",\"backup\":\"$OKD/Ph/sub\"}"
eq "PUT roots okdisk nested share" "$CODE/$(jqb .reason)" 400/overlap
req PUT /api/settings '{"cache":{"originals_cap_bytes":9223372036854775808}}'
eq "PUT settings int64 overflow" "$CODE/$(jqb .param)" 400/cache.originals_cap_bytes
req PUT /api/settings '{"apply":{"policy":"manual\u0000"}}'
eq "PUT settings NUL" "$CODE/$(jqb .param)" 400/apply.policy
eq "refused PUTs leave config.json and the catalog" "$(sums "$T")" "$before"
req PUT /api/settings '{"cache":{"originals_cap_bytes":9223372036854775807}}'
eq "PUT settings int64 max" "$CODE/$(jqb .cache.originals_cap_bytes)" 200/9223372036854775807
eq "int64 max in config.json" "$(grep -c '"originals_cap_bytes": 9223372036854775807,' "$T/state/config.json")" 1
stop

# ---- 3. temp_dir: checked as CheckTempDir, never created ---------------------------------------
cfg_temp() { # T DIR
  cp "$S/base.json" "$1/state/config.json"
  sed_i "s|^  \"roots\": {|  \"roots\": {|; s|$T0|$1|g" "$1/state/config.json"
  variant "$1" '  }
}' "  },
  \"temp_dir\": \"$2\"
}"
}
T="$S/t2"
mkgo "$T"
cfg_temp "$T" "$S/ext-missing"
start native "$BIN" --state "$T/state" --cache "$T/cache" || fail "temp missing: start: $(cat "$S/d.err")"
grep -q "temp_dir unavailable ($S/ext-missing does not exist); falling back to $T/cache/tmp" "$S/d.err" && pass ||
  fail "temp missing: no fallback: $(grep temp "$S/d.err")"
grep -q "temp $T/cache/tmp (default" "$S/d.err" && pass || fail "temp missing: not the default: $(grep temp "$S/d.err")"
req POST /api/backup/run '{}'
eq "backup with fallback temp" "$CODE/$(wait_job "$(jqb .job_id)")" 202/done
eq "missing temp_dir not created" "$(test -e "$S/ext-missing" && echo yes || echo no)" no
stop

mkdir -m 500 "$S/ext-ro"
cfg_temp "$T" "$S/ext-ro"
start native "$BIN" --state "$T/state" --cache "$T/cache" || fail "temp read-only: start: $(cat "$S/d.err")"
grep -q "temp_dir unavailable ($S/ext-ro is not writable" "$S/d.err" && pass || fail "temp read-only: no fallback: $(grep temp "$S/d.err")"
stop
eq "read-only temp untouched" "$(find "$S/ext-ro" -mindepth 1 | wc -l)" 0

mkdir -m 700 "$S/ext"
cfg_temp "$T" "$S/ext"
start native "$BIN" --state "$T/state" --cache "$T/cache" || fail "temp ok: start: $(cat "$S/d.err")"
grep -q "temp $S/ext (config)" "$S/d.err" && pass || fail "temp ok: not from config: $(grep temp "$S/d.err")"
eq "no probe file left" "$(find "$S/ext" -mindepth 1 | wc -l)" 0
rmdir "$S/ext"
req POST /api/backup/run '{}'
eq "backup without the configured temp" "$CODE/$(wait_job "$(jqb .job_id)")" 202/failed
eq "configured temp not re-created" "$(test -e "$S/ext" && echo yes || echo no)" no
mkdir -m 700 "$S/ext"
req POST /api/backup/run '{}'
eq "backup with the configured temp" "$CODE/$(wait_job "$(jqb .job_id)")" 202/done
eq "staging below the configured temp" "$(test -d "$S/ext/okphotos-native-backup" && echo yes || echo no)" yes
stop

# ---- 4. okphotosd reopens what the native daemon wrote -----------------------------------------
if [ -n "$GOD" ]; then
  G="$S/g"
  mkdir -m 700 "$G" "$G/working" "$G/picked" "$G/backup"
  start go "$GOD" --state "$G/state" --cache "$G/cache" || fail "okphotosd new library: $(tail -3 "$S/d.err")"
  req PUT /api/storage/roots "{\"working\":\"$G/working\",\"picked\":\"$G/picked\",\"backup\":\"$G/backup\",\"create_markers\":true}"
  eq "okphotosd: roots" "$CODE" 200
  for j in $(jqb '.probe_jobs[].job_id'); do wait_job "$j" >/dev/null; done
  stop
  start native "$BIN" --state "$G/state" --cache "$G/cache" || fail "native on okphotosd library: $(cat "$S/d.err")"
  before=$(sums "$G")
  req PUT /api/settings '{"cache":{"originals_cap_bytes":9223372036854775808}}'
  eq "native on Go: PUT overflow" "$CODE" 400
  req PUT /api/storage/roots "{\"working\":\"$G/working\\u0000\",\"picked\":\"$G/picked\",\"backup\":\"$G/backup\"}"
  eq "native on Go: PUT roots NUL" "$CODE/$(jqb .reason)" 400/not_absolute
  eq "native on Go: refusals change nothing" "$(sums "$G")" "$before"
  req PUT /api/settings '{"verify":"size","cache":{"proxies_cap_bytes":9223372036854775807}}'
  eq "native on Go: PUT settings" "$CODE" 200
  stop
  start go "$GOD" --state "$G/state" --cache "$G/cache" || fail "okphotosd reopen: $(tail -3 "$S/d.err")"
  req GET /api/settings
  eq "okphotosd reopen: settings" "$CODE/$(jqb '.verify + "/" + (.cache.proxies_cap_bytes|tostring)')" 200/size/9223372036854775807
  req GET /api/storage/roots
  eq "okphotosd reopen: roots" "$CODE/$(jqb '[.roots[].state] | join(",")')" 200/online,online,online,unset
  stop
  # A config.json refused by both is not rewritten by either.
  variant "$G" '"verify": "size"' '"verify": "size\u0000"'
  before=$(sha256sum <"$G/state/config.json")
  eq "native on Go: NUL config refused" "$(try native "$G")" refused
  eq "okphotosd: NUL config refused" "$(try go "$G")" refused
  eq "NUL config not rewritten" "$(sha256sum <"$G/state/config.json")" "$before"
else
  echo "go_strict.sh: OKPHOTOSD not set; okphotosd differential and reopen skipped"
fi

echo "go_strict.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
