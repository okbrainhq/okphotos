#!/bin/bash
# native/tests/go_migrate.sh - safe upgrade of existing Linux Go okphotosd catalogs
# (go_catalog_upgrade in native/go_migrate.c, wired into --state startup in native/main.c).
#
#   BIN=/abs/build/okphotos-native [HOOKS_BIN=/abs/build/native/okphotos-native-hooks] \
#     [OKPHOTOSD=/abs/build/okphotosd] bash native/tests/go_migrate.sh
#
# Tests:
#   1. Real generated older schemas (v1, v2, v3 from internal/catalog/migrations/*.sql) populated
#      with folders, assets, marks, edits, keywords, collections, edit_history, presets, filters,
#      batches, done ops, backups, cache_entries, imports/import_files (v2+), verify_runs/findings
#      (v3+) upgrade cleanly under --state startup with all data, foreign keys, triggers, and
#      a secure durable 0600 pre-upgrade rollback copy (.replaced-v<ver>-<stamp>) intact without
#      clobbering unexpected files, plus rollback restoration checks.
#   2. Current-schema catalog without WAL is a strict no-op (byte-for-byte, inode and mtime
#      unchanged, no extra rollback copy); current-schema catalogs WITH uncheckpointed WAL (both
#      normal writes in -wal and first-open crash where all tables/migrations/library_id live only
#      in -wal, with and without -shm) open cleanly WITHOUT full-size scratch copies (verified in
#      a 0500 read-only dir) and clean owned abandoned scratch dirs first.
#   3. Direct C hook test of explicit go_catalog_upgrade (live, keeps durable rollback copy) vs
#      go_catalog_upgrade_staged (staged snapshots, never creates/accumulates rollback copies in
#      restore workspace, refuses -wal/-shm).
#   4. Fail-closed refusals leave every tree byte-for-byte untouched: future/newer schema (incl.
#      in active WAL), gaps, edited migration name/sha256, user_version mismatch, missing/bad
#      library_id, empty schema_migrations, corrupt DB, corrupt WAL header, broken foreign key,
#      non-WAL, forged schema, read-only older DB, interrupted work (live ops, running imports,
#      running/paused verify_runs, unstored imported assets, older -wal/-shm including real
#      uncheckpointed v2 WAL and first-open v2 WAL, -journal, leftover .pre-upgrade/.pre-upgrade.tmp,
#      suspicious/tampered/hard-linked scratch entries), held state lock (exit 3), and pending
#      restore.json journal.
#   5. Fault & crash safety (HOOKS_BIN): injected migration failure and post-upgrade row-count loss
#      leave original byte-for-byte/inode untouched with zero rollback copy/leftovers and clean
#      retry; crashes at after_copy/mid_tx/after_commit leave original untouched with no rollback
#      copy; crash at after_rollback leaves original untouched (nlink=1) AND durable 0600 rollback
#      copy (separate inode, nlink=1) safe for both native retry (never clobbering) and Go reopen;
#      crash at after_install leaves durably upgraded catalog + rollback copy and cleans scratch.
#   6. Real Go okphotosd reopen of upgraded v1, v2, v3 catalogs (verifying rollback copy stays
#      untouched), Go reopen right after after_rollback crash (zero stale hard link risk), and
#      Go SIGKILL WAL recovery (both first-open and normal current-schema active WAL).
set -u

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
HBIN=${HOOKS_BIN:-}
GOD=${OKPHOTOSD:-}
[ -x "$BIN" ] || { echo "go_migrate.sh: $BIN is not executable" >&2; exit 1; }
[ -z "$HBIN" ] || [ -x "$HBIN" ] || { echo "go_migrate.sh: $HBIN is not executable" >&2; exit 1; }
[ -z "$GOD" ] || [ -x "$GOD" ] || { echo "go_migrate.sh: $GOD is not executable" >&2; exit 1; }
for t in curl jq sqlite3 sha256sum flock python3; do
  command -v "$t" >/dev/null || { echo "go_migrate.sh: $t not found" >&2; exit 1; }
done
[ -d internal/catalog/migrations ] || { echo "go_migrate.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-gomig-test.XXXXXX") || exit 1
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
export no_proxy='*' NO_PROXY='*' http_proxy= HTTP_PROXY= https_proxy= HTTPS_PROXY= all_proxy= ALL_PROXY=
export GOPROXY=off GOTOOLCHAIN=local
mkdir -p "$HOME"

pass() { PASSES=$((PASSES + 1)); }
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: got [$2] want [$3]"; fi; }

MIGS=(internal/catalog/migrations/*.sql)
LAST=${#MIGS[@]}
[ "$LAST" -ge 4 ] || { echo "go_migrate.sh: expected at least 4 migrations, found $LAST" >&2; exit 1; }

LIB="0123456789abcdef0123456789abcdef"

marker() { # DIR ROLE
  mkdir -p "$1/.okphotos"
  printf '{\n  "format": "okphotos-root",\n  "version": 1,\n  "library_id": "%s",\n  "role": "%s",\n  "created_at": "2026-12-16T10:00:00Z"\n}\n' \
    "$LIB" "$2" >"$1/.okphotos/root.json"
}

config() { # T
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
    "backup": {"schedule": {"mode": "off", "at": "03:00", "interval_minutes": null, "after_apply": false},
               "retention": {"daily": 7, "weekly": 4, "monthly": 12}},
    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
  }
}
EOF
  chmod 600 "$1/state/config.json"
}

# Emit SQL that populates schema version VER (1..LAST) from the real internal/catalog/migrations/*.sql.
emit_db_sql() { # VER ROOT_PREFIX
  local ver=$1 pfx=$2
  echo "PRAGMA foreign_keys = OFF;"
  echo "PRAGMA legacy_alter_table = ON;"
  echo "CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, name TEXT NOT NULL, sha256 TEXT NOT NULL, applied_at TEXT NOT NULL);"
  local k=0 f b sum
  for f in "${MIGS[@]}"; do
    k=$((k + 1))
    [ "$k" -le "$ver" ] || break
    b=${f##*/}
    sum=$(sha256sum "$f" | cut -c1-64)
    cat "$f"
    echo ";"
    echo "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES($k, '$b', '$sum', '2026-01-0${k}T00:00:00Z');"
    echo "PRAGMA user_version = $k;"
  done
  echo "PRAGMA legacy_alter_table = OFF;"
  echo "PRAGMA foreign_keys = ON;"
  cat <<SQL
INSERT INTO settings(key, value) VALUES
  ('library_id', '$LIB'),
  ('root.working', '$pfx/working'),
  ('root.picked', '$pfx/picked'),
  ('root.backup', '$pfx/backup');
INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
  (1, NULL, '2026', '2026', '2026', '2026', '2026-01-01T10:00:00Z'),
  (2, 1, 'Kyoto', 'kyoto', '2026/Kyoto', '2026/kyoto', '2026-01-02T10:00:00Z');
INSERT INTO assets(
  id, sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at,
  make, model, lens, iso, shutter, aperture, focal, width, height, orientation,
  rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json, edit_updated_at,
  meta_rev, tier, stored_path, sidecar_rev_stored, local_state, want_tier, want_path, trashed_at
) VALUES
  (10, x'0000000000000000000000000000000000000000000000000000000000000001', 12345, 'raw', 2, 'DSC0001.DNG', 'dsc0001.dng',
   '2026-01-02T09:30:00', '2026-01-02T11:00:00Z', 'Leica', 'Q3', '28mm', 100, 0.004, 2.0, 28.0,
   6000, 4000, 1, 5, 'pick', 'green', 0, '/card/DSC0001.DNG', 'i_00001',
   2, '{"exposure":0.5}', '2026-01-03T12:00:00Z', 3, 'picked', '2026/Kyoto/DSC0001.DNG',
   3, 'none', 'picked', '2026/Kyoto/DSC0001.DNG', NULL),
  (11, x'0000000000000000000000000000000000000000000000000000000000000002', 5432, 'jpeg', 2, 'IMG_0002.JPG', 'img_0002.jpg',
   '2026-01-02T09:31:00', '2026-01-02T11:00:01Z', 'Leica', 'Q3', '28mm', 200, 0.008, 2.8, 28.0,
   6000, 4000, 1, 3, 'none', 'blue', 0, '/card/IMG_0002.JPG', 'i_00001',
   0, NULL, NULL, 1, 'working', '2026/Kyoto/IMG_0002.JPG',
   1, 'none', 'working', '2026/Kyoto/IMG_0002.JPG', NULL),
  (12, x'0000000000000000000000000000000000000000000000000000000000000003', 3210, 'jpeg', 1, 'OLD.JPG', 'old.jpg',
   '2026-01-01T08:00:00', '2026-01-01T10:05:00Z', '', '', '', 0, 0, 0, 0,
   1000, 800, 1, 0, 'reject', 'red', 0, '/card/OLD.JPG', NULL,
   0, NULL, NULL, 1, 'working', '.okphotos/trash/OLD.JPG',
   1, 'none', 'working', '2026/OLD.JPG', '2026-01-04T00:00:00Z');
INSERT INTO keywords(id, name, name_fold, created_at) VALUES (1, 'Travel', 'travel', '2026-01-02T12:00:00Z');
INSERT INTO asset_keywords(keyword_id, asset_id) VALUES (1, 10), (1, 11);
INSERT INTO collections(id, name, name_fold, created_at, updated_at) VALUES
  (1, 'Best', 'best', '2026-01-02T12:00:00Z', '2026-01-02T12:00:00Z');
INSERT INTO collection_assets(collection_id, asset_id, added_at) VALUES (1, 10, '2026-01-02T12:01:00Z');
INSERT INTO presets(id, name, name_fold, groups, params, created_at, updated_at) VALUES
  (1, 'Warm', 'warm', '["tone"]', '{"exposure":0.25}', '2026-01-02T12:00:00Z', '2026-01-02T12:00:00Z');
INSERT INTO edit_history(id, asset_id, rev, at, label, params) VALUES
  (1, 10, 1, '2026-01-03T11:00:00Z', 'Initial', '{"exposure":0.2}'),
  (2, 10, 2, '2026-01-03T12:00:00Z', 'Tweak', '{"exposure":0.5}');
INSERT INTO saved_filters(id, name, name_fold, query, created_at, updated_at) VALUES
  (1, 'Picks', 'picks', 'flag=pick', '2026-01-02T12:00:00Z', '2026-01-02T12:00:00Z');
INSERT INTO batches(id, plan_id, kind, kinds, created_at, applied_at, finished_at, summary) VALUES
  (1, 'p_001', 'sync', '["store"]', '2026-01-02T11:00:00Z', '2026-01-02T11:00:01Z', '2026-01-02T11:00:05Z', '{}');
INSERT INTO ops(id, batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, attempts, bytes, created_at, updated_at) VALUES
  (1, 1, 'store', 10, 'inbox', 'i_00001/a.dng', 'picked', '2026/Kyoto/DSC0001.DNG', 'done', 'done', 1, 12345, '2026-01-02T11:00:01Z', '2026-01-02T11:00:05Z');
INSERT INTO backups(id, name, at, path, sha256, size, schema_version, asset_count, state, created_at, updated_at) VALUES
  (1, 'okphotos-20260103T000000Z.db.gz', '2026-01-03T00:00:00Z', '', 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 4096, $ver, 3, 'ok', '2026-01-03T00:00:00Z', '2026-01-03T00:00:01Z');
INSERT INTO cache_entries(kind, key, bytes, last_used, pins) VALUES ('thumbs', 'k1.jpg', 2048, 1700000000, 0);
SQL
  if [ "$ver" -ge 2 ]; then
    cat <<SQL
INSERT INTO imports(seq, import_id, source, dest_folder, state, created_at, finished_at) VALUES
  (1, 'i_00001', '/card', '2026/Kyoto', 'done', '2026-01-02T10:59:00Z', '2026-01-02T11:01:00Z');
INSERT INTO import_files(import_id, idx, rel, source_path, size, mtime_ns, format, folder, dest_name, status, state, asset_id) VALUES
  ('i_00001', 0, 'DSC0001.DNG', '/card/DSC0001.DNG', 12345, 1700000000, 'raw', '2026/Kyoto', 'DSC0001.DNG', 'new', 'stored', 10),
  ('i_00001', 1, 'IMG_0002.JPG', '/card/IMG_0002.JPG', 5432, 1700000001, 'jpeg', '2026/Kyoto', 'IMG_0002.JPG', 'new', 'stored', 11);
SQL
  fi
  if [ "$ver" -ge 3 ]; then
    cat <<SQL
INSERT INTO verify_runs(id, depth, roles, state, phase, cursor, checked, bytes_hashed, created_at, updated_at, finished_at) VALUES
  (1, 'quick', 'picked,working', 'done', 'done', 12, 3, 0, '2026-01-03T01:00:00Z', '2026-01-03T01:00:05Z', '2026-01-03T01:00:05Z');
INSERT INTO verify_findings(run_id, seq, phase, finding, repair, asset_id, name, src_root, src, size) VALUES
  (1, 1, 'walk', 'sidecar_stale', NULL, 10, 'DSC0001.DNG', 'picked', '2026/Kyoto/DSC0001.DNG', 12345);
SQL
  fi
}

# Build a clean checkpointed catalog at schema version VER (1..LAST).
build_db() { # DBPATH VER [ROOT_PREFIX]
  local db=$1 ver=$2 pfx=${3:-$S/fake}
  rm -f "$db" "$db-wal" "$db-shm" "$db-journal"
  {
    echo "PRAGMA journal_mode = WAL;"
    emit_db_sql "$ver" "$pfx"
    echo "PRAGMA foreign_key_check;"
    echo "PRAGMA wal_checkpoint(TRUNCATE);"
  } | sqlite3 -bail "$db" >/dev/null || { echo "go_migrate.sh: build_db v$ver failed" >&2; exit 1; }
  chmod 600 "$db"
}

# Build a first-open crash DB at schema VER: main DB file is a 4096-byte WAL header with 0 tables
# and user_version=0; ALL migrations, library_id, and rows live ONLY in the uncheckpointed -wal.
build_first_open_wal_db() { # DBPATH VER [ROOT_PREFIX]
  local db=$1 ver=$2 pfx=${3:-$S/fake}
  rm -f "$db" "$db-wal" "$db-shm" "$db-journal"
  local sqlfile="$S/first_open.sql"
  emit_db_sql "$ver" "$pfx" >"$sqlfile"
  python3 - "$db" "$sqlfile" <<'PY' || { echo "go_migrate.sh: build_first_open_wal_db failed" >&2; exit 1; }
import os, sqlite3, sys
db_path, sql_path = sys.argv[1], sys.argv[2]
os.umask(0o077)
c = sqlite3.connect(db_path, isolation_level=None)
c.execute("PRAGMA journal_mode = WAL")
c.execute("PRAGMA wal_autocheckpoint = 0")
with open(sql_path, "r", encoding="utf-8") as f:
    sql = f.read()
c.executescript(sql)
os._exit(0)
PY
  chmod 600 "$db" "$db-wal"
  [ -f "$db-shm" ] && chmod 600 "$db-shm"
}

# Append an uncheckpointed WAL transaction to an existing WAL database and exit abruptly.
append_uncheckpointed_wal() { # DBPATH SQL
  local db=$1 sql=$2
  python3 - "$db" "$sql" <<'PY' || { echo "go_migrate.sh: append_uncheckpointed_wal failed" >&2; exit 1; }
import os, sqlite3, sys
db_path, sql = sys.argv[1], sys.argv[2]
os.umask(0o077)
c = sqlite3.connect(db_path, isolation_level=None)
c.execute("PRAGMA wal_autocheckpoint = 0")
c.execute("BEGIN IMMEDIATE")
c.executescript(sql)
os._exit(0)
PY
  chmod 600 "$db" "$db-wal"
  [ -f "$db-shm" ] && chmod 600 "$db-shm"
}

mkgo_layout() { # T
  local t=$1
  mkdir -p "$t" && chmod 700 "$t"
  (umask 077 && mkdir -p "$t/state/catalog" "$t/state/inbox" "$t/state/jobs" "$t/state/snapshots" \
    "$t/cache/thumbs" "$t/cache/previews" "$t/cache/embedded" "$t/cache/originals" "$t/cache/proxies" "$t/cache/tmp" \
    "$t/working/2026/Kyoto" "$t/picked/2026/Kyoto" "$t/backup")
  (umask 077 && : >"$t/state/lock")
  marker "$t/working" working
  marker "$t/picked" picked
  marker "$t/backup" backup
  config "$t"
}

mkgo_ver() { # T VER
  local t=$1 ver=$2
  mkgo_layout "$t"
  build_db "$t/state/catalog/okphotos.db" "$ver" "$t"
}

manifest() {
  (cd "$1" && find . \( -path ./state/lock -printf '%p %y %m\n' \) -o -printf '%p %y %m %s\n' | LC_ALL=C sort &&
    find . -type f ! -path ./state/lock -print0 | LC_ALL=C sort -z | xargs -0 sha256sum)
}

URL=
start_bin() { # KIND CMD ARGS...
  local kind=$1
  shift
  "$@" --port 0 >"$S/d.out" 2>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 200); do
    if [ "$kind" = go ]; then
      URL=$(sed -n 's/.*listening on \(http:\/\/127\.0\.0\.1:[0-9]*\/\).*/\1/p' "$S/d.out" "$S/d.err" 2>/dev/null | head -1)
    else
      URL=$(head -n1 "$S/d.out" 2>/dev/null)
    fi
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.1
  done
  wait "$SERVER" 2>/dev/null
  SERVER=
  return 1
}
stop_srv() {
  [ -n "$SERVER" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop: exit status" "$?" 0
  SERVER=
}
ST=
req() { # METHOD PATH [BODY]
  local args=(-s --noproxy '*' -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl "${args[@]}" "${URL}${2#/}") || ST=000
}

no_leftovers() { # LABEL DB
  local label=$1 db=$2
  local d b scratch
  d=$(dirname "$db")
  b=$(basename "$db")
  for sfx in .pre-upgrade .pre-upgrade.tmp -wal -shm -journal; do
    [ ! -e "${db}${sfx}" ] && pass || fail "$label: leftover ${db}${sfx}"
  done
  scratch=$(find "$d" -maxdepth 1 -name ".${b}.upgrade-*")
  [ -z "$scratch" ] && pass || fail "$label: leftover scratch [$scratch]"
}

count_rollbacks() { # DB [VER]
  local d b ver=${2:-}
  d=$(dirname "$1")
  b=$(basename "$1")
  if [ -n "$ver" ]; then
    find "$d" -maxdepth 1 -name "${b}.replaced-v${ver}-*" | wc -l
  else
    find "$d" -maxdepth 1 -name "${b}.replaced-*" | wc -l
  fi
}

verify_rollback_copy() { # LABEL DB VER ORIG_SHA [WANT_COUNT]
  local label=$1 db=$2 ver=$3 orig_sha=$4 want_n=${5:-1}
  local d b rb rbs cnt
  d=$(dirname "$db")
  b=$(basename "$db")
  cnt=$(count_rollbacks "$db" "$ver")
  eq "$label: rollback copy count" "$cnt" "$want_n"
  rb=$(find "$d" -maxdepth 1 -name "${b}.replaced-v${ver}-*" | LC_ALL=C sort | head -n 1)
  [ -f "$rb" ] && pass || { fail "$label: missing rollback copy"; return; }
  eq "$label: rollback mode 600" "$(stat -c '%a' "$rb")" 600
  eq "$label: rollback nlink 1" "$(stat -c '%h' "$rb")" 1
  eq "$label: live db nlink 1" "$(stat -c '%h' "$db")" 1
  [ "$(stat -c '%i' "$rb")" != "$(stat -c '%i' "$db")" ] && pass || fail "$label: rollback shares inode with live db"
  eq "$label: rollback sha matches pre-upgrade" "$(sha256sum <"$rb" | cut -c1-64)" "$orig_sha"
  eq "$label: rollback user_version" "$(sqlite3 "file:$rb?immutable=1" 'PRAGMA user_version;')" "$ver"
  eq "$label: rollback integrity_check" "$(sqlite3 "file:$rb?immutable=1" 'PRAGMA integrity_check;')" ok
  for sfx in -wal -shm -journal; do
    [ ! -e "${rb}${sfx}" ] && pass || fail "$label: unexpected rollback sidecar ${rb}${sfx}"
  done
}

verify_upgraded_db() { # LABEL DB VER
  local label=$1 db=$2 orig_ver=$3
  eq "$label: integrity_check" "$(sqlite3 "$db" 'PRAGMA integrity_check;')" ok
  eq "$label: foreign_key_check" "$(sqlite3 "$db" 'PRAGMA foreign_key_check;' | wc -l)" 0
  eq "$label: journal_mode" "$(sqlite3 "$db" 'PRAGMA journal_mode;')" wal
  eq "$label: user_version" "$(sqlite3 "$db" 'PRAGMA user_version;')" "$LAST"
  eq "$label: schema_migrations count" "$(sqlite3 "$db" 'SELECT count(*) FROM schema_migrations;')" "$LAST"
  local k=0 f b want got
  for f in "${MIGS[@]}"; do
    k=$((k + 1))
    b=${f##*/}
    want="$k|$b|$(sha256sum "$f" | cut -c1-64)"
    got=$(sqlite3 "$db" "SELECT version || '|' || name || '|' || sha256 FROM schema_migrations WHERE version = $k;")
    eq "$label: migration $k row" "$got" "$want"
  done
  eq "$label: library_id" "$(sqlite3 "$db" "SELECT value FROM settings WHERE key='library_id';")" "$LIB"
  eq "$label: folders survived" "$(sqlite3 "$db" "SELECT count(*) FROM folders;")" 2
  eq "$label: assets survived" "$(sqlite3 "$db" "SELECT count(*) FROM assets;")" 3
  eq "$label: asset 10 data" "$(sqlite3 "$db" "SELECT name || '|' || rating || '|' || flag || '|' || edit_rev || '|' || edit_json || '|' || tier || '|' || coalesce(copy_of, 'NULL') || '|' || copy_name FROM assets WHERE id = 10;")" \
    'DSC0001.DNG|5|pick|2|{"exposure":0.5}|picked|NULL|'
  eq "$label: asset_keywords FK survived" "$(sqlite3 "$db" "SELECT count(*) FROM asset_keywords WHERE asset_id IN (10, 11);")" 2
  eq "$label: collection_assets FK survived" "$(sqlite3 "$db" "SELECT count(*) FROM collection_assets WHERE asset_id = 10;")" 1
  eq "$label: edit_history FK survived" "$(sqlite3 "$db" "SELECT count(*) FROM edit_history WHERE asset_id = 10;")" 2
  eq "$label: presets/filters/backups/cache" "$(sqlite3 "$db" "SELECT (SELECT count(*) FROM presets) || ',' || (SELECT count(*) FROM saved_filters) || ',' || (SELECT count(*) FROM batches) || ',' || (SELECT count(*) FROM ops) || ',' || (SELECT count(*) FROM backups) || ',' || (SELECT count(*) FROM cache_entries);")" \
    "1,1,1,1,1,1"
  if [ "$orig_ver" -ge 2 ]; then
    eq "$label: imports/import_files survived" "$(sqlite3 "$db" "SELECT (SELECT count(*) FROM imports) || ',' || (SELECT count(*) FROM import_files WHERE asset_id IN (10,11));")" "1,2"
  else
    eq "$label: imports table added" "$(sqlite3 "$db" "SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN ('imports','import_files');")" 2
  fi
  if [ "$orig_ver" -ge 3 ]; then
    eq "$label: verify_runs/findings survived" "$(sqlite3 "$db" "SELECT (SELECT count(*) FROM verify_runs) || ',' || (SELECT count(*) FROM verify_findings WHERE asset_id = 10);")" "1,1"
  else
    eq "$label: verify tables added" "$(sqlite3 "$db" "SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN ('verify_runs','verify_findings');")" 2
  fi
  no_leftovers "$label" "$db"
}

# ---- 1. Real generated older schemas (v1, v2, v3) upgrade on --state startup -------------------
declare -A UP_ORIG_SHA
for ver in 1 2 3; do
  T="$S/up_v$ver"
  mkgo_ver "$T" "$ver"
  ORIG_SHA=$(sha256sum <"$T/state/catalog/okphotos.db" | cut -c1-64)
  UP_ORIG_SHA[$ver]=$ORIG_SHA
  start_bin native "$BIN" --state "$T/state" --cache "$T/cache" || { fail "v$ver: start failed: $(cat "$S/d.err")"; continue; }
  grep -q "upgraded catalog .* from schema $ver to $LAST (rollback copy: okphotos.db.replaced-v$ver-" "$S/d.err" && pass || fail "v$ver: missing upgrade/rollback log: $(cat "$S/d.err")"
  req GET /api/status
  eq "v$ver: status" "$ST" 200
  eq "v$ver: status schema" "$(jq -r .library.schema "$S/body")" "$LAST"
  eq "v$ver: status library_id" "$(jq -r .library.library_id "$S/body")" "$LIB"
  eq "v$ver: status assets" "$(jq -r '.library.assets | tostring' "$S/body")" 2
  eq "v$ver: status trashed" "$(jq -r '.library.trashed | tostring' "$S/body")" 1
  req GET /api/folders
  eq "v$ver: folders API" "$ST/$(jq '[.folders[]] | length' "$S/body")" 200/2
  req GET /api/assets
  eq "v$ver: assets API" "$ST/$(jq '[.items[]] | length' "$S/body")" 200/2
  req GET /api/keywords
  eq "v$ver: keywords API" "$ST/$(jq -r '.keywords[0].name' "$S/body")" 200/Travel
  req GET /api/collections
  eq "v$ver: collections API" "$ST/$(jq -r '.collections[0].name' "$S/body")" 200/Best
  stop_srv
  verify_upgraded_db "v$ver" "$T/state/catalog/okphotos.db" "$ver"
  verify_rollback_copy "v$ver" "$T/state/catalog/okphotos.db" "$ver" "$ORIG_SHA" 1
  # Verify v4 ops_live_* triggers work after the assets table rebuild.
  eq "v$ver: ops_live trigger" "$(sqlite3 "$T/state/catalog/okphotos.db" "
    BEGIN;
    INSERT INTO ops(id, kind, asset_id, step, state, created_at, updated_at) VALUES(99, 'sidecar_put', 10, 'put', 'queued', '2026-01-05T00:00:00Z', '2026-01-05T00:00:00Z');
    SELECT live_ops FROM assets WHERE id = 10;
    ROLLBACK;")" 1
done

# ---- 1b. Rollback copy restoration & never-clobber unexpected files ----------------------------
TRB="$S/rollback_restore_v2"
mkgo_ver "$TRB" 2
RB_ORIG_SHA=$(sha256sum <"$TRB/state/catalog/okphotos.db" | cut -c1-64)
# Pre-populate unexpected files/symlinks for the current & next few seconds to prove non-clobbering.
NOW_S=$(date -u +%s)
CLOBBER_FILES=()
for dt in 0 1 2 3; do
  stmp=$(date -u -d "@$((NOW_S + dt))" +%Y%m%dT%H%M%SZ)
  cf="$TRB/state/catalog/okphotos.db.replaced-v2-$stmp"
  if [ "$dt" -eq 0 ]; then
    ln -s /nonexistent-sentinel "$cf"
  else
    printf 'sentinel-%d\n' "$dt" >"$cf" && chmod 600 "$cf"
  fi
  CLOBBER_FILES+=("$cf")
done
start_bin native "$BIN" --state "$TRB/state" --cache "$TRB/cache" || fail "rollback non-clobber: start failed: $(cat "$S/d.err")"
stop_srv
verify_upgraded_db "rollback non-clobber" "$TRB/state/catalog/okphotos.db" 2
[ -L "${CLOBBER_FILES[0]}" ] && eq "rollback non-clobber: symlink target intact" "$(readlink "${CLOBBER_FILES[0]}")" /nonexistent-sentinel || fail "rollback non-clobber: symlink clobbered"
for dt in 1 2 3; do
  eq "rollback non-clobber: file $dt intact" "$(cat "${CLOBBER_FILES[$dt]}")" "sentinel-$dt"
done
REAL_RB=$(find "$TRB/state/catalog" -maxdepth 1 -name 'okphotos.db.replaced-v2-*-1' | head -n 1)
[ -f "$REAL_RB" ] && pass || fail "rollback non-clobber: expected non-colliding -1 rollback copy"
if [ -f "$REAL_RB" ]; then
  eq "rollback non-clobber: sha matches pre-upgrade" "$(sha256sum <"$REAL_RB" | cut -c1-64)" "$RB_ORIG_SHA"
  eq "rollback non-clobber: mode 600" "$(stat -c '%a' "$REAL_RB")" 600
  # Perform actual rollback by moving the preserved copy back to okphotos.db.
  mv -f "$REAL_RB" "$TRB/state/catalog/okphotos.db"
  eq "rollback restore: sha matches original v2" "$(sha256sum <"$TRB/state/catalog/okphotos.db" | cut -c1-64)" "$RB_ORIG_SHA"
  eq "rollback restore: user_version back to 2" "$(sqlite3 "$TRB/state/catalog/okphotos.db" 'PRAGMA user_version;')" 2
  eq "rollback restore: integrity_check" "$(sqlite3 "$TRB/state/catalog/okphotos.db" 'PRAGMA integrity_check;')" ok
fi

# ---- 2a. Current schema WITHOUT WAL is a strict no-op (and keeps existing rollback copy) -------
CUR="$S/up_v3"
DB="$CUR/state/catalog/okphotos.db"
B_SUM=$(sha256sum <"$DB" | cut -c1-64)
B_STAT=$(stat -c '%i %s %Y' "$DB")
B_RB_CNT=$(count_rollbacks "$DB" 3)
start_bin native "$BIN" --state "$CUR/state" --cache "$CUR/cache" || fail "current no-op: start: $(cat "$S/d.err")"
req GET /api/status
eq "current no-op: status" "$ST/$(jq -r .library.schema "$S/body")" "200/$LAST"
grep -q "upgraded catalog" "$S/d.err" && fail "current no-op: unexpectedly logged upgrade" || pass
stop_srv
eq "current no-op: sha256 unchanged" "$(sha256sum <"$DB" | cut -c1-64)" "$B_SUM"
eq "current no-op: inode/size/mtime unchanged" "$(stat -c '%i %s %Y' "$DB")" "$B_STAT"
eq "current no-op: rollback count unchanged" "$(count_rollbacks "$DB" 3)" "$B_RB_CNT"
no_leftovers "current no-op" "$DB"

# ---- 2b. Current schema WITH uncheckpointed WAL (with and without -shm) ------------------------
for shm_mode in with_shm no_shm; do
  TW="$S/cur_wal_$shm_mode"
  mkgo_ver "$TW" "$LAST"
  WDB="$TW/state/catalog/okphotos.db"
  append_uncheckpointed_wal "$WDB" \
    "INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES(3, 1, 'WalFresh', 'walfresh', '2026/WalFresh', '2026/walfresh', '2026-01-05T00:00:00Z');"
  [ "$shm_mode" = no_shm ] && rm -f "$WDB-shm"
  [ -s "$WDB-wal" ] && pass || fail "cur_wal $shm_mode: expected non-empty -wal"
  # Confirm immutable read does NOT see WalFresh (only in -wal).
  eq "cur_wal $shm_mode: WalFresh only in -wal" \
    "$(sqlite3 "file:$WDB?immutable=1" "SELECT count(*) FROM folders WHERE name='WalFresh';")" 0
  # Seed a verified owned abandoned scratch dir beside the active WAL DB: must be cleaned first.
  ABAND="$TW/state/catalog/.okphotos.db.upgrade-ab1234"
  mkdir -m 700 "$ABAND"
  printf 'stale' >"$ABAND/upgrade.db" && chmod 600 "$ABAND/upgrade.db"
  start_bin native "$BIN" --state "$TW/state" --cache "$TW/cache" || { fail "cur_wal $shm_mode: start failed: $(cat "$S/d.err")"; continue; }
  grep -q "upgraded catalog" "$S/d.err" && fail "cur_wal $shm_mode: unexpectedly logged upgrade" || pass
  [ ! -e "$ABAND" ] && pass || fail "cur_wal $shm_mode: owned abandoned scratch dir not cleaned"
  req GET /api/status
  eq "cur_wal $shm_mode: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
  req GET /api/folders
  eq "cur_wal $shm_mode: WalFresh served from WAL" "$ST/$(jq '[.folders[] | select(.name=="WalFresh")] | length' "$S/body")" 200/1
  stop_srv
  eq "cur_wal $shm_mode: integrity_check" "$(sqlite3 "$WDB" 'PRAGMA integrity_check;')" ok
  eq "cur_wal $shm_mode: foreign_key_check" "$(sqlite3 "$WDB" 'PRAGMA foreign_key_check;' | wc -l)" 0
  eq "cur_wal $shm_mode: no rollback copy created" "$(count_rollbacks "$WDB")" 0
  no_leftovers "cur_wal $shm_mode" "$WDB"
done

# ---- 2c. Current schema FIRST-OPEN CRASH (all tables/migrations/library_id ONLY in -wal) -------
for shm_mode in with_shm no_shm; do
  TF1="$S/first_open_$shm_mode"
  mkgo_layout "$TF1"
  FDB="$TF1/state/catalog/okphotos.db"
  build_first_open_wal_db "$FDB" "$LAST" "$TF1"
  [ "$shm_mode" = no_shm ] && rm -f "$FDB-shm"
  [ -s "$FDB-wal" ] && pass || fail "first_open $shm_mode: expected non-empty -wal"
  # Confirm main DB file alone has 0 tables and user_version=0 under ?immutable=1.
  eq "first_open $shm_mode: main file has 0 tables" \
    "$(sqlite3 "file:$FDB?immutable=1" "SELECT count(*) FROM sqlite_master;")" 0
  eq "first_open $shm_mode: main file user_version=0" \
    "$(sqlite3 "file:$FDB?immutable=1" "PRAGMA user_version;")" 0
  start_bin native "$BIN" --state "$TF1/state" --cache "$TF1/cache" || { fail "first_open $shm_mode: start failed: $(cat "$S/d.err")"; continue; }
  grep -q "upgraded catalog" "$S/d.err" && fail "first_open $shm_mode: unexpectedly logged upgrade" || pass
  req GET /api/status
  eq "first_open $shm_mode: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
  eq "first_open $shm_mode: assets" "$(jq -r '.library.assets | tostring' "$S/body")" 2
  req GET /api/folders
  eq "first_open $shm_mode: folders" "$ST/$(jq '[.folders[]] | length' "$S/body")" 200/2
  stop_srv
  verify_upgraded_db "first_open $shm_mode" "$FDB" "$LAST"
  eq "first_open $shm_mode: no rollback copy created" "$(count_rollbacks "$FDB")" 0
done

# ---- 3. Direct C hook test: go_catalog_upgrade (live) vs go_catalog_upgrade_staged -------------
MIG_OBJ=$(dirname "$BIN")/native/obj/go_migrate.o
[ -f "$MIG_OBJ" ] || MIG_OBJ=build/native/obj/go_migrate.o
if command -v cc >/dev/null && [ -f "$MIG_OBJ" ]; then
  cat >"$S/hook_test.c" <<'EOF'
#include "go_layout.h"
#include <stdio.h>
#include <string.h>
int go_catalog_upgrade_staged(const char *path, char *err, size_t errcap);
int main(int argc, char **argv) {
    char err[1024] = "";
    int rc;
    if (argc == 2) {
        rc = go_catalog_upgrade(argv[1], err, sizeof err);
    } else if (argc == 3 && strcmp(argv[1], "live") == 0) {
        rc = go_catalog_upgrade(argv[2], err, sizeof err);
    } else if (argc == 3 && strcmp(argv[1], "staged") == 0) {
        rc = go_catalog_upgrade_staged(argv[2], err, sizeof err);
    } else {
        return 2;
    }
    if (rc != 0) fprintf(stderr, "%s\n", err);
    return rc == 0 ? 0 : 1;
}
EOF
  cc -std=c11 -D_GNU_SOURCE -Inative -o "$S/hook_test" "$S/hook_test.c" "$MIG_OBJ" -lsqlite3 ||
    { fail "hook_test compile failed"; }
  if [ -x "$S/hook_test" ]; then
    # 3a. Staged snapshot upgrades in a dedicated restore workspace must NOT accumulate rollback copies.
    RWS="$S/restore_ws"
    mkdir -m 700 "$RWS"
    for ver in 1 2 3; do
      STG="$RWS/staged-v$ver.db"
      build_db "$STG" "$ver" "$RWS"
      "$S/hook_test" staged "$STG" 2>"$S/h.err"
      eq "hook staged v$ver: rc" "$?" 0
      verify_upgraded_db "hook staged v$ver" "$STG" "$ver"
    done
    # Repeated staged upgrade into the same workspace still leaves ZERO .replaced-* files.
    STG_REP="$RWS/staged-v2.db"
    build_db "$STG_REP" 2 "$RWS"
    "$S/hook_test" staged "$STG_REP" 2>"$S/h.err"
    eq "hook staged repeat v2: rc" "$?" 0
    eq "hook staged workspace: zero rollback copies" "$(find "$RWS" -maxdepth 1 -name '*.replaced-*' | wc -l)" 0
    # Current staged backup without WAL: strict no-op (bytes, inode, mtime unchanged)
    STGC="$RWS/staged-v3.db"
    HS=$(sha256sum <"$STGC" | cut -c1-64)
    HSTAT=$(stat -c '%i %s %Y' "$STGC")
    "$S/hook_test" staged "$STGC" 2>"$S/h.err"
    eq "hook staged current: rc" "$?" 0
    eq "hook staged current: sha unchanged" "$(sha256sum <"$STGC" | cut -c1-64)" "$HS"
    eq "hook staged current: stat unchanged" "$(stat -c '%i %s %Y' "$STGC")" "$HSTAT"
    # Staged snapshot with -wal is refused outright.
    STGW_REF="$RWS/staged-with-wal.db"
    build_first_open_wal_db "$STGW_REF" "$LAST" "$RWS"
    WS_R1=$(sha256sum <"$STGW_REF" | cut -c1-64)
    "$S/hook_test" staged "$STGW_REF" 2>"$S/h.err"
    eq "hook staged with WAL: refused" "$?" 1
    grep -q "staged catalog has -wal/-shm" "$S/h.err" && pass || fail "hook staged with WAL err: $(cat "$S/h.err")"
    eq "hook staged with WAL: untouched" "$(sha256sum <"$STGW_REF" | cut -c1-64)" "$WS_R1"
    # Refused staged backup (edited name): returns -1, untouched
    STGB="$RWS/staged-bad.db"
    build_db "$STGB" 2 "$RWS"
    sqlite3 "$STGB" "UPDATE schema_migrations SET name='0001_bad.sql' WHERE version=1; PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
    BS=$(sha256sum <"$STGB" | cut -c1-64)
    "$S/hook_test" staged "$STGB" 2>"$S/h.err"
    eq "hook staged bad name: rc" "$?" 1
    grep -q "was recorded with name" "$S/h.err" && pass || fail "hook staged bad name err: $(cat "$S/h.err")"
    eq "hook staged bad name: untouched" "$(sha256sum <"$STGB" | cut -c1-64)" "$BS"

    # 3b. Live go_catalog_upgrade on older DB preserves durable 0600 rollback copy.
    LIVE_D="$S/live_hook_dir"
    mkdir -m 700 "$LIVE_D"
    LIVE_DB="$LIVE_D/okphotos.db"
    build_db "$LIVE_DB" 2 "$LIVE_D"
    LIVE_ORIG_SHA=$(sha256sum <"$LIVE_DB" | cut -c1-64)
    "$S/hook_test" live "$LIVE_DB" 2>"$S/h.err"
    eq "hook live v2: rc" "$?" 0
    verify_upgraded_db "hook live v2" "$LIVE_DB" 2
    verify_rollback_copy "hook live v2" "$LIVE_DB" 2 "$LIVE_ORIG_SHA" 1

    # 3c. Zero-copy proof for active WAL (normal current WAL AND first-open crash WAL):
    # Making the catalog directory read-only (0500) guarantees NO scratch dir or DB copy can be created.
    for wcase in cur_wal first_open; do
      ZDIR="$S/zerocopy_$wcase"
      mkdir -m 700 "$ZDIR"
      ZDB="$ZDIR/okphotos.db"
      if [ "$wcase" = cur_wal ]; then
        build_db "$ZDB" "$LAST" "$ZDIR"
        append_uncheckpointed_wal "$ZDB" \
          "INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES(5, 1, 'ZeroCopyWal', 'zerocopywal', '2026/ZeroCopyWal', '2026/zerocopywal', '2026-01-05T00:00:00Z');"
      else
        build_first_open_wal_db "$ZDB" "$LAST" "$ZDIR"
      fi
      ZS1=$(sha256sum <"$ZDB" | cut -c1-64)
      ZS2=$(sha256sum <"$ZDB-wal" | cut -c1-64)
      chmod 500 "$ZDIR"
      "$S/hook_test" live "$ZDB" 2>"$S/h.err"
      ZRC=$?
      chmod 700 "$ZDIR"
      eq "hook zero-copy $wcase (0500 dir): rc" "$ZRC" 0
      eq "hook zero-copy $wcase: db untouched" "$(sha256sum <"$ZDB" | cut -c1-64)" "$ZS1"
      eq "hook zero-copy $wcase: wal untouched" "$(sha256sum <"$ZDB-wal" | cut -c1-64)" "$ZS2"
    done
  fi
fi

# ---- 4. Fail-closed refusals (every tree byte-for-byte untouched) ------------------------------
RN=0
refuse_ver() { # NAME VER WANT_RC PAT SQL|- [SHELL]
  local name=$1 ver=$2 want=$3 pat=$4 sql=$5 shcmd=${6:-}
  RN=$((RN + 1))
  local t="$S/ref_$RN"
  mkgo_ver "$t" "$ver"
  local db="$t/state/catalog/okphotos.db"
  if [ "$sql" != - ]; then
    sqlite3 "$db" "$sql" >/dev/null
    sqlite3 "$db" "PRAGMA wal_checkpoint(TRUNCATE);" >/dev/null
  fi
  if [ -n "$shcmd" ]; then
    eval "$shcmd"
  fi
  local before after st
  before=$(manifest "$t")
  timeout 20 "$BIN" --state "$t/state" --cache "$t/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  st=$?
  after=$(manifest "$t")
  eq "refuse $name: exit" "$st" "$want"
  grep -q -- "$pat" "$S/r.err" && pass || fail "refuse $name: stderr lacks [$pat]: $(cat "$S/r.err")"
  [ ! -s "$S/r.out" ] && pass || fail "refuse $name: printed URL"
  [ "$before" = "$after" ] && pass || fail "refuse $name: tree changed: $(diff <(echo "$before") <(echo "$after") | head -6)"
  chmod -R u+rwx "$t" 2>/dev/null
  rm -rf "$t"
}

refuse_ver "future schema v5" 4 1 "newer than this program knows" \
  "INSERT INTO schema_migrations VALUES($((LAST + 1)), '0005_future.sql', 'abc', '2026-12-16T00:00:00Z'); PRAGMA user_version = $((LAST + 1));"
refuse_ver "gap missing v2" 3 1 "has a gap at version 2" \
  "DELETE FROM schema_migrations WHERE version = 2;"
refuse_ver "gap missing v1" 2 1 "has a gap at version 1" \
  "DELETE FROM schema_migrations WHERE version = 1;"
refuse_ver "edited migration name" 2 1 "was recorded with name" \
  "UPDATE schema_migrations SET name = '0002_wrong.sql' WHERE version = 2;"
refuse_ver "edited migration sha256" 2 1 "was recorded with sha256" \
  "UPDATE schema_migrations SET sha256 = 'deadbeef' WHERE version = 1;"
refuse_ver "user_version mismatch" 2 1 "user_version" \
  "PRAGMA user_version = 1;"
refuse_ver "empty schema_migrations" 1 1 "schema_migrations is empty" \
  "DELETE FROM schema_migrations; PRAGMA user_version = 0;"
refuse_ver "missing library_id" 2 1 "no valid library_id" \
  "DELETE FROM settings WHERE key = 'library_id';"
refuse_ver "bad library_id" 2 1 "no valid library_id" \
  "UPDATE settings SET value = 'NOTHEX' WHERE key = 'library_id';"
refuse_ver "non-WAL DELETE mode" 2 1 "not in WAL mode" \
  "PRAGMA journal_mode = DELETE;"
refuse_ver "forged v4 claiming v3" 4 1 "already contains migration 4 columns" \
  "DELETE FROM schema_migrations WHERE version = 4; PRAGMA user_version = 3;"
refuse_ver "corrupt older db" 2 1 "damaged" - \
  'sz=$(stat -c %s "$db"); dd if=/dev/zero of="$db" bs=1 seek=$((sz - 2000)) count=1500 conv=notrunc status=none; printf "\xff\xff\xff\xff" | dd of="$db" bs=1 seek=$((4096 + 8)) conv=notrunc status=none'
refuse_ver "corrupt current db" 4 1 "damaged" - \
  'sz=$(stat -c %s "$db"); dd if=/dev/zero of="$db" bs=1 seek=$((sz - 2000)) count=1500 conv=notrunc status=none; printf "\xff\xff\xff\xff" | dd of="$db" bs=1 seek=$((4096 + 8)) conv=notrunc status=none'
refuse_ver "broken FK in older db" 2 1 "foreign key check failed" \
  "PRAGMA foreign_keys = OFF; INSERT INTO asset_keywords(keyword_id, asset_id) VALUES(1, 99999);"
refuse_ver "read-only older db" 2 1 "read-only" - \
  'chmod 400 "$db"'
refuse_ver "interrupted queued op (v1)" 1 1 "interrupted work in progress" \
  "INSERT INTO ops(id, kind, asset_id, step, state, created_at, updated_at) VALUES(2, 'store', 10, 'put', 'queued', '2026-01-03T00:00:00Z', '2026-01-03T00:00:00Z');"
refuse_ver "interrupted running import (v2)" 2 1 "interrupted work in progress" \
  "INSERT INTO imports(seq, import_id, source, dest_folder, state, created_at) VALUES(2, 'i_00002', '/src', '', 'running', '2026-01-03T00:00:00Z');"
refuse_ver "interrupted paused verify (v3)" 3 1 "interrupted work in progress" \
  "INSERT INTO verify_runs(id, depth, roles, state, phase, created_at, updated_at) VALUES(2, 'deep', 'working', 'paused', 'hash', '2026-01-03T00:00:00Z', '2026-01-03T00:00:00Z');"
refuse_ver "interrupted unstored asset (v2)" 2 1 "interrupted work in progress" \
  "INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, imported_at, import_id, tier, stored_path, want_tier, want_path) VALUES(99, x'0000000000000000000000000000000000000000000000000000000000000099', 100, 'jpeg', 1, 'U.JPG', 'u.jpg', '2026-01-03T00:00:00Z', 'i_00001', '', '', 'working', '2026/U.JPG');"
refuse_ver "older db with stray -wal" 2 1 "has -wal/-shm files" - \
  'printf "wal" >"$db-wal" && chmod 600 "$db-wal"'
refuse_ver "older db with real uncheckpointed -wal" 2 1 "has -wal/-shm files" - \
  'append_uncheckpointed_wal "$db" "INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES(9, 1, '\''OlderWal'\'', '\''olderwal'\'', '\''2026/OlderWal'\'', '\''2026/olderwal'\'', '\''2026-01-05T00:00:00Z'\'');"'
refuse_ver "older db with -shm only" 2 1 "has -wal/-shm files" - \
  'printf "shm" >"$db-shm" && chmod 600 "$db-shm"'
refuse_ver "older db with -journal" 2 1 "rollback journal" - \
  'printf "jrn" >"$db-journal" && chmod 600 "$db-journal"'
refuse_ver "leftover .pre-upgrade on older db" 2 1 "interrupted catalog upgrade" - \
  'cp "$db" "$db.pre-upgrade" && chmod 600 "$db.pre-upgrade"'
refuse_ver "leftover .pre-upgrade.tmp on current db" 4 1 "interrupted catalog upgrade" - \
  'printf "partial" >"$db.pre-upgrade.tmp" && chmod 600 "$db.pre-upgrade.tmp"'
refuse_ver "suspicious scratch file on current db" 4 1 "unexpected upgrade scratch entry" - \
  'printf "x" >"$t/state/catalog/.okphotos.db.upgrade-bad123" && chmod 600 "$t/state/catalog/.okphotos.db.upgrade-bad123"'
refuse_ver "suspicious scratch mode on older db" 2 1 "not a private 0700 directory" - \
  'mkdir -m 755 "$t/state/catalog/.okphotos.db.upgrade-bad456"'
refuse_ver "unknown file inside scratch dir on older db" 2 1 "unknown file" - \
  'mkdir -m 700 "$t/state/catalog/.okphotos.db.upgrade-bad789" && printf "x" >"$t/state/catalog/.okphotos.db.upgrade-bad789/stray.txt" && chmod 600 "$t/state/catalog/.okphotos.db.upgrade-bad789/stray.txt"'
refuse_ver "hard-linked file inside scratch dir on current db" 4 1 "unexpected file" - \
  'mkdir -m 700 "$t/state/catalog/.okphotos.db.upgrade-hl1234" && ln "$db" "$t/state/catalog/.okphotos.db.upgrade-hl1234/upgrade.db"'
refuse_ver "current db with future schema v5 in active WAL" 4 1 "newer than this program knows" - \
  "append_uncheckpointed_wal \"\$db\" \"INSERT INTO schema_migrations VALUES($((LAST + 1)), '0005_future.sql', 'abc', '2026-12-16T00:00:00Z'); PRAGMA user_version = $((LAST + 1));\""
refuse_ver "current db with corrupt non-zero -wal header" 4 1 "invalid or unsupported WAL header" - \
  'printf "not-a-valid-sqlite-wal-header-bytes!!" >"$db-wal" && chmod 600 "$db-wal"'
refuse_ver "first-open crash of older v2 db in WAL" 4 1 "has -wal/-shm files" - \
  'build_first_open_wal_db "$db" 2 "$t"'
refuse_ver "pending restore.json before upgrade" 2 1 "restore" - \
  'echo "{}" >"$t/state/snapshots/restore.json" && chmod 600 "$t/state/snapshots/restore.json"'
refuse_ver "simultaneous restore + rebuild journals before upgrade" 2 1 "both a restore" - \
  'mkdir -m 700 -p "$t/state/catalog/rebuild" && echo "{}" >"$t/state/snapshots/restore.json" && echo "{}" >"$t/state/catalog/rebuild/install.json" && chmod 600 "$t/state/snapshots/restore.json" "$t/state/catalog/rebuild/install.json"'
refuse_ver "unsupported config version before upgrade" 2 1 "version must be from 1 to 1" - \
  'sed -i "s/\"version\": 1,/\"version\": 2,/" "$t/state/config.json"'

# Current v4 DB with tampered schema_migrations in active WAL (user_version still 4):
# go_catalog_upgrade defers without copying; go_catalog_open validates WAL and refuses startup.
TTW="$S/ref_tampered_wal"
mkgo_ver "$TTW" "$LAST"
append_uncheckpointed_wal "$TTW/state/catalog/okphotos.db" \
  "UPDATE schema_migrations SET sha256 = 'deadbeef' WHERE version = 1;"
timeout 20 "$BIN" --state "$TTW/state" --cache "$TTW/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
eq "tampered WAL schema_migrations: exit 1" "$?" 1
grep -q "was recorded with sha256" "$S/r.err" && pass || fail "tampered WAL err: $(cat "$S/r.err")"
[ ! -s "$S/r.out" ] && pass || fail "tampered WAL: printed URL"
rm -rf "$TTW"

# Unsupported/invalid --okdisk grant on an older v2 catalog must never modify the catalog.
TOD="$S/ref_okdisk_v2"
mkgo_ver "$TOD" 2
BOD=$(manifest "$TOD")
timeout 20 "$BIN" --state "$TOD/state" --cache "$TOD/cache" --okdisk "okdisk://nas.local/Photos" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
eq "bad --okdisk on v2: exit 1" "$?" 1
grep -q "numeric" "$S/r.err" && pass || fail "bad --okdisk on v2: err: $(cat "$S/r.err")"
eq "bad --okdisk on v2: tree untouched" "$(manifest "$TOD")" "$BOD"
eq "bad --okdisk on v2: still schema 2" "$(sqlite3 "$TOD/state/catalog/okphotos.db" 'PRAGMA user_version;')" 2
rm -rf "$TOD"

# Lock order: held STATE/lock must exit 3 BEFORE any migration on an older v2 catalog.
TL="$S/ref_lock"
mkgo_ver "$TL" 2
BL=$(manifest "$TL")
flock "$TL/state/lock" sleep 3 &
FLP=$!
sleep 0.3
timeout 20 "$BIN" --state "$TL/state" --cache "$TL/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
LST=$?
wait "$FLP"
eq "lock order: exit 3" "$LST" 3
eq "lock order: older v2 catalog untouched" "$(manifest "$TL")" "$BL"
eq "lock order: still schema 2" "$(sqlite3 "$TL/state/catalog/okphotos.db" 'PRAGMA user_version;')" 2

# ---- 5. Transactional fault & crash safety + clean retry (HOOKS_BIN) ---------------------------
if [ -n "$HBIN" ]; then
  # 5a. Injected failure during migration 4 on a real v1 DB: original untouched, zero rollback/leftovers, retry succeeds.
  TF="$S/fault_v1"
  mkgo_ver "$TF" 1
  BF=$(manifest "$TF")
  FSTAT=$(stat -c '%i %s %Y' "$TF/state/catalog/okphotos.db")
  F_ORIG_SHA=$(sha256sum <"$TF/state/catalog/okphotos.db" | cut -c1-64)
  OKPHOTOS_MIGRATE_FAIL_AT=4 timeout 20 "$HBIN" --state "$TF/state" --cache "$TF/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  eq "fault fail_at=4: exit 1" "$?" 1
  grep -q "injected failure" "$S/r.err" && pass || fail "fault fail_at=4: err: $(cat "$S/r.err")"
  eq "fault fail_at=4: tree byte-for-byte untouched" "$(manifest "$TF")" "$BF"
  eq "fault fail_at=4: inode/size/mtime untouched" "$(stat -c '%i %s %Y' "$TF/state/catalog/okphotos.db")" "$FSTAT"
  eq "fault fail_at=4: still v1" "$(sqlite3 "$TF/state/catalog/okphotos.db" 'PRAGMA user_version;')" 1
  eq "fault fail_at=4: zero rollback copies" "$(count_rollbacks "$TF/state/catalog/okphotos.db")" 0
  no_leftovers "fault fail_at=4" "$TF/state/catalog/okphotos.db"
  # Normal retry start after failed upgrade succeeds cleanly and preserves rollback copy.
  start_bin native "$BIN" --state "$TF/state" --cache "$TF/cache" || fail "fault recovery start: $(cat "$S/d.err")"
  stop_srv
  verify_upgraded_db "fault recovery v1" "$TF/state/catalog/okphotos.db" 1
  verify_rollback_copy "fault recovery v1" "$TF/state/catalog/okphotos.db" 1 "$F_ORIG_SHA" 1

  # 5a2. Injected post-upgrade row loss: row-count guard aborts before rollback/install, original untouched.
  TD="$S/fault_drop_row"
  mkgo_ver "$TD" 2
  BD=$(manifest "$TD")
  D_ORIG_SHA=$(sha256sum <"$TD/state/catalog/okphotos.db" | cut -c1-64)
  OKPHOTOS_MIGRATE_DROP_ROW=1 timeout 20 "$HBIN" --state "$TD/state" --cache "$TD/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  eq "fault drop_row: exit 1" "$?" 1
  grep -q "row count mismatch in saved_filters" "$S/r.err" && pass || fail "fault drop_row: err: $(cat "$S/r.err")"
  eq "fault drop_row: tree byte-for-byte untouched" "$(manifest "$TD")" "$BD"
  eq "fault drop_row: zero rollback copies" "$(count_rollbacks "$TD/state/catalog/okphotos.db")" 0
  start_bin native "$BIN" --state "$TD/state" --cache "$TD/cache" || fail "fault drop_row retry: $(cat "$S/d.err")"
  stop_srv
  verify_upgraded_db "fault drop_row retry" "$TD/state/catalog/okphotos.db" 2
  verify_rollback_copy "fault drop_row retry" "$TD/state/catalog/okphotos.db" 2 "$D_ORIG_SHA" 1

  # 5b. Crash points BEFORE rollback/install: after_copy, mid_tx, after_commit.
  # Original okphotos.db is NEVER modified (sha/inode/mtime unchanged, no sidecars, no rollback copy);
  # only private 0700 scratch dir remains; next start safely cleans scratch and completes the upgrade.
  for stage in after_copy mid_tx after_commit; do
    TC="$S/crash_$stage"
    mkgo_ver "$TC" 1
    CDB="$TC/state/catalog/okphotos.db"
    ORIG_SHA=$(sha256sum <"$CDB" | cut -c1-64)
    ORIG_STAT=$(stat -c '%i %s %Y' "$CDB")
    OKPHOTOS_MIGRATE_CRASH_AT="$stage" timeout 20 "$HBIN" --state "$TC/state" --cache "$TC/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
    eq "crash $stage: exit 77" "$?" 77
    eq "crash $stage: original sha unchanged" "$(sha256sum <"$CDB" | cut -c1-64)" "$ORIG_SHA"
    eq "crash $stage: original inode/size/mtime unchanged" "$(stat -c '%i %s %Y' "$CDB")" "$ORIG_STAT"
    eq "crash $stage: still v1" "$(sqlite3 "$CDB" 'PRAGMA user_version;')" 1
    eq "crash $stage: zero rollback copies before install" "$(count_rollbacks "$CDB")" 0
    for sfx in .pre-upgrade .pre-upgrade.tmp -wal -shm -journal; do
      [ ! -e "${CDB}${sfx}" ] && pass || fail "crash $stage: unexpected ${CDB}${sfx}"
    done
    SDIR=$(find "$TC/state/catalog" -maxdepth 1 -name ".okphotos.db.upgrade-*" | head -1)
    [ -d "$SDIR" ] && pass || fail "crash $stage: expected private scratch dir"
    [ -n "$SDIR" ] && eq "crash $stage: scratch dir mode 700" "$(stat -c '%a' "$SDIR")" 700
    # Clean retry succeeds, removes abandoned scratch dir, and creates rollback copy.
    start_bin native "$BIN" --state "$TC/state" --cache "$TC/cache" || { fail "crash $stage retry: start failed: $(cat "$S/d.err")"; continue; }
    req GET /api/status
    eq "crash $stage retry: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
    stop_srv
    verify_upgraded_db "crash $stage retry" "$CDB" 1
    verify_rollback_copy "crash $stage retry" "$CDB" 1 "$ORIG_SHA" 1
  done

  # 5b2. Crash at after_commit on a 0644 older catalog: retry cleans 0644 scratch copy, preserves mode,
  # and creates private 0600 rollback copy.
  T644="$S/crash_after_commit_644"
  mkgo_ver "$T644" 2
  DB644="$T644/state/catalog/okphotos.db"
  chmod 644 "$DB644"
  SHA644=$(sha256sum <"$DB644" | cut -c1-64)
  OKPHOTOS_MIGRATE_CRASH_AT=after_commit timeout 20 "$HBIN" --state "$T644/state" --cache "$T644/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  eq "crash after_commit 0644: exit 77" "$?" 77
  start_bin native "$BIN" --state "$T644/state" --cache "$T644/cache" || fail "crash after_commit 0644 retry: $(cat "$S/d.err")"
  stop_srv
  eq "crash after_commit 0644 retry: mode preserved" "$(stat -c '%a' "$DB644")" 644
  verify_upgraded_db "crash after_commit 0644 retry" "$DB644" 2
  verify_rollback_copy "crash after_commit 0644 retry" "$DB644" 2 "$SHA644" 1

  # 5b3. Crash point AFTER durable rollback copy, BEFORE atomic install (after_rollback):
  # Original okphotos.db is still untouched v1 (nlink=1, no sidecars); rollback copy is already
  # durable (0600, separate inode, nlink=1, exact orig sha); native retry never clobbers it.
  TR="$S/crash_after_rollback"
  mkgo_ver "$TR" 1
  RDB="$TR/state/catalog/okphotos.db"
  R_ORIG_SHA=$(sha256sum <"$RDB" | cut -c1-64)
  R_ORIG_STAT=$(stat -c '%i %s %Y' "$RDB")
  OKPHOTOS_MIGRATE_CRASH_AT=after_rollback timeout 20 "$HBIN" --state "$TR/state" --cache "$TR/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  eq "crash after_rollback: exit 77" "$?" 77
  eq "crash after_rollback: original sha unchanged" "$(sha256sum <"$RDB" | cut -c1-64)" "$R_ORIG_SHA"
  eq "crash after_rollback: original inode/size/mtime unchanged" "$(stat -c '%i %s %Y' "$RDB")" "$R_ORIG_STAT"
  eq "crash after_rollback: still v1" "$(sqlite3 "$RDB" 'PRAGMA user_version;')" 1
  verify_rollback_copy "crash after_rollback" "$RDB" 1 "$R_ORIG_SHA" 1
  FIRST_RB=$(find "$TR/state/catalog" -maxdepth 1 -name 'okphotos.db.replaced-v1-*' | head -n 1)
  FIRST_RB_STAT=$(stat -c '%i %s %Y' "$FIRST_RB")
  start_bin native "$BIN" --state "$TR/state" --cache "$TR/cache" || fail "crash after_rollback retry: $(cat "$S/d.err")"
  req GET /api/status
  eq "crash after_rollback retry: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
  stop_srv
  verify_upgraded_db "crash after_rollback retry" "$RDB" 1
  eq "crash after_rollback retry: first rollback untouched" "$(stat -c '%i %s %Y' "$FIRST_RB")" "$FIRST_RB_STAT"
  eq "crash after_rollback retry: first rollback sha intact" "$(sha256sum <"$FIRST_RB" | cut -c1-64)" "$R_ORIG_SHA"
  eq "crash after_rollback retry: non-clobbering second rollback" "$(count_rollbacks "$RDB" 1)" 2

  # 5c. Crash point AFTER atomic install (after_install): catalog is already durably upgraded to
  # schema LAST with durable rollback copy preserved; only empty private 0700 scratch dir remains;
  # next start cleans it cleanly without re-upgrading or creating another rollback copy.
  TI="$S/crash_after_install"
  mkgo_ver "$TI" 1
  IDB="$TI/state/catalog/okphotos.db"
  I_ORIG_SHA=$(sha256sum <"$IDB" | cut -c1-64)
  OKPHOTOS_MIGRATE_CRASH_AT=after_install timeout 20 "$HBIN" --state "$TI/state" --cache "$TI/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
  eq "crash after_install: exit 77" "$?" 77
  eq "crash after_install: already schema $LAST" "$(sqlite3 "$IDB" 'PRAGMA user_version;')" "$LAST"
  eq "crash after_install: integrity_check" "$(sqlite3 "$IDB" 'PRAGMA integrity_check;')" ok
  verify_rollback_copy "crash after_install" "$IDB" 1 "$I_ORIG_SHA" 1
  SDIR=$(find "$TI/state/catalog" -maxdepth 1 -name ".okphotos.db.upgrade-*" | head -1)
  [ -d "$SDIR" ] && pass || fail "crash after_install: expected empty scratch dir"
  [ -n "$SDIR" ] && eq "crash after_install: scratch dir mode 700" "$(stat -c '%a' "$SDIR")" 700
  start_bin native "$BIN" --state "$TI/state" --cache "$TI/cache" || fail "crash after_install retry: start failed: $(cat "$S/d.err")"
  grep -q "upgraded catalog" "$S/d.err" && fail "crash after_install retry: unexpectedly re-upgraded" || pass
  req GET /api/status
  eq "crash after_install retry: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
  stop_srv
  verify_upgraded_db "crash after_install retry" "$IDB" 1
  verify_rollback_copy "crash after_install retry" "$IDB" 1 "$I_ORIG_SHA" 1
else
  echo "go_migrate.sh: HOOKS_BIN not set; fault/crash rollback hooks skipped"
fi

# ---- 6. Real Go okphotosd reopen of upgraded v1, v2, v3 libraries ------------------------------
if [ -n "$GOD" ]; then
  for ver in 1 2 3; do
    TG="$S/up_v$ver"
    start_bin go "$GOD" --state "$TG/state" --cache "$TG/cache" || { fail "go reopen v$ver: start failed: $(tail -5 "$S/d.err")"; continue; }
    req GET /api/status
    eq "go reopen v$ver: status" "$ST/$(jq -r '.library.schema | tostring' "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$LIB"
    eq "go reopen v$ver: assets count" "$(jq -r '.library.assets | tostring' "$S/body")" 2
    req GET /api/folders
    eq "go reopen v$ver: folders" "$ST/$(jq '[.folders[]] | length' "$S/body")" 200/2
    req GET /api/assets
    eq "go reopen v$ver: assets" "$ST/$(jq '[.items[]] | length' "$S/body")" 200/2
    req GET /api/keywords
    eq "go reopen v$ver: keywords" "$ST/$(jq -r '.keywords[0].name' "$S/body")" 200/Travel
    req GET /api/collections
    eq "go reopen v$ver: collections" "$ST/$(jq -r '.collections[0].name' "$S/body")" 200/Best
    req POST /api/folders '{"op":"create","parent_id":null,"name":"GoAfterUpgrade"}'
    eq "go reopen v$ver: Go write after upgrade" "$ST" 200
    stop_srv
    eq "go reopen v$ver: integrity_check" "$(sqlite3 "$TG/state/catalog/okphotos.db" 'PRAGMA integrity_check;')" ok
    eq "go reopen v$ver: foreign_key_check" "$(sqlite3 "$TG/state/catalog/okphotos.db" 'PRAGMA foreign_key_check;' | wc -l)" 0
    # Verify rollback copy remained completely untouched (no stale hard link / sidecar risk).
    verify_rollback_copy "go reopen v$ver" "$TG/state/catalog/okphotos.db" "$ver" "${UP_ORIG_SHA[$ver]}" 1
  done

  # Real Go okphotosd reopen right after native crashes at after_rollback: proves zero stale hard
  # link risk because Go mutates okphotos.db in place while the preserved rollback copy stays intact.
  if [ -n "$HBIN" ]; then
    TGR="$S/go_after_rollback_crash"
    mkgo_ver "$TGR" 2
    GRDB="$TGR/state/catalog/okphotos.db"
    GR_ORIG_SHA=$(sha256sum <"$GRDB" | cut -c1-64)
    OKPHOTOS_MIGRATE_CRASH_AT=after_rollback timeout 20 "$HBIN" --state "$TGR/state" --cache "$TGR/cache" --port 0 >"$S/r.out" 2>"$S/r.err" </dev/null
    eq "go after_rollback: crash exit 77" "$?" 77
    if start_bin go "$GOD" --state "$TGR/state" --cache "$TGR/cache"; then
      req GET /api/status
      eq "go after_rollback: Go opened & upgraded" "$ST/$(jq -r '.library.schema | tostring' "$S/body")" "200/$LAST"
      req POST /api/folders '{"op":"create","parent_id":null,"name":"GoAfterRollbackCrash"}'
      eq "go after_rollback: Go write" "$ST" 200
      stop_srv
      verify_rollback_copy "go after_rollback" "$GRDB" 2 "$GR_ORIG_SHA" 1
      # Native reopen cleans abandoned scratch dir and serves Go's folder cleanly.
      if start_bin native "$BIN" --state "$TGR/state" --cache "$TGR/cache"; then
        req GET /api/folders
        eq "go after_rollback native: folder served" "$ST/$(jq '[.folders[] | select(.name=="GoAfterRollbackCrash")] | length' "$S/body")" 200/1
        stop_srv
        no_leftovers "go after_rollback native" "$GRDB"
        verify_rollback_copy "go after_rollback native" "$GRDB" 2 "$GR_ORIG_SHA" 1
      else
        fail "go after_rollback native: start failed: $(cat "$S/d.err")"
      fi
    else
      fail "go after_rollback: Go start failed: $(tail -5 "$S/d.err")"
    fi
  fi

  # Real Go okphotosd first-open SIGKILL crash: main okphotos.db has 0 tables/user_version=0 while
  # all schema/library_id/folder data live only in okphotos.db-wal; native must open it cleanly.
  TK="$S/go_first_open_kill"
  mkdir -p "$TK/state" "$TK/cache" "$TK/w" "$TK/p" "$TK/b"
  chmod 700 "$TK" "$TK/state" "$TK/cache" "$TK/w" "$TK/p" "$TK/b"
  if start_bin go "$GOD" --state "$TK/state" --cache "$TK/cache"; then
    req PUT /api/storage/roots "{\"working\":\"$TK/w\",\"picked\":\"$TK/p\",\"backup\":\"$TK/b\",\"create_markers\":true}"
    eq "go sigkill: create library" "$ST" 200
    GKLIB=$(jq -r .library_id "$S/body")
    req POST /api/folders '{"op":"create","parent_id":null,"name":"GoFirstOpenWal"}'
    eq "go sigkill: create folder" "$ST" 200
    kill -KILL "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null || true
    SERVER=
    GKDB="$TK/state/catalog/okphotos.db"
    [ -s "$GKDB-wal" ] && pass || fail "go sigkill: expected non-empty -wal"
    eq "go sigkill: immutable main file empty" "$(sqlite3 "file:$GKDB?immutable=1" 'SELECT count(*) FROM sqlite_master;')" 0
    if start_bin native "$BIN" --state "$TK/state" --cache "$TK/cache"; then
      grep -q "upgraded catalog" "$S/d.err" && fail "go sigkill: unexpectedly logged upgrade" || pass
      req GET /api/status
      eq "go sigkill native: status" "$ST/$(jq -r .library.schema "$S/body")/$(jq -r .library.library_id "$S/body")" "200/$LAST/$GKLIB"
      req GET /api/folders
      eq "go sigkill native: WAL folder served" "$ST/$(jq '[.folders[] | select(.name=="GoFirstOpenWal")] | length' "$S/body")" 200/1
      stop_srv
      eq "go sigkill native: integrity_check" "$(sqlite3 "$GKDB" 'PRAGMA integrity_check;')" ok
      no_leftovers "go sigkill native" "$GKDB"
    else
      fail "go sigkill: native failed to open first-open crash DB: $(cat "$S/d.err")"
    fi
  else
    fail "go sigkill: okphotosd start failed: $(tail -5 "$S/d.err")"
  fi

  # Real Go okphotosd normal current-schema SIGKILL crash (main okphotos.db already at schema LAST
  # with uncheckpointed folder write in -wal): native opens cleanly without copying or upgrading,
  # then Go reopens cleanly.
  TK2="$S/go_current_wal_kill"
  mkgo_ver "$TK2" "$LAST"
  if start_bin go "$GOD" --state "$TK2/state" --cache "$TK2/cache"; then
    req POST /api/folders '{"op":"create","parent_id":null,"name":"GoCurrentWal"}'
    eq "go current wal kill: create folder" "$ST" 200
    kill -KILL "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null || true
    SERVER=
    GK2DB="$TK2/state/catalog/okphotos.db"
    [ -s "$GK2DB-wal" ] && pass || fail "go current wal kill: expected non-empty -wal"
    if start_bin native "$BIN" --state "$TK2/state" --cache "$TK2/cache"; then
      grep -q "upgraded catalog" "$S/d.err" && fail "go current wal kill: unexpectedly logged upgrade" || pass
      req GET /api/folders
      eq "go current wal kill native: WAL folder served" "$ST/$(jq '[.folders[] | select(.name=="GoCurrentWal")] | length' "$S/body")" 200/1
      stop_srv
      no_leftovers "go current wal kill native" "$GK2DB"
      if start_bin go "$GOD" --state "$TK2/state" --cache "$TK2/cache"; then
        req GET /api/folders
        eq "go current wal kill reopen: folder served" "$ST/$(jq '[.folders[] | select(.name=="GoCurrentWal")] | length' "$S/body")" 200/1
        stop_srv
      else
        fail "go current wal kill: Go reopen failed: $(tail -5 "$S/d.err")"
      fi
    else
      fail "go current wal kill: native start failed: $(cat "$S/d.err")"
    fi
  else
    fail "go current wal kill: Go start failed: $(tail -5 "$S/d.err")"
  fi
else
  echo "go_migrate.sh: OKPHOTOSD not set; real Go okphotosd reopen skipped"
fi

echo "go_migrate.sh: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
