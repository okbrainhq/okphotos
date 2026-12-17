#!/bin/sh
# native/tests/host.sh - the native daemon over HTTP on its own loopback port (native/README.md).
#
#   BIN=/abs/build/okphotos-native sh native/tests/host.sh      (from the repository root;
#                                                                 `make native-check` does this)
#
# Creates its own roots in a scratch directory (removed at the end), never reads user data, never
# leaves 127.0.0.1. Needs curl, jq, sqlite3 (CLI), sha256sum and POSIX sh tools.
# Only the real binary on the real OkCore 0.3 host is tested: there is no stand-in mode.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "host.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum; do
  command -v "$t" >/dev/null || { echo "host.sh: $t not found" >&2; exit 1; }
done
[ -d internal/server/static ] && [ -d internal/catalog/migrations ] ||
  { echo "host.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-native-test.XXXXXX") || exit 1
FAILS=0 PASSES=0 SERVER=
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  rm -rf "$S"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
check() { # check DESC CONDITION...
  _desc=$1; shift
  if "$@" >/dev/null; then pass; else fail "$_desc"; fi
}

# gone PID SECONDS: true once PID exited (zombie or reaped) within SECONDS.
gone() {
  _n=0
  while [ $_n -le $(($2 * 10)) ]; do
    _st=$(ps -o stat= -p "$1" 2>/dev/null) || return 0
    case $_st in Z*) return 0;; esac
    sleep 0.1; _n=$((_n + 1))
  done
  return 1
}

# start ROOT: run the daemon in the background; sets SERVER, URL, PORT.
start() {
  : > "$S/out"; : > "$S/err"
  "$BIN" --root "$1" --port 0 > "$S/out" 2> "$S/err" &
  SERVER=$!
  n=0
  while [ $n -lt 100 ]; do
    URL=$(head -n 1 "$S/out")
    [ -n "$URL" ] && break
    gone "$SERVER" 0 && break
    sleep 0.1; n=$((n + 1))
  done
  case $URL in http://127.0.0.1:*/) ;; *) echo "host.sh: no URL line; stderr:" >&2; cat "$S/err" >&2; exit 1;; esac
  PORT=${URL#http://127.0.0.1:}; PORT=${PORT%/}
}

# stop SIG: signal the server, expect exit 0 within 5 s.
stop() {
  kill "-$1" "$SERVER"
  if gone "$SERVER" 5; then
    wait "$SERVER"; rc=$?
    check "exit status 0 after SIG$1 (got $rc)" [ "$rc" -eq 0 ]
  else
    fail "no exit within 5 s of SIG$1"; kill -KILL "$SERVER"; wait "$SERVER"
  fi
  SERVER=
}

# req METHOD PATH [curl args]: $CODE, $S/body, $S/hdr.
req() {
  _m=$1 _p=$2; shift 2
  if [ "$_m" = HEAD ]; then set -- -I "$@"; else set -- -X "$_m" "$@"; fi
  CODE=$(curl -s --path-as-is --max-time 10 -o "$S/body" -D "$S/hdr" -w '%{http_code}' "$@" "http://127.0.0.1:$PORT$_p")
}
hdr() { tr -d '\r' < "$S/hdr" | grep -i "^$1:" | head -n 1 | sed 's/^[^:]*: *//'; }
err() { jq -r .error "$S/body" 2>/dev/null; }

# expect DESC CODE ERROR: the last reply had status CODE and JSON error ERROR ("" = no check).
expect() {
  check "$1: status $CODE, want $2 ($(head -c 200 "$S/body"))" [ "$CODE" = "$2" ]
  [ -z "$3" ] || check "$1: error $(err), want $3" [ "$(err)" = "$3" ]
}

NMIG=$(ls internal/catalog/migrations/*.sql | wc -l)

# ---- usage and refusals -------------------------------------------------------------------
"$BIN" >/dev/null 2>&1; check "no arguments: usage (2)" [ $? -eq 2 ]
"$BIN" --root "$S/x" --state "$S/y" >/dev/null 2>&1; check "--state refused (2)" [ $? -eq 2 ]
"$BIN" --root "$S/x" --port 70000 >/dev/null 2>&1; check "--port 70000 refused (2)" [ $? -eq 2 ]
"$BIN" --version | grep -q '^okphotos-native '; check "--version" [ $? -eq 0 ]
"$BIN" --root "$S/missing" >/dev/null 2>&1; check "missing root (1)" [ $? -eq 1 ]
mkdir -m 700 "$S/plain"
"$BIN" --root "$S/plain" 2>"$S/stderr.txt" >/dev/null; rc=$?
check "directory without marker refused (1)" [ $rc -eq 1 ]
check "marker named in the refusal" grep -q OKPHOTOS-NATIVE-v1 "$S/stderr.txt"
check "nothing written to a refused directory" [ -z "$(ls -A "$S/plain")" ]

# ---- init ---------------------------------------------------------------------------------
R=$S/root
out=$("$BIN" init --root "$R"); rc=$?
check "init exit 0" [ $rc -eq 0 ]
check "init prints the root" [ "$out" = "$(cd "$S" && pwd -P)/root" ]
"$BIN" init --root "$R" >/dev/null 2>&1; check "init refuses an existing root" [ $? -eq 1 ]
"$BIN" init --root "$S/plain" >/dev/null 2>&1; check "init refuses an existing directory" [ $? -eq 1 ]
"$BIN" init --root "$S/no/such/parent" >/dev/null 2>&1; check "init needs the parent" [ $? -eq 1 ]
check "init leaves no partial" [ -z "$(ls -d "$S"/*.partial.* 2>/dev/null)" ]
for d in state state/catalog cache temp originals export inbox backup; do
  check "root has $d/" [ -d "$R/$d" -a ! -L "$R/$d" ]
  check "$d/ is 0700" [ "$(st_mode "$R/$d" 2>/dev/null)" = 700 ]
done
check "root is 0700" [ "$(st_mode "$R")" = 700 ]
check "marker first line" [ "$(head -n 1 "$R/OKPHOTOS-NATIVE-v1")" = "okphotos-native-root v1" ]
LIB=$(sed -n 's/^library_id //p' "$R/OKPHOTOS-NATIVE-v1")
check "marker library_id is 32 hex" sh -c "printf %s '$LIB' | grep -Eq '^[0-9a-f]{32}$'"
DB=$R/state/catalog/okphotos.db
check "catalog library_id = marker" [ "$(sqlite3 "$DB" "SELECT value FROM settings WHERE key='library_id'")" = "$LIB" ]
check "catalog user_version = $NMIG" [ "$(sqlite3 "$DB" 'PRAGMA user_version')" = "$NMIG" ]
check "catalog is WAL" [ "$(sqlite3 "$DB" 'PRAGMA journal_mode')" = wal ]
check "catalog integrity" [ "$(sqlite3 "$DB" 'PRAGMA integrity_check')" = ok ]
check "catalog foreign keys" [ -z "$(sqlite3 "$DB" 'PRAGMA foreign_key_check')" ]
for f in internal/catalog/migrations/*.sql; do
  b=${f##*/}
  want=$(sha256sum "$f" | cut -c1-64)
  got=$(sqlite3 "$DB" "SELECT sha256 FROM schema_migrations WHERE name='$b'")
  check "schema_migrations records $b" [ "$got" = "$want" ]
done
check "every table of the shipped schema" [ "$(sqlite3 "$DB" "SELECT count(*) FROM sqlite_master WHERE name IN ('assets','folders','settings','ops','backups','cache_entries')")" = 6 ]

# ---- serving ------------------------------------------------------------------------------
start "$R"
req GET /api/status; expect "status" 200 ""
check "status content type" [ "$(hdr Content-Type)" = application/json ]
check "status no-store" [ "$(hdr Cache-Control)" = no-store ]
check "status nosniff" [ "$(hdr X-Content-Type-Options)" = nosniff ]
check "status fields" jq -e --argjson port "$PORT" --arg lib "$LIB" --arg sd "$(cd "$R" && pwd -P)/state" \
  --argjson n "$NMIG" '.app == "okphotos" and .api == 1 and .port == $port and .state_dir == $sd and
   (.pid | type) == "number" and (.started_at | test("^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}Z$")) and
   (.core.abi | type) == "number" and (.core.caps | index("synthetic")) != null and
   .library.library_id == $lib and .library.schema == $n and .library.assets == 0 and
   .library.running_jobs == 0 and ([.library.roots[] | .role + ":" + .state] == ["working:unset","picked:unset","backup:unset","previews:unset"]) and
   .library.last_backup_at == null' "$S/body"
req HEAD /api/status; expect "HEAD status" 200 ""
check "HEAD has no body" sh -c "! grep -q '^{' '$S/body'"
req GET '/api/status?x=1'; expect "unknown query parameter" 400 bad_request
check "param named" [ "$(jq -r .param "$S/body")" = x ]

"$BIN" --root "$R" >/dev/null 2>&1; check "second daemon on the root: locked (3)" [ $? -eq 3 ]

# Static files: exactly the production UI, byte for byte, with internal/server's types.
req GET /; expect "index" 200 ""
check "index bytes" cmp -s "$S/body" internal/server/static/index.html
check "index type" [ "$(hdr Content-Type)" = "text/html; charset=utf-8" ]
nstatic=0
for f in $(find internal/server/static -mindepth 1 \( -name '.*' -o -name '_*' \) -prune -o -type f -print); do
  case $f in
    *.html|*.htm) ct="text/html; charset=utf-8";; *.css) ct="text/css; charset=utf-8";;
    *.js|*.mjs) ct="text/javascript; charset=utf-8";; *.json|*.map) ct=application/json;;
    *.svg) ct=image/svg+xml;; *.woff2) ct=font/woff2;; *.txt) ct="text/plain; charset=utf-8";;
    *.png) ct=image/png;; *.jpg|*.jpeg) ct=image/jpeg;; *.webp) ct=image/webp;; *.gif) ct=image/gif;;
    *.ico) ct=image/x-icon;; *.woff) ct=font/woff;; *.ttf) ct=font/ttf;; *) continue;;
  esac
  case $f in *.htm) continue;; esac
  req GET "/static/${f#internal/server/static/}"
  if [ "$CODE" = 200 ] && cmp -s "$S/body" "$f" && [ "$(hdr Content-Type)" = "$ct" ] &&
     [ "$(hdr Cache-Control)" = no-store ]; then nstatic=$((nstatic + 1)); else fail "static $f ($CODE, $(hdr Content-Type))"; fi
done
check "static files served ($nstatic)" [ "$nstatic" -gt 50 ]
for p in /index.html /static/ /static/lib /static//index.html /static/./index.html /static/../static/index.html \
         /static/lib/../index.html /favicon.ico /static/index.html.bak; do
  req GET "$p"; expect "GET $p" 404 not_found
done

# Guards (docs/API.md 1.2).
req GET /api/status -H 'Host: evil.example'
check "foreign Host refused ($CODE)" [ "$CODE" = 421 -o "$CODE" = 403 ]
req GET /api/status -H "Host: localhost:$PORT"; expect "Host localhost:port" 200 ""
req GET /api/status -H "Origin: http://evil.example"
check "foreign Origin refused ($CODE)" [ "$CODE" = 403 ]
req GET /api/status -H "Origin: http://127.0.0.1:$PORT"; expect "same Origin" 200 ""
req GET /api/status -H 'Sec-Fetch-Site: cross-site'; expect "cross-site" 403 cross_site_request
req GET / -H 'Sec-Fetch-Site: same-site'; expect "same-site static" 403 cross_site_request
req GET /api/status -H 'Sec-Fetch-Site: same-origin'; expect "same-origin" 200 ""
req GET /api/status -H 'Sec-Fetch-Site: none'; expect "Sec-Fetch-Site none" 200 ""
req OPTIONS /api/status; check "OPTIONS refused ($CODE)" [ "$CODE" = 405 ]

# Jobs and events.
req GET /api/jobs; expect "jobs" 200 ""
check "jobs list" jq -e '.jobs == []' "$S/body"
req GET '/api/jobs?state=queued,running&kind=import&state=done&limit=500'; expect "jobs filters" 200 ""
req GET '/api/jobs?state=bogus'; expect "bad state" 400 bad_request
req GET '/api/jobs?kind=import,nope'; expect "bad kind" 400 bad_request
req GET '/api/jobs?limit=0'; expect "limit 0" 400 bad_request
req GET '/api/jobs?limit=501'; expect "limit 501" 400 bad_request
req GET '/api/jobs?limit=5&limit=6'; expect "limit twice" 400 bad_request
req GET /api/jobs/j_00042; expect "unknown job" 404 job_not_found
req GET /api/jobs/nope; expect "bad job id" 404 job_not_found
req GET '/api/jobs/j_1?log_after=-1'; expect "bad log_after" 400 bad_request
req GET /api/jobs/j_1/cancel; expect "GET cancel" 405 method_not_allowed
req HEAD /api/events; expect "HEAD events" 200 ""
check "events type" [ "$(hdr Content-Type)" = text/event-stream ]
curl -s -N --max-time 2 "http://127.0.0.1:$PORT/api/events" > "$S/sse" 2>/dev/null
# Go's stream (internal/server/sse.go): "retry: 2000", then hello with the id taken at subscribe
# (one counter for the process, never 0), then frames.
check "events start with retry, then hello" sh -c "head -n 4 '$S/sse' | tr '\n' ' ' | grep -Eqx 'retry: 2000  id: [1-9][0-9]* event: hello '"
sed -n '5s/^data: //p' "$S/sse" > "$S/hello"
check "hello data" jq -e --argjson port "$PORT" '.api == 1 and .status.port == $port and .jobs == [] and
  (.server_time | test("Z$"))' "$S/hello"

# Writes (OkCore 0.3 write_handler) and request bodies.
{
  req POST /api/status; expect "POST without X-OKPhotos" 403 header_required
  req POST /api/status -H 'X-OKPhotos: 1'; expect "POST status" 405 method_not_allowed
  req DELETE / -H 'X-OKPhotos: 1'; expect "DELETE /" 405 method_not_allowed
  req PUT /api/nothing -H 'X-OKPhotos: 1'; expect "PUT unknown" 404 not_found
  req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1'; expect "cancel unknown, no body" 404 job_not_found
  req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data '{}'
  expect "cancel unknown, {}" 404 job_not_found
  req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data '{"x":1}'
  expect "cancel with a field" 400 bad_request
  req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1' -H 'Content-Type: text/plain' --data '{}'
  expect "cancel text/plain" 415 unsupported_media_type
  for b in '{' '[]' '{} {}' '"x"' '{"a":1,}'; do
    req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data "$b"
    expect "cancel body $b" 400 invalid_json
  done
  head -c 1048577 /dev/zero | tr '\0' ' ' > "$S/big"
  req POST /api/jobs/j_1/cancel -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data-binary "@$S/big"
  check "body over 1 MiB: 413 ($CODE)" [ "$CODE" = 413 ]

  # At most 16 event streams; they end when the daemon stops.
  i=0; pids=
  while [ $i -lt 16 ]; do
    curl -s -N --max-time 20 "http://127.0.0.1:$PORT/api/events" > "$S/sse.$i" 2>/dev/null &
    pids="$pids $!"; i=$((i + 1))
  done
  w=0
  while [ $w -lt 50 ]; do
    nhello=$(grep -l '^event: hello' "$S"/sse.* 2>/dev/null | wc -l)
    [ "$nhello" = 16 ] && break
    sleep 0.1; w=$((w + 1))
  done
  req GET /api/events; expect "17th stream" 503 unavailable
  stop TERM
  for p in $pids; do
    gone "$p" 3 || fail "event stream $p still open after stop"
    wait "$p" 2>/dev/null
  done
  check "streams got hello" grep -q '^event: hello' "$S/sse.15"
  check "the runner's own ready frame is not relayed" sh -c "! grep -q '^event: ready' '$S/sse.15'"
}

# Concurrency, then SIGINT.
start "$R"
i=0; pids=
while [ $i -lt 24 ]; do
  curl -s -o /dev/null -w '%{http_code}\n' "http://127.0.0.1:$PORT/api/status" > "$S/c.$i" &
  pids="$pids $!"; i=$((i + 1))
done
for p in $pids; do wait "$p"; done
check "24 concurrent status requests" [ "$(cat "$S"/c.* | sort -u)" = 200 ]
stop INT
check "lock released after stop" flock_run -n "$R/state/lock" true

# The daemon writes only below its root, and only the lock and the catalog's WAL files.
find "$R" -type f | sed "s|^$R/||" | sort > "$S/files"
check "root files after runs" sh -c "grep -Ev '^(OKPHOTOS-NATIVE-v1|state/lock|state/catalog/okphotos\.db(-wal|-shm)?)$' '$S/files' | wc -l | tr -d ' ' | grep -qx 0"

# ---- refusals of damaged or foreign roots (copies) ------------------------------------------
mk() { rm -rf "$S/$1"; cp -a "$R" "$S/$1"; rm -f "$S/$1/state/lock"; echo "$S/$1"; }
refused() { # DESC ROOT
  "$BIN" --root "$2" --port 0 >/dev/null 2>"$S/stderr.txt"; rc=$?
  check "$1: refused (rc $rc: $(head -c 160 "$S/stderr.txt"))" [ $rc -eq 1 ]
}
c=$(mk g); chmod 750 "$c"; refused "group-accessible root" "$c"
c=$(mk h); chmod 755 "$c/cache"; refused "world-readable cache/" "$c"
c=$(mk s); rm -rf "$c/cache"; mkdir -m 700 "$S/elsewhere"; ln -s "$S/elsewhere" "$c/cache"
refused "symlinked cache/" "$c"
c=$(mk m); rm -rf "$c/export"; refused "missing export/" "$c"
c=$(mk l); ln -s "$c" "$S/link"; refused "root given as a symlink" "$S/link"
c=$(mk f); sed_i 's/^library_id .*/library_id 00000000000000000000000000000000/' "$c/OKPHOTOS-NATIVE-v1"
refused "marker of another library" "$c"
c=$(mk v); sed_i '1s/.*/okphotos-native-root v2/' "$c/OKPHOTOS-NATIVE-v1"; refused "marker v2" "$c"
c=$(mk e); sqlite3 "$c/state/catalog/okphotos.db" "UPDATE schema_migrations SET sha256 = 'x' WHERE version = 1"
refused "edited migration" "$c"
c=$(mk n); sqlite3 "$c/state/catalog/okphotos.db" "INSERT INTO schema_migrations VALUES(999, '0999_x.sql', 'x', '')"
refused "newer schema" "$c"
c=$(mk d); rm -f "$c"/state/catalog/okphotos.db*; refused "missing catalog" "$c"

# A catalog made by an older program (every migration but the last, as catalog.Migrate records
# them) is brought up to date on start.
c=$(mk u); odb=$c/state/catalog/okphotos.db
rm -f "$odb" "$odb-wal" "$odb-shm"
{
  echo "CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, name TEXT NOT NULL, sha256 TEXT NOT NULL, applied_at TEXT NOT NULL);"
  k=0
  for f in internal/catalog/migrations/*.sql; do
    k=$((k + 1)); [ $k -lt "$NMIG" ] || break
    cat "$f"; echo ";"
    echo "INSERT INTO schema_migrations VALUES($k, '${f##*/}', '$(sha256sum "$f" | cut -c1-64)', '2026-01-01T00:00:00Z');"
    echo "PRAGMA user_version = $k;"
  done
  echo "INSERT INTO settings(key, value) VALUES('library_id', '$LIB');"
  echo "PRAGMA journal_mode = WAL;"
} | sqlite3 -bail "$odb" >/dev/null
chmod 600 "$odb"
start "$c"
req GET /api/status
check "older catalog migrated to $NMIG" jq -e --argjson n "$NMIG" '.library.schema == $n' "$S/body"
stop TERM
check "schema_migrations complete" [ "$(sqlite3 "$odb" "SELECT count(*) FROM schema_migrations")" = "$NMIG" ]
check "last migration recorded with its sha256" [ "$(sqlite3 "$odb" "SELECT sha256 FROM schema_migrations WHERE version = $NMIG")" = \
  "$(sha256sum "$(ls internal/catalog/migrations/*.sql | tail -n 1)" | cut -c1-64)" ]

echo "native host tests: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
