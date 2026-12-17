#!/bin/bash
# native/tests/state.sh - serving an existing Go okphotosd library in place
# (okphotos-native --state DIR [--cache DIR] [--temp DIR], native/EXISTING.md).
#
#   BIN=/abs/build/okphotos-native sh native/tests/state.sh     (from the repository root;
#                                                               `make native-check` does this)
#
# No Go here: the Go directories are written the way okphotosd writes them (config.json of
# internal/server/config, .okphotos/root.json markers of internal/fsx, STATE/lock) around a
# catalog made by `$BIN init` (the shipped migrations, a library_id). The real Go -> native ->
# Go round trip on trees made by the real okphotosd is the opt-in harness
# native/compat/state/roundtrip.sh (OKPHOTOS_COMPAT_GO=1 here runs it after these tests).
#
# Checks: a good tree serves (status, roots online, a catalog write); every refusal (bad paths,
# config.json, catalog schema, damage, restore journal, lock) exits before writing anything (a
# manifest of the whole tree, file contents included, is unchanged); the lock is the one
# okphotosd takes; endpoints of modules not wired for the layout answer 503 (develop is wired); the native --root
# mode is unchanged. Everything lives in a scratch directory below TMPDIR with HOME pointed into
# it; only 127.0.0.1. Needs curl, jq, sqlite3, flock, sha256sum.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "state.sh: $BIN is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum flock; do
  command -v "$t" >/dev/null || { echo "state.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "state.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-state-test.XXXXXX") || exit 1
chmod 700 "$S"
SERVER= FAILS=0 PASSES=0
cleanup() {
  [ -n "$SERVER" ] && kill -KILL "$SERVER" 2>/dev/null
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM
export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP=
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

# ---- a Go tree -------------------------------------------------------------------------------
"$BIN" init --root "$S/tpl" >/dev/null || { echo "state.sh: init failed" >&2; exit 1; }
LIB=$(sed -n 's/^library_id //p' "$S/tpl/OKPHOTOS-NATIVE-v1")

marker() { # DIR ROLE [LIBRARY_ID]
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "${3:-$LIB}" "$2" >"$1/.okphotos/root.json"
}

config() { # T [EXTRA_TOP_LEVEL_JSON]: config.json as config.writeFile (MarshalIndent) writes it
  cat >"$1/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "$1/working",
    "picked": "$1/picked",
    "backup": "$1/backup"
  },
  "settings": {
    "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
    "auto_demote": false,
    "verify": "hash",
    "transfers_per_root": 2,
    "watchdog_seconds": 30,
    "cache": {"originals_cap_bytes": 0, "previews_cap_bytes": 1000000000, "embedded_cap_bytes": 0,
              "proxies_cap_bytes": 1000000000, "inbox_min_free_bytes": 20000000000},
    "backup": {"schedule": {"mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false},
               "retention": {"daily": 7, "weekly": 4, "monthly": 12}},
    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
  }${2:+,
  $2}
}
EOF
  chmod 600 "$1/state/config.json"
}

mkgo() { # T: a fresh tree as okphotosd leaves it after a library was made and served
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" \
    "$t/working/Trip" "$t/picked" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  cp "$S/tpl/state/catalog/okphotos.db" "$t/state/catalog/okphotos.db"
  chmod 600 "$t/state/catalog/okphotos.db"
  # The catalog copies of the root paths (storageapi syncCatalogConfig).
  sqlite3 "$t/state/catalog/okphotos.db" "INSERT INTO settings(key, value) VALUES('root.working', '$t/working'),
    ('root.picked', '$t/picked'), ('root.backup', '$t/backup'); PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  sqlite3_clean_wal "$t/state/catalog/okphotos.db"
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  printf 'photo' >"$t/working/Trip/a.jpg"
  config "$t"
}

# Every path with type, mode, size and content hash (STATE/lock content excluded: okphotosd and
# this daemon both write their pid into it once they hold the lock).
manifest() { tree_manifest "$1" nolock; }

N=0
# refuse NAME WANT_STATUS PATTERN TREE ARGS...: the daemon exits with WANT_STATUS, says PATTERN,
# and the tree is byte for byte as before.
refuse() {
  local name=$1 want=$2 pat=$3 tree=$4
  shift 4
  N=$((N + 1))
  local before after st
  before=$(manifest "$tree")
  timeout 20 "$BIN" "$@" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  st=$?
  after=$(manifest "$tree")
  eq "$name: exit status" "$st" "$want"
  grep -q -- "$pat" "$S/r.err" && pass || fail "$name: stderr lacks [$pat]: $(cat "$S/r.err")"
  [ ! -s "$S/r.out" ] && pass || fail "$name: printed a URL: $(cat "$S/r.out")"
  [ "$before" = "$after" ] && pass || fail "$name: the tree changed: $(diff <(echo "$before") <(echo "$after") | head -5)"
}

URL=
start() { # start ARGS...: serve, set URL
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
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop: exit status" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]: sets ST, $S/body
  local args=(-s -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl "${args[@]}" "${URL}${2#/}") || ST=000
}

# ---- 1. a good tree serves ---------------------------------------------------------------------
G="$S/go1"
mkgo "$G"
B0=$(manifest "$G")
start --state "$G/state" --cache "$G/cache" || exit 1
req GET /api/status
eq "status" "$ST" 200
eq "status library_id" "$(jq -r .library.library_id "$S/body")" "$LIB"
eq "status state_dir" "$(jq -r .state_dir "$S/body")" "$G/state"
eq "status cache_dir" "$(jq -r .cache_dir "$S/body")" "$G/cache"
eq "status schema" "$(jq -r .library.schema "$S/body")" "$(ls internal/catalog/migrations/*.sql | wc -l)"
eq "status roots" "$(jq -c '[.library.roots[] | .state]' "$S/body")" '["online","online","online","unset"]' # live, all four roles (storageapi)
grep -q "working root $G/working: online" "$S/d.err" && pass || fail "working root not online: $(cat "$S/d.err")"
grep -q "picked root $G/picked: online" "$S/d.err" && pass || fail "picked root not online"
grep -q "backup root $G/backup: left alone" "$S/d.err" && pass || fail "backup root not left alone"
grep -q "temp $G/cache/tmp (default)" "$S/d.err" && pass || fail "temp default: $(cat "$S/d.err")"
eq "lock pid" "$(cat "$G/state/lock")" "$SERVER"
# The same lock as okphotosd: flock(1) on STATE/lock cannot take it, a second daemon exits 3.
flock -n "$G/state/lock" true && fail "STATE/lock is not held" || pass
refuse "second daemon" 3 "already running on this state directory" "$G" --state "$G/state" --cache "$G/cache"
# A catalog write through the library module, and a read back.
req POST /api/folders '{"op":"create","parent_id":null,"name":"Kyoto"}'
eq "create folder" "$ST" 200
eq "folder row" "$(sqlite3 "$G/state/catalog/okphotos.db" "SELECT count(*) FROM folders WHERE name = 'Kyoto'")" 1
req GET /api/folders
eq "folders" "$ST" 200
# Roots, settings and backup status are served (go_config.sh tests them); a read writes nothing.
for p in "GET /api/storage/roots" "GET /api/settings" "GET /api/backup"; do
  set -- $p
  req "$1" "$2"
  eq "config.json read $p" "$ST" 200
done
# The import module serves the layout (native/tests/state_import.sh tests it): a request is
# answered, not gated; okphotosd has no upload route.
req POST /api/import/scan '{}'
eq "import served: scan needs a source" "$ST/$(jq -r .param "$S/body")" 400/source
req POST "/api/import/upload?name=x.jpg" '{}'
eq "import served: no upload route" "$ST/$(jq -r .error "$S/body")" 404/not_found
# The library module serves the layout in full (library_go_layout): /img/ is answered from the
# Go CACHE and the originals (native/tests/state_media.sh tests it); an unknown sha is a 404.
req GET "/img/thumb/$(printf 'a%.0s' $(seq 64))/0"
eq "img served: unknown sha" "$ST/$(jq -r .error "$S/body")" 404/asset_not_found
# Restore serves the layout (okphotosd's journal; native/compat/state/restore.sh tests it):
# answered, not gated; without `replace` nothing is done.
req POST /api/backup/restore '{}'
eq "restore served: a library exists" "$ST/$(jq -r .error "$S/body")" 409/library_exists
# Develop serves the layout (native/tests/state_develop.sh tests it): answered, not gated; these
# write nothing.
req GET /api/assets/1/edit
eq "develop served: no such asset" "$ST/$(jq -r .error "$S/body")" 404/asset_not_found
req POST /api/develop/open '{}'
eq "develop served: open needs an asset" "$ST" 400
# The storage engine serves the layout (native/tests/state_storage.sh tests it): a verify of
# both roots starts (catalog rows only), apply without a plan id is a 400, the ops list reads.
req POST /api/storage/verify '{}'
eq "storage verify served" "$ST" 202
req POST /api/storage/apply '{}'
eq "storage apply served" "$ST/$(jq -r .param "$S/body")" 400/plan_id
req GET /api/storage/ops
eq "storage ops served" "$ST" 200
req POST /api/storage/rebuild '{"nope":1}'
eq "storage rebuild served (native/tests/state_rebuild.sh tests it): a bad body reads nothing" "$ST/$(jq -r .param "$S/body")" 400/nope
req GET /api/no-such-path
eq "unknown path" "$ST" 404
stop
A0=$(manifest "$G")
# The verify above is a job: its record is new in STATE/jobs (Go's history layout, read by both
# daemons, as okphotosd would write it). Nothing else is added; existing records stay.
NEWJOBS=$(comm -13 <(echo "$B0" | awk '$1 ~ /^\.\/state\/jobs\// {print $1}' | sort -u) \
                   <(echo "$A0" | awk '$1 ~ /^\.\/state\/jobs\// {print $1}' | sort -u))
eq "after serving: only job records added in STATE/jobs" "$(echo "$NEWJOBS" | grep -Evc '^(\./state/jobs/j_[0-9]+\.(json|log))?$')" 0
eq "after serving: the verify's job record" "$(echo "$NEWJOBS" | grep -c '^\./state/jobs/j_[0-9]*\.json$')" 1
A0=$(echo "$A0" | awk -v n="$NEWJOBS" 'BEGIN { split(n, a, "\n"); for (i in a) if (a[i] != "") skip[a[i]] = 1 }
  !(($1 in skip) || ($2 in skip))')
# Only the catalog changed (the folder row); WAL and SHM files are gone again.
# (Adding job records in ./state/jobs changes that directory's size on APFS.)
eq "after serving: changed files" "$(diff <(echo "$B0") <(echo "$A0") | grep '^>' | grep -v ' f 600 ' | grep -v '^> \./state/jobs d ' | awk '{print $3}' | sort -u | tr '\n' ' ')" "./state/catalog/okphotos.db "
eq "no files added" "$(diff <(echo "$B0" | awk '$2 ~ /^[fdl]$/{print $1}') <(echo "$A0" | awk '$2 ~ /^[fdl]$/{print $1}') | grep -c '^[<>]')" 0
flock -n "$G/state/lock" true && pass || fail "STATE/lock still held after stop"
# Held by another process (okphotosd): exit 3, nothing written.
flock "$G/state/lock" sleep 2 &
FL=$!
sleep 0.3
refuse "lock held by okphotosd" 3 "already running on this state directory" "$G" --state "$G/state" --cache "$G/cache"
wait "$FL"

# ---- 2. path selection -------------------------------------------------------------------------
# Environment and defaults as okphotosd (flag, OKPHOTOS_*, XDG/HOME), but --state is required.
refuse "no --state" 2 "needs an explicit" "$G" --cache "$G/cache"
refuse "--root with --state" 2 "exclusive" "$G" --root "$S/tpl" --state "$G/state"
refuse "init --state" 2 "init --state is refused" "$G" init --state "$G/state"
if [ "$(uname -s)" = Darwin ]; then
  DEF_CACHE="$HOME/Library/Caches/OKPhotos"
else
  DEF_CACHE="$HOME/.cache/okphotos"
fi
mkdir -p "$(dirname "$DEF_CACHE")" && cp -a "$G/cache" "$DEF_CACHE"
start --state "$G/state" || exit 1
grep -q "cache $DEF_CACHE" "$S/d.err" && pass || fail "default cache: $(cat "$S/d.err")"
stop
OKPHOTOS_CACHE="$G/cache" start --state "$G/state" || exit 1
grep -q "cache $G/cache, temp $G/cache/tmp" "$S/d.err" && pass || fail "OKPHOTOS_CACHE: $(cat "$S/d.err")"
stop
mkdir -m 700 "$S/tmpdir"
OKPHOTOS_TEMP="$S/tmpdir" start --state "$G/state" --cache "$G/cache" || exit 1
grep -q "temp $S/tmpdir (env)" "$S/d.err" && pass || fail "OKPHOTOS_TEMP: $(cat "$S/d.err")"
stop
start --state "$G/state" --cache "$G/cache" --temp "$S/tmpdir" || exit 1
grep -q "temp $S/tmpdir (cli)" "$S/d.err" && pass || fail "--temp: $(cat "$S/d.err")"
stop
# A missing STATE is a first start (native/tests/go_first.sh), but only with an explicit --cache.
refuse "missing state, no --cache" 1 "a NEW library is set up only with an explicit --cache" "$G" --state "$S/nope"
[ ! -e "$S/nope" ] && pass || fail "missing state, no --cache: $S/nope was created"
refuse "missing cache" 1 "does not exist" "$G" --state "$G/state" --cache "$S/nope"
refuse "missing temp" 1 "it must exist; nothing is created" "$G" --state "$G/state" --cache "$G/cache" --temp "$S/nope"
refuse "temp inside state" 1 "temp_dir" "$G" --state "$G/state" --cache "$G/cache" --temp "$G/state/inbox"
refuse "temp in a root" 1 "must not overlap the working storage root" "$G" --state "$G/state" --cache "$G/cache" --temp "$G/working/Trip"
refuse "cache inside state" 1 "must be different and neither may contain the other" "$G" --state "$G/state" --cache "$G/state/inbox"
chmod 770 "$G/state"
refuse "state writable by others" 1 "not writable by others" "$G" --state "$G/state" --cache "$G/cache"
chmod 700 "$G/state"
E="$S/empty"
mkdir -m 700 "$E" "$E/state" "$E/cache"
# An empty STATE with an explicit --cache is a first start (native/tests/go_first.sh); without it, refused.
refuse "never served by okphotosd, no --cache" 1 "only with an explicit --cache" "$E" --state "$E/state"
refuse "a native root's state" 1 "config.json" "$S/tpl" --state "$S/tpl/state" --cache "$S/tpl/cache"

# ---- 3. config.json ----------------------------------------------------------------------------
cfg_refuse() { # NAME PATTERN SED_EXPR | EXTRA
  local t="$S/c$N"
  mkgo "$t"
  if [ -n "$3" ]; then sed_i "$3" "$t/state/config.json"; else config "$t" "$4"; fi
  refuse "config: $1" 1 "$2" "$t" --state "$t/state" --cache "$t/cache"
  rm -rf "$t"
}
cfg_refuse "unknown top key" "unknown or misplaced key" "" '"future": 1'
cfg_refuse "unknown nested key" "unknown or misplaced key" 's/"auto_demote": false,/"auto_demote": false, "auto_magic": true,/'
cfg_refuse "version 2" "version must be from 1 to 1" 's/"version": 1,/"version": 2,/'
cfg_refuse "duplicate key" "appears twice" 's/"verify": "hash",/"verify": "hash", "verify": "size",/'
cfg_refuse "wrong type" "wrong type" 's/"transfers_per_root": 2,/"transfers_per_root": "2",/'
cfg_refuse "float" "wrong type" 's/"transfers_per_root": 2,/"transfers_per_root": 2.0,/'
cfg_refuse "range" "from 1 to 8" 's/"transfers_per_root": 2,/"transfers_per_root": 9,/'
cfg_refuse "enum" "must be one of" 's/"policy": "manual"/"policy": "sometimes"/'
cfg_refuse "clock" "HH:MM" 's/"at": "02:00"/"at": "24:00"/'
cfg_refuse "missing" "is missing" 's/"watchdog_seconds": 30,//'
cfg_refuse "interval needs minutes" "interval_minutes is required" 's/"mode": "daily"/"mode": "interval"/'
cfg_refuse "inbox reserve" "inbox_min_free_bytes must be from" 's/"inbox_min_free_bytes": 20000000000/"inbox_min_free_bytes": 5/'
cfg_refuse "not JSON" "not one JSON object" 's/^}$/}}/'
cfg_refuse "relative root" "clean absolute path" 's#"working": "[^"]*"#"working": "photos"#'
cfg_refuse "unclean root" "clean absolute path" 's#"working": "\([^"]*\)"#"working": "\1/"#'
cfg_refuse "nested roots" "must be different and neither may contain" 's#"picked": "\([^"]*\)/picked"#"picked": "\1/working/p"#'
cfg_refuse "root in state" "must not contain each other" 's#"picked": "\([^"]*\)/picked"#"picked": "\1/state/x"#'
cfg_refuse "temp_dir in cache data" "temp_dir" "" "\"temp_dir\": \"$S/c$N/cache/thumbs\""

# ---- 4. the catalog ------------------------------------------------------------------------------
cat_refuse() { # NAME PATTERN SQL|-  [SHELL]
  local t="$S/k$N"
  mkgo "$t"
  local db="$t/state/catalog/okphotos.db"
  [ "$3" != - ] && sqlite3 "$db" "$3" && sqlite3 "$db" "PRAGMA wal_checkpoint(TRUNCATE)" >/dev/null && sqlite3_clean_wal "$db"
  [ -n "${4-}" ] && eval "$4"
  refuse "catalog: $1" 1 "$2" "$t" --state "$t/state" --cache "$t/cache"
  rm -rf "$t"
}
LAST=$(ls internal/catalog/migrations/*.sql | wc -l)
cat_refuse "tampered older schema" "already contains migration" \
  "DELETE FROM schema_migrations WHERE version = $LAST; PRAGMA user_version = $((LAST - 1));"
cat_refuse "schema gap" "has a gap at version 2" \
  "DELETE FROM schema_migrations WHERE version = 2;"
cat_refuse "edited migration name" "was recorded with name" \
  "UPDATE schema_migrations SET name = '0001_other.sql' WHERE version = 1"
cat_refuse "newer schema" "newer than this program knows" \
  "INSERT INTO schema_migrations VALUES($((LAST + 1)), '9999_future.sql', 'x', '2026-12-16T00:00:00Z')"
cat_refuse "edited migration" "was recorded with sha256" "UPDATE schema_migrations SET sha256 = 'x' WHERE version = 1"
cat_refuse "user_version" "user_version" "PRAGMA user_version = 1"
cat_refuse "no library_id" "no valid library_id" "DELETE FROM settings WHERE key = 'library_id'"
cat_refuse "not WAL" "not in WAL mode" "PRAGMA journal_mode = DELETE"
cat_refuse "not SQLite" "not an SQLite database" - 'printf "not a database at all, padded to more than one hundred bytes ......................................................." >"$db"'
cat_refuse "damaged" "damaged" - 'sz=$(st_size "$db"); dd if=/dev/zero of="$db" bs=1 seek=$((sz - 2000)) count=1500 conv=notrunc status=none; printf "\xff\xff\xff\xff" | dd of="$db" bs=1 seek=$((4096 + 8)) conv=notrunc status=none'
cat_refuse "restore journal" "interrupted during a restore" - 'echo "{}" >"$t/state/snapshots/restore.json"'
cat_refuse "catalog symlink" "not a regular file" - 'mv "$db" "$db.real" && ln -s "$db.real" "$db"'

# ---- 5. roots: never repaired, unsupported ones never opened --------------------------------------
R="$S/roots"
mkgo "$R"
marker "$R/picked" picked ffffffffffffffffffffffffffffffff
sed_i 's#"working": "[^"]*"#"working": "okdisk://nas.local:8773/Photos"#' "$R/state/config.json"
BR=$(manifest "$R")
start --state "$R/state" --cache "$R/cache" || exit 1
grep -q "working root okdisk://nas.local:8773/Photos: left alone" "$S/d.err" && pass || fail "okdisk not left alone: $(cat "$S/d.err")"
grep -q "picked root $R/picked: offline, marker of another library" "$S/d.err" && pass || fail "foreign marker: $(cat "$S/d.err")"
stop
eq "roots: tree unchanged" "$(manifest "$R")" "$BR"

# ---- 6. the native --root mode is unchanged --------------------------------------------------
start --root "$S/tpl" || exit 1
req GET /api/status
eq "native root status" "$ST" 200
eq "native root library" "$(jq -r .library.library_id "$S/body")" "$LIB"
stop

echo "state.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ] || exit 1

if [ "${OKPHOTOS_COMPAT_GO:-0}" = 1 ]; then
  echo "state.sh: OKPHOTOS_COMPAT_GO=1: native/compat/state/roundtrip.sh"
  BIN="$BIN" sh native/compat/state/roundtrip.sh || exit 1
fi
exit 0
