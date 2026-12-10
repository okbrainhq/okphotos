-- OKPhotos catalog migration 2: durable state of imports (WP-B5, internal/ingest).
--
-- An import is planned once (one row per scanned file, in source path order) and then driven
-- file by file. Each file's state is advanced in the catalog transaction that records the
-- step's result, so an import killed at any point resumes from these rows (STORAGE.md 13):
--
--   pending   not copied yet (or its inbox copy was lost and must be copied again)
--   copied    sha recorded, then the inbox file inbox/<import_id>/<sha>.<ext> was created
--             (the row is written BEFORE the rename, so no inbox file is ever unaccounted for)
--   inserted  the asset row exists (asset_id), written in the same transaction as the asset
--   stored    handed to the store operation (Storer.Store returned nil)
--   duplicate same bytes as an asset of the library or an earlier file of this import: skipped
--   excluded  deselected by the owner
--   empty     zero-length file: reported, not imported (damaged, STORAGE.md 8.6)
--   failed    could not be imported (error, message)
--   cancelled not copied because the owner cancelled the import

CREATE TABLE imports (
  seq         INTEGER PRIMARY KEY,                      -- import_id is 'i_' || printf('%05d', seq)
  import_id   TEXT NOT NULL UNIQUE,
  source      TEXT NOT NULL,                            -- absolute source directory
  dest_folder TEXT NOT NULL,                            -- library folder path, '' = top level
  state       TEXT NOT NULL DEFAULT 'running' CHECK (state IN ('running', 'done', 'cancelled')),
  created_at  TEXT NOT NULL,
  finished_at TEXT
);

CREATE TABLE import_files (
  import_id   TEXT NOT NULL REFERENCES imports(import_id) ON DELETE CASCADE,
  idx         INTEGER NOT NULL CHECK (idx >= 0),        -- position in source path order
  rel         TEXT NOT NULL,                            -- path below the source, '/'-separated
  source_path TEXT NOT NULL,                            -- absolute path of the source file
  size        INTEGER NOT NULL CHECK (size >= 0),
  mtime_ns    INTEGER NOT NULL,                         -- source mtime, Unix nanoseconds
  format      TEXT NOT NULL,                            -- raw | jpeg | tiff | heic | video | other
  folder      TEXT NOT NULL,                            -- destination library folder path
  dest_name   TEXT NOT NULL,                            -- planned name (collision suffix applied)
  status      TEXT NOT NULL,                            -- scan status: new | duplicate | collision | damaged | excluded
  damaged     TEXT CHECK (damaged IS NULL OR damaged IN ('empty', 'truncated')),
  scan_sha    BLOB CHECK (scan_sha IS NULL OR length(scan_sha) = 32),  -- hash taken by the scan
  sha         BLOB CHECK (sha IS NULL OR length(sha) = 32),            -- hash taken while copying
  state       TEXT NOT NULL CHECK (state IN ('pending', 'copied', 'inserted', 'stored',
                'duplicate', 'excluded', 'empty', 'failed', 'cancelled')),
  asset_id    INTEGER REFERENCES assets(id) ON DELETE SET NULL,
  dup_of      INTEGER REFERENCES assets(id) ON DELETE SET NULL,
  error       TEXT,                                     -- API error code of a failure, or of a decode problem
  message     TEXT,
  PRIMARY KEY (import_id, idx)
) WITHOUT ROWID;

-- Quick duplicate check of a later scan: the same source file (path, size, mtime) already
-- imported into an asset, or found to hold the bytes of one, that still exists (API.md 7, "the
-- scan may decide duplicate without reading whole files").
CREATE INDEX import_files_source ON import_files (source_path, size, mtime_ns)
  WHERE asset_id IS NOT NULL OR dup_of IS NOT NULL;

-- Foreign-key lookups when an asset row is deleted (empty trash, restore).
CREATE INDEX import_files_asset ON import_files (asset_id) WHERE asset_id IS NOT NULL;
CREATE INDEX import_files_dup ON import_files (dup_of) WHERE dup_of IS NOT NULL;
