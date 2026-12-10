// Package catalog is the SQLite catalog on the local SSD: schema, numbered append-only
// migrations, queries, catalog.SetMarks (rules R1-R5) and the filter compiler of docs/API.md
// section 3. Contract: docs/STORAGE.md sections 7 and 12, docs/API.md sections 3 and 4.
// Owned by WP-B1.
//
// # Schema
//
// migrations/NNNN_name.sql are applied in order by Migrate (Open calls it); a released file is
// never edited (its SHA-256 is recorded and checked). Schema v1 holds every table of the
// contract: folders, assets (marks, desired and actual storage columns, derived columns for
// filters), keywords, asset_keywords, collections, collection_assets, presets, edit_history,
// saved_filters, ops, batches, backups, cache_entries, settings. Two rules are enforced by the
// schema itself: want_tier follows the flag (R4, a CHECK constraint), and assets.live_ops
// follows ops through triggers (the pending filter).
//
// # API by user
//
// Everyone: Open, Close, DB (the sqlite.DB for statements this package does not cover; writes
// through DB().Write or Catalog.Update), Update (a write transaction exposing Tx methods), View
// (a read snapshot), Fold, FormatTime, the error types (NotFoundError, ConflictError,
// ParamError, FilterError, EditConflictError; sentinels ErrNotFound, ErrConflict, ErrInvalid,
// ErrBadFilter).
//
// C2 (library API): ParseFilter / ParseFilterString / IsFilterParam / Filter.Canonical,
// ListAssets (keyset pages, counts on the first page), AssetIDs, AssetsByIDs, Asset,
// AssetDetail, Facets, SetMarks / SetMarksItems (with_stack, prev, changed), SetTrashed,
// MoveAssets, Folders / Folder / CreateFolder / RenameFolder / MoveFolder / DeleteFolder,
// Keywords / UpdateAssetKeywords, Collections / SaveCollection / DeleteCollection /
// UpdateCollectionAssets, SavedFilters / SaveFilter / DeleteSavedFilter.
//
// C3 (develop): GetEdit, PutEdit (Tx.PutEdit for paste), EditHistory. Params must already be
// the canonical PARAMS.md JSON; the catalog stores and compares it.
//
// B5 (import): Tx.EnsureFolderPath, Tx.InsertAsset (identity and metadata; tier ” = inbox),
// Tx.SetStack (RAW+JPEG), AssetBySHA (duplicates), Tx.SetDamaged. Migration 0002_ingest adds
// the tables imports and import_files, which only internal/ingest reads and writes.
//
// B4 (planner, executor): Asset.PlanKind is the row-by-row diff of STORAGE.md 7.3 for one
// asset; the ops, batches columns and the storage columns of assets are written with SQL
// through Update/DB. LiveOpStates lists the non-terminal op states.
//
// B6 (backup): DB().Backup, SchemaVersion, AppliedVersion, Settings / SetSettings (root paths
// and config copied into the catalog), sqlite.IntegrityCheckFile.
//
// B7 (reconcile, rebuild): Tx.InsertAsset with Tier, StoredPath and stored marks, and
// Tx.RestoreMarks: the raw marks path that does not run R1 (R5), still derives want_tier (R4).
//
// Tests: package catalogtest builds a deterministic synthetic library (100,000 assets by
// default) for C2 and D2 tests.
package catalog
