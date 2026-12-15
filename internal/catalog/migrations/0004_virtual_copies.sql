-- OKPhotos catalog migration 4: virtual copies and physical file duplicates.
--
-- Adds copy_of, copy_name and file_sha256 to assets:
--   * Virtual copy: copy_of points to the root master asset (ON DELETE CASCADE), copy_name is
--     a non-empty label such as 'Copy 1', sha256 is a unique per-copy rendition key so thumbnails
--     and previews never collide with the master or sibling copies, and file_sha256 holds the
--     underlying file's real SHA-256. Virtual copies have no separate original on disk, so
--     sync_pending is always 0.
--   * Physical duplicate: copy_of IS NULL, copy_name = '', sha256 is a unique per-asset rendition
--     key, and file_sha256 holds the real content SHA-256 of the duplicated file on disk.
--   * Regular imported asset: copy_of IS NULL, copy_name = '', file_sha256 IS NULL, and sha256 is
--     both the real file SHA-256 and the rendition key.

DROP TRIGGER IF EXISTS ops_live_insert;
DROP TRIGGER IF EXISTS ops_live_update;
DROP TRIGGER IF EXISTS ops_live_delete;

ALTER TABLE assets RENAME TO assets_v1;

CREATE TABLE assets (
  id                 INTEGER PRIMARY KEY AUTOINCREMENT,
  sha256             BLOB NOT NULL UNIQUE CHECK (typeof(sha256) = 'blob' AND length(sha256) = 32),
  size               INTEGER NOT NULL CHECK (size >= 0),
  kind               TEXT NOT NULL CHECK (kind IN ('raw', 'jpeg', 'video', 'other')),
  folder_id          INTEGER NOT NULL REFERENCES folders(id) ON DELETE RESTRICT,
  name               TEXT NOT NULL CHECK (name <> '' AND instr(name, '/') = 0),
  name_fold          TEXT NOT NULL,
  stack_id           INTEGER,
  stack_top          INTEGER NOT NULL DEFAULT 1 CHECK (stack_top IN (0, 1)),
  captured_at        TEXT NOT NULL DEFAULT '',
  captured_offset    TEXT,
  imported_at        TEXT NOT NULL,
  make               TEXT NOT NULL DEFAULT '',
  model              TEXT NOT NULL DEFAULT '',
  lens               TEXT NOT NULL DEFAULT '',
  iso                INTEGER NOT NULL DEFAULT 0 CHECK (iso >= 0),
  shutter            REAL NOT NULL DEFAULT 0 CHECK (shutter >= 0),
  aperture           REAL NOT NULL DEFAULT 0 CHECK (aperture >= 0),
  focal              REAL NOT NULL DEFAULT 0 CHECK (focal >= 0),
  width              INTEGER NOT NULL DEFAULT 0 CHECK (width >= 0),
  height             INTEGER NOT NULL DEFAULT 0 CHECK (height >= 0),
  orientation        INTEGER NOT NULL DEFAULT 1 CHECK (orientation BETWEEN 1 AND 8),
  embedded_width     INTEGER,
  embedded_height    INTEGER,
  develop_reason     TEXT CHECK (develop_reason IS NULL OR develop_reason IN
                       ('jpeg', 'tiff', 'video', 'other', 'unsupported_raw', 'damaged')),
  rating             INTEGER NOT NULL DEFAULT 0 CHECK (rating BETWEEN 0 AND 5),
  flag               TEXT NOT NULL DEFAULT 'none' CHECK (flag IN ('pick', 'none', 'reject')),
  label              TEXT NOT NULL DEFAULT 'none'
                       CHECK (label IN ('none', 'red', 'yellow', 'green', 'blue', 'purple')),
  damaged            INTEGER NOT NULL DEFAULT 0 CHECK (damaged IN (0, 1)),
  source_path        TEXT NOT NULL DEFAULT '',
  import_id          TEXT,
  edit_rev           INTEGER NOT NULL DEFAULT 0 CHECK (edit_rev >= 0),
  edit_json          TEXT,
  edit_updated_at    TEXT,
  meta_rev           INTEGER NOT NULL DEFAULT 0 CHECK (meta_rev >= 0),
  tier               TEXT NOT NULL DEFAULT '' CHECK (tier IN ('', 'working', 'picked')),
  stored_path        TEXT NOT NULL DEFAULT '',
  stored_verified_at TEXT,
  sidecar_rev_stored INTEGER NOT NULL DEFAULT 0 CHECK (sidecar_rev_stored >= 0),
  local_state        TEXT NOT NULL DEFAULT 'inbox' CHECK (local_state IN ('inbox', 'cached', 'none')),
  want_tier          TEXT NOT NULL DEFAULT 'working' CHECK (want_tier IN ('working', 'picked')),
  want_path          TEXT NOT NULL,
  trashed_at         TEXT,
  live_ops           INTEGER NOT NULL DEFAULT 0 CHECK (live_ops >= 0),
  copy_of            INTEGER REFERENCES assets(id) ON DELETE CASCADE,
  copy_name          TEXT NOT NULL DEFAULT '',
  file_sha256        BLOB CHECK (file_sha256 IS NULL OR (typeof(file_sha256) = 'blob' AND length(file_sha256) = 32)),
  trashed            INTEGER GENERATED ALWAYS AS (trashed_at IS NOT NULL) VIRTUAL,
  edited             INTEGER GENERATED ALWAYS AS (edit_json IS NOT NULL) VIRTUAL,
  capture_day        TEXT GENERATED ALWAYS AS (substr(captured_at, 1, 10)) VIRTUAL,
  sync_pending       INTEGER GENERATED ALWAYS AS (CASE
                         WHEN copy_of IS NOT NULL THEN 0
                         WHEN tier = '' THEN 1
                         WHEN trashed_at IS NOT NULL THEN substr(stored_path, 1, 16) <> '.okphotos/trash/'
                         WHEN tier <> want_tier OR stored_path <> want_path
                              OR meta_rev <> sidecar_rev_stored THEN 1
                         ELSE 0 END) VIRTUAL,
  pending            INTEGER GENERATED ALWAYS AS (sync_pending = 1 OR live_ops > 0) VIRTUAL,
  facet_key          INTEGER GENERATED ALWAYS AS (rating
                         + 8 * (CASE flag WHEN 'pick' THEN 0 WHEN 'none' THEN 1 ELSE 2 END)
                         + 32 * (CASE label WHEN 'none' THEN 0 WHEN 'red' THEN 1 WHEN 'yellow' THEN 2
                                 WHEN 'green' THEN 3 WHEN 'blue' THEN 4 ELSE 5 END)
                         + 256 * (CASE tier WHEN 'working' THEN 0 WHEN 'picked' THEN 1 ELSE 2 END)
                         + 1024 * (CASE kind WHEN 'raw' THEN 0 WHEN 'jpeg' THEN 1 WHEN 'video' THEN 2 ELSE 3 END)
                         + 4096 * damaged + 8192 * (edit_json IS NOT NULL)
                         + 16384 * (sync_pending = 1 OR live_ops > 0)) VIRTUAL,
  CHECK (want_tier = CASE WHEN flag = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END),
  CHECK (copy_of IS NOT NULL OR (tier = '') = (stored_path = '')),
  CHECK ((copy_of IS NULL) = (copy_name = '')),
  CHECK (copy_of IS NULL OR copy_of <> id)
);

INSERT INTO assets (
  id, sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,
  captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,
  aperture, focal, width, height, orientation, embedded_width, embedded_height,
  develop_reason, rating, flag, label, damaged, source_path, import_id,
  edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,
  stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,
  trashed_at, live_ops
)
SELECT
  id, sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,
  captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,
  aperture, focal, width, height, orientation, embedded_width, embedded_height,
  develop_reason, rating, flag, label, damaged, source_path, import_id,
  edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,
  stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,
  trashed_at, live_ops
FROM assets_v1;

DROP TABLE assets_v1;

CREATE UNIQUE INDEX assets_folder_name_fold ON assets (folder_id, name_fold);
CREATE INDEX assets_folder_captured ON assets (folder_id, captured_at, id, trashed, stack_top);
CREATE INDEX assets_folder_name ON assets (folder_id, name COLLATE NOCASE, id, trashed, stack_top);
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
CREATE INDEX assets_facets ON assets (trashed, stack_top, facet_key, model, lens, iso,
  folder_id, rating, flag, label, tier, kind, edited, damaged, pending, capture_day, focal, aperture,
  name_fold);
CREATE INDEX assets_rated ON assets (rating, trashed, stack_top) WHERE rating > 0;
CREATE INDEX assets_flagged ON assets (flag, trashed, stack_top) WHERE flag <> 'none';
CREATE INDEX assets_tier ON assets (tier, trashed, stack_top);
CREATE INDEX assets_model ON assets (model, trashed, stack_top);
CREATE INDEX assets_lens ON assets (lens, trashed, stack_top);
CREATE INDEX assets_label ON assets (label, trashed, stack_top);
CREATE INDEX assets_stack ON assets (stack_id) WHERE stack_id IS NOT NULL;
CREATE INDEX assets_import ON assets (import_id) WHERE import_id IS NOT NULL;
CREATE INDEX assets_copy_of ON assets (copy_of) WHERE copy_of IS NOT NULL;
CREATE INDEX assets_file_sha256 ON assets (file_sha256) WHERE file_sha256 IS NOT NULL;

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
