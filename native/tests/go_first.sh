#!/bin/bash
# native/tests/go_first.sh - okphotosd's FIRST start by the native daemon on a new STATE
# (okphotos-native --state NEW --cache NEW, native/go_setup.h, native/EXISTING.md "First start").
#
#   BIN=/abs/build/okphotos-native sh native/tests/go_first.sh   (from the repository root;
#                                                               `make native-check` does this)
#
# No Go here (tests/backend/launch.sh switches between the real daemons). Checks: the files a
# first start makes (modes, config.json bytes as okphotosd writes its defaults), "library": null
# with the 409 no_library gate and the write guards, PUT /api/storage/roots config_only (folders
# only) and the library creation (catalog with every migration, library_id, markers, inbox,
# catalog copies), restart serves it strictly; an existing library's three marked folders save
# config only; refusals that write nothing (unknown STATE content, a half catalog directory, an
# older catalog, nested CACHE, no --cache, locked); Go-style flags; okdisk endpoints are opened
# only when granted (--okdisk / --okdisk-from-config), never for a request's new URI.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "go_first.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum python3 flock; do
  command -v "$t" >/dev/null || { echo "go_first.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "go_first.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-gofirst-test.XXXXXX") || exit 1
chmod 700 "$S"
SERVER= LISTEN= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  [ -n "$LISTEN" ] && kill "$LISTEN" 2>/dev/null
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
has() { if grep -q -- "$2" "$3"; then pass; else fail "$1: $3 lacks [$2]: $(tail -n 3 "$3")"; fi; }

manifest() { tree_manifest "$1" plain; }

URL=
start() { # ARGS... (a --port is added unless one is given)
  local port=0
  case " $* " in *" --port "* | *" -port "*) port= ;; esac
  "$BIN" "$@" ${port:+--port "$port"} >"$S/d.out" 2>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 100); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) URL=${URL%/}; return 0 ;; esac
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
refuse() { # NAME STATUS PATTERN TREE ARGS...
  local name=$1 want=$2 pat=$3 tree=$4 before after st
  shift 4
  before=$(manifest "$tree")
  timeout 20 "$BIN" "$@" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  st=$?
  after=$(manifest "$tree")
  eq "$name: exit status" "$st" "$want"
  has "$name: message" "$pat" "$S/r.err"
  [ ! -s "$S/r.out" ] && pass || fail "$name: printed a URL"
  [ "$before" = "$after" ] && pass || fail "$name: the tree changed: $(diff <(echo "$before") <(echo "$after") | head -5)"
}
get() { curl -s -o "$S/body" -w '%{http_code}' "$URL$1"; }
send() { # METHOD PATH BODY [extra curl args]
  local m=$1 p=$2 b=$3
  shift 3
  curl -s -o "$S/body" -w '%{http_code}' -X "$m" -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' "$@" --data-binary "$b" "$URL$p"
}
roots() { # W P B [extra json members]
  printf '{"working":"%s","picked":"%s","backup":"%s"%s}' "$1" "$2" "$3" "${4:-}"
}

# The bytes okphotosd's config.Open writes on its first start (json.MarshalIndent of
# config.Default(), inbox reserve max(1 GiB, min(free/4, 20 GB)) of STATE).
want_config() { # INBOX_RESERVE
  printf '{\n  "version": 1,\n  "roots": {\n    "working": null,\n    "picked": null,\n    "backup": null\n  },\n'
  printf '  "settings": {\n    "apply": {\n      "policy": "manual",\n      "at": "02:00",\n      "idle_minutes": 15\n    },\n'
  printf '    "auto_demote": false,\n    "verify": "hash",\n    "transfers_per_root": 2,\n    "watchdog_seconds": 30,\n'
  printf '    "cache": {\n      "originals_cap_bytes": 0,\n      "previews_cap_bytes": 1000000000,\n      "embedded_cap_bytes": 0,\n'
  printf '      "proxies_cap_bytes": 1000000000,\n      "inbox_min_free_bytes": %s\n    },\n' "$1"
  printf '    "backup": {\n      "schedule": {\n        "mode": "daily",\n        "at": "03:00",\n        "interval_minutes": null,\n'
  printf '        "after_apply": false\n      },\n      "retention": {\n        "daily": 7,\n        "weekly": 4,\n        "monthly": 12\n'
  printf '      }\n    },\n    "deep_verify": {\n      "mode": "off",\n      "at": "01:00",\n      "slice_minutes": 60\n    }\n  }\n}\n'
}
reserve_ok() { # VALUE STATE: within the formula for the free space around the start
  python3 -I - "$1" "$2" <<'EOF'
import os, sys
v, st = int(sys.argv[1]), os.statvfs(sys.argv[2])
free = st.f_bavail * (st.f_frsize or st.f_bsize)
want = max(1 << 30, min(free // 4, 20 * 10**9))
sys.exit(0 if abs(v - want) <= 64 << 20 else 1)
EOF
}

# ---- 1. a new STATE: okphotosd's first start ---------------------------------------------------
T="$S/t1"
mkdir -m 700 "$T"
mkdir -p "$T/w" "$T/p" "$T/b"
start --state "$T/state" --cache "$T/cache" || exit 1
has "first start logged" "first start: created okphotosd's layout" "$S/d.err"
for d in state cache state/jobs state/snapshots cache/thumbs cache/previews cache/originals cache/proxies cache/embedded cache/tmp; do
  eq "mode of $d" "$(st_type_mode "$T/$d")" "directory 700"
done
eq "lock" "$(st_type_mode "$T/state/lock") $(cat "$T/state/lock")" "regular file 600 $SERVER"
eq "config.json mode" "$(st_mode "$T/state/config.json")" "600"
[ ! -e "$T/state/catalog" ] && [ ! -e "$T/state/inbox" ] && pass || fail "a catalog or inbox was made before the library"
R=$(jq -r '.settings.cache.inbox_min_free_bytes' "$T/state/config.json")
reserve_ok "$R" "$T/state" && pass || fail "inbox reserve $R is not okphotosd's first-start value"
if cmp -s "$T/state/config.json" <(want_config "$R"); then pass; else fail "config.json bytes differ: $(diff "$T/state/config.json" <(want_config "$R") | head -5)"; fi
eq "status" "$(get /api/status) $(jq -c .library "$S/body")" "200 null"
eq "roots" "$(get /api/storage/roots) $(jq -c '[.library_id, [.roots[].state]]' "$S/body")" '200 [null,["unset","unset","unset","unset"]]'
eq "settings" "$(get /api/settings) $(jq -c .verify "$S/body")" '200 "hash"'
eq "jobs" "$(get /api/jobs)" "200"
eq "assets gate" "$(get /api/assets) $(jq -r .error "$S/body")" "409 no_library"
eq "folders gate" "$(get /api/folders) $(jq -r .error "$S/body")" "409 no_library"
eq "temp before the library" "$(get /api/storage/temp) $(jq -r .error "$S/body")" "503 unavailable"
eq "probe gate" "$(send POST /api/storage/roots/probe '{"role":"working"}') $(jq -r .error "$S/body")" "409 no_library"
eq "write without header" "$(curl -s -o /dev/null -w '%{http_code}' -X PUT --data-binary '{}' "$URL/api/storage/roots")" "403"
eq "foreign origin" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"config_only":true')" -H 'Origin: http://evil.example')" "403"
case "$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: evil.example' "$URL/api/status")" in 403 | 421) pass ;; *) fail "foreign host served" ;; esac
[ "$(jq -r '.roots.working' "$T/state/config.json")" = null ] && pass || fail "a refused write changed config.json"

# config_only: the folders only, no catalog, no marker
eq "config_only" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"config_only":true')") $(jq -c '[.library_id, .probe_jobs]' "$S/body")" '200 [null,[]]'
eq "config_only saved" "$(jq -c '[.roots.working, .roots.picked, .roots.backup]' "$T/state/config.json")" "[\"$T/w\",\"$T/p\",\"$T/b\"]"
[ ! -e "$T/state/catalog" ] && [ ! -e "$T/w/.okphotos" ] && pass || fail "config_only made a catalog or a marker"
eq "status after config_only" "$(get /api/status) $(jq -c .library "$S/body")" "200 null"
eq "config_only + create_markers" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"config_only":true,"create_markers":true')")" "400"
stop
has "stopped" "stopped" "$S/d.err"

# restart: still no library; then the library is created
start --state "$T/state" --cache "$T/cache" || exit 1
has "no library logged" "no library yet" "$S/d.err"
eq "no markers yet" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b")") $(jq -c .roles "$S/body")" '409 ["working","picked","backup"]'
eq "create" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"create_markers":true')")" "200"
LIB=$(jq -r .library_id "$S/body")
case "$LIB" in [0-9a-f][0-9a-f]*) [ ${#LIB} = 32 ] && pass || fail "library_id $LIB" ;; *) fail "library_id $LIB" ;; esac
eq "roots online" "$(jq -c '[.roots[].state]' "$S/body")" '["online","online","online","unset"]'
for r in w:working p:picked b:backup; do
  eq "marker ${r#*:}" "$(jq -c '[.format, .version, .library_id, .role]' "$T/${r%%:*}/.okphotos/root.json")" "[\"okphotos-root\",1,\"$LIB\",\"${r#*:}\"]"
done
eq "status library" "$(get /api/status) $(jq -c '[.library.library_id, .library.schema, .library.assets]' "$S/body")" "200 [\"$LIB\",$(ls internal/catalog/migrations/*.sql | wc -l),0]"
eq "assets served" "$(get /api/assets)" "200"
eq "config_only after the library" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"config_only":true')") $(jq -r .error "$S/body")" "409 library_exists"
eq "catalog files" "$(st_type_mode "$T/state/catalog" "$T/state/catalog/okphotos.db" "$T/state/inbox" | tr '\n' ' ')" "directory 700 regular file 600 directory 700 "
[ -z "$(ls -A "$T/state/catalog" | grep -v '^okphotos\.db\(-wal\|-shm\)\?$')" ] && pass || fail "stray catalog files: $(ls -A "$T/state/catalog")"
stop
DB="$T/state/catalog/okphotos.db"
eq "catalog schema" "$(sqlite3 "$DB" 'PRAGMA journal_mode; PRAGMA user_version; SELECT count(*) FROM schema_migrations;' | tr '\n' ' ')" \
  "wal $(ls internal/catalog/migrations/*.sql | wc -l) $(ls internal/catalog/migrations/*.sql | wc -l) "
eq "catalog copies" "$(sqlite3 "$DB" "SELECT value FROM settings WHERE key IN ('library_id','root.working','root.picked','root.backup') ORDER BY key" | tr '\n' ' ')" \
  "$LIB $T/b $T/p $T/w "
eq "catalog config copy" "$(sqlite3 "$DB" "SELECT value FROM settings WHERE key = 'config'" | jq -c .verify)" '"hash"'
eq "originals cap of a new library" "$(jq .settings.cache.originals_cap_bytes "$T/state/config.json")" "0"
start --state "$T/state" --cache "$T/cache" || exit 1
eq "restart serves the library" "$(get /api/status) $(jq -r .library.library_id "$S/body")" "200 $LIB"
# A second daemon on the same STATE: locked (3), nothing written.
refuse "second daemon" 3 "already running" "$T/state" --state "$T/state" --cache "$T/cache"
stop

# ---- 2. Go-style flags (okphotosd's flag package) ------------------------------------------------
start -state "$T/state" --cache="$T/cache" -port=0 --log-requests || exit 1
eq "go-style flags" "$(get /api/status) $(jq -r .library.library_id "$S/body")" "200 $LIB"
has "log-requests accepted" "log-requests: accepted" "$S/d.err"
stop
timeout 10 "$BIN" --state "$T/state" --version=true >"$S/r.out" 2>&1
has "--version=true" "okphotos-native" "$S/r.out"
timeout 10 "$BIN" --state "$T/state" --log-requests=maybe --port 0 >"$S/r.out" 2>&1
eq "bad bool value is usage" "$?" "2"

# ---- 3. an existing library's marked folders: config only, never an empty catalog -----------
T2="$S/t2"
mkdir -m 700 "$T2"
start --state "$T2/state" --cache "$T2/cache" || exit 1
eq "marked folders: config only" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T/p" "$T/b" ',"create_markers":true')") $(jq -c .library_id "$S/body")" "200 null"
[ ! -e "$T2/state/catalog" ] && pass || fail "a catalog was made over an existing library's folders"
eq "status still null" "$(get /api/status) $(jq -c .library "$S/body")" "200 null"
mkdir -p "$T2/fresh"
eq "mixed marked/unmarked is foreign" "$(send PUT /api/storage/roots "$(roots "$T/w" "$T2/fresh" "$T/b" ',"create_markers":true')") $(jq -r .error "$S/body")" "409 root_foreign"
[ ! -e "$T2/fresh/.okphotos" ] && pass || fail "a marker was written on a refused PUT"
stop

# ---- 4. refusals before any write ------------------------------------------------------------
U="$S/t3"
mkdir -m 700 "$U" "$U/state" "$U/cache"
echo mine >"$U/state/notes.txt"
refuse "unknown content in STATE" 1 "refusing to adopt it" "$U" --state "$U/state" --cache "$U/cache"
rm "$U/state/notes.txt"
mkdir -m 700 "$U/state/catalog"
refuse "a catalog directory without config.json" 1 "refusing to adopt it" "$U" --state "$U/state" --cache "$U/cache"
rmdir "$U/state/catalog"
refuse "no --cache for a new STATE" 1 "explicit --cache" "$U" --state "$U/state"
refuse "cache inside state" 1 "must be different" "$U" --state "$U/state" --cache "$U/state/cache"
chmod 770 "$U/state"
refuse "STATE writable by others" 1 "not writable by others" "$U" --state "$U/state" --cache "$U/cache"
chmod 700 "$U/state"
# Held lock on an empty STATE: 3, and nothing beyond the lock file okphotosd would also make.
: >"$U/state/lock"
chmod 600 "$U/state/lock"
python3 -I -c 'import fcntl, sys, time
f = open(sys.argv[1], "a"); fcntl.flock(f, fcntl.LOCK_EX); print("held", flush=True); time.sleep(60)' "$U/state/lock" >"$S/hold" &
HOLD=$!
for _ in $(seq 100); do [ -s "$S/hold" ] && break; sleep 0.05; done
refuse "locked new STATE" 3 "already running" "$U" --state "$U/state" --cache "$U/cache"
kill "$HOLD" 2>/dev/null
wait "$HOLD" 2>/dev/null
# A served Go STATE (config.json) with stray files in catalog/ but no okphotos.db: not guessed at.
start --state "$U/state" --cache "$U/cache" || exit 1
stop
[ -f "$U/state/config.json" ] && pass || fail "first start after the lock was released made no config.json: $(cat "$S/d.err")"
mkdir -m 700 "$U/state/catalog"
: >"$U/state/catalog/okphotos.db-wal"
refuse "half catalog directory" 1 "has no okphotos.db but holds" "$U" --state "$U/state" --cache "$U/cache"
rm "$U/state/catalog/okphotos.db-wal"
# An older catalog (the first migrations only, as an older okphotosd left it): never migrated.
for f in $(ls internal/catalog/migrations/*.sql | head -n 2); do cat "$f"; echo ';'; done | sqlite3 "$U/state/catalog/okphotos.db" >/dev/null
sqlite3 "$U/state/catalog/okphotos.db" "PRAGMA journal_mode=WAL; INSERT INTO settings(key, value) VALUES('library_id', '0123456789abcdef0123456789abcdef');" >/dev/null 2>&1
chmod 600 "$U/state/catalog/okphotos.db"
# (checked under the lock: only the pid line of STATE/lock is written, as okphotosd writes it;
# the catalog directory's bytes are compared: not migrated, not opened for writing)
refuse "older or user catalog" 1 "okphotos.db" "$U/state/catalog" --state "$U/state" --cache "$U/cache"

# ---- 5. okdisk endpoints: only granted ones, never a request's --------------------------------
# A TCP listener on numeric 127.0.0.1 counts every connection the daemon opens to it.
python3 -I -c '
import socket, sys
s = socket.socket(); s.bind(("127.0.0.1", 0)); s.listen(16)
print(s.getsockname()[1], flush=True)
n = 0
while True:
    c, _ = s.accept(); n += 1
    open(sys.argv[1], "w").write(str(n)); c.close()
' "$S/conns" >"$S/listen.port" 2>/dev/null &
LISTEN=$!
for _ in $(seq 100); do [ -s "$S/listen.port" ] && break; sleep 0.05; done
LP=$(head -n1 "$S/listen.port")
T4="$S/t4"
mkdir -m 700 "$T4"
start --state "$T4/state" --cache "$T4/cache" || exit 1
eq "ungranted okdisk folder" "$(send PUT /api/storage/roots "$(roots "okdisk://127.0.0.1:$LP/Share/w" "$T/p" "$T/b" ',"config_only":true')") $(jq -r .reason "$S/body")" "400 not_authorized"
stop
[ ! -s "$S/conns" ] && pass || fail "the daemon connected to an okdisk endpoint nobody granted ($(cat "$S/conns") connections)"
# A config.json the user saved (with okphotosd) naming okdisk roots; the daemon opens them only when
# granted: --okdisk-from-config authorizes exactly the roots config.json holds at start.
jq --arg w "okdisk://127.0.0.1:$LP/Share/w" --arg b "okdisk://localhost:$LP/Share/b" '.roots.working = $w | .roots.backup = $b' \
  "$T4/state/config.json" >"$S/cfg" && cat "$S/cfg" >"$T4/state/config.json"
start --state "$T4/state" --cache "$T4/cache" || exit 1
get /api/storage/roots >/dev/null
eq "not granted: offline, not contacted" "$(jq -r '.roots[0].error' "$S/body" | grep -c 'not authorized')" "1"
stop
[ ! -s "$S/conns" ] && pass || fail "an okdisk root of config.json was contacted without a grant"
start --state "$T4/state" --cache "$T4/cache" --okdisk-from-config || exit 1
has "config grant logged" "authorized by the operator (--okdisk-from-config): okdisk://127.0.0.1:$LP/Share/w" "$S/d.err"
has "DNS host not granted" "has no numeric host; not authorized" "$S/d.err"
get /api/storage/roots >/dev/null
[ -s "$S/conns" ] && pass || fail "the granted okdisk root was not contacted"
C1=$(cat "$S/conns" 2>/dev/null || echo 0)
eq "a request's new endpoint is refused" "$(send PUT /api/storage/roots "$(roots "okdisk://127.0.0.2:$LP/Other" "$T/p" "$T/b" ',"config_only":true')") $(jq -r .reason "$S/body")" "400 not_authorized"
eq "nothing new contacted" "$(cat "$S/conns")" "$C1"
stop
# Existing CLI policies remain numeric-IP-only, while macOS --okdisk-mac-app allows saved
# numeric IPs and well-validated DNS/mDNS hostnames (and optional private pipe capability).
jq --arg w "okdisk://127.0.0.1:$LP/Share/w" --arg p "okdisk://azero2.local:$LP/Share/p" \
   --arg b "okdisk://nas.home.arpa:$LP/Share/b" --arg v "okdisk://0177.0.0.1:$LP/Share/v" \
   '.roots.working = $w | .roots.picked = $p | .roots.backup = $b | .roots.previews = $v' \
   "$T4/state/config.json" >"$S/cfg" && cat "$S/cfg" >"$T4/state/config.json"
start --state "$T4/state" --cache "$T4/cache" --okdisk-from-config || exit 1
has "CLI --okdisk-from-config rejects .local" "the picked root okdisk://azero2.local:$LP/Share/p has no numeric host; not authorized" "$S/d.err"
has "CLI --okdisk-from-config rejects DNS" "the backup root okdisk://nas.home.arpa:$LP/Share/b has no numeric host; not authorized" "$S/d.err"
stop
eq "CLI --okdisk rejects .local" "$("$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk "okdisk://azero2.local:$LP/Share" --port 0 >/dev/null 2>&1; echo $?)" "1"
eq "no network flags without --state" "$("$BIN" --root "$S/none" --okdisk-from-config >/dev/null 2>&1; echo $?)" "2"

# Config trust: group-writable config.json is refused before startup.
chmod 620 "$T4/state/config.json"
eq "group-writable config.json refused" "$("$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk-from-config --port 0 >/dev/null 2>&1; echo $?)" "1"
chmod 600 "$T4/state/config.json"

if [ "$(uname -s)" = Darwin ]; then
  # Mac-specific launch mode (--okdisk-mac-app) authorizes saved numeric IPs + validated DNS/mDNS
  # hostnames (e.g. azero2.local, nas.home.arpa), rejects malformed/octal/hex IP lookalikes,
  # preserves numeric-only CLI --okdisk, and never authorizes plain HTTP requests without the
  # private per-launch capability.
  start --state "$T4/state" --cache "$T4/cache" --okdisk-mac-app || exit 1
  has "mac-app grants saved IP" "authorized by the operator (--okdisk-mac-app): okdisk://127.0.0.1:$LP/Share/w" "$S/d.err"
  has "mac-app grants saved .local" "authorized by the operator (--okdisk-mac-app): okdisk://azero2.local:$LP/Share/p" "$S/d.err"
  has "mac-app grants saved DNS" "authorized by the operator (--okdisk-mac-app): okdisk://nas.home.arpa:$LP/Share/b" "$S/d.err"
  has "mac-app refuses octal IP lookalike" "the previews root okdisk://0177.0.0.1:$LP/Share/v has no numeric IP or valid DNS/mDNS hostname; not authorized" "$S/d.err"
  : >"$S/conns"
  eq "plain HTTP PUT refused in mac-app mode" "$(send PUT /api/storage/roots "$(roots "okdisk://127.0.0.1:$LP/Other" "$T/p" "$T/b" ',"config_only":true')") $(jq -r .reason "$S/body")" "400 not_authorized"
  [ ! -s "$S/conns" ] && pass || fail "refused PUT in mac-app mode opened connections"
  stop
  # Shorthand and hex IP lookalikes refused too.
  jq --arg w "okdisk://127.1:$LP/Share/w" --arg p "okdisk://0x7f000001:$LP/Share/p" \
     --arg b "okdisk://127.0.0.0x1:$LP/Share/b" --arg v "okdisk://nas:$LP/Share/v" \
     '.roots.working = $w | .roots.picked = $p | .roots.backup = $b | .roots.previews = $v' \
     "$T4/state/config.json" >"$S/cfg" && cat "$S/cfg" >"$T4/state/config.json"
  start --state "$T4/state" --cache "$T4/cache" --okdisk-mac-app || exit 1
  has "mac-app refuses shorthand IP 127.1" "the working root okdisk://127.1:$LP/Share/w has no numeric IP or valid DNS/mDNS hostname; not authorized" "$S/d.err"
  has "mac-app refuses hex IP 0x7f000001" "the picked root okdisk://0x7f000001:$LP/Share/p has no numeric IP or valid DNS/mDNS hostname; not authorized" "$S/d.err"
  has "mac-app refuses mixed hex IP 127.0.0.0x1" "the backup root okdisk://127.0.0.0x1:$LP/Share/b has no numeric IP or valid DNS/mDNS hostname; not authorized" "$S/d.err"
  has "mac-app grants valid single-label DNS" "authorized by the operator (--okdisk-mac-app): okdisk://nas:$LP/Share/v" "$S/d.err"
  stop
  # CLI --okdisk STILL rejects hostnames even when --okdisk-mac-app is also passed.
  eq "CLI --okdisk stays numeric even with --okdisk-mac-app" "$("$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk-mac-app --okdisk "okdisk://azero2.local:$LP/Share" --port 0 >/dev/null 2>&1; echo $?)" "1"
  eq "no --okdisk-mac-app without --state" "$("$BIN" --root "$S/none" --okdisk-mac-app >/dev/null 2>&1; echo $?)" "2"
  eq "no --okdisk-roots-cap-fd without --okdisk-mac-app" "$("$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk-roots-cap-fd 3 --port 0 3<<<"$(printf 'a%.0s' {1..64})" >/dev/null 2>&1; echo $?)" "2"
  eq "bad capability on --okdisk-roots-cap-fd refused" "$("$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk-mac-app --okdisk-roots-cap-fd 3 --port 0 3<<<"not-a-valid-hex-cap" >/dev/null 2>&1; echo $?)" "1"
  # Valid capability over FD 3: never logged, wrong/missing cap refused with zero conns,
  # invalid host or overlapping roots with cap refused with zero conns, failed save grants nothing.
  CAP="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
  printf '%s\n' "$CAP" >"$S/cap.in"
  : >"$S/d.out"; : >"$S/d.err"; : >"$S/conns"
  "$BIN" --state "$T4/state" --cache "$T4/cache" --okdisk-mac-app --okdisk-roots-cap-fd 3 --port 0 3<"$S/cap.in" >"$S/d.out" 2>"$S/d.err" </dev/null &
  PID=$!
  URL=""
  for _ in $(seq 200); do
    [ -s "$S/d.out" ] && { URL=$(head -n1 "$S/d.out"); break; }
    kill -0 "$PID" 2>/dev/null || break
    sleep 0.05
  done
  URL=${URL%/}
  [ -n "$URL" ] && pass || { fail "mac-app daemon with cap-fd did not start: $(cat "$S/d.err")"; exit 1; }
  has "cap loaded logged" "macOS app per-launch roots-save capability loaded" "$S/d.err"
  grep -q "$CAP" "$S/d.err" && fail "capability leaked into stderr log!" || pass
  # Wrong cap -> refused, zero connections.
  C_CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H "X-OKPhotos-Roots-Cap: ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff" \
    -H 'Content-Type: application/json' --data "$(roots "okdisk://127.0.0.1:$LP/CapTest" "$T/p" "$T/b" ',"config_only":true')" "$URL/api/storage/roots")
  eq "wrong cap refused" "$C_CODE $(jq -r .reason "$S/body")" "400 not_authorized"
  [ ! -s "$S/conns" ] && pass || fail "wrong cap opened connections"
  # Valid cap + invalid octal IP -> refused, zero connections.
  C_CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H "X-OKPhotos-Roots-Cap: $CAP" \
    -H 'Content-Type: application/json' --data "$(roots "okdisk://0177.0.0.1:$LP/CapTest" "$T/p" "$T/b" ',"config_only":true')" "$URL/api/storage/roots")
  eq "valid cap still refuses octal IP" "$C_CODE $(jq -r .reason "$S/body")" "400 not_authorized"
  [ ! -s "$S/conns" ] && pass || fail "invalid host with cap opened connections"
  # Valid cap + overlapping roots -> refused, zero connections.
  C_CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H "X-OKPhotos-Roots-Cap: $CAP" \
    -H 'Content-Type: application/json' --data "$(roots "okdisk://127.0.0.1:$LP/Share" "okdisk://127.0.0.1:$LP/Share/sub" "$T/b" ',"config_only":true')" "$URL/api/storage/roots")
  eq "valid cap + overlap refused before network" "$C_CODE $(jq -r .reason "$S/body")" "400 overlap"
  [ ! -s "$S/conns" ] && pass || fail "overlapping roots with cap opened connections"
  # Valid cap + failing server (closes immediately) -> 400 not_found, and endpoint is NOT persistently authorized!
  C_CODE=$(curl -sS -o "$S/body" -w '%{http_code}' -X PUT -H 'X-OKPhotos: 1' -H "X-OKPhotos-Roots-Cap: $CAP" \
    -H 'Content-Type: application/json' --data "$(roots "okdisk://127.0.0.1:$LP/FailShare" "$T/p" "$T/b" ',"config_only":true')" "$URL/api/storage/roots")
  eq "valid cap + unreachable endpoint fails" "$C_CODE $(jq -r .reason "$S/body")" "400 not_found"
  C_BEFORE=$(cat "$S/conns" 2>/dev/null || echo 0)
  eq "failed cap save did not persistently grant endpoint" "$(send PUT /api/storage/roots "$(roots "okdisk://127.0.0.1:$LP/FailShare" "$T/p" "$T/b" ',"config_only":true')") $(jq -r .reason "$S/body")" "400 not_authorized"
  eq "subsequent plain PUT opened zero connections" "$(cat "$S/conns" 2>/dev/null || echo 0)" "$C_BEFORE"
  stop
fi

echo "go_first.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" = 0 ]
