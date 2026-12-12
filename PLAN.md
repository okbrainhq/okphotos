# OKPhotos: architecture and build plan

A local photo manager with a Lightroom-style Library/Develop workflow, RAW colour correction for
four cameras, and a storage layer built around a local SSD catalog plus tiered storage folders.
The storage folders are plain directory paths. They happen to be WebDAV-backed, so every file
operation on them is kept WebDAV friendly (2.2).

This document is the brief for the agents that will build it. Sections 3 to 9 are the design and the
contracts; section 11 is the list of work packages; section 12 is the order to run them in.

Status: wave 0. **WP-00 is done** (2026-12-10): repository skeleton and `Makefile`; the C API
(`core/include/okphoto.h`) with every function stubbed and the synthetic chart; the daemon with
its guards and the themed shell; the golden-diff tool; and the contract documents `docs/PARAMS.md`,
`docs/API.md`, `docs/STORAGE.md`, `docs/PIPELINE.md` and `docs/SAMPLES.md`. Where a contract file
and this plan differ, the contract file wins; each one ends with the decisions it made beyond this
plan. `make build test` and `make run` are verified on Linux only; the macOS build is written but
untested. WP-S0's corpus tools are in `tools/corpus/`. Nothing else is built yet.

Revision 3 (2026-12-10): storage roots are **directory paths**; the WebDAV client, its fake server
and everything about URLs, ETags and ACLs are gone (2.2, 6.4). Lightroom import removed; import is
one flow from any directory (6.14). No multi-machine support. A7 IV profile and unpick-demotes
confirmed. The sample drive is now mounted read-only at `/mnt/Arunoda002` (10.1).

Revision 2 (2026-12-10): stars and filtering with the sticky pick rule (6.13, 8.1); the owner's
sample drive inventoried and its findings applied (10.1); decoder scope cut to the two formats the
drive actually contains (7.1).

---

## 1. Goals and non-goals

**Goals**

1. Keep the Lightroom **Library → Develop** workflow: import, cull with flags and stars, filter,
   develop non-destructively, export.
2. RAW colour correction only, for **Leica Q2** (DNG), **Sony A7C II** (ILCE-7CM2, ARW),
   **Sony RX100 VII** (DSC-RX100M7, ARW) and **Sony A7 IV** (ILCE-7M4, ARW), each with its own
   camera profile (7.1).
3. Storage that matches the SSD + WebDAV setup. To OKPhotos the three storage folders are
   **directory paths**; mounting them is the owner's job.
   - catalog database on the local SSD;
   - scheduled catalog backup to the backup folder;
   - photos organised in nested directories under the working folder;
   - picked photos migrate to the picked folder, which has a higher replica count. Starring a photo
     picks it; removing the stars does not unpick it (6.13);
   - storage operations are planned, batched and applied, not executed one by one;
   - every operation on a storage folder is WebDAV friendly: whole-file sequential reads and
     writes, few metadata calls, SSD cache for everything interactive (2.2).
4. Import from **any directory** (SD card, USB drive, local folder) in one simple flow (6.14).
5. C for the critical paths, Go for the daemon and web layer. Runs on Linux and macOS.
6. Web UI served on `127.0.0.1` only, using the OKDisk theme.

**Non-goals (v1)**

AI features, masks and local adjustments, healing and retouching, HDR/panorama merge, face
recognition, maps, print/book/slideshow, tethering, video editing, multi-user access, mobile.
Also out: a WebDAV client (the owner mounts the folders), Lightroom catalog import, and using one
library from two machines.

**Settled by the owner**

- The Sony compact is the RX100 VII: 746 files on the sample drive report `DSC-RX100M7`.
- "Picked" is the Pick flag. Any star rating sets it and nothing but an explicit unpick clears it.
  There is no star threshold and no configurable promote rule.
- An explicit unpick moves the photo back to the working tier (6.13, rule R3).
- The A7 IV profile is wanted.
- WebDAV itself is out of scope. Storage is three directory paths.
- No Lightroom import. Ratings, picks and edits in the Lightroom catalog are not carried over.
- One library, one machine.

---

## 2. What OKDisk tells us

Inspected at `~/data/projects/okdisk` (`d367d49`). Two kinds of findings: conventions to copy, and
the behaviour of a WebDAV-backed folder, which shapes how OKPhotos touches files.

### 2.1 Conventions to copy

| OKDisk | OKPhotos |
|---|---|
| C11 core built as `libokdisk.a` + `okdiskctl` CLI (`linux/core.mk`) | `libokphoto.a` + `okphotoctl` (`core/core.mk`) |
| Go daemon `okdiskd`, standard library only, zero external modules, cgo-linked to the static lib | `okphotosd`, same rules |
| System SQLite is the only non-libc runtime dependency; macOS build fails on any non-system dylib (`otool` gate in `server.mk`) | same rule, same gate |
| Admin UI embedded with `go:embed`, plain HTML/CSS/JS, no build step, no framework | same |
| Admin site bound to `127.0.0.1`; `Host`, `Origin` and `Sec-Fetch-Site` checks; the UI sends `X-OKDisk-Admin: 1` on every request | same guards, header `X-OKPhotos: 1` |
| Theme in `linux/server/static/app.css`: boxy, zero radius, neutral grays (`#191919` / `#111` / `#222`), amber/green/red accents, JetBrains Mono | copy the tokens and base components into `theme.css` |
| Job manager with progress, cancel and persisted log (`server/jobs.go`) | same pattern |
| "Plan first, then apply exactly what was reviewed" (cleanup) | the storage plan/apply model in 6.6 |
| Strict gates: fault matrix, crash matrix with real `SIGKILL`, scratch dirs only | `make storage-gate` in section 10 |
| Fault injection at the I/O seam (`okd_test_fail_io`) | the fault-injecting wrapper around `internal/fsx` |
| macOS menu bar launcher bundling the helpers (`macos/`, `bundle.sh`) | ported in WP-E4 |
| Go test-only cgo SQLite wrapper (`tests/testutil/sqlite.go`) | grown into `internal/sqlite` for the catalog |

### 2.2 What a WebDAV-backed folder means for file operations

OKPhotos never speaks WebDAV. It gets directory paths, and the owner mounts them (the OKDisk README
names Finder's "Connect to Server" on macOS and `davfs2` on Linux). The server behaviours below were
read from `linux/dav/dav.go` and `linux/server/API.md`; the mount behaviours are the usual ones for
those two clients and are **not verified here**. The design does not depend on any of them being
exactly so. It only assumes that the folders are slow, whole-file and sometimes absent.

| Behaviour of the folder | Rule for OKPhotos (enforced in `internal/fsx`, 6.4) |
|---|---|
| A write replaces the whole file (`PUT`). There are no partial writes. | Files on a storage folder are written once, front to back, under a temporary name, then renamed. Never appended, patched, truncated or rewritten in place. Originals are never rewritten; edits go into small sidecar files. |
| A mount usually fetches the whole file on open, even for a small read. | Originals are read once, front to back, into the SSD cache. Decoding, `mmap` and random access use the cached copy only. |
| Listing and `stat` are network round trips. | The catalog is the listing. Storage folders are walked only by probe, verify and add-in-place. |
| No usable file locks, no shared memory. | No SQLite database, lock file or `mmap` on a storage folder. The catalog stays on the SSD and reaches the backup folder as whole snapshot files. |
| The replica count belongs to an OKDisk **dir**, and a move between two dirs is refused (`409`). | Each tier is its own root path. Moving a photo between tiers is copy → verify → delete, never `rename`. `rename` is used only inside one root. |
| A mount may upload after `close` returns, and may answer a read-back from its own cache. | Check the error of `fsync` and `close`. Deleting the source copy is a separate, later phase of the batch that re-checks the destination first (6.7). |
| The mount can be absent, and its mount point is then an empty local directory. | Every root carries a marker file. No marker means the root is offline: nothing is written and nothing is reported missing. |
| A network mount can hang inside a system call. | Bounded concurrency, a watchdog per operation, the root is marked offline on a stall, retries with backoff. |
| Deletes may go to a server-side recycle bin (OKDisk does this). | The UI never promises that a delete freed space. |
| Free-space numbers from a mount may be meaningless. | A failed write (`ENOSPC`, `EIO`) is handled as retryable; free space is shown only as a hint. |
| Modification time can be set (`X-OC-Mtime`) but a mount may not pass it on. | Capture time is set as mtime, best effort. Nothing depends on it. |

---

## 3. Architecture

```
 Browser (127.0.0.1:8780)             okphotosd (Go, stdlib only)                 storage roots
┌──────────────────────────┐   HTTP  ┌─────────────────────────────────────┐     (directory paths)
│ Library  grid/loupe      │ ◄─────► │ server    API, SSE, static embed    │      ┌──────────────────┐
│ Develop  canvas + panels │         │ catalog   SQLite on SSD (WAL)       │ copy │ working/  (R=low)│
│ Import / Storage / Backup│         │ storage   planner + executor        │ ◄──► │ picked/   (R=hi) │
└──────────────────────────┘         │ fsx       WebDAV-friendly file I/O  │      │ backup/   (R=hi) │
                                     │ cache     SSD cache (LRU + pins)    │      └──────────────────┘
                                     │ ingest    import pipeline           │       mounted by the owner
                                     │ backup    snapshot + retention      │
                                     │ imaging   cgo ──► libokphoto.a (C)  │
                                     └──────────────┬──────────────────────┘
                                                    │ first decode of a new file runs out of process
                                                    ▼
                                            okphotoctl (C CLI over libokphoto.a)
```

- **`libokphoto.a`** (C11): container parsing, RAW decoding, demosaic, colour, tone, geometry,
  JPEG/TIFF encoding. No I/O policy, no network, no database.
- **`okphotoctl`** (C): CLI over the library for tests, golden images, benchmarks and batch export.
  The daemon also uses it as a worker for the first decode of every newly imported file, so a
  malformed file cannot crash the daemon.
- **`okphotosd`** (Go): everything else. Interactive rendering calls the library in-process through
  cgo for latency.
- **One daemon per state directory** (`flock`). One library, one machine (6.11).

**Offline behaviour.** Thumbnails stay on the SSD for every photo, and flags, ratings and edits are
catalog writes. Browsing, culling and developing cached photos all work with the storage roots
unmounted. Storage changes accumulate as desired state and are applied later.

---

## 4. Language and dependency policy

| Area | Rule |
|---|---|
| C | C11, `-Wall -Wextra -Wshadow -Wformat=2`, builds clean with gcc and clang. |
| C runtime deps | libc, libm, pthreads. Nothing else. |
| Go | Go 1.22+, standard library only, `CGO_ENABLED=1`. |
| Go runtime deps | system SQLite through an in-tree cgo binding (`internal/sqlite`). |
| Test-only deps | LibRaw as a **decoder oracle** (installed here: 0.22.3). Optional Playwright for UI tests. |
| Web | Plain HTML/CSS/ES modules, embedded. No npm packages, no bundler. |
| Licence | MIT. Do not copy code from GPL or LGPL projects (darktable, RawTherapee, LibRaw, rawspeed). Implement from specifications and papers; cite them in comments. |

RAW decoding is written in-tree for the target cameras. This keeps the runtime free of
third-party libraries (the macOS bundle needs no Homebrew), and each decoder has an exact acceptance
test: its output must be bit-identical to LibRaw's. An optional `WITH_LIBRAW=1` build flag may add a
LibRaw-backed decoder for other cameras; it is not part of v1.

---

## 5. Repository layout

```
Makefile                      build, test, run, bench, gates (root entry points, like OKDisk)
PLAN.md                       this file
core/
  core.mk
  include/okphoto.h           public C API: the cgo boundary (contract, section 7.5)
  src/
    util/                     arena, aligned alloc, thread pool, cpu features, error, json
    container/                tiff/exif/dng/arw IFD parser, sony sr2, preview locator
    decode/                   dng_packed.c, lj92.c, arw2_lossy.c, arw_lossless.c, arw_raw.c
    profile/                  profile table (generated), matching, dual-illuminant maths
    pipeline/                 linearize, wb, demosaic, color, tone, hsl, output, histogram
    geometry/                 dng opcodes, sony lens params, warp, crop/rotate, resample
    encode/                   jpeg.c, icc.c, exif_write.c, tiff.c
    simd/                     kernels: scalar reference + AVX2 + NEON, runtime dispatch
    cli/                      okphotoctl
  tests/                      C unit tests, golden tests, fuzz targets, benches
profiles/                     camera profile sources (*.json) + generator
go.mod                        module okphotos
cmd/okphotosd/                daemon entry point
internal/
  sqlite/                     thin cgo binding to system SQLite
  catalog/                    schema, migrations, queries
  fsx/                        the only code that touches storage roots: whole-file copy, temp +
                              rename, marker check, watchdog, probe; fault-injecting wrapper (tests)
  cache/                      SSD cache
  storage/                    tiers, planner, executor
  ingest/                     import pipeline
  backup/                     snapshot, write to the backup root, retention, restore
  reconcile/                  verify, add in place, rebuild from the roots
  imaging/                    cgo bridge to libokphoto.a, render sessions
  jobs/                       job manager
  server/                     HTTP API, SSE, guards
    static/                   index.html, theme.css, *.js, jetbrains-mono.woff2
docs/                         PARAMS.md, API.md, STORAGE.md, PIPELINE.md (written by WP-00)
tools/                        profile-dump (LibRaw oracle), fixture generators, golden diff,
                              corpus/ (read-only drive scanner and sample picker, WP-S0)
testdata/                     small synthetic fixtures only; real RAW samples stay out of git (10.1)
macos/                        menu bar launcher and bundle script
```

---

## 6. Storage design

### 6.1 Terms

- **Library**: one catalog plus its three storage roots. Identified by a `library_id`.
- **Root**: an absolute directory path with a role: `working`, `picked` or `backup`. OKPhotos does
  not know or care how it is mounted.
- **Tier**: `working` or `picked`. A photo's original is in exactly one tier.
- **Asset**: one original file. Its identity is the **SHA-256 of its bytes**, computed once at
  import. Ratings, edits and cache entries are keyed by it, so moving a file between tiers or
  folders never breaks anything.
- **Folder**: a logical path such as `2026/2026-12 Kyoto/day1`. The same relative path is used
  under both tier roots. The UI shows **one** folder tree; the tier is a badge on the photo.

```
working:  /mnt/okdisk/photos/            2026/2026-12 Kyoto/L1000123.DNG
picked:   /mnt/okdisk/photos-picked/     2026/2026-12 Kyoto/L1000123.DNG   (+ L1000123.DNG.okp)
backup:   /mnt/okdisk/okphotos-backup/   catalog/…
```

Each root also holds `.okphotos/root.json` (the marker: `library_id`, role, creation time) and
`.okphotos/trash/`. The three paths must be different and none may contain another.

### 6.2 Local layout

```
STATE  (--state; default Linux ~/.local/share/okphotos, macOS ~/Library/Application Support/OKPhotos)
  catalog/okphotos.db         SQLite, WAL, synchronous=FULL, foreign keys on
  inbox/<import-id>/…         imported originals not yet verified on a root. Never evicted.
  snapshots/                  local staging for catalog backups
  config.json                 root paths, schedules, cache caps
  lock                        flock, one daemon per state dir

CACHE  (--cache; default Linux ~/.cache/okphotos, macOS ~/Library/Caches/OKPhotos)
  thumbs/ab/cd/<sha>-<rev>.jpg       384 px. Kept for every asset.
  previews/ab/cd/<sha>-<rev>.jpg     2048 px rendered. LRU.
  embedded/ab/cd/<sha>.jpg           camera-embedded preview. LRU.
  originals/ab/cd/<sha>.<ext>        LRU, capped (default 100 GB).
  proxies/ab/cd/<sha>.okpx           demosaiced linear proxy for Develop. LRU. (M4)
  tmp/
```

The inbox is under STATE, not CACHE, because the OS may purge cache directories. A file in the inbox
can be the only copy outside the SD card.

STATE and CACHE must be on a local disk, and the daemon refuses a path inside a storage root. On
this machine `/` has 31 GB free and `~/data` has 103 GB, so both belong under `~/data`; the first-run
screen shows free space for the chosen paths.

### 6.3 Catalog schema (sketch; WP-B1 finalises it)

```sql
folders(id, parent_id, name, path UNIQUE)

assets(
  id, sha256 BLOB UNIQUE, size, kind,            -- raw | jpeg | video | other
  folder_id, name, UNIQUE(folder_id, name),
  stack_id,                                      -- RAW+JPEG pair
  captured_at, imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation,
  rating, flag, label,                           -- marks: 0..5, pick|none|reject, colour (6.13)
  damaged,                                       -- empty or truncated file (10.1); never promoted
  source_path, import_id,                        -- where the file was imported from
  edit_rev, edit_json,                           -- develop params (section 7.4)
  meta_rev,                                      -- bumps on any mark, keyword or edit change
  -- actual storage state
  tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state,   -- inbox | cached | none
  -- desired storage state
  want_tier, want_path, trashed_at)

keywords, asset_keywords, collections, collection_assets, presets, edit_history
saved_filters(id, name, query)                   -- a stored 8.1 filter; shown beside collections
ops(id, batch_id, kind, asset_id, src, dst, step, state, attempts, next_try_at, last_error)
batches(id, created_at, applied_at, summary)
backups(id, at, path, sha256, size, state)
cache_entries(kind, key, bytes, last_used, pins)
settings(key, value)
```

User actions only change the **desired** columns and marks. They are local, instant and work offline.

`want_tier` is never set directly by the UI. `catalog.SetMarks` derives it from `flag` in the same
transaction (6.13). Filter columns are indexed: `(folder_id, captured_at, id)`, `(folder_id, name)`,
partial indexes on `rating > 0` and `flag != 'none'`, plus `tier`, `model`, `lens`, `label`.

### 6.4 Storage roots (`internal/fsx`)

`fsx` is the only package that opens a path under a storage root. Everything else calls it. This
keeps the WebDAV-friendly rules of 2.2 in one place and gives the tests one seam for faults.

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

- **Writes**: `Put` creates `.<name>.part-<op>` beside the destination with `O_EXCL`, writes front
  to back in 1 MiB blocks, then `fsync`, `close` (both errors checked), sets mtime, and renames to
  the final name after checking that it does not exist. There is no other way to write. A leftover
  `.part-` file from a crash is removed by the operation that owns it, or by verify.
- **Reads**: `Fetch` streams the file once and returns its hash. Callers pass the cache's temp file
  as `dst`. Nothing decodes or maps a file on a root.
- **Marker**: every call checks `.okphotos/root.json` (cached for a few seconds). A missing or
  foreign marker returns `ErrOffline`. Operations then wait; nothing is written into what may be an
  empty mount point, and verify does not report the whole library as missing.
- **Stalls**: each call runs under a watchdog (default 30 s without progress). A blocked system
  call cannot be cancelled, so the root is marked offline, no new calls start on it, and the
  blocked one is left to finish or fail. The UI shows which root is stalled.
- **Concurrency**: default two transfers per root, configurable. Small files (sidecars) share it.
- **Errors**: `EIO`, `ENOTCONN`, `ESTALE`, `ETIMEDOUT`, `ENOSPC` and short writes are retryable with
  backoff and jitter; the operation stays in `ops`. `EXDEV` or any failed rename is reported, never
  worked around silently.
- **Names**: files keep their names. Two names in one folder that differ only by letter case count
  as a collision, because the server or the Mac may fold case.
- **Probe**, when a root is added and on demand: make a directory, `Put` a small and a 64 MB file,
  `Fetch` them back and compare hashes, set and read mtime, rename, remove, time each step, read
  free space. The result is shown in Settings. Only write, read, rename and remove must pass.
- **Verification** of a stored copy, setting `verify`: `hash` (default: `Fetch` the destination and
  compare SHA-256 and size) or `size` (`Stat` only; weak, must be chosen explicitly). OKPhotos
  cannot see behind the mount, so a mount that acknowledges a write it later loses is outside what
  this can catch. The deferred delete in 6.7 and the scheduled verify in 6.10 narrow that window.
- **Tests**: `fsx.Faulty` wraps a root over a scratch directory and injects errors, short writes,
  delays, hangs, a vanishing marker, a lost write after a clean `close`, and a kill point before or
  after any step.

### 6.5 SSD cache (`internal/cache`)

- Content-addressed by SHA-256. Files are written to `tmp/`, fsynced, then renamed.
- Per-kind byte caps with LRU eviction. Pins protect entries that are open in Develop, queued for
  copying to a root, or part of a running batch.
- Thumbnails are not evicted. They are about 20 KB each, so 100,000 photos take about 2 GB.
- Sizes are set against the real files (10.1): a Q2 DNG is 85 MB and one shoot can reach 65 GB.
  The default cap for originals is the smaller of 100 GB and a quarter of the free space when the
  library is created. The inbox has a high-water mark (initially ¼ of free STATE space, 1 GiB to 20 GB); import pauses
  at the mark and resumes as copies to the working root complete, so a large card never fills the
  SSD.
- Read path for an original: cache hit → file; miss → `Fetch` from the asset's tier into the cache.
  The C core then maps the cached file.
- Prefetch: opening a folder in Develop warms the next and previous originals.

### 6.6 Plan and apply

Storage work is driven by a diff, not by a queue of user intents.

1. **Desired state** is stored per asset (`want_tier`, `want_path`, `trashed_at`, `meta_rev`).
2. **Plan** = diff(desired, actual). It lists the operations needed: `promote`, `demote`, `move`,
   `sidecar_put`, `trash`. Picking and then unpicking a photo before applying produces no operation.
   Ten edits to one photo produce one sidecar write.
3. **Apply** executes a reviewed plan as a batch. Each operation is a resumable state machine
   recorded in `ops`.

Apply policy (setting): `manual` (review and click Apply), `scheduled` (for example nightly at
02:00), or `idle` (after N minutes without input). Copies of newly imported files to the working
root are not batched; they start immediately, because durability comes first.

Demotions lower a photo's replica count, so they never run unattended. Under `scheduled` and `idle`
they stay in the plan until approved by hand (setting `auto_demote`, default off). The plan review
lists promotions, demotions, moves, sidecar writes and trash as separate groups with byte totals.

### 6.7 Operation state machines

**store** (import → working tier)

```
hashed in inbox → MkdirAll parents → Put (temp name, fsync, close, rename)
  → verify → catalog commit: tier=working, verified → unpin inbox copy (moves to cache)
```

**promote** (working → picked; **demote** is the mirror image)

```
phase 1, copy     ensure local copy (cache hit, or Fetch from working and check the hash)
                    → Put on picked → verify on picked
                    → catalog commit: tier=picked            ← the commit point
                    → Put sidecar on picked
phase 2, release  after every copy of the batch is done:
                    re-check the picked copy (exists, size) → Remove original and sidecar on working
```

The source is never renamed across roots (2.2). Splitting copy and release gives the mount time to
finish its own upload before the only other copy goes away, and it means a batch that dies half way
has lost nothing: every photo is in its old place, its new place, or both.

**sidecar_put**: build JSON from the catalog → `Remove` the old sidecar → `Put` the new one → record
`sidecar_rev_stored`. A crash in between leaves no sidecar and an unchanged `sidecar_rev_stored`, so
the replay writes it again from the catalog.

**trash**: `Rename` to `.okphotos/trash/<date>/…` inside the same root. "Empty trash" is a separate,
confirmed operation that removes the files.

**move** (rename or folder reorganisation): `Rename` inside the same root, original then sidecar.

Every step first checks whether its effect already exists (destination present with the right size,
and the right hash where one is needed), so a replay after a crash converges instead of duplicating
work.

**Damaged files.** Import marks a file `damaged` when it is empty or when its header points past
the end of the file. A zero-length file is reported and not imported. A truncated file is imported
and stored in the working tier, because it may be the only copy, but it is never promoted and is
never treated as the duplicate of an intact file. The import report lists every damaged file.

### 6.8 Sidecars

- One file per asset that has non-default metadata: `<name>.<ext>.okp`, JSON, a few KB.
- Content: format version, asset SHA-256, marks, keywords, develop params, `meta_rev`, timestamps.
- Written lazily by apply, always as a whole new file. Never appended or patched.
- The catalog is the working source of truth. Sidecars are the second recovery path: a library can
  be rebuilt from the storage roots alone (6.10).

### 6.9 Catalog backup (`internal/backup`)

1. Take a consistent snapshot with the SQLite online backup API (no downtime).
2. `gzip`, hash, `Put` to `backup:/catalog/okphotos-<UTC timestamp>.db.gz`, then verify it.
3. Write `backup:/catalog/latest.json` last (name, SHA-256, size, schema version, asset count), as
   remove + `Put`. The manifest is the commit. If a crash leaves no manifest, restore lists the
   snapshot files and takes the newest one whose gzip stream and SQLite integrity check pass.
4. Retention: keep 7 daily, 4 weekly, 12 monthly (configurable). Older snapshots are deleted.

Triggers: daily at a set time (default), any interval the user sets, after each applied batch
(option), and "Back up now".

Restore: on a new install choose "Restore from backup", pick a snapshot, fetch and verify it,
install it, then run a reconcile (6.10). Thumbnails and previews are caches and regenerate.

A change journal between snapshots (small segment files) is a possible later addition. It is not in
v1, because sidecars already carry edits and marks to the storage roots at every apply.

### 6.10 Reconcile (`internal/reconcile`)

- **Verify library**, two depths. *Quick* walks both tier roots and compares names and sizes with
  the catalog: missing files, unknown files, leftover `.part-` files, assets present in both tiers.
  *Deep* also re-hashes the originals; it reads everything through the mount, so it runs as a
  resumable, throttled job (for example a slice per night). Either produces a plan; nothing is
  changed until it is applied.
- **Add in place** (Lightroom's "Synchronize Folder"): catalog files that are already under a tier
  root, put there outside the app. Each new file is read once into the cache to get its hash,
  metadata and embedded preview. Nothing is copied or moved.
- **Rebuild catalog**: build a candidate catalog from the roots and sidecars, review it, then
  promote it. Same shape as OKDisk's catalog recovery.

### 6.11 One library, one machine

The catalog lives on one machine and there is no hand-off between machines. `flock` on the state
directory stops a second daemon. The marker in each root carries the `library_id`, so a root that
belongs to another library is refused. Moving to a new machine is a restore from backup (6.9).

### 6.12 Invariants (tested by `make storage-gate`)

- **I1** Every asset has at least one hash-verified copy: on a storage root, or in the inbox.
- **I2** A source copy is deleted only after the destination is verified **and** the catalog commit
  recording it is durable.
- **I3** Killing the daemon at any step and restarting converges to the planned state.
- **I4** Original bytes on a storage root are never modified in place, and no file on a root is
  opened for append, update or `mmap`.
- **I5** Eviction never removes inbox files or pinned entries.
- **I6** A backup manifest never points at a missing or partial snapshot.
- **I7** After any sequence of marks writes, `want_tier = picked` exactly when `flag = pick` and the
  file is not damaged; no write that lowers or clears a rating changes the flag.
- **I8** Nothing is written under a root whose marker is missing or foreign.
- The app never writes, deletes or formats anything in an import source. It is opened read-only.

### 6.13 Marks: stars, pick and tier

Three independent marks per photo, with Lightroom's keys.

| Mark | Values | Keys |
|---|---|---|
| Stars (`rating`) | 0 to 5 | `1`–`5` set, `0` clear, `]` and `[` raise and lower |
| Flag (`flag`) | `pick`, `none`, `reject` | `P`, `U`, `X` |
| Colour label (`label`) | none, red, yellow, green, blue, purple | `6`–`9` |

Rules:

- **R1 Stars pick.** A marks write that sets `rating ≥ 1` and carries no flag also sets
  `flag = pick`. This holds for a rejected photo too: starring it makes it picked.
- **R2 Pick is sticky.** Lowering the stars, or clearing them with `0`, never changes the flag.
- **R3 Only an explicit flag change unpicks.** `U` or `X` clears the pick and keeps the stars. A
  later star change picks the photo again through R1.
- **R4 The tier follows the flag and nothing else.** `want_tier = picked` exactly when
  `flag = pick`. A damaged file (10.1) is the one exception: it stays in the working tier.
- **R5 One place enforces this:** `catalog.SetMarks`, in one transaction that also bumps
  `meta_rev`. The API and bulk edits go through it. Sidecar restore and
  catalog rebuild write the stored rating and flag as they are and do not re-run R1, so a starred
  photo that was unpicked on purpose stays unpicked.
- **Undo** (`Ctrl/Cmd+Z` in Library) restores the previous rating and flag together. It does this by
  sending both fields, which R1 leaves alone.

| Action on a photo in the working tier | Stars | Flag | Next plan |
|---|---|---|---|
| Press `3` | 3 | pick | promote |
| Then press `0` | 0 | pick | nothing; it stays picked |
| Then press `U` | 0 | none | demote, held for manual approval (6.6) |
| Press `P` with no stars | 0 | pick | promote |
| Press `4` on a rejected photo | 4 | pick | promote |
| Press `3`, then `U`, before any apply | 3 | none | nothing |

### 6.14 Import from any directory (`internal/ingest`)

One flow, two choices: **where from** and **where to**.

1. **Source**: any readable directory, typed or browsed. Mounted cards and drives are listed as
   shortcuts. The scan is recursive and read-only.
2. **Destination**: a folder in the library, new or existing. The source's subfolders are kept
   under it. Importing `/mnt/Arunoda002/Q2` into `Q2` gives `Q2/2020-…/L1090001.DNG`.
3. The scan lists what it found: new files, files already in the library (same SHA-256, skipped),
   damaged files, and name collisions (same folder and name, different content; the new file gets
   a `-2` suffix). The owner confirms, optionally after deselecting folders or files.
4. Each file is copied to the inbox while it is hashed, gets its thumbnail and preview, is added to
   the catalog, and is stored on the working root (6.7). The source is never changed.

There are no rename templates, no date-based destination rules and no metadata import from other
tools. A second import of the same directory finds nothing new. If the source is already inside a
tier root, the dialog offers "add in place" (6.10) instead of copying.

---

## 7. Imaging core (C)

### 7.1 Camera support

Checked against the sample drive (10.1): the headers of all 12,608 readable RAW files were read, and
twelve files were run through LibRaw.

| Camera | Model string | Files on the drive | Container and compression | Bits | Stored raw size | Embedded JPEG |
|---|---|---|---|---|---|---|
| Leica Q2 | `LEICA Q2` | 8,777 | DNG 1.4, uncompressed packed (compression 1) | 14 | 8424 × 5632 | 8368 × 5584 |
| Sony A7C II | `ILCE-7CM2` | 2,855 | ARW, lossy compressed ARW2 (compression 32767) | 14 | 7040 × 4688 | 7008 × 4672 |
| Sony RX100 VII | `DSC-RX100M7` | 746 | ARW, lossy compressed ARW2 | 12 | 5504 × 3672 | 1616 × 1080 |
| Sony A7 IV | `ILCE-7M4` | 230 (film scans) | ARW, lossy compressed ARW2 | 14 | 7040 × 4688 | 6224 × 4672 on the sample |

What this changes:

- **v1 needs two decoders**: packed 14-bit DNG and Sony ARW2. No file on the drive uses lossless
  JPEG DNG, uncompressed ARW or Sony lossless tiles. Those three move to WP-A2b after v1. Until
  then such a file imports with its embedded preview and Develop is disabled for it, as for Sony's
  reduced-size M and S modes.
- **The A7 IV is a fourth body.** It writes the same container and compression as the A7C II, so it
  costs one profile and no decoder work. The owner confirmed the profile is wanted; most of the
  A7 IV photos are on a second drive (`Arunoda001`, not attached).
- **Read the CFA layout and active area from each file.** LibRaw reports a different Bayer phase for
  the Q2 than for the Sony bodies, and the A7 IV film scans carry an in-camera crop (6224 × 4672
  inside 7028 × 4688). Nothing about geometry is hard-coded per model.
- **The embedded JPEG is full resolution on the Q2 and both A7 bodies.** Culling at 1:1 can use it
  with no RAW decode. The RX100 VII embeds only 1616 × 1080, so its previews must be rendered.
- **The sampled A7C II files carry no lens data** (focal length and aperture are zero, as with an
  adapted manual lens). Lens correction must degrade to "none" and the UI must say so.

Other files on the drive: 1,561 JPEG, 147 TIFF (film scans), 14 HEIC, 234 video. JPEGs are
catalogued, thumbnailed (Go `image/jpeg`), rated and stored; Develop is disabled in v1. TIFF film
scans get thumbnails and previews from a baseline TIFF reader in the C core (WP-A8b); Develop is
disabled for them in v1. HEIC, video and anything else are stored and listed without a preview. A
RAW+JPEG pair with the same base name becomes one stack with the RAW on top (the Q2 folders hold
1,098 JPEGs, most of them beside a DNG of the same shoot).

### 7.2 Camera profiles

A profile is a checked-in JSON file per camera, compiled into the library by a generator.

| Field | Leica Q2 | Sony bodies (A7C II, A7 IV, RX100 VII) |
|---|---|---|
| Colour matrices | read from the DNG (ColorMatrix1/2, ForwardMatrix, calibration illuminants); profile holds fallbacks | per-model matrix in the profile |
| White balance | AsShotNeutral | as-shot levels from the maker data (encrypted SR2 block) |
| Black and white levels, active area | DNG tags | maker data, with profile fallbacks |
| Base look | BaselineExposure plus a standard tone curve | standard tone curve per model |
| Lens corrections | DNG opcode lists | embedded distortion, vignetting and CA parameters |

- Matrix and level values are **not** to be typed from memory. `tools/profile-dump` links LibRaw at
  development time and dumps them from a sample file; the JSON records that provenance.
- Lens corrections matter for this camera set. The Q2 and RX100 VII are fixed-lens cameras whose
  files rely on software distortion correction, so an uncorrected render will not match the camera
  or Lightroom. WP-A7 is required for v1, not optional. Whether the Q2 files carry DNG opcode lists
  and the Sony files carry usable parameters is still unverified; WP-S0 reports it.
- The Q2 crop modes (35/50/75 mm) should be honoured as the initial crop when the DNG records one.
- Vendor "looks" (Sony Creative Looks, Leica film styles) are not reproduced. Later, a
  `tools/fit-look` step can fit the standard curve of each profile to the embedded previews of the
  user's own samples.

### 7.3 Pipeline

Float32, linear, scene-referred until the output transform. Working space: linear Rec.2020 (D65).

```
 1 unpack CFA (uint16)
 2 linearize: black subtract, white normalise, (DNG linearization table)
 3 pre-demosaic gain: DNG GainMap, as-shot white balance, highlight clip handling
 4 demosaic: 2x2 binning for preview scales; Malvar-He-Cutler for full resolution (v1)
 5 lens geometry: distortion and CA warp, vignetting gain
 6 camera RGB → XYZ (profile, dual-illuminant) → working space
 7 white balance delta (user temp/tint relative to as-shot)
 8 exposure
 9 tone: highlights, shadows, whites, blacks (global, luminance based in v1)
10 base curve (profile look) + contrast + user curve
11 colour: vibrance, saturation, HSL bands, in Oklab
12 crop, rotate, flip, resample
13 output: gamut map → sRGB (Display P3 later) → transfer curve → dither → 8 bit (or 16)
14 (export) output sharpening, JPEG/TIFF encode with ICC and EXIF
```

Design points:

- Stages 1 to 6 build a **base image** that does not depend on user sliders. It is cached per open
  photo at preview scale. Stages 7 to 13 run on every slider change, on the preview base only.
- White balance is applied before demosaic at its as-shot value; the user's change is a relative
  gain at stage 7. Changing temperature therefore does not re-run the demosaic. Export uses the same
  order, so preview and export match.
- Full resolution is tile based. For 1:1 zoom only the visible tiles are demosaiced and cached; a
  47 MP float image is never held whole in memory.
- Every stage has a scalar reference implementation. SIMD versions are tested against it.
- A better demosaic (RCD class) and locally adaptive highlights/shadows are later upgrades behind
  the same parameters.

### 7.4 Develop parameters v1 (contract; `docs/PARAMS.md`)

Stored in the catalog, in sidecars, and passed to the C core as JSON. Defaults are omitted.

```json
{
  "v": 1,
  "profile": "auto",
  "look": "standard",
  "wb": {"mode": "as_shot", "temp": 5500, "tint": 0},
  "exposure": 0.0,
  "contrast": 0, "highlights": 0, "shadows": 0, "whites": 0, "blacks": 0,
  "curve": {"rgb": [[0,0],[1,1]], "r": null, "g": null, "b": null},
  "vibrance": 0, "saturation": 0,
  "hsl": {"h": [0,0,0,0,0,0,0,0], "s": [0,0,0,0,0,0,0,0], "l": [0,0,0,0,0,0,0,0]},
  "crop": {"x": 0, "y": 0, "w": 1, "h": 1, "angle": 0},
  "rotate": 0, "flip_h": false,
  "lens": {"distortion": true, "vignette": true, "ca": true},
  "sharpen": {"amount": 40, "radius": 1.0}
}
```

`look` is `standard`, `neutral` or `linear`. `wb.mode` is `as_shot`, `auto`, `custom` or a preset
name. Slider ranges follow Lightroom: exposure −5 to +5 EV, the rest −100 to +100. HSL bands are
red, orange, yellow, green, aqua, blue, purple, magenta.

### 7.5 C API (contract; `core/include/okphoto.h`)

```c
typedef struct okp_ctx   okp_ctx;    /* thread pool, profile table, limits            */
typedef struct okp_image okp_image;  /* one opened file: metadata, lazily decoded CFA */
typedef struct okp_base  okp_base;   /* slider-independent linear image at one scale  */

okp_ctx *okp_ctx_new(const okp_ctx_opts *opts);
void     okp_ctx_free(okp_ctx *);

int okp_open_path(okp_ctx *, const char *path, okp_image **out, okp_err *err);       /* mmap */
int okp_open_mem (okp_ctx *, const uint8_t *p, size_t n, okp_image **out, okp_err *err);
void okp_close(okp_image *);

int okp_meta_json(okp_image *, okp_buf *out);                      /* EXIF, geometry, profile id */
int okp_embedded_preview(okp_image *, const uint8_t **jpeg, size_t *len);    /* zero copy */

int okp_params_default(okp_image *, okp_buf *json_out);
int okp_params_parse(const char *json, size_t n, okp_params *out, okp_err *err);

int okp_base_build(okp_image *, int scale /* 1,2,4,8 */, const okp_cancel *, okp_base **out);
void okp_base_free(okp_base *);

int okp_render(okp_base *, const okp_params *, const okp_view *view,   /* source rect + out size */
               okp_pixfmt fmt, uint8_t *dst, size_t stride, const okp_cancel *);
int okp_histogram(okp_base *, const okp_params *, uint32_t hist[4][256]);

int okp_jpeg_encode(const okp_pixels *, const okp_jpeg_opts *, okp_write_fn, void *user);
int okp_export(okp_image *, const okp_params *, const okp_export_opts *, okp_write_fn, void *user);
```

Rules: every function returns an `okp_status` code and fills `okp_err` with a message. Objects are
safe to use from several threads for reading; one render per `okp_base` at a time. Long calls take a
cancel flag. C allocates pixel buffers (64-byte aligned); Go never hands C a pointer that C keeps.

### 7.6 Using C properly

- SIMD kernels with runtime dispatch: AVX2+FMA on x86-64, NEON on arm64, scalar fallback always.
- A pthread worker pool that schedules cache-sized tiles or row strips. ARW2 rows and lossless-JPEG
  tiles decode in parallel.
- `mmap` for input files, which are always SSD copies (inbox or cache), never a file on a storage
  root; arena allocators for per-render scratch; no per-pixel `malloc`.
- `restrict`, aligned allocation, branch-free inner loops, lookup tables for curves and transfer
  functions.
- Every parser bounds-checks against the mapped length. Fuzz targets for the container parser, each
  decoder and the params JSON. ASan/UBSan build (`make core-asan`).

### 7.7 Performance targets

Targets to validate with `make bench`, on this machine (24 threads, AVX2) and on Apple Silicon.

| Operation | Target |
|---|---|
| Slider change to new frame, 2048 px preview | ≤ 33 ms end to end, ≤ 16 ms in C |
| Open a cached 47 MP photo in Develop (preview base) | ≤ 300 ms |
| Full-resolution 47 MP export to JPEG | ≤ 1.5 s |
| Thumbnail + 2048 px preview during import | ≤ 250 ms per photo |
| Grid thumbnail served from SSD | ≤ 5 ms |

---

## 8. Daemon and HTTP API (contract; `docs/API.md`)

`okphotosd --state DIR [--cache DIR] [--port 8780]`. Binds `127.0.0.1` only. JSON errors as
`{"error": CODE, "message": …}`. Mutations require `X-OKPhotos: 1`. Strict CSP.

```
GET  /api/status
GET  /api/events                         SSE: jobs, ops, cache, backup, import progress, root online/offline

Library
GET  /api/folders                        tree with counts
POST /api/folders                        create, rename, move
GET  /api/assets?folder=&recursive=&<filter>&sort=&after=&limit=     keyset pagination (8.1)
GET  /api/assets/facets?folder=&recursive=&<filter>                  counts per filter value
GET  /api/assets/{id}
POST /api/assets/marks                   {ids, rating?, flag?, label?} → resulting marks (6.13)
GET  /api/filters                POST /api/filters               DELETE /api/filters/{id}
GET  /img/thumb/{sha}/{rev}              immutable cache headers
GET  /img/preview/{sha}/{rev}
GET  /img/embedded/{sha}

Develop
GET  /api/assets/{id}/edit       PUT /api/assets/{id}/edit
POST /api/develop/open                   {id} → session, warms the base image
POST /api/develop/render                 {session, params, view, fmt} → RGBA8 or JPEG bytes
POST /api/develop/histogram
POST /api/edits/paste                    {from, to[], groups[]}
GET  /api/presets                POST /api/presets
POST /api/export                         → job

Import (6.14)
GET  /api/fs/list?path=                  server-side directory browser
GET  /api/import/sources                 shortcuts: mounted cards and drives, home
POST /api/import/scan                    {source, dest_folder} → new, duplicate, damaged, collisions
POST /api/import                         {scan_id, exclude[]} → job
POST /api/import/in-place                {folder} → job (files already under a tier root, 6.10)

Storage and backup
GET  /api/storage/roots          PUT /api/storage/roots          POST /api/storage/roots/probe
GET  /api/storage/plan                   diff of desired and actual
POST /api/storage/apply                  {plan_id} → job
GET  /api/storage/ops
GET  /api/storage/cache          POST /api/storage/cache/evict
POST /api/storage/verify                 {depth: quick|deep} → job
GET  /api/backup                 POST /api/backup/run            POST /api/backup/restore

GET  /api/jobs                   POST /api/jobs/{id}/cancel
```

Interactive rendering: the client keeps at most one render request in flight and one pending; a
newer request replaces the pending one and cancels the running one. Frames travel as uncompressed
RGBA8 over loopback and are painted to a canvas. Cached previews and thumbnails are JPEG.

### 8.1 Filters (contract)

One filter grammar serves the grid, the filmstrip, loupe navigation, select-all, facet counts,
saved filters and export. Fields combine with AND; values inside one field combine with OR.

| Parameter | Values | Example |
|---|---|---|
| `rating` | `eq:N`, `ge:N`, `le:N`; N = 0 means unrated | `rating=ge:3` |
| `flag` | `pick`, `none`, `reject` | `flag=pick,none` |
| `label` | `red`, `yellow`, `green`, `blue`, `purple`, `none` | `label=red` |
| `tier` | `working`, `picked`, `inbox` | `tier=working` |
| `pending` | `1`: has a planned or running storage operation | `pending=1` |
| `camera`, `lens` | model or lens string | `camera=LEICA Q2` |
| `kind` | `raw`, `jpeg`, `video`, `other` | `kind=raw` |
| `edited` | `1` or `0` | `edited=0` |
| `damaged` | `1` or `0` | `damaged=1` |
| `from`, `to` | capture date, inclusive | `from=2026-08-01` |
| `iso`, `focal`, `aperture` | `min..max`, either end open | `iso=1600..` |
| `keyword`, `collection` | id | |
| `q` | text matched against file name and folder path | `q=khalaj` |
| `sort` | `captured_at`, `name`, `rating`, `imported_at`, each `:asc` or `:desc` | `sort=name:asc` |

- The useful query "picked but never starred" is `flag=pick&rating=eq:0`; "starred, then unpicked"
  is `rating=ge:1&flag=none`.
- Facet counts for a field ignore that field's own filter, so the bar can show how many photos each
  other value would give.
- A saved filter stores the query string and appears in the left panel beside collections. It is
  the equivalent of a Lightroom smart collection.
- Capture time cannot be trusted as the only order: the RX100 VII files on the sample drive are
  dated 2019 although they were shot in 2025. `sort=name` is always offered, and folders stay the
  main way to organise.

---

## 9. Web UI

Theme: the OKDisk tokens and components, unchanged (zero radius, neutral grays, JetBrains Mono,
amber/green/red status colours). The neutral gray surround suits colour work.

| Module | Contents | Keys kept from Lightroom |
|---|---|---|
| **Library** | folder tree, collections, saved filters, virtualised grid, loupe, compare, survey, filmstrip, filter bar, metadata and keyword panels, clickable stars and flag on each cell, tier and sync badges | `G` `E` `C` `N`, `P` `X` `U`, `0`–`5`, `[` `]`, `6`–`9`, `\` filter bar, `Ctrl/Cmd+L` filters on/off, `Ctrl/Cmd+F` text search, `Ctrl/Cmd+Z` undo mark, arrows, Caps Lock auto-advance |
| **Develop** | canvas with zoom/pan and 1:1, histogram with clipping, Basic, Tone Curve, HSL, Crop, Lens panels, before/after, WB picker, copy/paste/sync settings, presets, history, reset | `D`, `\`, `R`, `W`, `J`, `Ctrl/Cmd+Shift+C/V`, `Ctrl/Cmd+Z` |
| **Import** | source: any directory (browser, typed path, card and drive shortcuts); destination folder; scan result with new, duplicate, damaged and collision counts; preview grid with deselect; progress; add in place | |
| **Storage** | pending plan with review and Apply, operation log, tier usage, cache usage, root status (online, offline, stalled), verify quick and deep, trash | |
| **Backup** | schedule, snapshot list, Back up now, Restore | |
| **Settings / Activity** | the three root paths with probe results, apply policy, `auto_demote`, `verify`, cache caps, jobs and logs | |

The filter bar has three rows, as in Lightroom: **Text** (`q`), **Attribute** (stars with ≥ / = / ≤,
flag, colour label, kind, edited, tier, pending) and **Metadata** (date, camera, lens, ISO columns
with facet counts). A lock keeps the filter when the folder changes. The count of shown and total
photos is always visible, so a filtered grid is never mistaken for an empty folder.

Starring a photo shows the pick flag appear on the cell at once, and the tier badge switches to
"promote pending" until the next apply.

---

## 10. Tests and gates

| Target | What it runs |
|---|---|
| `make test` | C unit tests, Go unit tests with scratch directories as storage roots. Quick baseline. |
| `make test-samples` | Needs `OKPHOTOS_SAMPLES`. Decoder output bit-exact against LibRaw; metadata against expected JSON; golden renders within a ΔE tolerance. Strict mode fails when samples are missing. |
| `make core-asan`, `make fuzz` | Sanitizer build; fuzz targets for parsers, decoders and params. |
| `make bench` | Performance targets of 7.7, with pass/fail budgets. |
| `make storage-gate` | Crash matrix (`SIGKILL` at every executor step, restart, assert I1–I8); fault matrix through `fsx.Faulty` (`EIO`, `ENOSPC`, short write, hang, marker vanishes mid-batch, write lost after a clean `close`, rename refused); backup/restore round trip. |
| `make test-roots` | Opt-in. Needs `OKPHOTOS_TEST_ROOTS=dirA,dirB,dirC`: three scratch directories the owner provides on the real mounts. Runs the probe and the storage flows there with synthetic files, inside a `okphotos-test-<id>/` subfolder that it removes afterwards. |
| `make test-ui` | Opt-in Playwright pass with a mocked API, as OKDisk does. |
| `make test-import-drive` | Opt-in. Needs `OKPHOTOS_DRIVE=/mnt/Arunoda002`. Imports a slice of the sample drive (10.1) into a scratch library whose roots are scratch directories on the SSD: a full Q2 shoot folder, the damaged-file folder, and one folder per Sony body. |

Real RAW files are never committed. `OKPHOTOS_SAMPLES` points at a local folder with a manifest.

### 10.1 Sample corpus: the owner's drive `Arunoda002`

A 931.5 GB exFAT drive (`/dev/sdb1`) holding real shoots. The owner mounted it **read-only** at
`/mnt/Arunoda002` (`touch` there fails with "Read-only file system"; checked 2026-12-10).

**Rules. These are hard limits for every agent.**

1. **Nothing on the drive is written, deleted, renamed or moved.** The read-only mount enforces
   this, and no agent remounts, unmounts, repairs or runs `fsck` on it.
2. **Check before reading.** `tools/corpus` and `make test-import-drive` read the mount table and
   refuse to run unless the drive's mount has the `ro` option. If the drive shows up read-write
   (for example after a replug at `/run/media/…`), stop and ask the owner.
3. **These are private photos.** No pixels, thumbnails, file names, folder names, GPS data or
   manifests derived from them go into git, into test fixtures in the repository, or to any outside
   service. Git holds code, formats and aggregate counts like the ones below.
4. Gates read the local sample set, never the drive, so they run with the drive unplugged. The one
   exception is `make test-import-drive`, which treats the drive as an import source.
5. The `Lightroom/` folder on the drive is not used by anything.

**What is on it** (15,576 files, 924 GB):

| Folder | Files | Size | Contents |
|---|---|---|---|
| `Q2/` | 10,010 | 768 GB | 8,893 DNG (about 85 MB each) and 1,098 JPEG in 20 numbered shoot folders plus two subject folders; also 18 RX100 VII ARW |
| `A7C2/` | 2,883 | 104 GB | 2,855 ARW (34–43 MB) in 5 shoot folders |
| `RX100/` | 728 | 15 GB | 728 ARW (about 21 MB) in 4 shoot folders |
| `Film/` | 488 | 11 GB | 231 ARW film scans from the A7 IV (one is empty), 147 TIFF, 73 JPEG |
| `Lightroom/` | 63 + data folders | 11 GB | Lightroom catalogs. Not used |
| `Bread Modular/` | 796 | 15 GB | JPEG, video, audio and archives |
| other | | under 1 GB | music, 3D print files, macOS metadata |

- **Folder convention**: `<Camera>/<NNNN>-<slug>-<month>-<year>/`, at most two levels below the
  camera folder. Import keeps the source's subfolders, so the convention carries over as it is
  (6.14).
- **Shoot size**: a Q2 shoot is up to about 850 files and 65 GB. This machine has 103 GB free on
  `~/data` and 31 GB on `/`, so one card can fill most of it (6.2, 6.5, WP-B5).
- **Damaged files**: 117 zero-length RAW files and 7 truncated ones (cut at a round size; the
  header parses but the pixel data runs past the end of the file). 121 of them are in
  `Q2/2020-bass-bridges-nov-2026`, where 119 have an intact copy named `…-2.DNG` beside them. Three
  photos have no intact copy in their folder: `L1088787` and `L1088920` in `Q2/2016-…` and
  `L1090690` in `Q2/2020-…`. Whether they exist elsewhere was not checked. This is the test set for
  damaged-file handling.

**Sizing facts** (read once from a copy of the owner's Lightroom catalog during revision 2; the
catalog is not imported and no package uses it): 33,634 photos in total (17,625 Q2; 12,027 A7 IV;
2,892 A7C II; 753 RX100 VII), 3,184 picked and 1,428 starred. So the 100,000-asset fixture is about
three times the real library, and roughly a tenth of it will sit in the picked tier.

**Local sample set** (`OKPHOTOS_SAMPLES`, default `~/data/okphotos-samples`, outside git):

- `lightroom/`: a 466 MB copy of the Lightroom catalog from revision 2. No longer needed; the owner
  can delete it.
- `probe/`: 12 RAW files copied during the inventory (4 Q2 including one truncated, 3 A7C II,
  3 RX100 VII, 2 A7 IV). All decode in LibRaw 0.22.3 with `packed_dng_load_raw` or
  `sony_arw2_load_raw`.
- WP-S0 grows this into the real set: about 60 files, 4 GB, chosen from the header census.

---

## 11. Work packages

Each package owns the listed paths. Contract files (`okphoto.h`, `docs/*.md`, schema migrations) are
changed only in a clearly labelled contract commit. Migrations are append-only numbered files.

### Phase 0: foundation (two agents, first)

| ID | Scope | Done when |
|---|---|---|
| **WP-00** | Repo skeleton, `Makefile`, `core.mk`, `go.mod`; `okphoto.h` with every function declared and stubbed (the stub `okp_base_build` returns a synthetic test chart, so the UI → API → cgo → C path works before any decoder exists); `docs/PARAMS.md`, `docs/API.md`, `docs/STORAGE.md`, `docs/PIPELINE.md` extracted from this plan; daemon that serves the themed empty shell on `127.0.0.1` with the guards; theme copied from OKDisk; sample manifest format and golden-diff tool | `make build test run` works on Linux and macOS; the shell loads; the synthetic chart reaches the browser through cgo |
| **WP-S0** | Sample corpus, under the rules of 10.1. `tools/corpus`: scanner that refuses to run unless the drive's mount is `ro`, header census, sample picker, local manifest. Builds the local sample set: per body a spread of ISO and, for the RX100 VII, focal lengths; overexposed frames; the A7 IV crop case; the damaged files; three RAW+JPEG pairs; two TIFF scans. Records LibRaw oracle output (CFA hash, metadata) beside each sample. Reports whether the Q2 files carry opcode lists and the Sony files carry lens parameters | Runs beside WP-00. `make test-samples` finds the set; the report answers the open points of 7.1 and 7.2; the drive is still mounted `ro` at the end |

### Track A: imaging core (`core/`, `profiles/`, `tools/`)

| ID | Scope | Depends on | Done when |
|---|---|---|---|
| **A1** | TIFF/EXIF/DNG/ARW container parser, Sony maker data (SR2), embedded preview locator, CFA layout and active area from the file, truncation check (strip or tile data past end of file), `okp_meta_json`, fuzz target | WP-00, S0 | Metadata matches expected JSON for all samples; the 7 truncated files are reported as truncated and none crashes; fuzz runs clean for 10 minutes |
| **A2** | Decoders for the two formats in use: packed 14-bit DNG and Sony ARW2 (12- and 14-bit bodies); parallel row decode | A1 | CFA output bit-identical to LibRaw for every sample of all four bodies |
| **A2b** | After v1: lossless JPEG DNG, uncompressed ARW, Sony lossless tiles | A2 | Same bit-exact test, on files the owner supplies if a camera setting changes |
| **A3** | Profile format, generator, `tools/profile-dump`, four profiles (Q2, A7C II, A7 IV, RX100 VII), dual-illuminant maths, temp/tint ↔ multipliers | A1 | Neutral patch stays neutral; matrices have recorded provenance |
| **A4** | Linearize, highlight handling, binning and MHC demosaic, base builder with scales and tile cache | A2 | Golden base images; no magenta highlights on the overexposed samples |
| **A5** | Stages 7–13 as scalar reference: WB delta, exposure, tone, curves, Oklab colour, output transform, histogram, `okp_render` | WP-00 (works on synthetic linear input) | Golden renders; each slider has a monotonic, range-checked test |
| **A6** | Thread pool, AVX2 and NEON kernels, runtime dispatch, benches | A4, A5 | SIMD equals scalar within tolerance; 7.7 targets met |
| **A7** | DNG opcodes, Sony embedded lens parameters, warp and CA resampling, crop/rotate/flip, default crops (Q2 crop modes, Sony in-camera aspect crop); no-op path when a file has no lens data | A1, A4 | Straight-line test targets render straight; geometry matches embedded preview within 0.5% |
| **A8a** | JPEG encoder (4:4:4 and 4:2:0, optimised Huffman, SIMD DCT), resize, `okp_jpeg_encode` | WP-00 | Output decodes in Go `image/jpeg` and browsers; PSNR budget met |
| **A8b** | ICC, EXIF write, 16-bit TIFF, output sharpening, `okp_export`, `okphotoctl` commands; baseline TIFF reader (8- and 16-bit RGB, uncompressed and LZW) for film-scan thumbnails and previews | A4, A5, A8a | Full-resolution export of every sample; ICC and EXIF present; the sample TIFF scans get previews |

### Track B: storage (`internal/sqlite`, `catalog`, `fsx`, `cache`, `storage`, `ingest`, `backup`, `reconcile`)

| ID | Scope | Depends on | Done when |
|---|---|---|---|
| **B1** | SQLite binding, schema v1, migrations, catalog query API (folders, assets, keyset paging); `SetMarks` with rules R1–R5; the 8.1 filter compiler (parameters → SQL with bound values), facet counts, saved filters, indexes | WP-00 | 100,000-asset fixture: any single-field or combined filter page under 10 ms, facets under 50 ms; table-driven test of every row in 6.13; property test of I7 over random mark sequences |
| **B2** | `internal/fsx` (6.4): the `Root` interface over a directory path, `Put` and `Fetch`, marker, watchdog and offline state, retry classification, probe, and the `fsx.Faulty` test wrapper. A lint test fails the build if any other package opens a path under a root | WP-00 | Unit tests for every rule of 2.2; a write is never visible under its final name before it is complete; a missing marker blocks every write; a hung call marks the root offline within the watchdog time |
| **B3** | SSD cache: content addressing, caps, LRU, pins, crash-safe writes | WP-00 | Eviction honours caps and pins under concurrent load; I5 holds |
| **B4** | Desired-state columns, planner, executor state machines (store, promote, demote, move, sidecar, trash), the two-phase batch (copy, then release), apply policies, demotions held under automatic policies, damaged files never promoted | B1, B2, B3 | `make storage-gate` crash and fault matrices pass; I1–I4 and I8 hold; star → plan shows a promotion, unstar → plan unchanged, unpick → plan shows a held demotion; a write lost after a clean `close` is caught before the source is removed |
| **B5** | Import from any directory (6.14): recursive read-only scan, hash, duplicate skip, name collisions, damaged-file detection, copy to inbox with fsync, inbox high-water mark with back-pressure, out-of-process first decode, thumbnail and preview from the embedded JPEG (rendered ones switch on when A4 lands; RX100 VII needs them), catalog insert with `source_path`, hand-off to the store operation, shortcuts for mounted cards and drives. Source subfolders are kept under the destination folder | B1, B3, A1, A8a | 1,000-file import resumes correctly after `SIGKILL`; a second import of the same directory adds nothing; `make test-import-drive` imports the damaged folder with 121 files flagged and the 119 intact twins imported; a 65 GB source completes with 30 GB of free space; the source directory is unchanged |
| **B6** | Catalog snapshot, gzip, write to the backup root, manifest, retention, schedule, restore | B1, B2 | Round trip restores an identical catalog; I6 holds |
| **B7** | Verify (quick, and deep as a resumable throttled job), add in place, rebuild catalog from the roots and sidecars | B4 | A deleted catalog is rebuilt from scratch roots with all marks and edits, including a starred photo that was unpicked on purpose; files dropped into a tier root by hand are added in place without being copied |

### Track C: daemon and API (`cmd/okphotosd`, `internal/server`, `jobs`, `imaging`)

| ID | Scope | Depends on | Done when |
|---|---|---|---|
| **C1** | Guards, routing, JSON errors, job manager, SSE, static embed, config | WP-00 | Guard tests: foreign `Host`, `Origin`, missing header all refused |
| **C2** | Library API and image endpoints; marks endpoint returning the resulting marks; filter, facet and saved-filter endpoints | B1, B3 | API tests against a fixture catalog; every 8.1 parameter has a test; a bad filter value returns `400` and names the parameter |
| **C3** | cgo bridge, render sessions with base cache, latest-wins cancel, histogram, edit get/put, paste/sync, presets, history, export jobs | A5, C1 (runs on the WP-00 synthetic base until A4 lands) | Render endpoint returns frames; cancel verified; no leaks under ASan |
| **C4** | Storage, backup, import and file-browser endpoints | B4, B5, B6, C1 | End-to-end: import → star → plan → apply → unstar → plan empty → backup, through HTTP |

### Track D: web UI (`internal/server/static`)

| ID | Scope | Depends on | Done when |
|---|---|---|---|
| **D1** | Shell, theme, module switcher, icons, keyboard manager, dialogs, toasts, mock API for offline UI work | WP-00 | Shell matches the OKDisk look; all modules reachable by keyboard |
| **D2** | Library: virtualised grid, loupe, filmstrip, compare, survey, folder tree, metadata, marks (keys, clickable stars and flag, undo), the three-row filter bar with facet counts and lock, saved filters, shown/total count | D1; integrates with C2 | 100,000-photo grid scrolls smoothly; all Library keys work; starring shows the pick flag within one frame; a filter change repaints the grid under 100 ms |
| **D3** | Develop: canvas, panels, histogram, before/after, WB picker, crop tool, copy/paste/sync, presets, history | D1; integrates with C3 | Slider drag stays within the 33 ms budget |
| **D4** | Import flow (6.14): source browser and shortcuts, destination folder, scan result, deselect, damaged-file report, add in place | D1; integrates with C4 | Any directory to grid without leaving the keyboard |
| **D5** | Storage, Backup, Settings, Activity; root paths with probe results and online state; plan review grouped by operation kind, with demotions approved separately | D1; integrates with C4 | Plan review and apply; restore flow; an offline root is shown and nothing is attempted on it |
| **D6** | Export dialog | D3; integrates with C3 export jobs and A8b | JPEG and TIFF export with size, quality and colour space |

UI packages are built against the mock API from D1 and the frozen `docs/API.md`. Each one is
finished only when it passes against the real endpoints of the C package it integrates with.

### Track E: platform and QA

| ID | Scope | Depends on |
|---|---|---|
| **E1** | `make storage-gate` harness, `make test-roots`, bench budgets in CI form | B4, B6 |
| **E2** | Playwright visual and interaction pass | D2, D3 |
| **E3** | Proxies (`.okpx`) for instant and offline Develop | A4, B3, C3 |
| **E4** | macOS menu bar app and bundle (port of OKDisk `macos/`), Linux tarball, systemd user unit, desktop entry | C4 |

---

## 12. Order of work

Each wave contains only packages whose dependencies finished in an earlier wave.

| Wave | Packages in parallel | State at the end of the wave |
|---|---|---|
| 0 | WP-00, WP-S0 | Contracts frozen; everything builds; a synthetic chart renders end to end; the local sample set exists |
| 1 | A1, A5, A8a, B1, B2, B3, C1, D1 | Independent foundations. Stars, the pick rule and filters work at the catalog level |
| 2 | A2, A3, B4, B5, B6, C2, C3, D2, D3 | Library browses, stars and filters a fixture catalog; Develop sliders work on the synthetic chart; the storage engine passes on scratch roots with injected faults |
| 3 | A4, B7, C4, D4, D5, E1 | **M1 "Library and storage"**: import from any directory, cull with stars and filters, plan/apply between the tier roots, sidecars, backup and restore. First real RAW in Develop, uncorrected and unoptimised |
| 4 | A6, A7, A8b, D6, E2, E3 | **M2 "Develop"**: lens corrections, real-time speed, export, proxies |
| 5 | E4, A2b, quality upgrades | **M3 "Polish"**: macOS app, packaging, remaining decoders, better demosaic and tone |

After wave 0, tracks A, B and C/D touch disjoint paths and meet only at the three contracts:
`okphoto.h`, `docs/PARAMS.md` and `docs/API.md`.

---

## 13. Needed from the owner

Nothing blocks wave 0 or wave 1. Answered so far: sample files (the drive, now read-only), the RX
model, the promote rule, unpick demotes, no Lightroom import, A7 IV profile wanted, one machine,
WebDAV out of scope.

Needed before `make test-roots` and before first real use (wave 3):

1. **Three directory paths** on this machine: working, picked and backup. For `make test-roots`,
   scratch folders on the same mounts are enough.
2. **Where STATE and CACHE go.** The plan assumes `~/data/okphotos/state` and
   `~/data/okphotos/cache`, because `/` has only 31 GB free.

Good to know, not blocking:

3. `Arunoda001` holds most of the A7 IV photos. It is needed only when those are imported.
4. The damaged files in `Q2/2020-bass-bridges-nov-2026` and `Q2/2016-secret-events-aug-2026` (10.1)
   are worth a look before the cards are reused.
5. `~/data/okphotos-samples/lightroom/` (466 MB) is no longer used and can be deleted.

## 14. Risks

| Risk | Mitigation |
|---|---|
| In-tree decoders take longer than expected | v1 needs only packed DNG and ARW2, the two simplest; the bit-exact oracle makes progress measurable; `WITH_LIBRAW=1` exists as an escape hatch |
| A camera setting changes and files arrive in a format v1 cannot decode | They import with the embedded preview and are flagged; WP-A2b adds the decoder |
| An agent writes to the sample drive | The drive is mounted read-only; the tools that read it check for `ro` first (10.1) |
| A stray key press stars a photo and promotes it | Undo restores rating and flag; promotion waits for apply; an unpick before apply cancels it |
| Private photos leak into git or a test fixture | Rule 4 of 10.1; the sample set and its manifest live outside the repository |
| Colour does not match expectations from Lightroom | Profiles from dumped matrices; golden comparisons against the embedded previews; `fit-look` later |
| Lens correction parameters are poorly documented for Sony | Verify geometry against the embedded preview; ship distortion first, CA and vignetting after |
| Promotion copies every picked RAW through this machine | Batched and resumable; the cache usually holds the file already, so most promotions are one write and no read |
| The mount acknowledges a write and loses it later, or answers a read-back from its cache | `fsync` and `close` errors checked; source removed only in the later release phase after a re-check; scheduled deep verify; `make test-roots` on the real mounts. A loss the mount hides completely cannot be detected from here |
| A storage folder is not mounted and the path is an empty local directory | Marker file per root; no marker means offline (I8) |
| A network mount hangs | Watchdog, root marked offline, bounded concurrency; the UI and catalog stay responsive because nothing interactive reads a root |
| Importing fills the SSD inbox (one Q2 shoot is up to 65 GB; this machine has 103 GB free on `~/data`) | Inbox high-water mark with back-pressure; free-space check before import; inbox usage shown in Storage |
