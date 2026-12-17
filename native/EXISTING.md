# Serving an existing Go library in place

```
okphotos-native --state DIR [--cache DIR] [--temp DIR] [--okdisk URI]... [--okdisk-from-config]
                [--okdisk-mac-app [--okdisk-roots-cap-fd N]] [--port N] [--log-requests]
```

(okphotosd's spellings work too: `-state DIR`, `--state=DIR`, `--log-requests=true`; the one
launch line for both daemons is `make run BACKEND=go|c STATE=... CACHE=... PORT=... [OKDISK=...]`,
README.md "Running either backend")

serves the library of the Go daemon (`okphotosd --state ... --cache ...`) **in place**: the same
directories, the same catalog file, the same lock, the same `config.json`. Nothing about the
layout is converted or copied at start, and no marker is added unless an operator asks for it
(`PUT /api/storage/roots` with `create_markers`). Under `STATE/lock` (after pending journal
recovery), `go_catalog_upgrade` (`native/go_migrate.c`) upgrades a validated older Go catalog
through the shipped `internal/catalog/migrations/*.sql` SQL via an isolated private scratch copy
and atomic rename; a current-schema catalog is untouched. `--root` (a native root) is unchanged
and exclusive with these flags; `init` refuses them. Code:
`native/go_layout.[ch]` (checks), `native/go_migrate.c` (shared migrations and safe upgrade),
`native/go_config.[ch]` (config.json, roots, okdisk),
`native/go_api.c` (roots and settings endpoints), `native/main.c` (`go_prepare`, dispatch),
`native/common.c` (shared path and root helpers), `native/app.h` ("Layouts", roots by role); the
modules that serve it: storage (`st_tier.c`: local and okdisk:// tier roots), import
(`im_go.c`, `im_gorun.c`), backup (`backup.c`, local and okdisk:// backup root), shared
previews (`pv_publish.c`) and develop (`develop.c`, `dev_*.c`: edits, presets, export). OkCore SDK 0.4.2 (native/README.md "SDK").

## Paths (as `internal/server/config`)

| | chosen from | must already be |
|---|---|---|
| STATE | `--state` (required here: the Go default is never picked up implicitly) | a directory of this user, not writable by others, local disk, holding `config.json`, `lock`, `catalog/okphotos.db` |
| CACHE | `--cache`, else `OKPHOTOS_CACHE`, else `$XDG_CACHE_HOME/okphotos` or `~/.cache/okphotos` | the same; not nested with STATE |
| temp | `--temp`, else `OKPHOTOS_TEMP`, else `config.json` `temp_dir`, else `CACHE/tmp` | `ValidateTempDirPath` rules; overrides must pass `CheckTempDir` (existing, local, writable probe); a `temp_dir` failing it falls back to `CACHE/tmp` (logged); only `CACHE/tmp` is ever created |
| inbox, snapshots | `STATE/inbox`, `STATE/snapshots` | (snapshots is okphotosd's restore staging: written only by a restore, as okphotosd writes it; "Restore" below) |
| jobs | `STATE/jobs` | the job history in Go's layout (`<id>.json` + `.log`, `jobs.New`): both daemons read and write it the same way (records left running are marked `interrupted`, the newest 500 are kept), so native's jobs show up there as okphotosd's would |
| working, picked, backup, previews | `config.json` roots | checked **live** (every use): a local directory whose marker `.okphotos/root.json` is `okphotos-root` v1 of this `library_id` and role → online; else offline (missing, no marker, unreadable marker) or foreign; never repaired |
| `okdisk://` roots | `config.json` | only when the operator authorized the endpoint (below); otherwise offline, never contacted |

Nothing is created at the start of a STATE that okphotosd (or this daemon) has served: a
missing directory or file is a refusal. A **new** STATE is the exception (below).

## First start on a new STATE (`native/go_setup.[ch]`)

`--state NEW --cache DIR` (both given explicitly) on a STATE that does not exist, or exists and
holds nothing but what okphotosd's own first start leaves before a library (`lock`, `jobs/`,
`snapshots/`, a `.config.json.tmp-*`), does what okphotosd's first start does, in its formats:
STATE and CACHE `MkdirAll` 0700 (owner, not group/other-writable, local disk, not nested: checked
before CACHE is created), `STATE/lock` created and flock'ed (`config.Lock`; everything below
happens under it, and a racing okphotosd that wrote `config.json` first wins), `STATE/jobs`,
`STATE/snapshots`, `CACHE/{thumbs,previews,originals,proxies,embedded,tmp}`, and `config.json`
with `config.Default()` written as `config.AtomicWrite` (the same bytes; the inbox reserve sized
once on STATE: max(1 GiB, min(free/4, 20 GB))). No catalog: `"library": null`.

- **No library yet** (also a STATE okphotosd left without a catalog, e.g. after `config_only`):
  served are the UI, `/api/status` (`library: null`), `/api/events`, `/api/jobs*`,
  `GET/PUT /api/settings`, `GET/PUT /api/storage/roots`; everything else needing the catalog is
  `409 no_library` (as okphotosd, docs/API.md 1.5); the other 1.5 exceptions (`/api/fs/list`,
  `/api/import/sources`, `/api/storage/cache|temp`, `/api/dev/chart`, backup snapshots/restore)
  answer `503 unavailable` here (use okphotosd for a restore into an empty STATE). The catalog
  rebuild IS served (`GET/POST /api/storage/rebuild`, `POST .../install`: how a lost catalog comes
  back; native/RECONCILE.md "Go library"). The probe is `409 no_library`. A `STATE/catalog/`
  without `okphotos.db` may hold only what is no catalog: the rebuild's own directory `rebuild/`
  and kept previous catalogs `okphotos.db.replaced-*`; anything else is refused.
- **`PUT /api/storage/roots`** as storageapi `newLib`: `config_only: true` validates (the backup
  folder needs only to be readable) and saves just the folders in `config.json`, no catalog, no
  marker; three core folders carrying markers of one existing library save config only too
  (never an empty catalog over a library: restore it with okphotosd); a mix of marked/unmarked
  folders is `409 root_foreign`; unmarked folders need `create_markers` (`409 marker_missing`).
  Otherwise the library is created as `libraryapi.Create`: a new catalog with every shipped
  migration and `settings.library_id` (16 random bytes, hex), made as
  `catalog/.okphotos.db.create-<pid>` and renamed into place with `RENAME_NOREPLACE` (an existing
  catalog is never replaced), `STATE/inbox` 0700, the catalog opened exactly as at start
  (`go_catalog_open`), the modules' start-up (import, storage); then the markers, `config.json`
  (roots; `originals_cap_bytes` 0 as `OriginalsCapFor`) and the catalog copies; probes start.
- Refused before any write: a STATE without `config.json` holding anything else (an unknown
  directory is never adopted), no explicit `--cache`, nested or shared directories, a STATE
  writable by others; a held lock is exit 3. Go -> C and C -> Go switch freely on one STATE:
  `tests/backend/launch.sh`.

## Roots and settings: config.json is the authority

As okphotosd's `config.Store`: `GET /api/settings` is `config.json` `settings`;
`PUT /api/settings` merges (unknown keys, objects replaced by scalars and the reverse are 400
with `param`), validates the **whole new file** with the same checks as the start
(`config.Validate`), writes it as `config.AtomicWrite` (`.config.json.tmp-*` 0600, fsync, rename,
fsync of STATE) with exactly the bytes `json.MarshalIndent(f, "", "  ")` + newline writes (key
order, `previews`/`temp_dir` omitted when unset, Go's HTML-safe string escaping), then mirrors the
catalog copies (`syncCatalogConfig`: `root.working`, `root.picked`, `root.backup`, `config`) and
publishes `settings`. A refused change writes nothing. okphotosd rewriting the same content gives
byte-identical files (compat round trip).

`GET /api/storage/roots` (docs/API.md 8.1 shape) reports every role live. `PUT
/api/storage/roots` (an existing library: `config_only` is 409 `library_exists`) checks shapes,
okdisk authorization (400 `root_invalid` reason `not_authorized`), the changed folders (exist,
directory, writable / OKDisk directory), overlaps with each other, STATE, CACHE and temp (the
whole new file is validated), then the markers of the changed paths: 409 `root_foreign`,
`root_in_use` (no marker on a tier that has assets), `marker_missing` (without
`create_markers`), 400 `marker_unreadable` (a damaged marker is never replaced). Only then are
missing markers written (`st_marker_write`, or `od_init` over OKDisk), `config.json` saved and
the catalog copies updated; probes of the changed online roots start (`probe_jobs`).
`POST /api/storage/roots/probe` probes a local or authorized okdisk root inside
`.okphotos/probe-*` and removes it (mkdir, small and 4 MiB put/fetch with SHA-256, rename,
remove, free space; okphotosd's large file is 64 MiB). Probe results are kept in memory, never
in the catalog.

### okdisk:// endpoints (operator-authorized only)

`--okdisk okdisk://IP[:PORT]/Share[/dir]` (repeatable, at most 8, numeric IPv4/IPv6 host: no DNS)
authorizes that endpoint: a configured root at or below it is used through the OKDisk v1 client
(`native/od_client.h`, libcurl, no proxy, no redirect, the server's identity guard on every call).
`--okdisk-from-config` grants, in addition, exactly the numeric-IP `okdisk://` roots that
`config.json` holds when the daemon starts (folders the user already saved, e.g. with okphotosd;
read under the lock after strict ownership/mode checks; a root whose host is not numeric stays
ungranted and offline, logged). `make run BACKEND=c OKDISK='URI ... | config'` passes these
grants.

On macOS only, `OKPhotos.app` launches `okphotos-native` in its Mac-specific launch mode
(`--okdisk-mac-app`) together with a random 256-bit per-launch capability passed privately over an
inherited pipe (`--okdisk-roots-cap-fd N`, never in argv, environment, disk, or logs):

- Saved `okdisk://` roots in owner-owned, non-group/other-writable `STATE/config.json` are
  authorized automatically at startup (including numeric IPv4/IPv6 literals and well-validated
  DNS/mDNS hostnames such as `azero2.local` or `nas.home.arpa`; malformed/octal/hex shorthand IP
  forms like `0177.0.0.1`, `127.1`, `0x7f000001` are refused). CLI `--okdisk` and
  `--okdisk-from-config` policies remain numeric-IP-only.
- Plain HTTP `PUT /api/storage/roots` requests without the per-launch capability are still refused
  (`400 root_invalid` `not_authorized`) with zero outbound connections.
- When the local UI opened from **Open OKPhotos** submits `PUT /api/storage/roots` with the
  per-launch capability header (`X-OKPhotos-Roots-Cap`), only the requested roots that pass full
  validation and succeed in saving `config.json` become the daemon's active config-derived grants
  (failed saves leave grants unchanged; removed roots are revoked immediately).

Without a grant the daemon opens no network connection at all.

## Refused before any write (exit 1; 3 when locked; 2 usage)

- STATE/CACHE missing, not ours, group/other-writable, remote filesystem, nested.
- `config.json`: not one JSON object, a duplicate or unknown key (Go: `DisallowUnknownFields`),
  a missing or wrongly typed value, a value outside docs/API.md 10, version not 1, root paths not
  clean/absolute or overlapping each other, STATE or CACHE; bad `temp_dir`.
- Simultaneous pending journals: if both `STATE/snapshots/restore.json` and
  `STATE/catalog/rebuild/install.json` exist (or either cannot be examined), startup refuses
  under `STATE/lock` before touching either journal, `config.json` or the catalog.
- `STATE/snapshots/restore.json` that is not exactly okphotosd's journal shape, or that this
  daemon cannot complete with the strict checks below (it is never touched: start okphotosd).
  A valid journal is completed or undone under the lock first ("Restore").
- `STATE/catalog/rebuild/install.json` that is unreadable or in an uncertain state (never
  touched). A valid journal (the install of a rebuilt catalog is live; a journal is what a kill
  inside it left) is checked and installed or rejected under the lock before opening the
  catalog (`storage_rebuild_go_recover`).
- The catalog: not SQLite, not WAL, `quick_check` not ok, `schema_migrations` newer than the
  shipped migrations or with gaps / mismatched `name` or `sha256`, `user_version` mismatch, or
  no valid `library_id`.
- Older Go catalog upgrade (`native/go_migrate.c`, `go_catalog_upgrade`): runs only under
  `STATE/lock` after layout/config validation and pending journal recovery. Current-schema
  catalogs (including valid uncheckpointed WAL, verified read-only directly on the WAL stream
  with zero copy of the main database) are never rewritten by the upgrade check. An
  older catalog is validated read-only first (WAL mode, contiguous prefix of shipped migrations
  with exact `name` and `sha256`, matching `user_version`, valid `library_id`, `integrity_check`,
  `foreign_key_check`, structure check, no live/interrupted work in `ops`/`imports`/`verify_runs`/
  unstored assets, no `-wal`/`-shm`/`-journal` or leftover upgrade files), copied into a private
  0700 scratch directory beside `okphotos.db`, upgraded transactionally with the embedded
  `internal/catalog/migrations/*.sql`, verified, checkpointed (`TRUNCATE`), synced, preserves an
  independent private (0600) durable pre-upgrade rollback copy
  (`okphotos.db.replaced-v<cur>-<stamp>[-<k>]`, via `RENAME_NOREPLACE`, no hard link to the live
  catalog), and installed with atomic `renameat` + directory `fsync`. Any failure or unsupported
  layout leaves the original catalog untouched. Disposable staged snapshot copies use
  `go_catalog_upgrade_staged` instead, which runs the same checks and isolated migration but
  refuses `-wal`/`-shm` and omits `.replaced-*` rollback copies so `STATE/snapshots/` never
  accumulates stray files.
- `STATE/lock` held (okphotosd or another native daemon): the same `flock(LOCK_EX|LOCK_NB)` as
  `config.Lock`, so Go and C never write one library at once; the pid line is written like Go's.
- `--okdisk` with a non-numeric host (DNS/mDNS name) or a malformed URI (checked before touching
  STATE or the catalog); `--okdisk`, `--okdisk-from-config`, or macOS `--okdisk-mac-app` /
  `--okdisk-roots-cap-fd` without `--state` (usage); `--okdisk-roots-cap-fd` without
  `--okdisk-mac-app` (usage) or carrying an invalid capability (exit 1).

All checks are repeated under the lock. Writes after that: the catalog (WAL, `foreign_keys`,
`synchronous=FULL`, as `internal/sqlite`) by modules that serve the layout, `config.json` by the
roots/settings endpoints and `PUT /api/storage/temp`, markers on request, and the files of
okphotosd's own layout: `STATE/inbox/<import_id>/` (import), CACHE renditions and originals,
the temp directory (staging), originals and sidecars on the working/picked roots (storage
operations, local or authorized okdisk://), catalog backups to the backup root and shared
previews to the previews root (local or authorized okdisk://). An `okdisk://` root of an
endpoint the operator did not name with `--okdisk` is never contacted.

## What is served

- `/api/status` (its working/picked roots live, as `GET /api/storage/roots`), `/api/events`,
  `/api/jobs*`, the UI.
- Roots and settings (above).
- The library module's catalog routes (folders, assets, marks, keywords, collections, filters).
- Backup (`backup_go_layout`): `POST /api/backup/run`, `GET /api/backup`,
  `GET /api/backup/snapshots[?validate=1]` on the config.json backup root, local or okdisk://;
  okphotosd's snapshot format (`catalog/okphotos-<stamp>.db.gz`, `latest.json`, `backups` rows),
  staging in `<temp>/okphotos-native-backup`; retention from config.json; `GET /api/backup` reports
  the configured root path and its live state. An **okdisk://** backup root is used only when its
  endpoint is authorized (`--okdisk`) and its marker is this library's: the run of
  `backup.Service.backup` over OKDisk (`bk_run_backup_od`): repair (part names, a manifest that
  does not parse, names another library or a missing/resized snapshot), the empty-catalog guard,
  snapshot staged locally, `od_put` (no-clobber) of the snapshot, verified by the server's hash
  (a mismatch removes it), `latest.json` written last as Remove + Put (MarshalIndent bytes) and
  checked (hash read-back, both files listed with their sizes; removed again when the check
  fails), retention as `retain` (newest-of-day/week/month, protected current and newest verified,
  unverified kept snapshots read through gzip and removed when damaged, rows follow the listing),
  a last check; errors classified as `backup.classify` (offline -> `root_offline`, mismatch ->
  `hash_mismatch`, retryable/lost writes -> `io_error`, cancel -> `cancelled`). The listing and
  `validate=1` read the root over OKDisk (`od_walk`, `od_get`) as `ListRoot`/`ValidateRoot`
  (`error` is a string there). An unauthorized, missing-marker, foreign or unreachable okdisk root
  fails the job with `root_offline` before anything is staged; an unauthorized one is never
  contacted. A job result above 255 bytes is summarised (`pruned` becomes a count, as for a local
  root). `POST /api/backup/restore`: "Restore" below (local and authorized okdisk:// backup roots).
- Shared previews (`native/pv_publish.c`, `pv.h`; routed by `backup_handle` for a Go layout only;
  storage answers 1 for these two paths): `POST /api/storage/previews/build` (job
  `previews_build`, one at a time: 409 `job_running` with `job_id`; cancellable; rerunnable) and
  `POST /api/storage/previews/warm` on the config.json previews root, local or authorized
  okdisk://. Objects at `thumbnails|previews/<ab>/<sha64>.jpg` carry the APP15 `OKPREV` v1 marker
  of internal/sharedpreview/format.go (embedded on write after SOI/APP0, verified and stripped on
  read). Build: every supported non-trashed asset (okphotosd's SQL), both objects read (OKDisk:
  one `batch`), current ones skipped (marker sha/kind/edit_rev/version and payload hash), missing
  stale or corrupt ones republished from the CACHE renditions `thumbs|previews/ab/cd/<sha>-<rev>.jpg`
  after the asset is re-checked unchanged; OKDisk writes are `replace` (`od_replace_mem`, parent
  made on `missing`), local writes as `fsx.replaceLocal` (confined mkdir, `.<name>.part-x<8hex>`,
  fsync, destination and marker re-checked, rename over that exact path, fsync of the directory;
  modes from the daemon's umask 077, as okphotosd). A rendition missing from the CACHE is rendered
  from the original when `sharedpreview.CanGenerate` allows it (renderFallback: `rendition_render`,
  kept in the CACHE; the original found by `app_open_original`, see "Originals" below), so a cold
  CACHE publishes everything; a failed render is the asset's failure (skipped cleanly when the
  asset changed meanwhile); a rendition that cannot be generated (a TIFF scan, a RAW with a
  develop_reason) is counted in the job result (`unrendered`, the asset in `skipped`) and never
  faked. Result: okphotosd's `total, processed, ensured, skipped, failed`
  plus `published, current, unrendered` (and the first `errors` as far as 255 bytes allow).
  Warm: shared thumbnails only (one batch over OKDisk), verified and stripped into the CACHE
  (CACHE/tmp, fsync, rename, older revs dropped as cache.Writer); never reads originals; 200
  `{"ok":true}` no-op when the previews root is unset or offline (as okphotosd). Build with an
  unset, offline, foreign or unauthorized root: 503 `root_offline` (`root: "previews"`); an
  unauthorized root is never contacted. `pv_schedule(a, id)` (pv.h) queues an asset for
  publication (the internal job `previews_publish`, not listed by `GET /api/jobs`: not a Go kind, drains the queue; nothing is queued and no job runs while
  config.json has no previews root). The import calls it for every catalogued asset, also again
  for the rows a resumed import already catalogued (ingest `OnCommitted`); develop calls it for
  every asset whose edit a PUT or a paste changed (okphotosd `OnEditsSaved`).
- The storage engine (`storage_go_layout`, section "Storage" below): plan, plan items, apply,
  ops, ops retry, verify (quick/deep) and its repair plans, empty trash, cache and evict, temp
  (GET and PUT). `storage_recover` runs at start and resumes operations, okphotosd's included.
  The catalog rebuild (`/api/storage/rebuild[/install]`, st_rebuild_go.c) is served with or
  without a library (native/RECONCILE.md "Go library"); `/api/storage/roots*` are go_api.c's; `/api/storage/previews/{build,warm}` are left to the backup module.
- Import (`import_go_layout`, "Import" below): `/api/fs/list`, `/api/import/sources`, the
  scan, its items and `/img/scan/` thumbnails, `POST /api/import`, `POST /api/import/in-place`;
  `import_recover` resumes interrupted imports (okphotosd's too). `/api/import/upload` (native
  only) is `404 not_found`, as okphotosd answers an unknown path.
- The library module (`library_go_layout`) in full: the catalog routes, `/img/thumb`,
  `/img/preview` and `/img/embedded` from the CACHE and, on a miss, made from the original (as the
  Go Renditions hook; "Originals" below), and `POST /api/assets/duplicate` as storageapi
  DuplicateAssets: each source's original is copied while hashed into its own
  `STATE/inbox/d_<16 hex>/<file sha>.<ext>` (`.dup-*.part`, fsync, rename), checked against the
  catalog's size and file SHA-256, then one transaction inserts the rows (tier '', local_state
  `inbox`, file_sha256 the source's file, a new rendition sha256) and queues their store
  operations, which the storage engine runs. A source whose root is offline (and not on the SSD)
  is 503 `root_offline` with its root, a copy that does not match is 500; either leaves no row and
  no staged file. A staging directory whose import_id no asset has (a crash before the commit) is
  removed before the first library request after a start.
- Develop (`develop_go_layout`, "Develop" below): edits and their history, paste, sessions,
  render, histogram, wb-pick, presets, export presets, export.
- `backup_reconcile_check` runs (the backup module serves the layout); `backup_recover` (the
  native root's journal) never runs on a Go layout, `backup_go_recover` (okphotosd's journal,
  "Restore") does.

## Restore (native/bk_restore_go.[ch], backup.c bk_run_restore_go)

okphotosd's own journal, staging, lock and catalog identity (internal/backup/restore.go), and
okphotosd's live swap: the restore job installs the snapshot itself and the **same process, on
the same endpoint**, serves the restored catalog. No restart, by hand or hidden. The job ends
`done` with okphotosd's result (`snapshot`, `library_id`, `assets`, `verify_job_id`: the
reconcile's quick verify when both tier roots are online, else null); GET /api/backup carries
`last_restore` (`installed`, `rejected`, `failed`) and `restore_pending: null`. Any refusal or
failure ends the job `failed` with the catalog that was served still served; nothing is ever
reported as restored that is not.

How the catalog is replaced while the daemon runs (app.h "Live catalog maintenance",
native/live.c; the install of a rebuilt catalog over a present one runs through the same four
functions, RECONCILE.md "Go library"):

1. `app_maint_begin`: the writer gate closes (write requests 503 `unavailable`, "the catalog is
   being replaced (restore in progress)"; writer jobs are not submitted; the automatic worker -
   apply policy, prune, backup scheduler - runs inside that gate and stays out), the write
   requests in flight end (30 s at most), no other job of any kind may be queued or running (a
   writer job - import, storage, backup - is not waited for: `job_running`; anything else is
   given 30 s) and no other thread can submit one; then the reader gate closes and the requests
   that read the catalog end (new ones get 503). Static files, `GET /api/events` and
   `/api/jobs...` stay served, so the UI follows the job.
2. okphotosd's journal is written; `app_maint_catalog_close` checkpoints the WAL into the file
   and closes the one connection. `a->tier_mu` and `a->mu` stay held until a catalog is open
   again, so no thread ever sees a closed handle.
3. `backup_go_install_live` is the start-up recovery below, on the same journal: the staged copy
   re-checked, the previous catalog kept by a hard link, the copy renamed over `okphotos.db`,
   the install completed (rows, reconcile flag, config.json through the daemon's own store).
   Every file state is one a start of this daemon or of okphotosd resolves; a crash is
   completed or undone there. The journal STAYS until step 4 has the restored catalog open.
4. `app_maint_catalog_open` opens the file in place with every check of a start
   (`go_catalog_open`); then `backup_go_install_commit` removes the journal and the staging;
   `backup_reconcile_check`; `app_maint_end`: import scans and develop sessions are dropped,
   `import_recover` and `storage_recover` run on the new catalog (the reconcile verify starts),
   the scheduler's bookkeeping restarts from the restore (lastTry = now), the gates open, and
   `assets`/`folders` (reason `restore`), `settings`, `cache`, `plan` and `backup` events are
   published.

**Rollback (catalog and settings together).** An install that cannot be completed in step 3,
or whose catalog does not open in step 4, is undone at once by the same process, as okphotosd's
Restore rolls back: first config.json and the daemon's own copy of it are put back exactly as
they were when the install began (`keep_settings: false` and unset root paths are written while
completing, so a failure after that point would otherwise leave the previous catalog under the
snapshot's settings), then the journal is removed, then the previous catalog takes the name
`okphotos.db` again in one rename (on a new install the installed file is removed: no library
again). The order makes every kill in between a state a start serves: journal still there - the
start completes the restore, with the snapshot's settings again; journal gone, the restored
catalog still in place - an installed restore under the kept settings, the previous catalog
beside it as `okphotos.db.replaced-*`; never a journal over the previous catalog (which
okphotosd's Recover would "complete"). The job ends `failed` (`io_error` or `snapshot_invalid`),
`last_restore` is `failed`, and the previous catalog - the same file - is served again.

If no catalog can be opened at the end (the restored one and the previous one both refuse), or
the journal cannot be removed, the job fails, every gate stays closed (503 for everything but
static files, events and jobs) and the journal stays for the next start: fail closed, never a
guess.

- `POST /api/backup/restore {root, snapshot, replace, keep_settings}` as storageapi postRestore:
  `replace` needed (409 `library_exists`), `keep_settings` defaults to true, a name that is not a
  snapshot's 404 `snapshot_not_found`, a writer job 409 `job_running`. `root`: the configured
  backup root (its path, or absent); any other path answers by its marker as `backup.OpenRoot`
  with this library: missing 404 `fs_not_found`, no marker 409 `marker_missing`, another library
  or role 409 `root_foreign` (`roles: ["backup"]`), unreadable 503 `root_offline`; another backup
  root of this library 400 (only the configured one is read). An okdisk:// backup root is
  restored from when the operator authorized its endpoint (`--okdisk`, "Backup" above); an
  unauthorized, missing-marker, foreign or unreachable one answers 503 `root_offline` and an
  unauthorized one is never contacted. The root must hold the snapshot (404
  `snapshot_not_found`) before the job starts.
- A new install (no catalog in STATE, "library": null): `root` is required and names the backup
  root, a local directory or an authorized okdisk:// root whose marker is a backup marker of
  ANY library (`backup.OpenRoot(path, "")`: missing 404 `fs_not_found`, no marker 409
  `marker_missing`, another role 409 `root_foreign`, unreadable 503 `root_offline`); `replace`
  is not needed. `GET /api/backup/snapshots?root=` (and `validate=1`) lists that root the same
  way. The snapshot's library_id must be the marker's; the journal has `"replaced": ""`;
  STATE/catalog is made 0700; the staged copy is moved in, completed (the snapshot's working,
  picked and backup root paths go to config.json where unset, its settings unless
  `keep_settings`), the backup root restored from is recorded when none was configured, and the
  library exists from then on, in the same process (import, storage and the scheduler start as
  after `PUT /api/storage/roots`). A STATE that has folders but no catalog (`config_only`) is
  such an install too: the backup root must still be named (the configured one is not restored
  from unasked), the folders config.json already holds are KEPT (the snapshot's fill only unset
  ones; the catalog's copies follow config.json) and a kept folder is this library's root only
  if its marker says so (else offline: no marker is written, nothing is adopted). An okdisk://
  root the snapshot records is written to config.json like any path, but its endpoint is not
  authorized by that: it stays offline and is never contacted until the operator starts the
  daemon with `--okdisk` for it or `--okdisk-from-config`. A new-install journal a crash left with the staged copy still
  beside it is undone at the next start, as okphotosd's Recover undoes it (no library; restore
  again); once the copy had moved in, the start completes it.
- The job: candidates as Restore (the manifest's snapshot, then the others newest first; or the
  one named), each checked into `STATE/snapshots/restore-<name without .gz>` (okphotosd's
  staging path; MkdirAll 0700; leftovers `restore-*` cleared first): SHA-256 against the
  manifest or the catalog's row, gunzip (CRC, length), integrity_check, the library_id of the
  backup root's marker = this catalog's (catalog identity; another library's snapshot is skipped
  as okphotosd skips it, `snapshot_invalid` when named), exactly the shipped schema_migrations,
  no work in progress (`app_live_work`), left in WAL with no -wal/-shm. **An older snapshot**
  (its `schema_migrations` a contiguous prefix of the shipped ones) is migrated, as okphotosd's
  catalog.Open migrates the staged copy: only after the hash, integrity_check and library checks
  above passed, on the closed standalone staged copy, by `go_catalog_upgrade_staged`
  (native/go_migrate.c: its own read-only checks of the older schema - names and SHA-256 of every
  recorded migration, `user_version`, structure, foreign keys, no work in progress -, the
  migration on a private 0700 scratch copy beside it, verified and renamed over the staged
  file without creating a rollback copy in `STATE/snapshots/`). The migrated copy is then
  checked again (integrity_check, exactly the shipped
  migrations, the same library_id, no work in progress, its asset count) and re-hashed for the
  journal; the snapshot file on the backup root is never touched and its `backups` row keeps the
  file's own `schema_version`. There is no other way an older snapshot is accepted (no fallback
  when the upgrade refuses it): a newer or foreign schema, or an older copy
  `go_catalog_upgrade_staged` refuses, is `snapshot_invalid`. A schema or work-in-progress
  refusal stops the job. From an okdisk
  root the file is first downloaded to `STATE/snapshots/restore-<name>` (`od_get_fd`: verified
  against the server's hash, every call guarded by the root's marker), compared with the
  manifest's or the catalog row's SHA-256 and size, then read back through the same checks.
  Then the live maintenance above and okphotosd's journal
  `STATE/snapshots/restore.json` ({staged, catalog, replaced, snapshot{Name, At, Path, SHA256,
  Size, Schema, Assets, State}, library_id, keep_settings}, MarshalIndent bytes, AtomicWrite)
  with one member okphotosd ignores: `native` (format `okphotos-native-staged-restore`, the
  staged copy's SHA-256, size, time).
- The install (`backup_go_install_live` in the job; `backup_go_recover` at a start, main.c
  go_prepare, STATE/lock held, config.json read, before the catalog opens - for a journal a
  crash left): the journal is read strictly (exact members and types, paths re-resolved
  into STATE/snapshots/restore-*, STATE/catalog/okphotos.db and okphotos.db.replaced-*; anything
  else: the daemon does not start and nothing is touched).
  - Staged here (`native`) and the copy present: re-checked (private regular file, one link,
    recorded SHA-256 and size, go_catalog_open's checks: WAL, quick_check, shipped migrations,
    library_id = the journal's, asset count, no work in progress); the current catalog must be
    the journal's library and close cleanly (`PRAGMA wal_checkpoint(TRUNCATE)` verified to return
    `busy=0, log=0, checkpointed=0`, and neither `-wal` nor `-shm` remaining after close; if an
    external reader holds the WAL, the swap is refused and the previous catalog is reattached).
    Then it is kept by a **hard link** `okphotos.db.replaced-<stamp>` and the staged copy is
    renamed over
    `okphotos.db` (fsync of both directories): the catalog file exists at every instant, and
    every state in between is one okphotosd's Recover reads correctly. A copy that fails is
    never installed (the staged copy and the journal go, `last_restore` "rejected"); staged
    here but the copy gone before the swap: nothing happened ("failed"), never completed on the
    catalog it was to replace.
  - Otherwise Recover's rules (also for okphotosd's own journal): staged copy present or
    catalog gone: undo (the previous catalog back, the staged copy removed); else complete:
    the catalog strictly opened and of the journal's library, then finishInstall in one
    transaction (no `local` backups rows, the snapshot's row `ok` with Path "", the reconcile
    flag `{"snapshot","restored_at"}`), applyConfig through `go_store_update` (unset
    working/picked/backup roots from the snapshot's catalog copies; with keep_settings false
    the snapshot's settings object when it validates whole here, else the current settings and
    a warning; invalid root paths left as they are, warned) and the catalog copies of
    config.json (syncCatalogConfig). Then the journal and `restore-*` go, and config.json is
    read again. No journal: `restore-*` leftovers removed, and an `okphotos.db.replaced-*` that
    is a second link of the catalog itself removed.
  - Then the usual start: `backup_reconcile_check` records the baseline, storage holds its
    actions and starts the quick verify of both tier roots (as okphotosd at its start).
- okphotosd started instead of this daemon reads the same journal: a staged (not yet
  installed) restore is undone (its copy removed, the catalog unchanged: run the restore again);
  an install interrupted after the rename is completed by either daemon.
- A catalog moved aside by okphotosd's own interrupted swap (no `okphotos.db`, a journal,
  `okphotos.db.replaced-*`): the native start reads the layout without a catalog, recovers the
  journal under the lock (undo: the catalog back; or complete) and reads the layout again, so
  the library is served - never "no library" over a catalog that exists.
- Limits: a snapshot of a NEWER catalog schema or of another history is refused (update
  OKPhotos, or restore it with the okphotosd that wrote it); an older one must be a clean prefix
  with no work in progress; snapshots with work in progress are refused; only the configured
  backup root is read (a local directory or an authorized okdisk:// root), or on a new install
  the root the request names; STATE must support hard links (the previous catalog is kept by
  one). A restore waits for no job: `409 job_running` while a writer job or the reconcile verify
  of the last restore runs. After a kill inside a live install, starting okphotosd instead of
  this daemon undoes a restore whose staged copy is still there (run it again) and completes one
  whose copy had moved in.

## Automatic work (native/policy.[ch])

okphotosd's storage apply policy (`apply.policy` `manual` / `scheduled` at `apply.at` / `idle`
after `apply.idle_minutes`) and backup scheduler (`backup.schedule.mode` `off` / `daily` /
`interval`, `after_apply`), read from config.json at every evaluation; the last attempt comes
from the catalog's newest backups row, so a switch between the daemons neither repeats nor
forgets a backup. Work starts only through storage's and backup's own job paths, inside the
writer gate (`app_writes_begin`): a restore or the install of a rebuilt catalog holds all of it
until the new catalog is served (the scheduler then counts from the restore). A library whose config.json says `daily` gets its missed backup at the first
start of either daemon; tests that want none set `"mode": "off"` and `"policy": "manual"`.
`native/tests/state_policy.sh` tests it on a fake clock.

## Originals (native/md_original.c)

`app_open_original` of a Go library follows okphotosd's develop.CacheSource: the inbox copy of an
asset not stored yet (its store operation's name, else `<import_id>/<sha>.<ext>`; size checked),
else the SSD copy `CACHE/originals/ab/cd/<file sha>.<ext>` (size checked), else the file fetched
once from a tier root that holds it, the caller's first: a local working/picked directory (opened
confined, marker checked) or an authorized okdisk:// root (OKDisk client, server-guarded
identity), read front to back with the storage engine's `st_t_fetch_fd`, and used only when its
length and SHA-256 are the catalog's. Everything is keyed by the file hash
(`coalesce(file_sha256, sha256)`: a duplicate's or virtual copy's file, never its rendition
sha256) and judged against the rows holding that file (copy_of NULL); a hash no row holds is never
served. With room under `originals_cap_bytes` the verified file becomes the SSD copy (temp
`.md-*.tmp` 0600 in its directory, fsync, rename without replacing, then the originals kind
trimmed to its cap); with cap 0 (okphotosd's default, "on demand only") it is an unlinked private
file on the cache disk, nothing left behind. A wrong-size SSD copy is replaced only while it is
still that file; a symlink is never followed. Concurrent readers of one file share one fetch.
a->mu is held only for the catalog lookup, never across a read of a root or the network. Errors:
`-ENOENT` (nothing holds it), `-EHOSTDOWN` (root offline, foreign or unauthorized: never
contacted), `-EBADMSG` (the copy is not the catalog's file). No catalog row is changed.

## Storage (native/storage.c, st_*.c)

The same engine as for a native root, on okphotosd's directories and with okphotosd's rules:

| | native root | Go library |
|---|---|---|
| inbox | ROOT/inbox | STATE/inbox (`<import_id>/<sha>.<ext>`, never created) |
| cache | ROOT/cache | CACHE (`<kind>/ab/cd/<name>`; no `cache_entries` rows: okphotosd's index is in memory, disk is the truth) |
| staging | ROOT/cache/tmp | `<temp>/okphotos-native-st-*` (the Go temp choice; CACHE/tmp is created when it is the default, as okphotosd does); removed at start |
| roots | catalog settings, confined to ROOT/originals | config.json, live (`app_root_get`): local directories by marker, okdisk:// roots of an authorized endpoint (`--okdisk`) by marker over OKDisk; any other okdisk root is offline and never contacted |
| settings | catalog copy `config` | config.json (`go_store`) |
| `PUT /api/storage/temp` | catalog `native.temp_dir` | config.json `temp_dir` through `go_store_update` (ValidateTempDirPath + CheckTempDir; a refusal writes nothing) |

- **The operation runner** (`storage_ops`, one at a time) is started by `storage_kick` after an
  operation is committed (import hand-off, retry, duplicates, the reopened writer gate, start).
  A kick that finds a runner there is recorded, and the runner gives its slot up only after a
  look that found nothing with no kick recorded since (one lock for both, `st_runner_idle`): an
  operation queued while a runner is ending is run by that runner's next look or by a new
  runner, never left for a later request. It looks again once for any number of kicks, never
  retries in the same job what it could not move, and a stop of the daemon or a closed writer
  gate starts nothing.
- **Tier roots** go through one handle (`st_tier.c`): a confined local directory (st_fs.c) or an
  OKDisk client of this library's identity (`od_*`, every call guarded by the server). Over
  OKDisk the server stages uploads privately (no `.part` names), publishes without replacing,
  verification asks the server's hash (fsx.Hash), downloads are checked against the server's
  SHA-256, free space is unsupported. Errors map like `fsx.Classify`: offline (offline, stalled,
  protocol, missing or foreign marker) -> the operation is `blocked` (last_error
  `root_offline`), retryable -> `retrying` with backoff, permanent -> `failed`. Neither `a->mu`
  nor `a->tier_mu` is held across a call on an okdisk root (no import writes there).
- **Operations** keep okphotosd's rows so either daemon resumes the other's: the same kinds,
  steps, `src`/`dst` conventions (store: `inbox`, `<import_id>/<sha>.<ext>`), and `ops.detail`
  as `internal/storage` opDetail (`wrote`, `renamed`, `prev_sidecar_rev`, `committed`: a release
  needs the catalog to record the copy at `dst`). As okphotosd: an operation that is no longer
  wanted before it wrote anything ends `skipped`; a store's `mkdir` follows `want_path`; the
  commit points also move virtual copies; move/trash record `stored_path` with the rename; a
  copy this operation wrote that verifies wrong (or vanished) is quarantined into the trash and
  written again; a store whose copy was lost before `unpin` is taken back; `unpin` makes the
  inbox copy the cache copy when the originals cap has room (rename, or copy + fsync + rename +
  remove across filesystems), else removes it; promote/demote `local` fetches the source into
  the cache (hash checked) when no local copy exists, and the cap is applied at the end of the
  copy phase (`local_state` follows); assets are hashed as `coalesce(file_sha256, sha256)`.
- **Empty trash** keeps every trashed file a catalog row or a live operation still names (a
  photo restored from the trash whose move back has not run, a live operation, a virtual copy).
- **Adopt repairs**: a misplaced photo (its file found elsewhere on a tier root) is re-pointed
  when the file hashes to it, as okphotosd's repoint (catalog only: tier, stored_path, sidecar
  state; no renditions). `st_cat.no_insert` keeps the cataloguer from ever adding a row here:
  other bytes fail the operation `not_implemented`, a duplicate of another photo is left alone
  (done). A plan whose adopt items include unknown files (new photos) is refused whole (503
  `unavailable`, owner okphotosd, nothing applied); okphotosd's own adopt operation for an
  unknown file fails `not_implemented` and is never run here.
- **Not done** (explicit errors, never invented success): adding photos from unknown files
  (above; the catalog rebuild builds a NEW catalog instead, RECONCILE.md "Go library"), the
  previews endpoints (the backup module's). A rename_sidecar refused for
  good fails the operation (okphotosd instead finishes it and leaves a sidecar_put to the plan).
- `app_open_original` never fetches from an okdisk tier (a request thread): only the SSD copy is
  used, else `-ENOTSUP`; an offline tier without SSD copy is `-EHOSTDOWN`.

## Import (okphotosd's contract: internal/ingest, STORAGE.md 4, 6, 8.1, 13; API.md 7)

Code: `native/im_go.c` (sources, settings, add in place), `native/im_gorun.c` (the import job),
branches in `import.c`/`im_scan.c`; the native `--root` flow is unchanged.

- **Sources**: any readable local directory, never written. The source path and everything
  below it is opened from `/` one component at a time with `O_NOFOLLOW` (`O_NOATIME` where
  allowed): a symlink anywhere in it is `403 fs_denied` (okphotosd follows one in the path),
  symlinks below are skipped. Refused (`409 source_in_state`): inside STATE, CACHE, the temp
  directory (native addition), the backup or previews root. The walk skips STATE, CACHE, temp
  and, unless the source is inside a root, every local storage root (by device and inode), and
  dot names (counted as ignored). Hashing as `HashAuto` (sources up to 4 GiB). A source in a
  local working/picked root reports `in_root`. `/api/fs/list` and `/api/import/sources` are
  Go's (any directory, symlinks listed by their target; cards and drives from
  `/proc/self/mountinfo` below `/run/media`, `/media`, `/mnt`, home, the last 5 sources).
- **Import**: Go's import ids (`i_NNNNN`), plan rows and per-file states pending → copied →
  inserted → stored: copy to `STATE/inbox/<id>/tmp/<idx>.part` while hashing, fsync, duplicate
  check (an earlier file of the import or a non-trashed asset), row `copied` with the hash,
  rename to `STATE/inbox/<id>/<sha>.<ext>` (`inboxExt` of the source name), fsync of the
  directory; first decode of the inbox file, rev-0 thumbnail and preview (and the embedded JPEG
  when its cache cap is not 0) written to `CACHE/<kind>/ab/cd/` through `CACHE/tmp` (0600 files,
  0700 directories); the asset row exactly as `Tx.InsertAsset` writes an import's (`tier` '',
  `local_state` inbox, `want_tier` working, `want_path`, `source_path`, `import_id`, `meta_rev`
  0; a re-import of bytes only in Trash gets a derived key and seeded renditions); the
  hand-off: `storage_queue_store_locked` (st_ops.c) + `storage_kick`, with the op's `src` kept as
  the import's inbox name, and a new store op when only an ended one exists (Go's
  `insertStore`); then `stored`. RAW+JPEG stacking, collision names, damaged files and the job
  result are Go's. The compat differential checks every decided column against okphotosd.
- **Resume** (every run, also after okphotosd stopped): `tmp/` emptied, a `copied` row whose
  inbox file is missing goes back to pending, inbox files no row accounts for are removed; the
  queued files are finished first.
- **Inbox high-water mark**: `cache.inbox_min_free_bytes` of config.json (read live; 20 GB when
  not positive): before each copy the free space of STATE minus the file must stay above it;
  else the import pauses (job message `inbox_paused`, `import` event `inbox_paused: true`) until
  the store operations drain the inbox, and a file that does not fit an empty inbox fails
  `no_space`. The store operations of the storage engine (above) drain it.
- **Cancel** (`POST /api/jobs/{id}/cancel`) ends the import for good (pending → cancelled, the
  files already in the inbox are catalogued and handed off, import `cancelled`); a daemon stop
  leaves it running for the next start of either daemon.
- **Add in place** on a local working/picked root (both online when `tier` is null): every file
  but sidecars, dot names and part files; places the catalog or a live operation accounts for,
  and bytes of an asset, are `known`; each new file is read once (into `CACHE/originals` when the
  originals cap has room: `local_state` cached; the native daemon never evicts to make room), its
  sidecar applied as stored (R5; unusable ones reported), a picked file without one flagged pick
  with `meta_rev` 1 (R4), keywords, the edit and its history entry, the stack partner. An
  authorized `okdisk://` tier root (`--okdisk`, its marker this library's) is read through the
  OKDisk client the same way (streamed walk, one verified download per new file into CACHE/tmp,
  nothing written on the root; `native/tests/state_inplace_okdisk.sh`); an okdisk root without a
  grant is offline and never contacted.
- **Events**: `import` (Go's `ImportData` shape), `assets` (reason import), `folders`.
- **Limits**: the job result is the final progress message (at most 255 bytes: counts only,
  with `truncated`, when longer). The RAW decode runs in process (no `okphotoctl` child, no
  rendered previews for small embedded JPEGs: Go's `Render` hook). Scan files are probed one by
  one (Go uses workers).

## Develop (okphotosd's internal/develop; API.md 6)

Code: `native/develop.c` (routes, edits, paste, presets), `native/dev_session.c` (originals,
sessions, bases), `native/dev_export.c` (export, export presets), `native/dev_db.c`. The same
handlers as for a native root; what differs in a Go layout:

- **Originals** are read where okphotosd's `develop.CacheSource` finds them: an asset not stored
  yet (file tier '') from okphotosd's inbox copy `STATE/inbox/<import_id>/<sha>.<ext>` (the
  master's import for a virtual copy; a regular file of the catalogued size, opened below
  STATE/inbox without following a symlink); otherwise `app_open_original` (the config.json tier
  root checked live, then `CACHE/originals/ab/cd/<sha>.<ext>`). Missing everywhere, an offline
  or foreign root (-EHOSTDOWN) and an okdisk:// tier `app_open_original` does not fetch
  (-ENOTSUP) are all `503 root_offline` with the role (`RootOfflineError`'s message); an
  unreadable file is `503 io_error`; never a stand-in image. A base already built stays usable
  while its root is away, as in okphotosd.
- **Saved edits** (a changed PUT edit or paste): the catalog rows exactly as `catalog.PutEdit`
  (`edit_json`, `edit_updated_at`, `edit_rev` and `meta_rev` + 1, an `edit_history` row), the
  `assets` event (reason edit), then okphotosd's `EditsChanged` and `OnEditsSaved`:
  `storage_publish_plan` (the sync plan with its `sidecar_put` items is recomputed and a `plan`
  event sent if it changed; computed on the request thread, concurrent savers coalesce, Go
  debounces 200 ms) and `pv_schedule(a, id)` per asset (shared previews; publishes the CACHE
  renditions of the new edit_rev, which only the library module renders).
- **Presets and export presets**: the `presets` table and the `export.presets` settings row, as
  okphotosd (both daemons read each other's).
- **Export destination**: any absolute directory outside STATE, CACHE and the local
  working/picked/backup roots of config.json (Go's `exclude`, same 400 `dest` message), plus the
  temp directory and the previews root (native additions). The folder is created and opened
  one component at a time from `/` (symlinks are followed, as Go's `MkdirAll`); before a
  component is created and at the end, the directory and every directory above it (walking
  `..`, so whatever symlink or bind mount led there) is compared by device and inode with the
  excluded ones: a destination reaching into the library is 400 and nothing is created there.
  Outputs are written into that directory fd (hidden `.okp-export-*.part`, published with
  `linkat` for suffix/skip, `renameat` only for `replace`), so a later path change cannot
  redirect them. Created folders get `0777 &^ umask`, files `0666 &^ umask`, with the umask the
  process started with (okphotosd's `ExportDirMode`/`ExportFileMode`; main.c then sets 077).
  A native root keeps its `ROOT/export` confinement.
- **Temporary response files** (frames over the host's memory limit) are unnamed `O_TMPFILE`s in
  the temp directory, else in CACHE (the default CACHE/tmp may not exist yet).
- **Not done**: proxies (CACHE/proxies, `.okpx`) are neither read nor written; okdisk:// originals
  are read only through `app_open_original` (from the SSD copy until it fetches them); edited
  renditions are not rendered here (the library module's `/img/`), so a shared preview of a new
  edit_rev is published only once its CACHE rendition exists (`unrendered` otherwise).

## Integration hooks (for the module owners)

- A module serves the layout once it defines `const int <module>_go_layout = 1;` (weak in
  main.c: `library`, `develop`, `import`, `storage`, `backup`); then main.c asks it for every
  path and runs its recovery. `backup`, `storage`, `import`, `library` and `develop` all do.
- Use `app_dir_path` / `app_path` / `app_open_in(a, APP_DIR_CACHE|TEMP|INBOX|STATE|BACKUP, rel,
  want)` instead of `a->root + "cache/..."` (a->root is NULL here); CACHE has the same
  `<kind>/ab/cd/<name>` entries as ROOT/cache. `APP_DIR_ORIGINALS`/`EXPORT` are NULL in a Go
  layout.
- Roots by role (app.h): `app_root_get(a, role, &r)` (live state, path, resolved dir, why),
  `app_root_dirfd(a, role)` (local online root), `app_root_okdisk(a, role, err, cap)` (an
  `od_client` with this library's identity for an authorized okdisk root),
  `app_settings_json(a, &json)` (config.json settings). `app_tier_root` is live too and returns
  `APP_TIER_UNSUPPORTED` for okdisk tiers (use `app_root_okdisk`); `app_tier_rel` is native only.
  `app_open_original` (same signature in both layouts) finds an original in a Go library from the
  inbox, the SSD copy, or a local or authorized okdisk:// tier root, verified ("Originals" above);
  develop and export read originals only through it.
- `a->config_path` must not be written directly: `go_store_update` (go_config.h) is the one
  writer (validation, atomic write, catalog mirror).
- Still okphotosd's: adopting unknown files as new photos into the served catalog, the
  `rebuild-catalog` command line, restoring a snapshot of a newer catalog schema.

## Tests

- `native/tests/go_first.sh` (in `make native-check`, no Go): the first start on a new STATE (modes,
  `config.json` bytes and reserve), the `no_library` gate and write guards, `config_only`, library
  creation (catalog, markers, inbox, copies), restart, an existing library's marked folders (config
  only), refusals that write nothing (unknown STATE content, half catalog, older catalog, nested,
  no `--cache`, locked), okphotosd flag spellings, okdisk grants (`--okdisk-from-config`; an
  ungranted or request-named endpoint gets no connection, counted by a listener on 127.0.0.1).
- `tests/backend/launch.sh` (`make test-backend-launch`, opt-in, Go + SDK): `make run BACKEND=c|go`
  on one STATE: C first -> Go -> C, Go first -> C -> Go, Go `config_only` -> C creates -> Go; C
  launches with a trapped `go` shim.
- `native/tests/state.sh` (in `make native-check`, no Go): Go-shaped trees, every refusal leaves
  the tree byte for byte unchanged, shared lock both ways, 503 gating, native `--root` intact.
- `native/tests/state_develop.sh` (in `make native-check`, no Go): DNGs imported by native onto a
  Go-shaped tree; develop from the working root and from STATE/inbox, 503 root_offline for an
  offline root; a saved edit (rows, history, `assets` and `plan` events, the sidecar plan applied
  to the `.okp`, the shared thumbnail republished), paste, presets, export presets; export
  outside the library (modes from the start umask, suffix/skip never clobber, STATE/CACHE/temp/
  every root refused also through a symlink, a symlink to another folder followed, fs_not_dir);
  everything persists over a restart; STATE gets only catalog, jobs and inbox changes.
- `native/compat/state/develop.sh` (opt-in, real Go): okphotosd makes a library and imports two
  DNGs; native develops, edits, pastes, saves a preset and an export preset, applies the sidecar
  plan and exports; okphotosd reopens it and sees the same edits, history and presets, no
  sidecar left to write, develops and exports the edited photo (same geometry as native's).
- `native/tests/go_config.sh` (in `make native-check`, no Go): settings and roots through HTTP,
  config.json bytes against the MarshalIndent form, catalog copies, refusals that change nothing,
  live offline/foreign states, markers only with `create_markers`, okdisk unauthorized (never
  contacted) and authorized (marker created over OKDisk, probe) against a private OKDisk v1
  fixture on 127.0.0.1, backup to the backup root and a restore without replace refused,
  restart, damaged config.json refused.
- `native/tests/state_media.sh` (in `make native-check`, no Go): `/img/thumb|preview|embedded`
  of generated DNGs and JPEGs with a cold CACHE from local tier roots (cap 0: nothing left on the
  SSD; cap > 0: the verified SSD copy kept and reused, also while the root is offline), an inbox
  asset, a duplicate row and a virtual copy (file_sha256 identity), a root copy that does not
  match (never served or cached), a wrong-size SSD copy replaced, a symlink never followed,
  offline roots 503 with their role; duplicates staged, stored by the storage engine, refused
  without a trace (offline, mismatch), an uncommitted staging directory removed at start; the
  previews build rendering from originals; an authorized okdisk:// working root read once and
  verified, an unauthorized one never contacted.
- `native/tests/state_import.sh` (in `make native-check`, no Go): the import contract above on
  Go-shaped trees (refusals, fs/list, sources from a test mountinfo, scan, the inbox files,
  catalog rows and store operations held by an offline working root, renditions, duplicates and
  the trash rule, collisions, damaged files, crash points with resume, the inbox mark: pause,
  stop, cancel, no_space; add in place with sidecars, the pick rule, the SSD copy, the okdisk
  refusal); then the held stores run end to end (bytes in the working root, a foreign file at a
  destination never overwritten); the shared previews published after an import.
- `native/compat/state/import.sh` (opt-in, real Go): native imports (working root offline) and
  okphotosd stores and finishes them (one interrupted at a crash point), okphotosd's import
  killed at the inbox mark is finished by native; native's storage engine stores okphotosd's
  queued import and its own, okphotosd reopens and sees every asset stored; a differential of
  every decided catalog column of an import and of an add in place done by each daemon.
- `native/tests/state_backup_previews.sh` (in `make native-check`, no Go): backups to an
  authorized okdisk backup root on the OKDisk v1 fixture (snapshot, latest.json bytes and hashes,
  rows, listing and validate over OKDisk, same-day and damaged-snapshot retention, a bad manifest
  repaired), unauthorized/missing-marker/foreign okdisk roots fail `root_offline` without a write
  (unauthorized: no request at all); previews build to a local and an okdisk previews root (markers
  checked by an independent python reader, reruns skip current objects, edit_rev changes and
  corrupt objects republish, missing renditions reported), warm, request validation, 409, and a
  cancelled build (hooks binary, `PV_TEST_DELAY_MS`).
- `native/compat/okdisk/backup_previews.sh` (opt-in, real Go okdisk-dav built from the OKDisk
  repository's tracked sources as run.sh does, and real okphotosd): okphotosd makes and imports a
  library; native moves backup and previews to okdisk folders, backs up and publishes; a Go
  checker (fsx.FetchBatch + sharedpreview.UnwrapJPEG) accepts every native object; okphotosd lists
  and validates native's snapshot as its latest, finds every shared object current and warms a
  thumbnail from it.
- `native/compat/state/roundtrip.sh` (opt-in, real Go; or `OKPHOTOS_COMPAT_GO=1` with state.sh):
  okphotosd makes a library and imports, native reopens it, verifies files/catalog, changes
  marks/keywords/collections/folders, okphotosd reopens and sees them, and back; then native
  changes settings and the picked root (with its marker) and backs up; okphotosd starts on that
  config.json, sees them, lists the snapshot and rewrites config.json byte for byte the same;
  locks both ways; integrity and foreign keys checked.
- `native/tests/go_migrate.sh` (in `make native-check`, no Go; with `OKPHOTOSD=...` also runs
  real Go reopen and first-open WAL crash recovery): upgrades real generated v1/v2/v3 Go catalogs
  under `--state` (verifying durable 0600 `.replaced-v*` pre-upgrade rollback copies), verifies
  zero-copy current-schema WAL startup checks (including 0500 read-only dir proof), tests direct
  `go_catalog_upgrade` (live, keeps rollback copy) vs `go_catalog_upgrade_staged` (staged
  snapshots, zero rollback copies), fail-closed refusals (tampered/future/corrupt/dirty-WAL/
  interrupted-work/simultaneous journals/bad `--okdisk`/unsupported config/held lock), and
  HOOKS_BIN fault & crash points.
- `native/tests/live_restore_wal.sh` (in `make native-check`, no Go): verifies live restore
  refuses when an external SQLite reader blocks `PRAGMA wal_checkpoint(TRUNCATE)` or leaves
  `-wal`/`-shm` files beside the catalog after close (reattaching the previous catalog in the
  same process with old data and settings intact), and succeeds live once the reader releases.
- `native/tests/state_rebuild.sh` (in `make native-check`, no Go): the catalog rebuild of a Go
  library (RECONCILE.md "Go library"): lost catalog, lost STATE, replace installed live (job
  `done`, same pid and endpoint, previous catalog kept, reads and writes at once), partial
  candidates (never over a catalog; without one only with `accept_partial`), a candidate with
  no unread count, tampered candidates, a new catalog that does not open (the kept one put
  back), kills at every install step both in the running daemon and while the next start
  completes it, a journal refused when the catalog changed, okdisk:// roots on the OKDisk
  fixture. Opt-in with Go: `native/compat/state/rebuild.sh` (okphotosd's own rebuild as the
  oracle, okphotosd reopens the live-installed catalog) and `native/compat/okdisk/rebuild.sh`
  (the same on a real OKDisk server, `OKDISK_SERVER=go` or `OKDISK_SERVER=c`).
- `native/tests/state_restore_safety.sh` (in `make native-check`, no Go): a snapshot of an older
  catalog schema restored live (migrated on the staged copy after its checks; older snapshots of
  another library or with work in progress and a newer-schema snapshot refused with nothing
  staged); a restore failing after config.json took the snapshot's settings (catalog and
  settings back in the same process; kills inside that undo; a new install left without a
  library); okphotosd's moved-aside catalog recovered and served; a restore into a STATE with
  folders but no catalog (folders kept, not adopted; an inherited okdisk:// root never
  contacted until the operator authorizes it).
- `native/tests/state_storage.sh` (in `make native-check`, no Go): the storage engine on
  Go-shaped trees with inbox assets as okphotosd's ingest leaves them: store (queued by ingest or
  by recovery), promote, demote, move, trash and empty trash, deep verify, retry, cache and temp
  (config.json only) on local roots and on authorized okdisk roots of the python OKDisk fixture
  (files checked on the fixture; no `.part` name sent); an unauthorized okdisk root never
  contacted, an authorized one without marker blocking until it has one; SIGKILL at steps
  (`OKPHOTOS_STORAGE_KILL_AT`, HOOKS_BIN) and a release row left by okphotosd resumed; catalog
  integrity, foreign keys and live_ops counters. `STATE_STORAGE_XDEV=DIR` (another filesystem)
  adds CACHE across filesystems (inbox -> cache copy, fetch staged in temp).
- `native/tests/state_store_drain.sh` (in `make native-check`, no Go): the wake-up of the
  operation runner. Imports of several files one after the other: every store operation runs
  without a later request (watched in the catalog file only). With HOOKS_BIN
  (`OKPHOTOS_TEST_RUNNER_TRACE`) a `storage_ops` job is kept at each point of its end (nothing
  found, its function returning, its slot torn down) while an import queues two operations:
  they run, once each. Operations blocked by an offline root or failed for good are not run
  again by kicks and the runner stays ended; a stop with a kick pending runs nothing more (they
  run at the next start); manual policy: no batch; a restore is refused (`job_running`) while a
  runner is at any of those points, and a staged one starts no runner.
- `native/compat/okdisk/tiers.sh` (opt-in, real Go and a real OKDisk server built from OKDisk's
  tracked sources as `native/compat/okdisk/run.sh` does): okphotosd makes a library with
  okdisk:// working and picked roots and imports while the server is away; native resumes
  okphotosd's blocked stores, promotes (one original fetched from okdisk into the cache),
  demotes, moves, trashes, empties the trash, imports two more photos itself (stored on the
  server) and deep-verifies; files read back over plain DAV; okphotosd reopens it: empty plan,
  its deep verify finds nothing, no failed operation.
- `native/compat/okdisk/run.sh` (opt-in, real OKDisk server): the `od_*` client of this
  checkout against okdisk-dav (`OD_CLIENT_REV=worktree`, the default; no pinned commit).

- `native/compat/state/restore.sh` (opt-in, real Go, HOOKS_BIN): two okphotosd libraries;
  wrong-library roots and snapshots refused before staging; the live restore (job `done`, same
  pid and endpoint, catalog, replaced, rows, reconcile flag and verify, config.json bytes);
  inside the install (journal members, paths, WAL copy, requests refused); okphotosd and native
  reopen; keep_settings false; power loss at 40/41 (staging) and 42-45 (install) restarted by
  native or okphotosd; a tampered copy rejected; a malformed journal stops the start untouched;
  a new install; and a snapshot written by an OLDER okphotosd (built from this repository's
  history, the commit before the newest migration; `OKPHOTOSD_OLD=/path` or `=skip`) of a
  library the current okphotosd then migrated: restored live by native, no restart, reopened by
  the current okphotosd with no conversion.
- `native/compat/state/adopt.sh` (opt-in, real Go): a misplaced photo of an okphotosd library
  re-pointed by native, a plan with a new photo refused whole, other bytes never re-pointed or
  added; okphotosd's own verify then finds nothing missing or misplaced.

Opt-in runs need `GO=/abs/go` (with `GOPROXY=off GOTOOLCHAIN=local`), `BIN` (and `HOOKS_BIN`
for import.sh); every server listens on 127.0.0.1 only, all state is under `build/`.
