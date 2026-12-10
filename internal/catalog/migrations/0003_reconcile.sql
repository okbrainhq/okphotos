-- OKPhotos catalog migration 3: verify runs and their findings (WP-B7, internal/reconcile).
--
-- A verify (docs/API.md 8.6, STORAGE.md 11) walks the tier roots and, for a deep one, reads and
-- hashes every original. Its findings are recorded here, and they are the stored repair plan
-- (plan_id) that POST /api/storage/apply applies. A deep verify is a resumable job: its
-- position (cursor) and counters are advanced in the catalog transaction that records each
-- hashed file, so a cancel or a daemon kill continues where it stopped, without reading a
-- finished file again.
--
--   state    running   the job is working on it (or the process died while it was)
--            paused    a deep verify stopped before the end (cancel, slice over, root offline,
--                      read error); the next deep verify of the same roots continues it
--            done      complete; plan_id is set when it had repair items
--            failed    a quick verify that could not finish (nothing of it is used)
--   phase    walk      listing the roots (findings of this phase are recomputed on resume)
--            hash      reading originals in asset id order; cursor is the last id finished
--            done

CREATE TABLE verify_runs (
  id            INTEGER PRIMARY KEY,
  depth         TEXT NOT NULL CHECK (depth IN ('quick', 'deep')),
  roles         TEXT NOT NULL,                       -- 'working', 'picked' or 'picked,working'
  state         TEXT NOT NULL CHECK (state IN ('running', 'paused', 'done', 'failed')),
  phase         TEXT NOT NULL DEFAULT 'walk' CHECK (phase IN ('walk', 'hash', 'done')),
  cursor        INTEGER NOT NULL DEFAULT 0,          -- deep: assets with id <= cursor are done
  checked       INTEGER NOT NULL DEFAULT 0,          -- assets checked (deep: hashed)
  bytes_hashed  INTEGER NOT NULL DEFAULT 0,
  plan_id       TEXT UNIQUE,                         -- 'r_<stamp>_<id>' once done with repairs
  applied_kinds TEXT NOT NULL DEFAULT '[]',          -- JSON array: repair kinds applied so far
  created_at    TEXT NOT NULL,
  updated_at    TEXT NOT NULL,
  finished_at   TEXT
);
CREATE INDEX verify_runs_roles ON verify_runs (roles, state, id);

-- One row per finding. repair is the operation of the repair plan (NULL: reported only, for
-- example sidecar_stale, which the normal plan repairs as a sidecar_put). src and dst follow
-- the item shape of API.md 8.2 (RepairItem in internal/storage).
CREATE TABLE verify_findings (
  run_id   INTEGER NOT NULL REFERENCES verify_runs(id) ON DELETE CASCADE,
  seq      INTEGER NOT NULL,
  phase    TEXT NOT NULL CHECK (phase IN ('walk', 'hash')),
  finding  TEXT NOT NULL CHECK (finding IN ('missing', 'unknown', 'size_mismatch', 'hash_mismatch',
             'leftover_part', 'both_tiers', 'sidecar_stale', 'misplaced')),
  repair   TEXT CHECK (repair IS NULL OR repair IN ('restore', 'adopt', 'forget', 'remove_part',
             'release_duplicate')),
  asset_id INTEGER REFERENCES assets(id) ON DELETE SET NULL,
  name     TEXT NOT NULL DEFAULT '',
  src_root TEXT CHECK (src_root IS NULL OR src_root IN ('working', 'picked')),
  src      TEXT,
  dst_root TEXT CHECK (dst_root IS NULL OR dst_root IN ('working', 'picked')),
  dst      TEXT,
  size     INTEGER NOT NULL DEFAULT 0,
  detail   TEXT,
  PRIMARY KEY (run_id, seq)
) WITHOUT ROWID;
CREATE INDEX verify_findings_asset ON verify_findings (asset_id) WHERE asset_id IS NOT NULL;
