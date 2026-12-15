# OKPhotos storage contract

Status: **contract**, frozen by WP-00 from `PLAN.md` sections 2.2 and 6. Changes go in a commit
whose subject starts with `contract:`.

Readers: WP-B1 to B7 (catalog, `fsx`, cache, planner and executor, import, backup, reconcile),
WP-C4 (storage, backup and import endpoints), WP-D5 (Storage, Backup and Settings UI), WP-E1
(`make storage-gate`).

This file says what the storage layer must do. The HTTP shapes are in `docs/API.md`; the develop
parameters stored in the catalog and in sidecars are in `docs/PARAMS.md`. Where this file pins
something the plan left open, it is listed in section 16.

All file and folder names in the examples are invented.

---

## 1. Terms

| Term | Meaning |
|---|---|
| **Library** | One catalog plus its three required storage roots (`working`, `picked`, `backup`) and an optional `previews` root. Identified by a `library_id`: 16 random bytes written as 32 lowercase hex characters, created once with the catalog. |
| **Root** | An absolute directory path or `okdisk://` URI with a role: `working`, `picked`, `backup`, or optional `previews`. OKPhotos does not know or care how local paths are mounted. |
| **Tier** | `working` or `picked`. A photo's original is in exactly one tier once it is stored. |
| **Asset** | One original file. Its identity is the **SHA-256 of its bytes**, computed once at import. Ratings, edits and cache entries are keyed by it, so moving a file between tiers or folders breaks nothing. |
| **Folder** | A logical path such as `2026/2026-12 Kyoto/day1`. Forward slashes, no leading or trailing slash, no `.` or `..` segment, no segment starting with `.okphotos`. The same relative path is used under both tier roots. The UI shows one folder tree; the tier is a badge on the photo. |
| **Relative path** (`rel`) | `<folder>/<name>`, the path of a file below a root. All `fsx` calls take one. |
| **Sidecar** | `<name>.okp` beside the original (the original's full name including its extension, plus `.okp`). Section 9. |
| **Desired state** | What the user asked for: `want_tier`, `want_path`, `trashed_at`, `meta_rev`. Catalog only. |
| **Actual state** | What is known to be on the roots: `tier`, `stored_path`, `stored_verified_at`, `sidecar_rev_stored`. |
| **Plan** | The diff between desired and actual state, as a list of operations (section 7). |
| **Batch** | One applied plan. Its operations are rows in `ops`. |

```
working:  /mnt/okdisk/photos/            2026/2026-12 Kyoto/L1000123.DNG
picked:   /mnt/okdisk/photos-picked/     2026/2026-12 Kyoto/L1000123.DNG   (+ L1000123.DNG.okp)
backup:   /mnt/okdisk/okphotos-backup/   catalog/…
```

---

## 2. What a WebDAV-backed folder means (PLAN 2.2)

OKPhotos never speaks WebDAV. It gets directory paths and the owner mounts them. The design assumes
only that the folders are **slow, whole-file and sometimes absent**. Each row is a rule that
`internal/fsx` enforces; nothing else in the program may work around it.

| Behaviour of the folder | Rule |
|---|---|
| A write replaces the whole file. There are no partial writes. | Files on a root are written once, front to back, under a temporary name, then renamed. Never appended, patched, truncated or rewritten in place. Originals are never rewritten; edits go into sidecars. |
| A mount usually fetches the whole file on open, even for a small read. | Originals are read once, front to back, into the SSD cache. Decoding, `mmap` and random access use the cached copy only. |
| Listing and `stat` are network round trips. | The catalog is the listing. Roots are walked only by probe, verify and add-in-place. |
| No usable file locks, no shared memory. | No SQLite database, lock file or `mmap` on a root. The catalog stays on the SSD and reaches the backup root as whole snapshot files. |
| The replica count belongs to one directory, and a move between two of them is refused. | Each tier is its own root. Moving a photo between tiers is copy → verify → delete, never `rename`. `rename` is used only inside one root. |
| A mount may upload after `close` returns, and may answer a read-back from its own cache. | The errors of `fsync` and `close` are checked. Deleting the source copy is a separate, later phase of the batch that re-checks the destination first (section 8.2). |
| The mount can be absent; its mount point is then an empty local directory. | Every root carries a marker file. No marker means the root is offline: nothing is written and nothing is reported missing. |
| A network mount can hang inside a system call. | Bounded concurrency, a watchdog per operation, the root is marked offline on a stall, retries with backoff. |
| Deletes may go to a server-side recycle bin. | The UI never promises that a delete freed space. |
| Free-space numbers from a mount may be meaningless. | A failed write (`ENOSPC`, `EIO`) is retryable; free space is shown only as a hint. |
| Modification time can be set but a mount may not pass it on. | Capture time is set as mtime, best effort. Nothing depends on it. |

---

## 3. Layout on a root

```
<root>/
  .okphotos/
    root.json                         the marker
    trash/<YYYY-MM-DD>/<folder>/<name>   trashed originals and sidecars (section 8.4)
  <folder>/<name>                     originals            (tier roots only)
  <folder>/<name>.okp                 sidecars             (tier roots only)
  <folder>/.<name>.part-<op>          a write in progress  (never a finished file)
  catalog/okphotos-<stamp>.db.gz      catalog snapshots    (backup root only)
  catalog/latest.json                 backup manifest      (backup root only)
  thumbnails/<ab>/<sha64>.jpg         shared 384 px thumbs (previews root only)
  previews/<ab>/<sha64>.jpg           shared 2048 px prevs (previews root only)
```

### 3.1 Marker: `.okphotos/root.json`

```json
{
  "format": "okphotos-root",
  "version": 1,
  "library_id": "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3",
  "role": "working",
  "created_at": "2026-12-10T08:15:00Z"
}
```

- `format` is always `okphotos-root`. `version` is `1`; a reader refuses a higher version.
- `role` is `working`, `picked`, `backup` or `previews`.
- `created_at` is RFC 3339 UTC, to the second. It is informational.
- A root is **online** exactly when the marker can be read, parses, has `format` and `version` as
  above, and its `library_id` and `role` equal the ones configured for that root. Anything else
  (missing file, unreadable, foreign library, wrong role) is **offline** and returns `ErrOffline`.
- The marker is written once, by `fsx.InitRoot`, when the owner adds the root in Settings. That is
  the only write `fsx` makes without a marker check, and it happens only on that explicit action.
  `InitRoot` refuses a directory that already holds a marker with another `library_id` or `role`;
  it accepts one that already holds the same marker (re-adding a root after a restore).
- Everything under `.okphotos/` is skipped by `Walk`, by verify and by add-in-place.

### 3.2 Root paths

The configured root paths (`working`, `picked`, `backup`, and optional `previews`) must be absolute
(or valid `okdisk://` URIs), different, and none may contain another. STATE, CACHE and the configured
temp directory must not be inside a root and no root may be inside STATE or CACHE. The comparison is
made on cleaned paths after resolving symbolic links (or normalized host, port and decoded path
segments for `okdisk://`). `PUT /api/storage/roots` refuses a configuration that breaks this.

---

## 4. Local layout (SSD)

```
STATE  (--state; default Linux ~/.local/share/okphotos, macOS ~/Library/Application Support/OKPhotos)
  catalog/okphotos.db         SQLite, WAL, synchronous=FULL, foreign keys on
  catalog/rebuild/            a rebuilt candidate catalog awaiting review (section 11)
  inbox/<import-id>/<sha>.<ext>   imported originals not yet verified on a root. Never evicted.
  inbox/<import-id>/tmp/      copies still being hashed
  snapshots/                  local staging for catalog backups
  config.json                 root paths, schedules, cache caps
  jobs/<job-id>.json, .log    job history and logs (API.md 2.3), the last 500 jobs
  lock                        flock, one daemon per state dir

CACHE  (--cache; default Linux ~/.cache/okphotos, macOS ~/Library/Caches/OKPhotos)
  thumbs/ab/cd/<sha>-<rev>.jpg       384 px. Kept for every asset.
  previews/ab/cd/<sha>-<rev>.jpg     2048 px rendered. LRU.
  embedded/ab/cd/<sha>.jpg           camera-embedded preview. LRU.
  originals/ab/cd/<sha>.<ext>        LRU, capped (default 100 GB).
  proxies/ab/cd/<sha>.okpx           demosaiced linear proxy for Develop. LRU. (WP-E3)
  tmp/
```

Path derivation, used by every package that touches CACHE or the inbox:

- `<sha>` is the asset's SHA-256 as 64 lowercase hex characters.
- `ab` is characters 0–1 of `<sha>` and `cd` is characters 2–3. An asset whose hash starts
  `9f86d081…` has its thumbnail at `thumbs/9f/86/9f86d081…-0.jpg`.
- `<rev>` is the asset's `edit_rev` in decimal. `0` means unedited.
- `<ext>` is the original's extension, lowercased, without the dot (`dng`, `arw`, `jpg`). A file
  with no extension uses `bin`.
- A proxy (`proxies/`, WP-E3) is one per asset: the preview base of the latest base Develop
  built for it at its preview scale. Its scale, lens flags, the core version and a checksum are
  in the file (docs/PIPELINE.md 20); a proxy whose key does not match what a session needs is
  not used, and is replaced when the new base's proxy is written. An open Develop session pins
  the proxy it renders from.
- `<import-id>` is the `import_id` of the import that brought the file in (API.md 7, for example
  `i_00007`; also stored in `assets.import_id`). It is not the job id: an import interrupted by a
  restart resumes as a new job with the same `import_id`, and finds its inbox files again.

Rules:

- The inbox is under STATE, not CACHE, because the OS may purge cache directories. A file in the
  inbox can be the only copy outside the SD card.
- STATE and CACHE must be on a local disk. The daemon refuses a path inside a storage root.
- `lock` is held with `flock` for the life of the daemon. A second daemon on the same STATE exits
  with an error. One library, one machine: there is no hand-off between machines; moving to a new
  machine is a restore from backup (section 10).

---

## 5. `internal/fsx`: the only code that touches a root

### Direct LAN roots

In Settings → Storage folders, mix e.g. `/Volumes/SSD/Working`, `okdisk://nas/Photos/picked`
and `okdisk://nas:8773/Backup`. No WebDAV mount is needed. Use only on a **trusted LAN**:
the daemon uses persistent plain HTTP without credentials, proxy or redirects. Supply the
existing share **name** and optional existing directory below it, not a host disk path.
Use URI escapes such as `%20` for spaces. Do not add a trailing slash, empty or dot segments,
encoded separators, credentials, query or fragment. Port defaults to 8773. Overlap compares
host, port and decoded path segments; do not configure aliases of the same disk via different
hosts, shares or mounts. Imports, exports, STATE and CACHE remain local paths.

Save checks directory existence and marker identity. Confirm only the intended locations to
initialize missing markers. A v1 server must echo `X-OKDisk-API: 1`, scope paths to the root,
guard each operation with the expected library and role, stage uploads privately and recheck
the marker under serialization before no-clobber publication. See the local contract below
for the corresponding filesystem rules. There are no client part files on OKDisk. `rename`
never falls back to copy. An interrupted mutation can have committed; use normal operation
recovery. Validation cannot predict writability; check the probe. Free space and mtime
preservation are optional. The probe fetches the bytes, as do all actual downloads, checking
length and SHA-256. Verification alone uses a fresh server `hash` read (deep verification
charges the throttle per file); a long silent server read may require a higher watchdog.
Walk streams files in server order and requires a final `done` record.

For the **opt-in integration test**, first create a fresh, empty disposable directory on a
scratch server under an existing share. Its final name must start with `okphotos-test-`.
For example, after creating `okphotos-test-123` under `Scratch`:

```sh
OKPHOTOS_OKDISK_TEST_ROOT='okdisk://nas:8773/Scratch/okphotos-test-123' \
  go test ./internal/fsx -run '^TestOKDiskIntegration$' -count=1 -v
```

The test refuses an existing marker and writes a new one. Remove the disposable directory
on the server afterwards, including the marker; the protocol cannot delete it. Never use a
library or production share. Without the variable, tests use a loopback mock only.

### Shared previews (`previews` root)

An optional fourth root (`role: "previews"`) stores disposable derived thumbnails (≤ 384 px) and
rendered previews (≤ 2048 px) so clients can warm and reuse renditions without repeatedly reading
originals. Existing 3-root libraries and catalog backups remain compatible; leaving `previews`
unset disables the feature.

- **Setup prerequisites:** Before enabling an `okdisk://` previews root, update and restart the
  OKDisk server so it supports role `previews`, `POST /_okdisk/v1/batch`, and
  `POST /_okdisk/v1/replace`.
- **Dedicated location and marker:** In **Settings → Storage folders**, configure an existing
  dedicated `okdisk://` address (or local folder) that does not overlap `working`, `picked`,
  `backup`, STATE, CACHE, or the temp directory, and confirm marker creation
  (`.okphotos/root.json` with `"role": "previews"`). The optional `previews` path lives in
  `STATE/config.json` only (deliberately not persisted in catalog `settings` or restored from
  catalog backups), and the `previews` root is excluded from tier moves, verify, catalog backups,
  and import sources.
- **Stable paths, in-JPEG freshness, and share-level retention:** Shared objects live at exact
  stable paths `thumbnails/<ab>/<sha64>.jpg` and `previews/<ab>/<sha64>.jpg` (`<ab>` is the first
  two lowercase hex digits of `<sha64>`, with no `-<rev>` in the filename). Each shared JPEG embeds
  a compact `APP15` (`OKPREV`, format version `1`) marker carrying the asset SHA-256, rendition
  kind, `edit_rev`, format version, and a payload integrity hash. On read, OKPhotos verifies the
  marker and payload hash, strips the `APP15` segment, and writes clean bytes into the local
  disposable SSD cache (`CACHE/thumbs/`, `CACHE/previews/`), keeping local cache paths, bytes, and
  HTTP image URLs unchanged. Because edits atomically replace the same stable path in place,
  capacity and retention are managed at the share level.
- **OKDisk `batch` and `replace` scope:** `POST /_okdisk/v1/replace` is restricted to `previews`
  roots and exact `thumbnails/<ab>/<sha64>.jpg` or `previews/<ab>/<sha64>.jpg` paths.
  `POST /_okdisk/v1/batch` streams verified `multipart/mixed` reads in chunks of up to 128 items,
  sending exact relative `paths` (or compact `directory` + `names` when multiple items share one
  directory) and falling back to bounded individual reads if an older server rejects `batch`.
  OKDisk also supports generic filename-range queries (`directory` + `from`/`to`/`limit`), which
  OKPhotos does not use because sort order can differ.
- **Lookup order and fallback rules:** Each open library session creates an optional shared preview
  engine. Image requests check the local SSD cache first, then the `previews` root (coalescing
  misses into bounded batch reads). Fallback to rendering from the original runs **only** when
  `previews` is unset or on a genuine shared miss (missing object, stale/mismatched `APP15`
  metadata or format version, or corrupt/checksum mismatch). It does **not** fall back to originals
  when the `previews` root is offline, stalled, interrupted, cancelled, or fails with a
  transport/I/O error.
- **Async updates, backfill, and warm:** After import and saved edits, shared thumbnail and preview
  updates are scheduled asynchronously (serialized per asset, rechecking current catalog identity
  and `edit_rev` before write). **Build Missing Previews** (`POST /api/storage/previews/build`)
  runs a cancellable, rerunnable backfill job that skips already-current objects and may read
  originals when local/shared renditions are absent. Viewport warm
  (`POST /api/storage/previews/warm`) fetches shared thumbnails only and never reads originals.

### Local filesystem contract

`fsx` is the only package that opens a path under a storage root. Everything else calls it. A lint
test (WP-B2) fails the build if another package does. This keeps the rules of section 2 in one place
and gives the tests one seam for faults.

```go
type Root interface {
    Online() error                                  // marker present and matching this library
    Put(rel string, src io.Reader, size int64, mtime time.Time) error   // temp name → fsync → close → rename
    Fetch(rel string, dst io.Writer) (sha [32]byte, n int64, err error) // one sequential pass
    Stat(rel string) (size int64, mtime time.Time, err error)
    Rename(oldRel, newRel string) error             // inside this root only, never overwrites
    Remove(rel string) error
    MkdirAll(rel string) error
    Walk(rel string, fn func(rel string, size int64, mtime time.Time) error) error
}
```

### 5.1 Common rules

- `rel` is a relative path as defined in section 1. An absolute path, a `..` segment or an empty
  segment is a programming error and returns `ErrBadPath` before any system call.
- **Marker check.** Every method first needs a marker check (3.1) no older than **5 seconds**; the
  result, good or bad, is cached for that long. If the root is offline the method returns
  `ErrOffline` and makes no other system call on the root. Callers wait and retry; they do not
  treat `ErrOffline` as "file missing".
- **Watchdog.** Every method runs under a watchdog: by default **30 seconds without progress**.
  Progress is a completed system call or, during `Put` and `Fetch`, a transferred block. A blocked
  system call cannot be cancelled, so on a stall the method returns `ErrStalled` to its caller, the
  root is marked `stalled` (reported as offline to callers, as `stalled` to the UI), no new call
  starts on it, and the blocked call is left to finish or fail in the background. The root returns
  to online when no call on it is blocked any more and a fresh marker check passes.
- **Concurrency.** The service passes `transfers_per_root` (default **2**) explicitly.
  Only direct fsx callers leaving the limit at zero get automatic sizing: 6 for OKDisk
  with GOMAXPROCS >= 8, otherwise 2. Puts, fetches, sidecars and OKDisk verification
  hashes share the root limit. A stalled transfer holds its slot until I/O actually exits.
  Extra storage workers overlap other steps; they do not raise this limit. Store checkpoints
  commit independently on the serialized catalog writer before the next step can run.
- **Error classes.** Every error is one of:

  | Class | Errors | What the caller does |
  |---|---|---|
  | offline | `ErrOffline`, `ErrStalled` | Wait for the root; the operation keeps its place in `ops`. |
  | retryable | `EIO`, `ENOTCONN`, `ESTALE`, `ETIMEDOUT`, `ENOSPC`, a short write, a short read (fewer bytes than `Stat` reported) | Retry with backoff and jitter; the operation stays in `ops`. |
  | permanent | `ErrExists` (destination present), `ErrNotExist`, `ErrBadPath`, `EXDEV`, any failed rename, `EACCES`, `EPERM`, `EROFS`, `ENAMETOOLONG`, anything unclassified | Report it. Never worked around silently. |

  `fsx.Classify(err)` returns the class. Backoff for retryable errors: first retry after 5 s,
  doubling to a ceiling of 10 minutes, each delay varied by ±20 %. There is no attempt limit for
  retryable errors; `ops.attempts` and `ops.last_error` make a stuck operation visible.
- **Names.** Files keep their names. Two names in one folder that are equal under Unicode simple
  case folding count as the same name, because the server or the Mac may fold case. `Put` and
  `Rename` return `ErrExists` when the destination, or a name equal to it under case folding, is
  already in the directory. The catalog enforces the same rule on `(folder_id, name)`.

### 5.2 Methods

**`Online() error`** — forces nothing; returns `nil` or `ErrOffline`/`ErrStalled` from the cached
marker check, refreshing it when older than 5 seconds.

**`Put(rel, src, size, mtime)`** — the only way to create a file on a root.

1. Marker check. Fail with `ErrExists` if `rel` exists.
2. Create `.<name>.part-<op>` in the destination directory with `O_WRONLY|O_CREAT|O_EXCL`.
   `<name>` is the final file name. `<op>` is the decimal `ops.id` of the operation that owns the
   write, or `x` followed by 8 random hex digits for a write outside `ops` (probe, backup, marker).
   The parent directory must exist (`MkdirAll` is a separate step).
3. Copy `src` front to back in **1 MiB** blocks. Exactly `size` bytes must arrive; fewer or more is
   a short write (retryable) and the temp file is removed.
4. `fsync`, then `close`. Both errors are checked; either one fails the `Put`.
5. Set mtime (best effort; an error here is ignored). A zero `mtime` skips this step.
6. Check again that `rel` does not exist, then rename the temp file to `rel`. The rename must not
   replace an existing file (`renameat2(RENAME_NOREPLACE)` on Linux, `renamex_np(RENAME_EXCL)` on
   macOS; where the file system refuses those flags, the check in this step is the guard).
7. On any failure the temp file is removed, best effort. A write is never visible under its final
   name before it is complete.

A leftover `.part-` file from a crash is removed by the operation that owns it when it replays, or
by verify when no live operation owns it.

**`Fetch(rel, dst)`** — opens the file read-only, streams it once front to back in 1 MiB blocks
into `dst` while hashing, and returns the SHA-256 and the byte count. No seek, no second pass.
Callers pass the cache's temp file as `dst`. Nothing decodes or maps a file on a root.

**`Stat(rel)`** — one `lstat`. Returns `ErrNotExist` for a missing file. A directory or a symbolic
link is `ErrBadPath`.

**`Rename(oldRel, newRel)`** — inside this root only; the interface has no way to name another
root. Never overwrites: `ErrExists` if `newRel` exists. The parent of `newRel` must exist.
`ErrNotExist` if `oldRel` is missing. Any other failure, `EXDEV` included, is permanent and
reported as it is.

**`Remove(rel)`** — removes one file. A missing file is success (the effect already exists). It
never removes a directory. Empty folders are left in place.

**`MkdirAll(rel)`** — creates the directory and its parents. Existing directories are success.

**`Walk(rel, fn)`** — depth-first, names sorted within a directory, files only. Skips `.okphotos/`.
Reports `.part-` files like any other file (verify needs them). Used only by probe, verify,
add-in-place and rebuild.

### 5.3 Probe

Run when a root is added and on demand (`POST /api/storage/roots/probe`). It works inside
`.okphotos/probe-<random>/` and removes it afterwards. Steps, each timed:

1. `MkdirAll` the probe directory.
2. `Put` a small file (4 KiB) and a 64 MiB file of pseudo-random bytes.
3. `Fetch` both back and compare SHA-256 and size.
4. `Stat` the small file and compare its mtime with the one set (reported, not required).
5. `Rename` the small file; check the old name is gone and the new one exists.
6. `Remove` both files and the probe directory.
7. Read free space with `statfs` (reported as a hint only).

**Only write, read, rename and remove must pass.** The result (pass or fail per step, duration,
throughput of the 64 MiB transfer, mtime kept or not, free-space hint) is stored and shown in
Settings.

### 5.4 Verification of a stored copy

Setting `verify`:

- `hash` (default): `Fetch` the destination into a discarding writer and compare SHA-256 and size
  with the asset.
- `size`: `Stat` only. Weak; it must be chosen explicitly.

OKPhotos cannot see behind the mount. A mount that acknowledges a write and later loses it is
outside what this can catch; the deferred delete (8.2) and the scheduled deep verify (section 11)
narrow that window.

### 5.5 `fsx.Faulty` (tests)

Wraps a root over a scratch directory and injects, per call or per step: an error from the
retryable or permanent list, a short write, a delay, a hang (to trip the watchdog), a vanishing
marker, a write lost after a clean `close` (the file is absent or shorter at the next call), a
refused rename, and a kill point (`SIGKILL` of the test daemon) before or after any step.

---

## 6. SSD cache (`internal/cache`)

- Content-addressed by SHA-256 with the paths of section 4. A file is written to `CACHE/tmp/`,
  fsynced, then renamed into place.
- Per-kind byte caps with LRU eviction (`cache_entries.last_used`). **Pins** protect entries that
  are open in Develop, queued for copying to a root, or part of a running batch. A pinned entry is
  never evicted (I5).
- Thumbnails are not evicted. They are about 20 KB each; 100,000 photos take about 2 GB.
- The default cap for originals is the smaller of 100 GB and a quarter of the free space when the
  library is created.
- The inbox is not part of the cache and is never evicted. It has a high-water mark (default:
  one quarter of free STATE space at first configuration, at least 1 GiB and at most 20 GB).
  The reserve is saved, not recalculated during import or on restart. Import pauses if copying
  would cross the reserve and fails the file with `no_space` if even an empty inbox cannot fit it.
- Read path for an original: cache hit → that file; miss → `Fetch` from the asset's tier into
  `CACHE/tmp/`, compare the returned hash with the asset's, then rename into `originals/`. A hash
  mismatch discards the file and is reported; it is never cached. The C core then maps the cached
  file.
- Prefetch: opening a folder in Develop warms the next and the previous originals.
- When a store operation completes, the inbox copy becomes the cache copy: renamed into
  `originals/` when STATE and CACHE share a file system, otherwise copied (temp, fsync, rename)
  and then removed from the inbox. If the originals cap leaves no room, the inbox copy is simply
  removed.

---

## 7. Desired state, actual state and the plan

### 7.1 Catalog schema (sketch)

This is the sketch from PLAN 6.3. **WP-B1 finalises it**, in numbered, append-only migration files;
a later change to the schema is a new migration, never an edit of an old one.

```sql
folders(id, parent_id, name, path UNIQUE)

assets(
  id, sha256 BLOB UNIQUE, size, kind,            -- raw | jpeg | video | other
  folder_id, name, UNIQUE(folder_id, name),
  stack_id,                                      -- RAW+JPEG pair
  captured_at, imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation,
  rating, flag, label,                           -- marks: 0..5, pick|none|reject, colour (section 12)
  damaged,                                       -- truncated file; never promoted
  source_path, import_id,                        -- where the file was imported from
  edit_rev, edit_json,                           -- develop params (docs/PARAMS.md)
  meta_rev,                                      -- bumps on any mark, keyword or edit change
  -- actual storage state
  tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state,   -- inbox | cached | none
  -- desired storage state
  want_tier, want_path, trashed_at)

keywords, asset_keywords, collections, collection_assets, presets, edit_history
saved_filters(id, name, query)
ops(id, batch_id, kind, asset_id, src, dst, step, state, attempts, next_try_at, last_error)
batches(id, created_at, applied_at, summary)
backups(id, at, path, sha256, size, state)
cache_entries(kind, key, bytes, last_used, pins)
settings(key, value)
```

Indexes on the filter columns: `(folder_id, captured_at, id)`, `(folder_id, name)`, partial indexes
on `rating > 0` and `flag != 'none'`, plus `tier`, `model`, `lens`, `label`.

**`settings(key, value)`** in the catalog holds what a restore needs besides the assets. Keys:
`library_id`; `root.working`, `root.picked`, `root.backup` (the three required root paths); `config`
(the settings object of API.md section 10, as JSON). `STATE/config.json` (section 4) stays the
authoritative copy while the daemon runs and exists before any library does; every change to those
three roots or settings is written to `config.json` first and then copied into the catalog in one
transaction, so each backup snapshot carries them. Restore (section 10) writes them back to
`config.json`. The optional `previews` root path lives in `config.json` only—it is deliberately not
persisted in catalog `settings` or restored via backup. WP-B1 may add keys in a migration.

**`ops.kind`** is one of `store`, `promote`, `demote`, `move`, `sidecar_put`, `trash` (section 8)
or a repair kind of a verify plan (section 11): `restore`, `adopt`, `forget`, `remove_part`,
`release_duplicate`. **`ops.state`** values are listed in section 8. **`backups.state`** is
`local` (staged in `STATE/snapshots/`, not yet on the backup root), `ok` (on the backup root and
verified) or `missing` (a later listing of the backup root did not find it); API.md 9 shows them.

### 7.2 The columns that drive storage

| Column | Kind | Meaning |
|---|---|---|
| `tier` | actual | `working` or `picked` once a verified copy is on that root; empty before the store operation commits. The filter value `tier=inbox` selects the assets where it is empty. |
| `stored_path` | actual | The `rel` of the original on its tier root. Empty while `tier` is empty. Once a `trash` operation commits it is the path under `.okphotos/trash/` (8.4), and `tier` is kept. |
| `stored_verified_at` | actual | When the copy at `stored_path` was last verified. |
| `sidecar_rev_stored` | actual | The `meta_rev` whose metadata is reflected on the root: a sidecar with that revision, or no sidecar when the metadata at that revision was all default. `0` at import. |
| `local_state` | actual | `inbox` (the only verified copy may be in the inbox), `cached` (a copy is in `CACHE/originals`), `none`. API.md calls it `local`. |
| `want_tier` | desired | `working` or `picked`. **Never set by the UI.** `catalog.SetMarks` derives it from `flag` (section 12). |
| `want_path` | desired | The `rel` the original should have: `<folder path>/<name>`. Changes when the asset is renamed or its folder is renamed or moved. |
| `trashed_at` | desired | Set when the user deletes the photo. |
| `meta_rev` | desired | Bumps by one in every transaction that changes a mark, a keyword or the edit of the asset. `0` at import. |

User actions change only the desired columns and the marks. They are local, instant and work with
every root offline.

### 7.3 Plan = diff(desired, actual)

For each asset, the first matching row decides the operation. "Metadata is default" means rating 0,
flag `none`, no label, no keywords and no edit.

| # | Condition | Operation |
|---|---|---|
| 1 | `tier` empty (not yet stored) | none in the plan. The **store** operation is created by import and starts at once (durability first). Nothing else is planned for the asset until it commits. |
| 2 | `trashed_at` set | `trash` (original and sidecar) when `stored_path` is not yet under `.okphotos/trash/`; nothing when it is. Nothing else is planned for a trashed asset. |
| 3 | `tier = working`, `want_tier = picked` | `promote` to `want_path` on the picked root. Includes the sidecar. |
| 4 | `tier = picked`, `want_tier = working` | `demote` to `want_path` on the working root. Includes the sidecar. Held unless approved (7.5). |
| 5 | `want_tier = tier`, `want_path ≠ stored_path` | `move` inside the tier root (original, then sidecar). This also brings a file back from the trash after `trashed_at` is cleared (8.4). |
| 6 | `meta_rev ≠ sidecar_rev_stored`, and the asset is not covered by row 3 or 4 | `sidecar_put`. May follow a `move` of the same asset in one plan; the move runs first. |
| 7 | otherwise | nothing |

An asset that has a non-terminal operation in `ops` (`queued`, `running`, `retrying`, `blocked`)
gets no new operation until that one ends; the API reports such operations as `in_flight`
(API.md 8.2), so the plan never duplicates work an earlier batch still owns.

Because `want_tier` is derived (R4): a row with `flag = pick` and `damaged = 0` has
`want_tier = picked`; every other row has `want_tier = working`. So a damaged file never reaches
row 3.

Consequences that the tests must show:

- Picking and then unpicking a photo before applying produces no operation.
- Ten edits to one photo produce one `sidecar_put`.
- Star → plan shows a promotion. Clear the stars → plan unchanged. Unpick → plan shows a demotion,
  held.
- A rename combined with a tier change is one `promote` or `demote` that lands at `want_path`;
  there is no separate `move`.

### 7.4 Plans and batches

- `GET /api/storage/plan` computes the diff and returns it grouped as **promotions, demotions,
  moves, sidecar writes, trash**, each group with a count and a byte total. Its `plan_id` is a
  digest of the operation list (kind, asset, source and destination of every operation, in a
  fixed order), so the same diff always has the same id and any change to the diff changes it.
- `POST /api/storage/apply {plan_id, kinds}` recomputes the diff. If its digest is not `plan_id`
  the request is refused (`409 plan_stale`) and nothing starts: the owner reviews the new plan.
  Otherwise the operations of the selected kinds become one batch, so a batch is always **exactly
  the list that was reviewed**. A plan made by verify (section 11) is stored instead and applied
  by its id in the same way.
- Before an operation of a running batch starts, it re-checks that the desired state still asks
  for it. If not (the user unpicked the photo in the meantime), the operation ends in state
  `skipped`. Changes made after apply started appear in the next plan.
- Only one batch runs at a time (one `storage_apply` job). The job ends when no operation can
  progress now; its `blocked` and `retrying` operations stay in `ops` and finish later, release
  phase included. Store operations run beside it and are not part of any plan.

### 7.5 Apply policy and held demotions

Setting `apply.policy` (the settings object is in API.md section 10):

| Value | Behaviour |
|---|---|
| `manual` (default) | The owner reviews the plan and clicks Apply. |
| `scheduled` | A plan is computed and applied at a set time (for example nightly at 02:00). |
| `idle` | A plan is computed and applied after N minutes without input. |

Demotions lower a photo's replica count, so they never run unattended. A batch contains demotions
only when the apply request approves them explicitly, or when the setting `auto_demote` is on
(default off). Under `scheduled` and `idle` the automatic batch leaves the demotions in the plan,
where they wait for approval by hand. Under `manual` the review lists the demotions as their own
group with their own approval. In the API the `demote` group is `held` exactly when `auto_demote`
is off (API.md 8.2), and apply takes the groups that are not held unless the request names more.

---

## 8. Operation state machines

Every operation is a row in `ops` and a resumable state machine. `ops.step` names the next step to
run; it is advanced in the catalog transaction that records the step's result. This section
defines the six kinds of the normal plan; the repair kinds of a verify plan (section 11) use the
same states and are defined in 8.7.

`ops.state` (the API shows the same values, API.md 8.4): `queued`, `running`, `retrying` (a
retryable error; the next attempt is at `next_try_at`), `blocked` (the root it needs is offline or
stalled), `done`, `failed` (permanent error; needs the owner), `skipped` (no longer wanted, 7.4),
`cancelled` (the batch was cancelled before the operation started; an operation that has passed
its commit point is never cancelled, it finishes).

**The replay rule.** Every step first checks whether its effect already exists, and if so records
it and moves on. After a crash the executor restarts each unfinished operation at `ops.step`. A
replay therefore converges instead of duplicating work (I3). The check for each step is given in
the "already done when" column.

A **commit point** is a catalog transaction (the catalog runs with `synchronous=FULL`, so a
committed transaction is durable).

### 8.1 store (import → working tier)

Starts as soon as the file is hashed in the inbox. Destination: `want_path` on the working root.

| Step | Action | Already done when |
|---|---|---|
| `mkdir` | `MkdirAll` the parent folder | (idempotent) |
| `put` | Remove a leftover `.part-<op>`; `Put` from the inbox copy | destination exists with the asset's size |
| `verify` | Verify the destination (5.4) | — (cheap to repeat) |
| `commit` | **Commit point.** `tier = working`, `stored_path`, `stored_verified_at`, `local_state = cached` (set to `none` by `unpin` if the copy is removed instead of cached) | `tier` is set |
| `unpin` | Move the inbox copy to the cache (section 6) | inbox copy is gone |

If `put` finds the destination present with the right size, `verify` decides: a matching hash means
the earlier attempt finished; a mismatch is a name collision with a foreign file and the operation
fails permanently (it never overwrites).

A **damaged** (truncated) file is stored like any other, because it may be the only copy.

### 8.2 promote (working → picked) and demote (picked → working)

Demote is the mirror image: exchange `working` and `picked` below. `src` is the tier the asset is
in, `dst` the tier it should be in. The batch runs in two phases.

**Phase 1, copy** — per operation:

| Step | Action | Already done when |
|---|---|---|
| `local` | Ensure a local copy: cache hit, or `Fetch` from `src` and check the hash (section 6). Pin it. | cache entry present |
| `mkdir` | `MkdirAll` the parent folder on `dst` | (idempotent) |
| `put` | Remove a leftover `.part-<op>`; `Put` on `dst` at `want_path` | destination exists with the asset's size |
| `verify` | Verify the copy on `dst` (5.4) | — |
| `commit` | **The commit point.** `tier = dst`, `stored_path = want_path`, `stored_verified_at`; remember the old location in `ops.src` | `tier = dst` |
| `sidecar` | If the metadata is not default: `Put` the sidecar beside the new copy. Record `sidecar_rev_stored = meta_rev`. | a sidecar with the current `meta_rev` is recorded |

**Phase 2, release** — only after every phase-1 step of every operation in the batch is done:

| Step | Action | Already done when |
|---|---|---|
| `recheck` | `Stat` the copy on `dst`: it must exist with the asset's size. If not, the operation stops in `failed`, the source stays, and the asset is flagged for verify. | — |
| `release` | `Remove` the original on `src` (`ops.src`), then its sidecar | both are gone |
| `done` | Unpin the cache entry; state `done` | |

The source is never renamed across roots. Splitting copy and release gives the mount time to finish
its own upload before the only other copy goes away. A batch that dies half way has lost nothing:
every photo is in its old place, its new place, or both. Between `commit` and `release` the asset
is in both tiers on purpose; verify reports that state as "release pending", not as an error, while
the operation is alive.

### 8.3 sidecar_put

| Step | Action | Already done when |
|---|---|---|
| `build` | Build the JSON from the catalog at the current `meta_rev` (section 9) | — |
| `remove` | `Remove` the old sidecar | it is absent |
| `put` | If the metadata is not default: remove a leftover `.part-<op>`, `Put` the new sidecar | — (see below) |
| `commit` | **Commit point.** `sidecar_rev_stored` = the `meta_rev` that was built | recorded |

A crash between `remove` and `commit` leaves no sidecar and an unchanged `sidecar_rev_stored`, so
the replay runs `remove` (no-op), builds again from the catalog and writes it. A replay that finds
a sidecar already present removes it first; it never trusts a sidecar it cannot tie to a recorded
revision. When the metadata has returned to all default, the operation removes the sidecar and
records the revision without writing a new one.

### 8.4 trash

The destination is `.okphotos/trash/<YYYY-MM-DD>/<folder>/<name>` inside the same root
(`<YYYY-MM-DD>` is the UTC date the operation was created). If that name is taken, `.<op>` is
appended. The destination is fixed when the operation is created and stored in `ops.dst`.

| Step | Action | Already done when |
|---|---|---|
| `mkdir` | `MkdirAll` the parent under `.okphotos/trash/` | (idempotent) |
| `rename` | `Rename` the original to the trash path | source absent and trash path present |
| `rename_sidecar` | `Rename` the sidecar beside it, if one is recorded | source absent |
| `commit` | **Commit point.** `stored_path` = the trash path (`ops.dst`). `tier` is kept: the file is still on that root | `stored_path` is the trash path |

**Restoring from the trash** clears `trashed_at`. If the `trash` operation has not run, it is
simply no longer planned (or ends `skipped`, 7.4). If it has, `want_path ≠ stored_path` and the
plan shows a `move` from the trash path back to `want_path` (7.3 row 5), original then sidecar.

**Empty trash** is a separate, confirmed operation. It `Remove`s the files under
`.okphotos/trash/` on both tier roots and then deletes from the catalog the trashed assets whose
`trash` operation has committed and whose file was removed. A root that is not online is skipped;
its trashed assets stay until a later run. The UI does not promise that this freed space.

### 8.5 move (rename or folder reorganisation)

| Step | Action | Already done when |
|---|---|---|
| `mkdir` | `MkdirAll` the new parent | (idempotent) |
| `rename` | `Rename` the original from `stored_path` to `want_path` | source absent and destination present with the asset's size |
| `rename_sidecar` | `Rename` the sidecar, if one is recorded | source absent |
| `commit` | **Commit point.** `stored_path = want_path` | recorded |

A destination that exists while the source also exists is `ErrExists`: a permanent error, reported.

### 8.6 Damaged files

Import marks a file `damaged` when its header points past the end of the file (truncated). A
zero-length file is reported and **not imported**. A truncated file is imported and stored in the
working tier, because it may be the only copy, but:

- it is never promoted (`want_tier` stays `working` whatever its flag);
- it is never treated as the duplicate of an intact file (its hash differs anyway, and no
  name-based matching may pair them);
- every damaged file is listed in the import report.

### 8.7 Repair operations (a verify's repair plan, section 11)

Run by the storage engine like the kinds above (states, replay rule, blocked on an offline root,
retries, the batch and its `storage_apply` job). `src` and `dst` are as in API.md 8.6. No repair
deletes or overwrites an original that the catalog cannot account for.

| Kind | Steps | Root of each step | Effect |
|---|---|---|---|
| `restore` | `local` → `check` → `put` → `verify` → `commit` | –, dst, dst, dst, – | write the asset again at its recorded place (`dst`) from an intact SSD copy |
| `adopt` | `check` → `adopt` | dst (or src for an unknown file), src | catalogue the file at `src` where it is |
| `forget` | `check` → `commit` | src, – | remove the asset from the catalog |
| `remove_part` | `remove` | src | remove a temp file |
| `release_duplicate` | `verify` → `check` → `release` | dst, src, src | remove the extra copy at `src` |

| Step | Action | Already done when |
|---|---|---|
| `restore.local` | Find an intact local copy: the cache's original (hashed again; a bad one is dropped from the cache) or the inbox copy; pin it. None: `failed` (`source_missing`), forget is the remaining repair | (cheap to repeat) |
| `restore.check` | Read the recorded copy: intact again (a remounted root) → `skipped`, `stored_verified_at` set; missing → next; different bytes → moved into `.okphotos/trash/…` (`.bad-<op>-<n>`, never deleted here) → next | the place is empty |
| `restore.put`, `restore.verify` | as `put` and `verify` of 8.1 (a copy this operation wrote that reads back wrong is moved into the trash and written again) | destination present with the asset's size |
| `restore.commit` | **Commit point.** `stored_verified_at` = now | recorded |
| `adopt.check` | For a known asset (misplaced): its recorded copy must still be missing; back with its size → `skipped` | – |
| `adopt.adopt` | **Commit point**, in one catalog transaction of the adopter (internal/reconcile): `Fetch` the file once into the cache; a known asset whose hash it has is re-pointed to it (`tier`, `stored_path`, a newer sidecar beside it taken over); any other file is added in place (section 11). An empty file fails (`bad_request`); the bytes of another asset are left alone (`done`, no asset) | the file is catalogued at `src` |
| `forget.check` | Read the recorded copy: intact again → `skipped` | – |
| `forget.commit` | **Commit point.** Delete the asset row (keywords, collection memberships and edit history go with it; a stack keeps a top). The files at the recorded place, if any, stay | the row is gone |
| `remove_part.remove` | `Remove` the temp file, unless the operation named in its name is live again (`skipped`) | it is absent |
| `release_duplicate.verify` | Read the copy the catalog records (`dst`): it must hash to the asset, else `failed` and nothing is removed | – |
| `release_duplicate.check` | Read the extra copy (`src`): it must hash to the asset, else `failed` (`dest_exists`) and it stays | – |
| `release_duplicate.release` | `Remove` the extra copy, then its sidecar | both are gone |

---

## 9. Sidecars

- One file per asset that has non-default metadata: `<name>.okp` beside the original, for example
  `L1000123.DNG.okp`. JSON, UTF-8, a few KB.
- Written lazily by apply, always as a whole new file through `Put`. Never appended or patched.
- The catalog is the working source of truth. Sidecars are the second recovery path: a library can
  be rebuilt from the storage roots alone (section 11).

```json
{
  "format": "okphotos-sidecar",
  "version": 1,
  "sha256": "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08",
  "size": 85983232,
  "name": "L1000123.DNG",
  "meta_rev": 7,
  "marks": {"rating": 3, "flag": "none", "label": "red"},
  "keywords": ["kyoto", "temple"],
  "edit_rev": 2,
  "edit": {"v": 1, "exposure": 0.35, "wb": {"mode": "custom", "temp": 5200, "tint": 4}},
  "captured_at": "2026-12-02T09:41:07",
  "captured_offset": "+09:00",
  "imported_at": "2026-12-09T18:02:44Z",
  "written_at": "2026-12-10T02:00:13Z"
}
```

- `format` is always `okphotos-sidecar`. `version` is `1`. A reader ignores unknown fields and
  refuses a higher `version` (the file is reported and skipped, never rewritten or deleted).
- `sha256` and `size` identify the original the sidecar belongs to. On rebuild, a sidecar whose
  hash does not match the file beside it is reported and ignored.
- `marks` always carries all three fields. `label` is `none` or a colour.
- `edit` is the develop parameter object of `docs/PARAMS.md` with defaults omitted, or `null` when
  the photo has no edit. `edit_rev` is the catalog's revision of it.
- Timestamps are RFC 3339 UTC, except `captured_at`: the camera's wall-clock time with no zone
  (or `null`), with `captured_offset` carrying the EXIF offset when the file has one (or `null`).
  This is the same convention as API.md 1.6.
- The stored `rating` and `flag` are written back **as they are** on restore and rebuild; R1 is not
  re-run (section 12, R5). The example above is a starred photo that was unpicked on purpose, and
  it stays unpicked.

---

## 10. Catalog backup (`internal/backup`)

1. Take a consistent snapshot into `STATE/snapshots/` with the SQLite online backup API. No
   downtime.
2. `gzip` it, hash the compressed file, `Put` it to
   `backup:/catalog/okphotos-<stamp>.db.gz`, then verify it (5.4, always by hash). `<stamp>` is the
   UTC time of the snapshot as `YYYYMMDDTHHMMSSZ`, for example `okphotos-20261210T020000Z.db.gz`.
3. Write `backup:/catalog/latest.json` **last**, as `Remove` + `Put`. **The manifest is the
   commit.**
4. Apply retention, then remove the local staging file.

```json
{
  "format": "okphotos-backup",
  "version": 1,
  "library_id": "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3",
  "snapshot": "okphotos-20261210T020000Z.db.gz",
  "sha256": "2c26b46b68ffc68ff99b453c1d30413413422d706483bfa0f98a5e886266e7ae",
  "size": 48211932,
  "schema_version": 1,
  "asset_count": 33634,
  "created_at": "2026-12-10T02:00:41Z"
}
```

`sha256` and `size` are those of the `.db.gz` file as stored. `snapshot` is a file name in the same
directory.

- **I6**: the manifest never points at a missing or partial snapshot, because it is written only
  after the snapshot is verified, and retention never deletes the snapshot it names.
- A crash between `Remove` and `Put` of the manifest leaves no manifest. Restore then lists the
  snapshot files and takes the newest one whose gzip stream reads to the end and whose database
  passes `PRAGMA integrity_check`.
- **Retention** (configurable): keep 7 daily, 4 weekly, 12 monthly. A snapshot is kept when it is
  the newest of its UTC day for one of the 7 most recent days that have a snapshot, or the newest
  of its ISO week for one of the 4 most recent such weeks, or the newest of its month for one of
  the 12 most recent such months, or the one named by `latest.json`. The others are removed.
- **Triggers**: daily at a set time (default), any interval the user sets, after each applied batch
  (option), and "Back up now".
- **Restore**: on a new install choose "Restore from backup", pick a snapshot, `Fetch` it into
  STATE, check its hash against the manifest when the manifest names it, gunzip, run
  `PRAGMA integrity_check`, install it as the catalog, write the root paths and settings from its
  `settings` table (7.1) into `config.json`, then run a reconcile (section 11). A snapshot
  with another `library_id` than the backup root's marker is refused. Thumbnails and previews are
  caches and regenerate.
- No SQLite file is ever opened on the backup root. A change journal between snapshots is not in
  v1; sidecars already carry edits and marks to the roots at every apply.

---

## 11. Reconcile (`internal/reconcile`)

- **Verify library**, two depths. Either one produces a plan; nothing is changed until it is
  applied.
  - *Quick* walks both tier roots and compares names and sizes with the catalog. It reports missing
    files, unknown files, leftover `.part-` files that no live operation owns, and assets present
    in both tiers (other than "release pending", 8.2).
  - *Deep* also re-hashes the originals. It reads everything through the mount, so it runs as a
    resumable, throttled job (for example a slice per night) and records its position.
  - An offline root is never verified: with no marker, nothing is reported missing.
  - Assets in the trash (`stored_path` under `.okphotos/trash/`) are not checked; `Walk` does not
    enter `.okphotos/`.
  - The plan it produces uses the repair kinds of API.md 8.6 (`restore`, `adopt`, `forget`,
    `remove_part`, `release_duplicate`); it is stored and applied by its id (7.4).
- **Add in place**: catalog files that are already under a tier root, put there outside the app.
  Each new file is read once into the cache (`Fetch`) to get its hash, metadata and embedded
  preview. Nothing is copied or moved. The asset is recorded with `tier` and `stored_path` as
  found. A sidecar beside the file is read as in a rebuild; sidecars (`*.okp`) and names starting
  with `.` (`._*` AppleDouble files, `.part-` leftovers) are never catalogued (section 13).
- **Rebuild catalog**: build a candidate catalog from the roots and the sidecars, show it for
  review, then promote it to be the catalog. Marks are taken from the sidecars as stored (R5). The
  candidate is built in `STATE/catalog/rebuild/candidate.db`; `rebuild.json` beside it, written
  (and fsynced) only after the candidate is complete and closed, makes it installable. Installing
  renames it over `STATE/catalog/okphotos.db` with the catalog closed (a catalog that is there is
  kept as `okphotos.db.replaced-<time>`). A kill during the build leaves the roots untouched and
  only an unrecorded candidate, which the next rebuild removes. Surfaces: `POST
  /api/storage/rebuild` and `…/rebuild/install` (API.md 8.8), and `okphotosd rebuild-catalog` with
  the daemon stopped.

Decisions of WP-B7:

- **Findings and repairs.** Besides those of API.md 8.6, `misplaced`: an asset's recorded copy is
  missing and a file with its name and size is elsewhere on a tier root (the other tier, or
  another folder): repair `adopt`, which re-points the asset to that file once its hash agrees.
  A missing copy whose bytes are found nowhere is `restore` when an intact SSD copy exists, else
  `forget` (held). `both_tiers` is `release_duplicate` when the asset is in the tier it wants;
  otherwise the planned promote or demote takes the copy over. A sidecar with no original beside
  it is reported `unknown` and left in place (it is a recovery path).
- **`sidecar_stale`** is recorded in the catalog: verify sets `sidecar_rev_stored` to 0 (or, when
  the metadata is all default, one past `meta_rev`), so that the normal plan's `sidecar_put`
  rewrites or removes it. A sidecar of a newer format version is not reported (never rewritten).
- **Nothing is reported missing for a root that went away**: a verify checks every walked root's
  marker afresh after the walk (waiting out the cached check) and ends `root_offline` with
  nothing recorded when one is gone.
- **Verify runs and findings** are catalog tables (migration 0003): the stored repair plan, and
  the position of a deep verify. A deep verify records each file's result and its position in
  one transaction: cancelled, ended by its slice, stopped by a root error, or killed, it
  continues at the next file the next time, without reading a finished file again. It yields to
  foreground work between files and holds a byte rate.
- **After a restore** (`backup.ReconcileNeeded`), a complete verify of both tier roots takes over
  the metadata of sidecars newer than the restored catalog (R5) and clears the flag; its repair
  plan brings back photos imported or moved since the snapshot.
- **Add in place** of a file in the picked root without a sidecar sets the flag `pick` (R4), so
  no demotion is planned and the plan writes its sidecar.
- **A rebuild cannot recover**: collections and their membership; saved filters and presets; edit
  history beyond the current edit; marks, keywords and edits changed after the last apply; the
  metadata of a photo whose sidecar is missing, unreadable, of a newer version or for other
  bytes; photos in the trash; photos still only in the inbox; import records and source paths;
  asset ids; operations, batches, backups and verify runs; the settings stored in the catalog
  (`config.json` has them). Two copies of one photo keep one asset (the copy in the tier its
  flag asks for); a name clash across tiers gets a `-2` name (the next apply renames the file).

---

## 12. Marks: stars, pick and tier

Three independent marks per photo.

| Mark | Values | Keys |
|---|---|---|
| Stars (`rating`) | 0 to 5 | `1`–`5` set, `0` clear, `]` and `[` raise and lower |
| Flag (`flag`) | `pick`, `none`, `reject` | `P`, `U`, `X` |
| Colour label (`label`) | none, red, yellow, green, blue, purple | `6`–`9` |

### 12.1 Rules

- **R1 Stars pick.** A marks write that sets `rating ≥ 1` and carries no flag also sets
  `flag = pick`, unless the write lowers the rating (R2). This holds for a rejected photo too:
  starring it makes it picked. Writing the rating a photo already has counts as starring it.
- **R2 Pick is sticky.** Lowering the stars, or clearing them with `0`, never changes the flag,
  whatever the flag is, **even on an unpicked photo**. PLAN 6.13 words R1 without this exception
  and I7 with it; I7 is the tested invariant, so a write that lowers 4 stars to 2 (or `[` from 4
  to 3) on a photo that was unpicked on purpose leaves it unpicked.

**Decision (R1 versus I7), kept on purpose:** raising or setting stars on a write that carries no
flag picks; lowering or clearing stars never changes the flag. API.md 4.5 and its section 13,
item 7, state the same rule.
- **R3 Only an explicit flag change unpicks.** `U` or `X` clears the pick and keeps the stars. A
  later star change picks the photo again through R1.
- **R4 The tier follows the flag and nothing else.** `want_tier = picked` exactly when
  `flag = pick`. A damaged file is the one exception: it stays in the working tier.
- **R5 One place enforces this:** `catalog.SetMarks`, in one transaction that also bumps
  `meta_rev`. The API and bulk edits go through it. Sidecar restore and catalog rebuild write the
  stored rating and flag as they are and do not re-run R1, so a starred photo that was unpicked on
  purpose stays unpicked. (They still derive `want_tier` from the stored flag by R4.)
- **Undo** (`Ctrl/Cmd+Z` in Library) restores the previous rating and flag together. It does this
  by sending both fields, which R1 leaves alone.

### 12.2 `SetMarks` as a function

Input: a list of asset ids and up to three optional fields, `rating`, `flag`, `label`. A field
that is absent is not touched. The same input applies to every id. A relative change (the keys `]`
and `[`, `rating_delta` in API.md 4.5) is resolved per asset to an absolute rating, clamped to
0..5, and is then a given `rating` in the function below. The per-asset `items` form of the API is
several such inputs applied in one transaction.

For each asset, with `old` the stored values:

```
rating' = rating            if rating is given     else old.rating
flag'   = flag              if flag is given
          pick              if flag is absent and rating is given
                               and rating ≥ 1 and rating ≥ old.rating                 (R1)
          old.flag          otherwise                                                  (R2)
label'  = label             if label is given      else old.label
want_tier' = picked         if flag' = pick and the asset is not damaged               (R4)
             working        otherwise
meta_rev'  = old.meta_rev + 1   if rating', flag' or label' differs from old; else unchanged
```

| Input | Stars | Flag | Notes |
|---|---|---|---|
| `rating ≥ 1` and not below the old rating, no flag | set | **pick** | R1. Also when the old flag was `reject` or `none`, and also when the rating given equals the old rating. |
| `rating ≥ 1` but below the old rating, no flag | set | unchanged | R2: a lowering write never changes the flag, even when the photo is unpicked (`none` stays `none`, `reject` stays `reject`). |
| `rating = 0`, no flag | 0 | unchanged | R2 |
| `flag` only | unchanged | set | R3. `none` or `reject` unpicks and keeps the stars. |
| `rating` and `flag` | set | set as given | R1 does not apply. This is how undo restores "3 stars, not picked". |
| `label` only | unchanged | unchanged | The tier is not touched. |
| any, on a damaged asset | as above | as above | The flag is stored as computed; `want_tier` stays `working`. |

Validation: `rating` is an integer 0 to 5; `flag` is `pick`, `none` or `reject`; `label` is
`none`, `red`, `yellow`, `green`, `blue` or `purple`; at least one field is given; every id exists.
If any check fails, nothing is written. The whole call is one transaction. It returns the resulting
`rating`, `flag`, `label`, `want_tier` and `meta_rev` of every asset.

### 12.3 Worked table

| Action on a photo in the working tier | Stars | Flag | Next plan |
|---|---|---|---|
| Press `3` | 3 | pick | promote |
| Then press `0` | 0 | pick | nothing; it stays picked |
| Then press `U` | 0 | none | demote, held for manual approval (7.5) |
| Press `P` with no stars | 0 | pick | promote |
| Press `4` on a rejected photo | 4 | pick | promote |
| Press `3`, then `U`, before any apply | 3 | none | nothing |
| Press `[` on an unpicked 4-star photo | 3 | none | nothing (R2) |
| Press `]` on an unpicked 3-star photo | 4 | pick | promote (R1) |

"Next plan" assumes each row follows an apply of the row before it, except the last row.

---

## 13. Import from any directory (`internal/ingest`)

One flow, two choices: **where from** and **where to**.

1. **Source**: any readable directory, typed or browsed. Mounted cards and drives are listed as
   shortcuts. The scan is recursive and read-only. The source is opened read-only and nothing in it
   is ever written, deleted, renamed or formatted. A source inside STATE, CACHE, the backup root or
   the previews root is refused; directories below the source that are a storage root, STATE or
   CACHE are skipped.
   **Ignored names**: every file and directory whose name starts with `.` is skipped, above all
   the macOS AppleDouble companions `._*` (4 KB metadata files; the WP-S0 census found 478 on the
   sample drive, including `._*.jpg` and `._*.arw`, which would otherwise import as broken JPEGs
   and RAWs), and also `.DS_Store`, `.Trashes`, `.Spotlight-V100`. They are not read, not
   listed and not imported; the scan reports only their number.
2. **Destination**: a folder in the library, new or existing. The source's subfolders are kept
   under it: importing `/media/card/DCIM` into `2026/2026-12 Kyoto` gives
   `2026/2026-12 Kyoto/100LEICA/L1000123.DNG`.
3. **Scan result**. Every file is placed in exactly one group:

   The groups are checked in this order and the first match wins: damaged-empty, duplicate,
   damaged-truncated, collision, new (API.md 7 states the same precedence).

   | Group | Rule | What happens |
   |---|---|---|
   | new | not in any group below | imported |
   | duplicate | a non-trashed original with the same content SHA-256 is already in the library (any folder), or appeared earlier in this scan (files are taken in sorted path order) | skipped |
   | damaged, empty | zero length | reported, **not imported** |
   | damaged, truncated | the header parses but strip or tile data runs past the end of the file. Checked for the TIFF-based formats the container parser reads; other kinds can only be "empty". | imported with `damaged = 1` |
   | collision | the destination folder already reserves that name (case-folded, 5.1), including an entry in Trash, or an earlier file of this scan lands there with the same case-folded name | imported under a new name |

   **Collision names**: `-2` is inserted before the extension (`L1000123.DNG` → `L1000123-2.DNG`);
   if that is taken too, `-3`, and so on. A truncated file is checked for collisions like any other
   file. The owner confirms the scan, optionally after deselecting folders or files.
4. **Per file**: copy to `STATE/inbox/<import-id>/tmp/` while hashing; fsync; rename to
   `inbox/<import-id>/<sha>.<ext>`; first decode out of process (`okphotoctl`); thumbnail and
   preview; catalog insert (`tier` empty, `local_state = inbox`, `want_tier = working`,
   `want_path`, `source_path`, `import_id`, `meta_rev = 0`); then the store operation (8.1).

- The duplicate check of step 3 may hash the source files during the scan; the hash is computed
  again while copying. A match only in Trash allows a fresh import without changing the trash
  entry. Like a physical copy, it uses a distinct rendition key and stores the content hash in
  `file_sha256` for storage, verification and subsequent duplicate checks.
- A RAW and a JPEG with the same base name in the same folder become one stack with the RAW on
  top. Stacking uses the final names, after any collision suffix.
- There are no rename templates, no date-based destination rules and no metadata import from other
  tools. A second import of the same directory finds nothing new unless files were changed or removed from the library.
- If the source is already inside a tier root, the dialog offers "add in place" (section 11)
  instead of copying.
- Import pauses at the inbox high-water mark (section 6) and resumes as store operations complete.
- An import killed at any point resumes: files already in the catalog are found by hash, and
  leftovers in `inbox/<import-id>/tmp/` are discarded.

---

## 14. Invariants (tested by `make storage-gate`)

| | Invariant | How it is tested |
|---|---|---|
| **I1** | Every asset has at least one hash-verified copy: on a storage root, or in the inbox. | After every crash-matrix and fault-matrix run, each catalog asset is hashed on its recorded tier root or in the inbox and compared. |
| **I2** | A source copy is deleted only after the destination is verified **and** the catalog commit recording it is durable. | Kill points before and after every step of 8.2; the "write lost after a clean `close`" fault must be caught by `verify` or `recheck` with the source still present. |
| **I3** | Killing the daemon at any step and restarting converges to the planned state. | `SIGKILL` at every executor step of every operation kind, restart, wait for the batch, compare actual with desired state. |
| **I4** | Original bytes on a storage root are never modified in place, and no file on a root is opened for append, update or `mmap`. | `fsx` exposes no such call; the lint test forbids opening root paths elsewhere; `fsx` unit tests record the open flags used. |
| **I5** | Eviction never removes inbox files or pinned entries. | Concurrent load test of the cache with caps far below the pinned and inbox volume. |
| **I6** | A backup manifest never points at a missing or partial snapshot. | Kill points and faults around every step of section 10; then read the manifest and verify the snapshot it names. |
| **I7** | After any sequence of marks writes, `want_tier = picked` exactly when `flag = pick` and the file is not damaged; no write that lowers or clears a rating changes the flag. | Table test of every row of 12.2 and 12.3; property test over random sequences of marks writes. |
| **I8** | Nothing is written under a root whose marker is missing or foreign. | The "marker vanishes mid-batch" fault: after it, the scratch directory gains no file; a foreign marker blocks `Put`, `Rename`, `Remove` and `MkdirAll`. |
| | The app never writes, deletes or formats anything in an import source. It is opened read-only. | The import tests compare a listing with sizes, mtimes and hashes of the source before and after. |

---

## 15. Offline behaviour

Thumbnails stay on the SSD for every photo, and flags, ratings and edits are catalog writes.
Browsing, culling and developing cached photos all work with the storage roots unmounted. Storage
changes accumulate as desired state and are applied later. While a root is offline or stalled:

- nothing is attempted on it, and its operations wait in `ops` (`state = blocked`);
- verify does not report its files as missing;
- the UI shows which root is offline or stalled;
- import still copies to the inbox, up to the high-water mark; the store operations wait.

---

## 16. Decisions beyond PLAN.md

Pinned here because the plan left them open. Each can be changed in a `contract:` commit.

1. **Marker shape** (3.1): `format`, `version`, `library_id` (32 hex), `role`, `created_at`. Written
   only by an explicit `InitRoot`.
2. **Marker cache time** is 5 seconds, for good and bad results alike. A stalled root is a distinct
   UI state but is `ErrOffline`-class for callers (`ErrStalled`).
3. **Temp-name token**: `<op>` is the decimal `ops.id`, or `x` + 8 hex digits outside `ops`.
4. **Retry backoff**: 5 s doubling to 10 min, ±20 % jitter, no attempt limit for retryable errors.
   Unclassified errors are permanent.
5. **Case folding** is Unicode simple case folding. No Unicode normalisation in v1 (a name in NFD
   and the same name in NFC are different names).
6. **`tier` is empty until the store operation commits**; `tier=inbox` in the filter grammar means
   that state.
7. **Diff precedence** (7.3): store, then trash, then tier change, then move, then sidecar. A tier
   change lands directly at `want_path` and carries the sidecar; no separate `move` or
   `sidecar_put`.
8. **`plan_id` is a digest of the diff.** Apply recomputes the diff and refuses a different one
   (`plan_stale`), so a batch is exactly the reviewed list; each operation re-checks that it is
   still wanted and is `skipped` otherwise. One batch at a time.
9. **Demotions need explicit approval in every policy** unless `auto_demote` is on.
10. **Step names and `ops.state` values** of section 8.
11. **Sidecar for all-default metadata**: none. When metadata returns to default, `sidecar_put`
    removes the sidecar. `sidecar_rev_stored` means "the root reflects this `meta_rev`".
12. **Sidecar shape** (section 9) and **manifest shape** (section 10), both with `format` and
    `version`; snapshot stamp `YYYYMMDDTHHMMSSZ`; retention buckets by UTC day, ISO week and month.
13. **Trash path**: `.okphotos/trash/<UTC date>/<folder>/<name>`, `.<op>` appended on a clash.
14. **R1 applies to a write that carries `rating ≥ 1` and no flag unless it lowers the rating**
    (I7 wins over the wider wording of R1); an unchanged rating counts as starring. A marks write
    that changes nothing does not bump `meta_rev`. Marks on a damaged file are stored normally;
    only `want_tier` is held at `working`.
15. **`SetMarks` is all or nothing**: an invalid value or an unknown id fails the whole call.
16. **Inbox file names**: `inbox/<import-id>/<sha>.<ext>`, with `tmp/` beside them during hashing.
17. **Duplicates inside one scan**: the first in sorted path order is imported, the rest are
    duplicates. Truncation is checked only for TIFF-based formats.
18. **Collision suffix** continues `-2`, `-3`, … before the extension.
19. **`Remove` of a missing file succeeds**; `Rename` and `Put` never overwrite and treat a
    case-folded match as existing.
20. **A trashed file keeps its `tier`**; `stored_path` points into `.okphotos/trash/`, and
    restoring from the trash is an ordinary `move` back to `want_path` (8.4). This is what
    API.md 4.6 promises ("a `move` operation brings the file back").
21. **Root paths and settings are copied into the catalog `settings` table** (7.1) so a snapshot
    carries them; `config.json` stays authoritative.
22. **Import ignores names starting with `.`**, in particular AppleDouble `._*` files (WP-S0
    finding), in scan, import and add in place.
23. **No new operation for an asset with a live one** (7.3); `blocked` and `retrying` operations
    outlive their apply job.
24. **`<import-id>` is the `import_id`**, not a job id, so a resumed import finds its inbox.
25. **R1 versus I7** (12.1): raising or setting stars without a flag picks; lowering or clearing
    never changes the flag, even on an unpicked photo.
