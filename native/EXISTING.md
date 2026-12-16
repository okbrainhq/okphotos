# Serving an existing Go library (no migration)

```
okphotos-native --state DIR [--cache DIR] [--temp DIR] [--okdisk URI]... [--okdisk-from-config]
                [--port N] [--log-requests]
```

(okphotosd's spellings work too: `-state DIR`, `--state=DIR`, `--log-requests=true`; the one
launch line for both daemons is `make run BACKEND=go|c STATE=... CACHE=... PORT=... [OKDISK=...]`,
README.md "Running either backend")

serves the library of the Go daemon (`okphotosd --state ... --cache ...`) **in place**: the same
directories, the same catalog file, the same lock, the same `config.json`. Nothing is migrated,
copied, converted or rewritten at start; no marker is added unless an operator asks for it
(`PUT /api/storage/roots` with `create_markers`); the schema is never touched. `--root` (a
native root) is unchanged and exclusive with these flags; `init` refuses them. Code:
`native/go_layout.[ch]` (checks), `native/go_config.[ch]` (config.json, roots, okdisk),
`native/go_api.c` (roots and settings endpoints), `native/main.c` (`go_prepare`, dispatch),
`native/common.c` (shared path and root helpers), `native/app.h` ("Layouts", roots by role); the
modules that serve it: storage (`st_tier.c`: local and okdisk:// tier roots), import
(`im_go.c`, `im_gorun.c`), backup (`backup.c`, local and okdisk:// backup root), shared
previews (`pv_publish.c`) and develop (`develop.c`, `dev_*.c`: edits, presets, export). OkCore SDK 0.4.1 (native/README.md "SDK").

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
  `/api/import/sources`, `/api/storage/cache|temp`, `/api/dev/chart`, backup snapshots/restore,
  rebuild) answer `503 unavailable` here (use okphotosd for a restore into an empty STATE).
  The probe is `409 no_library`. A `STATE/catalog/` with anything but `okphotos.db` is refused.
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
`--okdisk-from-config` grants, in addition, exactly the okdisk:// roots that `config.json` holds
when the daemon starts (folders the user already saved, e.g. with okphotosd; read under the lock;
a root without a numeric host stays ungranted and offline, logged). `make run BACKEND=c
OKDISK='URI ... | config'` passes these grants.
Any other okdisk root is reported offline (`okdisk endpoint not authorized ...`) and never
contacted; a PUT naming one is refused (`400 root_invalid` `not_authorized`), so a request can
never point the daemon at a new network destination. Without a grant the daemon opens no
network connection at all.

## Refused before any write (exit 1; 3 when locked; 2 usage)

- STATE/CACHE missing, not ours, group/other-writable, remote filesystem, nested.
- `config.json`: not one JSON object, a duplicate or unknown key (Go: `DisallowUnknownFields`),
  a missing or wrongly typed value, a value outside docs/API.md 10, version not 1, root paths not
  clean/absolute or overlapping each other, STATE or CACHE; bad `temp_dir`.
- `STATE/snapshots/restore.json` that is not exactly okphotosd's journal shape, or that this
  daemon cannot complete with the strict checks below (it is never touched: start okphotosd).
  A valid journal is completed or undone under the lock first ("Restore").
- The catalog: not SQLite, not WAL, `quick_check` not ok, `schema_migrations` not exactly the
  shipped migrations (older, newer, gap, other sha256), `user_version` different, no valid
  `library_id`. An older Go catalog must be opened by its okphotosd release first.
- `STATE/lock` held (okphotosd or another native daemon): the same `flock(LOCK_EX|LOCK_NB)` as
  `config.Lock`, so Go and C never write one library at once; the pid line is written like Go's.
- `--okdisk` with a DNS name or a malformed URI; `--okdisk` without `--state` (usage).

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
  root). `POST /api/backup/restore`: "Restore" below.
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
  `POST /api/storage/rebuild[/install]` stays okphotosd's (503); `/api/storage/roots*` are
  go_api.c's; `/api/storage/previews/{build,warm}` are left to the backup module.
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
- Everything else answers `503 unavailable` (never 404, never a write): rebuild.
  `backup_reconcile_check` runs (the backup module serves the layout); `backup_recover` (the
  native root's journal) never runs on a Go layout, `backup_go_recover` (okphotosd's journal,
  "Restore") does.

## Restore (native/bk_restore_go.[ch], backup.c bk_run_restore_go)

okphotosd's own journal, staging, lock and catalog identity (internal/backup/restore.go); the
catalog this daemon serves is never swapped while it runs, so the install waits for the next
start. A staged restore is never reported as a success: the job ends **failed** with the error
`restart_required` and no result (the shared UI shows "Catalog restored" for any `done` restore
job; here it shows that nothing was replaced, with the message "restart OkPhotos on the C backend
to install it ... starting the Go backend instead discards it"). GET /api/backup carries
`restore_pending` (`restart_required: true`) until the restart and `last_restore`
(`installed`, `rejected`, `failed`) after it. While it is staged every write answers 503 and the
automatic worker ("Automatic work" below) starts nothing: no apply, no prune, no backup, no row
in the catalog that is about to be replaced.

- `POST /api/backup/restore {root, snapshot, replace, keep_settings}` as storageapi postRestore:
  `replace` needed (409 `library_exists`), `keep_settings` defaults to true, a name that is not a
  snapshot's 404 `snapshot_not_found`, a writer job 409 `job_running`. `root`: the configured
  backup root (its path, or absent); any other path answers by its marker as `backup.OpenRoot`
  with this library: missing 404 `fs_not_found`, no marker 409 `marker_missing`, another library
  or role 409 `root_foreign` (`roles: ["backup"]`), unreadable 503 `root_offline`; another backup
  root of this library 400 (only the configured one is read). An okdisk:// backup root: 501
  `not_implemented` (okphotosd restores from it).
- The job: candidates as Restore (the manifest's snapshot, then the others newest first; or the
  one named), each checked into `STATE/snapshots/restore-<name without .gz>` (okphotosd's
  staging path; MkdirAll 0700; leftovers `restore-*` cleared first): SHA-256 against the
  manifest or the catalog's row, gunzip (CRC, length), integrity_check, the library_id of the
  backup root's marker = this catalog's (catalog identity; another library's snapshot is skipped
  as okphotosd skips it, `snapshot_invalid` when named), exactly this catalog's
  schema_migrations and user_version, no work in progress (`app_live_work`), left in WAL with no
  -wal/-shm. A schema or work-in-progress refusal stops the job (an older snapshot is not what
  okphotosd would restore). Then the writer gate (as a native root's restore: write requests
  503, writer jobs refused, in-flight writes drained) and okphotosd's journal
  `STATE/snapshots/restore.json` ({staged, catalog, replaced, snapshot{Name, At, Path, SHA256,
  Size, Schema, Assets, State}, library_id, keep_settings}, MarshalIndent bytes, AtomicWrite)
  with one member okphotosd ignores: `native` (format `okphotos-native-staged-restore`, the
  staged copy's SHA-256, size, time).
- At start (`backup_go_recover`, main.c go_prepare, STATE/lock held, config.json read, before
  the catalog opens): the journal is read strictly (exact members and types, paths re-resolved
  into STATE/snapshots/restore-*, STATE/catalog/okphotos.db and okphotos.db.replaced-*; anything
  else: the daemon does not start and nothing is touched).
  - Staged here (`native`) and the copy present: re-checked (private regular file, one link,
    recorded SHA-256 and size, go_catalog_open's checks: WAL, quick_check, shipped migrations,
    library_id = the journal's, asset count, no work in progress); the current catalog must be
    the journal's library and close cleanly (WAL checkpointed, no -wal/-shm left). Then it is
    kept by a **hard link** `okphotos.db.replaced-<stamp>` and the staged copy is renamed over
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
- Limits: never migrates (an older or newer snapshot schema: restore with okphotosd); snapshots
  with work in progress refused; only the configured local backup root; a catalog moved aside by
  okphotosd's own interrupted swap (no `okphotos.db`) stops the native start before recovery
  (go_layout's catalog check): okphotosd finishes it; STATE must support hard links; the
  install needs a restart of THIS daemon (`make run BACKEND=c` again on the same STATE/CACHE):
  until then the UI shows the restore job as not done, and switching to okphotosd first drops
  the staged restore (the catalog and the backup are untouched; restore again from either
  daemon).

## Automatic work (native/policy.[ch])

okphotosd's storage apply policy (`apply.policy` `manual` / `scheduled` at `apply.at` / `idle`
after `apply.idle_minutes`) and backup scheduler (`backup.schedule.mode` `off` / `daily` /
`interval`, `after_apply`), read from config.json at every evaluation; the last attempt comes
from the catalog's newest backups row, so a switch between the daemons neither repeats nor
forgets a backup. Work starts only through storage's and backup's own job paths, inside the
writer gate (`app_writes_begin`): a restore or rebuild being staged, or staged, holds all of it
until the restart. A library whose config.json says `daily` gets its missed backup at the first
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
  (above), rebuild and its install (503: a rebuild catalogues every file as a new photo, which
  only okphotosd's cataloguer does for its library), the previews endpoints (the backup
  module's). A rename_sidecar refused for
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
- Still okphotosd's: catalog rebuild, adopting unknown files as new photos, restore from an
  okdisk:// backup root or of another schema, every migration.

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
  wrong-library roots and snapshots refused before staging; staging (journal members, paths,
  WAL copy, writes refused); okphotosd restarting undoes it; native restarting installs it
  (catalog, replaced, rows, reconcile flag and verify, config.json bytes); okphotosd and native
  reopen; keep_settings false; power loss at 40/41 (staging) and 42-45 (install) restarted by
  native or okphotosd; a tampered copy rejected; a malformed journal stops the start untouched.
- `native/compat/state/adopt.sh` (opt-in, real Go): a misplaced photo of an okphotosd library
  re-pointed by native, a plan with a new photo refused whole, other bytes never re-pointed or
  added; okphotosd's own verify then finds nothing missing or misplaced.

Opt-in runs need `GO=/abs/go` (with `GOPROXY=off GOTOOLCHAIN=local`), `BIN` (and `HOOKS_BIN`
for import.sh); every server listens on 127.0.0.1 only, all state is under `build/`.
