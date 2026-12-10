-- OKPhotos catalog schema v1 (WP-B1). Contract: docs/STORAGE.md 7 and 12, docs/API.md 3 and 4.
--
-- Append-only: this file is never edited once released. A later change is a new numbered file
-- (0002_….sql). The runner records the SHA-256 of every applied file and refuses to open a
-- catalog whose recorded hash differs from the file shipped in the binary.
--
-- Conventions
--   * Timestamps are TEXT, RFC 3339 UTC, fixed width 'YYYY-MM-DDTHH:MM:SSZ' (catalog.FormatTime),
--     so text order is time order. captured_at is the exception (API.md 1.6): camera wall-clock
--     'YYYY-MM-DDTHH:MM:SS', no zone, and '' when unknown (API: null).
--   * *_fold columns hold the Unicode simple case folding of a name (catalog.Fold). They carry the
--     case-insensitive uniqueness rules (STORAGE.md 5.1) and the q= text search.
--   * Enumerations are TEXT with the contract's spelling and a CHECK.

-- Folders: one logical tree shared by both tier roots (STORAGE.md 1).
CREATE TABLE folders (
  id         INTEGER PRIMARY KEY,
  parent_id  INTEGER REFERENCES folders(id) ON DELETE RESTRICT,
  name       TEXT NOT NULL CHECK (name <> '' AND instr(name, '/') = 0),
  name_fold  TEXT NOT NULL,
  path       TEXT NOT NULL UNIQUE,              -- '2026/2026-12 Kyoto/day1'
  path_fold  TEXT NOT NULL,
  created_at TEXT NOT NULL
);
-- Sibling names are unique case-insensitively; top-level folders have parent_id NULL.
CREATE UNIQUE INDEX folders_sibling ON folders (ifnull(parent_id, 0), name_fold);

-- Assets: one original file each, identified by the SHA-256 of its bytes.
CREATE TABLE assets (
  id                 INTEGER PRIMARY KEY,
  sha256             BLOB NOT NULL UNIQUE CHECK (typeof(sha256) = 'blob' AND length(sha256) = 32),
  size               INTEGER NOT NULL CHECK (size >= 0),
  kind               TEXT NOT NULL CHECK (kind IN ('raw', 'jpeg', 'video', 'other')),
  folder_id          INTEGER NOT NULL REFERENCES folders(id) ON DELETE RESTRICT,
  name               TEXT NOT NULL CHECK (name <> '' AND instr(name, '/') = 0),
  name_fold          TEXT NOT NULL,
  -- RAW+JPEG pair: members share stack_id (the id of the top member when the stack was made,
  -- catalog.Tx.SetStack); the member shown when stacks are collapsed has stack_top = 1.
  -- Unstacked assets: NULL and 1.
  stack_id           INTEGER,
  stack_top          INTEGER NOT NULL DEFAULT 1 CHECK (stack_top IN (0, 1)),
  captured_at        TEXT NOT NULL DEFAULT '',  -- camera wall clock, '' = unknown
  captured_offset    TEXT,                      -- '+09:00' when EXIF has it
  imported_at        TEXT NOT NULL,
  make               TEXT NOT NULL DEFAULT '',
  model              TEXT NOT NULL DEFAULT '',  -- '' = unknown (camera= matches it)
  lens               TEXT NOT NULL DEFAULT '',  -- '' = no lens data
  iso                INTEGER NOT NULL DEFAULT 0 CHECK (iso >= 0),   -- 0 = unknown
  shutter            REAL NOT NULL DEFAULT 0 CHECK (shutter >= 0),  -- seconds
  aperture           REAL NOT NULL DEFAULT 0 CHECK (aperture >= 0), -- f-number
  focal              REAL NOT NULL DEFAULT 0 CHECK (focal >= 0),    -- mm as recorded
  width              INTEGER NOT NULL DEFAULT 0 CHECK (width >= 0),
  height             INTEGER NOT NULL DEFAULT 0 CHECK (height >= 0),
  orientation        INTEGER NOT NULL DEFAULT 1 CHECK (orientation BETWEEN 1 AND 8),
  embedded_width     INTEGER,                   -- camera-embedded JPEG size; NULL = none
  embedded_height    INTEGER,
  -- NULL: Develop can open the file. Otherwise the API's develop.reason.
  develop_reason     TEXT CHECK (develop_reason IS NULL OR develop_reason IN
                       ('jpeg', 'tiff', 'video', 'other', 'unsupported_raw', 'damaged')),
  -- marks (STORAGE.md 12); written only by catalog.SetMarks and the raw restore path
  rating             INTEGER NOT NULL DEFAULT 0 CHECK (rating BETWEEN 0 AND 5),
  flag               TEXT NOT NULL DEFAULT 'none' CHECK (flag IN ('pick', 'none', 'reject')),
  label              TEXT NOT NULL DEFAULT 'none'
                       CHECK (label IN ('none', 'red', 'yellow', 'green', 'blue', 'purple')),
  damaged            INTEGER NOT NULL DEFAULT 0 CHECK (damaged IN (0, 1)), -- 1 = truncated
  source_path        TEXT NOT NULL DEFAULT '',
  import_id          TEXT,
  -- develop: edit_json NULL = no stored edit (API.md 6.1)
  edit_rev           INTEGER NOT NULL DEFAULT 0 CHECK (edit_rev >= 0),
  edit_json          TEXT,
  edit_updated_at    TEXT,
  meta_rev           INTEGER NOT NULL DEFAULT 0 CHECK (meta_rev >= 0),
  -- actual storage state (STORAGE.md 7.2); tier '' = not stored yet (filter tier=inbox)
  tier               TEXT NOT NULL DEFAULT '' CHECK (tier IN ('', 'working', 'picked')),
  stored_path        TEXT NOT NULL DEFAULT '',
  stored_verified_at TEXT,
  sidecar_rev_stored INTEGER NOT NULL DEFAULT 0 CHECK (sidecar_rev_stored >= 0),
  local_state        TEXT NOT NULL DEFAULT 'inbox' CHECK (local_state IN ('inbox', 'cached', 'none')),
  -- desired storage state
  want_tier          TEXT NOT NULL DEFAULT 'working' CHECK (want_tier IN ('working', 'picked')),
  want_path          TEXT NOT NULL,
  trashed_at         TEXT,
  -- number of live (queued, running, retrying, blocked) rows in ops for this asset; kept by the
  -- ops_live_* triggers below, never written directly
  live_ops           INTEGER NOT NULL DEFAULT 0 CHECK (live_ops >= 0),
  -- derived columns used by filters, facets and indexes
  trashed            INTEGER GENERATED ALWAYS AS (trashed_at IS NOT NULL) VIRTUAL,
  edited             INTEGER GENERATED ALWAYS AS (edit_json IS NOT NULL) VIRTUAL,
  -- 'YYYY-MM-DD' of captured_at, '' when unknown. Ordering by (capture_day, captured_at, id) is
  -- the same total order as (captured_at, id), which lets one index serve both the
  -- captured_at sort and the date facet.
  capture_day        TEXT GENERATED ALWAYS AS (substr(captured_at, 1, 10)) VIRTUAL,
  -- 1 when desired and actual state differ (STORAGE.md 7.3 rows 1-6)
  sync_pending       INTEGER GENERATED ALWAYS AS (CASE
                         WHEN tier = '' THEN 1
                         WHEN trashed_at IS NOT NULL THEN substr(stored_path, 1, 16) <> '.okphotos/trash/'
                         WHEN tier <> want_tier OR stored_path <> want_path
                              OR meta_rev <> sidecar_rev_stored THEN 1
                         ELSE 0 END) VIRTUAL,
  -- the pending filter (API.md 3.3): a planned operation or a live one
  pending            INTEGER GENERATED ALWAYS AS (sync_pending = 1 OR live_ops > 0) VIRTUAL,
  -- every enum mark and state packed into one integer (bits: rating 0-2, flag 3-4, label 5-7,
  -- tier 8-9, kind 10-11, damaged 12, edited 13, pending 14; enum codes in contract table order,
  -- tier '' = inbox = 2). Facets group by it in one streaming pass (catalog.Facets).
  facet_key          INTEGER GENERATED ALWAYS AS (rating
                         + 8 * (CASE flag WHEN 'pick' THEN 0 WHEN 'none' THEN 1 ELSE 2 END)
                         + 32 * (CASE label WHEN 'none' THEN 0 WHEN 'red' THEN 1 WHEN 'yellow' THEN 2
                                 WHEN 'green' THEN 3 WHEN 'blue' THEN 4 ELSE 5 END)
                         + 256 * (CASE tier WHEN 'working' THEN 0 WHEN 'picked' THEN 1 ELSE 2 END)
                         + 1024 * (CASE kind WHEN 'raw' THEN 0 WHEN 'jpeg' THEN 1 WHEN 'video' THEN 2 ELSE 3 END)
                         + 4096 * damaged + 8192 * (edit_json IS NOT NULL)
                         + 16384 * (sync_pending = 1 OR live_ops > 0)) VIRTUAL,
  -- R4 as a table constraint: no write path can break the first half of I7.
  CHECK (want_tier = CASE WHEN flag = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END),
  CHECK ((tier = '') = (stored_path = ''))
);
-- File names are unique per folder under case folding (STORAGE.md 5.1).
CREATE UNIQUE INDEX assets_folder_name_fold ON assets (folder_id, name_fold);
-- Folder views (PLAN 6.3), with the scope columns carried so trashed and stacks are checked in
-- the index.
CREATE INDEX assets_folder_captured ON assets (folder_id, captured_at, id, trashed, stack_top);
CREATE INDEX assets_folder_name ON assets (folder_id, name COLLATE NOCASE, id, trashed, stack_top);
-- Library-wide sorts and facets. These are covering indexes: after the leading order columns
-- they carry every filter column, so a page, a count or a facet scan evaluates any filter
-- inside the index and touches the table only for the rows it returns (WP-B1 budgets: a page
-- under 10 ms and facets under 50 ms on 100,000 assets). Leading `trashed` is the trash scope;
-- stack_top (stacks=collapse) is checked inside the index.
CREATE INDEX assets_sort_captured ON assets (trashed, capture_day, captured_at, id,
  stack_top, folder_id, rating, flag, label, tier, kind, edited, damaged, pending, model, lens,
  iso, focal, aperture, name_fold);
CREATE INDEX assets_sort_name ON assets (trashed, name COLLATE NOCASE, id,
  stack_top, folder_id, rating, flag, label, tier, kind, edited, damaged, pending, model, lens,
  capture_day, iso, focal, aperture, name_fold);
CREATE INDEX assets_sort_rating ON assets (trashed, rating, id,
  stack_top, folder_id, flag, label, tier, kind, edited, damaged, pending, model, lens,
  capture_day, iso, focal, aperture, name_fold);
CREATE INDEX assets_sort_imported ON assets (trashed, imported_at, id,
  stack_top, folder_id, rating, flag, label, tier, kind, edited, damaged, pending, model, lens,
  capture_day, iso, focal, aperture, name_fold);
-- Facets and counts: one streaming GROUP BY over (facet_key, model, lens, iso) counts every
-- facet but date in a single pass.
CREATE INDEX assets_facets ON assets (trashed, stack_top, facet_key, model, lens, iso,
  folder_id, rating, flag, label, tier, kind, edited, damaged, pending, capture_day, focal, aperture,
  name_fold);
-- Filter columns named by PLAN 6.3: partial indexes for the sparse marks, plain ones for the
-- rest, each carrying the scope columns so a count over one field stays inside the index.
CREATE INDEX assets_rated ON assets (rating, trashed, stack_top) WHERE rating > 0;
CREATE INDEX assets_flagged ON assets (flag, trashed, stack_top) WHERE flag <> 'none';
CREATE INDEX assets_tier ON assets (tier, trashed, stack_top);
CREATE INDEX assets_model ON assets (model, trashed, stack_top);
CREATE INDEX assets_lens ON assets (lens, trashed, stack_top);
CREATE INDEX assets_label ON assets (label, trashed, stack_top);
CREATE INDEX assets_stack ON assets (stack_id) WHERE stack_id IS NOT NULL;
CREATE INDEX assets_import ON assets (import_id) WHERE import_id IS NOT NULL;

-- Keywords (written to sidecars; changes bump meta_rev).
CREATE TABLE keywords (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL CHECK (name <> ''),
  name_fold  TEXT NOT NULL UNIQUE,
  created_at TEXT NOT NULL
);
CREATE TABLE asset_keywords (
  keyword_id INTEGER NOT NULL REFERENCES keywords(id) ON DELETE CASCADE,
  asset_id   INTEGER NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
  PRIMARY KEY (keyword_id, asset_id)
) WITHOUT ROWID;
CREATE INDEX asset_keywords_asset ON asset_keywords (asset_id, keyword_id);

-- Collections (membership does not bump meta_rev).
CREATE TABLE collections (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL CHECK (name <> ''),
  name_fold  TEXT NOT NULL UNIQUE,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE collection_assets (
  collection_id INTEGER NOT NULL REFERENCES collections(id) ON DELETE CASCADE,
  asset_id      INTEGER NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
  added_at      TEXT NOT NULL,
  PRIMARY KEY (collection_id, asset_id)
) WITHOUT ROWID;
CREATE INDEX collection_assets_asset ON collection_assets (asset_id, collection_id);

-- Develop presets (API.md 6.5): params holds only the fields of the listed groups.
CREATE TABLE presets (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL CHECK (name <> ''),
  name_fold  TEXT NOT NULL UNIQUE,
  groups     TEXT NOT NULL,                     -- JSON array of group names
  params     TEXT NOT NULL,                     -- JSON params object (PARAMS.md)
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

-- Edit history (API.md 6.1): one row per stored edit revision; params NULL = reset.
CREATE TABLE edit_history (
  id       INTEGER PRIMARY KEY,
  asset_id INTEGER NOT NULL REFERENCES assets(id) ON DELETE CASCADE,
  rev      INTEGER NOT NULL,
  at       TEXT NOT NULL,
  label    TEXT NOT NULL,
  params   TEXT,
  UNIQUE (asset_id, rev)
);

-- Saved filters (API.md 4.7): query is canonical(query) of API.md 3.4.
CREATE TABLE saved_filters (
  id         INTEGER PRIMARY KEY,
  name       TEXT NOT NULL CHECK (name <> ''),
  name_fold  TEXT NOT NULL UNIQUE,
  query      TEXT NOT NULL,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

-- Applied plans (STORAGE.md 7.4). kinds is the JSON array of applied group kinds; summary is the
-- job result of API.md 8.3 as JSON.
CREATE TABLE batches (
  id          INTEGER PRIMARY KEY,
  plan_id     TEXT NOT NULL,
  kind        TEXT NOT NULL DEFAULT 'sync' CHECK (kind IN ('sync', 'repair')),
  kinds       TEXT NOT NULL DEFAULT '[]',
  created_at  TEXT NOT NULL,
  applied_at  TEXT,
  finished_at TEXT,
  summary     TEXT
);

-- Storage operations (STORAGE.md 8): each row is a resumable state machine. step is the next
-- step to run; src/dst are rel paths on the roots named by src_root/dst_root ('inbox' for the
-- source of a store). last_error is JSON {"error": CODE, "message": TEXT}. meta_rev is the
-- revision a sidecar write built (8.3); detail is kind-specific JSON (repair kinds).
CREATE TABLE ops (
  id          INTEGER PRIMARY KEY,
  batch_id    INTEGER REFERENCES batches(id) ON DELETE SET NULL,
  kind        TEXT NOT NULL CHECK (kind IN ('store', 'promote', 'demote', 'move', 'sidecar_put',
                'trash', 'restore', 'adopt', 'forget', 'remove_part', 'release_duplicate')),
  asset_id    INTEGER REFERENCES assets(id) ON DELETE SET NULL,
  src_root    TEXT CHECK (src_root IS NULL OR src_root IN ('working', 'picked', 'inbox')),
  src         TEXT,
  dst_root    TEXT CHECK (dst_root IS NULL OR dst_root IN ('working', 'picked')),
  dst         TEXT,
  step        TEXT NOT NULL,
  state       TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('queued', 'running', 'retrying',
                'blocked', 'done', 'failed', 'skipped', 'cancelled')),
  attempts    INTEGER NOT NULL DEFAULT 0 CHECK (attempts >= 0),
  next_try_at TEXT,
  last_error  TEXT,
  bytes       INTEGER NOT NULL DEFAULT 0,
  meta_rev    INTEGER,
  detail      TEXT,
  created_at  TEXT NOT NULL,
  updated_at  TEXT NOT NULL
);
-- Live (non-terminal) operations per asset: the pending filter and "no new operation for an
-- asset with a live one" (STORAGE.md 7.3).
CREATE INDEX ops_live ON ops (asset_id) WHERE state IN ('queued', 'running', 'retrying', 'blocked');
CREATE INDEX ops_batch ON ops (batch_id, id);
CREATE INDEX ops_state ON ops (state, id);
CREATE INDEX ops_asset ON ops (asset_id, id);
-- assets.live_ops follows ops: recomputed for the old and the new asset of every row change.
CREATE TRIGGER ops_live_insert AFTER INSERT ON ops WHEN NEW.asset_id IS NOT NULL BEGIN
  UPDATE assets SET live_ops = (SELECT count(*) FROM ops WHERE asset_id = NEW.asset_id
    AND state IN ('queued', 'running', 'retrying', 'blocked')) WHERE id = NEW.asset_id;
END;
CREATE TRIGGER ops_live_update AFTER UPDATE OF asset_id, state ON ops BEGIN
  UPDATE assets SET live_ops = (SELECT count(*) FROM ops WHERE asset_id = assets.id
    AND state IN ('queued', 'running', 'retrying', 'blocked')) WHERE id IN (OLD.asset_id, NEW.asset_id);
END;
CREATE TRIGGER ops_live_delete AFTER DELETE ON ops WHEN OLD.asset_id IS NOT NULL BEGIN
  UPDATE assets SET live_ops = (SELECT count(*) FROM ops WHERE asset_id = OLD.asset_id
    AND state IN ('queued', 'running', 'retrying', 'blocked')) WHERE id = OLD.asset_id;
END;

-- Catalog snapshots (STORAGE.md 10, API.md 9). name is 'okphotos-<stamp>.db.gz'; path is the
-- local staging file while state = 'local'; sha256 is hex of the .db.gz.
CREATE TABLE backups (
  id             INTEGER PRIMARY KEY,
  name           TEXT NOT NULL UNIQUE,
  at             TEXT NOT NULL,
  path           TEXT NOT NULL DEFAULT '',
  sha256         TEXT,
  size           INTEGER,
  schema_version INTEGER NOT NULL,
  asset_count    INTEGER NOT NULL,
  state          TEXT NOT NULL CHECK (state IN ('local', 'ok', 'missing')),
  created_at     TEXT NOT NULL,
  updated_at     TEXT NOT NULL
);

-- SSD cache index (STORAGE.md 6). key is the file name inside the kind's directory (for example
-- '<sha>-<rev>.jpg'); last_used is Unix time in nanoseconds; pins > 0 is never evicted (I5).
CREATE TABLE cache_entries (
  kind      TEXT NOT NULL CHECK (kind IN ('thumbs', 'previews', 'embedded', 'originals', 'proxies')),
  key       TEXT NOT NULL,
  bytes     INTEGER NOT NULL CHECK (bytes >= 0),
  last_used INTEGER NOT NULL,
  pins      INTEGER NOT NULL DEFAULT 0 CHECK (pins >= 0),
  PRIMARY KEY (kind, key)
) WITHOUT ROWID;
CREATE INDEX cache_entries_lru ON cache_entries (kind, last_used);

-- What a restore needs besides the assets (STORAGE.md 7.1): library_id, root.working,
-- root.picked, root.backup, config (API.md 10 settings object as JSON).
CREATE TABLE settings (
  key   TEXT PRIMARY KEY,
  value TEXT NOT NULL
) WITHOUT ROWID;
