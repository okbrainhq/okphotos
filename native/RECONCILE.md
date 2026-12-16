# Native reconcile: adopt, sidecars, catalog rebuild

The native storage engine's port of `internal/reconcile` (catalogue.go, verify.go `checkSidecar`,
rebuild.go) and `internal/server/storageapi/rebuild.go`, as docs/API.md 8.6 and 8.8 and
docs/STORAGE.md 9 and 11 describe them. Tests: `native/tests/reconcile.sh` (run by
`make native-check`).

| File | What |
|---|---|
| `st_sidecar.[ch]` | `ParseSidecar` + `validMarks`, `readSidecar`, `metaFor`, `applySidecar`, `setKeywords`, `staleSidecarRev` |
| `st_adopt.[ch]` | the cataloguer: read a file once, describe it, record it in place (`insertDescribed`, `repoint`, `adoptFile`) |
| `st_ops.c` | the `adopt` operation (`check`, `adopt`) of repair plans |
| `st_verify.c` | `checkSidecar`, newer sidecars taken over after a restore, unknown-file rules |
| `st_rebuild.[ch]`, `st_rebuild_install.c` | `POST /api/storage/rebuild`, `/rebuild/install`, and the start-up install hook |
| `st_rebuild_go.c`, `st_rebuild_int.h` | the same for a Go library (`--state`): roots (local, okdisk://), candidate, live install and its recovery at start ("Go library" below) |

## Safety rules (all of them)

- Nothing here writes, renames or removes a file on a tier root. The only files written are
  renditions in `ROOT/cache` and the rebuild's files in `ROOT/state/catalog/rebuild/`.
- Identity is the SHA-256 of the file's bytes (`coalesce(file_sha256, sha256)`; the storage engine's
  asset loader now uses the same, as Go's `loadAsset`). A file whose bytes a catalogued asset
  already has is a duplicate: never catalogued twice, left on the root. A misplaced asset is
  re-pointed only to a file that hashes to it; a file with its name and size but other bytes is
  catalogued as its own asset (as Go does) and the asset stays recorded where it was.
- The file is checked to be the one that was hashed (inode, size, mtime) under `a->tier_mu` right
  before the transaction that records it; a file that changed is retried later.
- Anything that cannot be judged (an I/O error, a symbolic link, an unreadable sidecar) records
  nothing and is retried or reported; it is never taken as "absent" or "no sidecar".
- Sidecars are only read here: one that does not parse, is of a newer version or describes other
  bytes is reported (`invalid`, `newer_version`, `other_file`, `unreadable`) and not used.

## Adopt (repair kind of a verify plan)

`check`: a misplaced asset must still be recorded at the operation's `dst` and not be in the trash,
else the operation is skipped; when a copy of its size is back at `dst`, it is skipped (nothing is
re-pointed). An unknown file has nothing to check.

`adopt` (`st_cat_adopt`): `known` (already recorded there), `repointed`, `duplicate` (done, no
asset), `added`; the catalog change and the end of the operation are ONE transaction, so a replay
after a crash finds the file `known`. `empty` fails `bad_request`, a case-insensitive name clash
fails `dest_exists`, other bytes than a misplaced asset's are never re-pointed, a file that is gone
fails `source_missing`. A new row gets the sidecar's marks as stored (R5), keywords, edit (compacted,
as the one entry of its history, label `From sidecar`), `imported_at` and, when the file has none,
the capture time; without a usable sidecar the defaults, and a file in the picked root gets `pick`
(meta_rev 1, so the plan writes its sidecar). RAW+JPEG pairs of a folder are stacked, RAW on top.
Metadata and renditions come from the import's first decode (`im_describe`).

Verify (as Go): unknown files at the top of a root and empty files get no repair (with a
`detail`); names with a segment starting with `.` are ignored; a sidecar with no original beside it
is an `unknown` finding without repair, left in place.

## Sidecar reconcile (verify)

For each intact copy (`checkSidecar`): when `sidecar_rev_stored == meta_rev`, a sidecar of that
revision must be there exactly when the metadata is not all default; otherwise a `sidecar_stale`
finding (its `dst` is the sidecar, `detail` says why) and `sidecar_rev_stored` is set so that the
normal plan rewrites or removes it. A pending `sidecar_put` is not a finding. After a restore
(`restore.reconcile_needed`, both tier roots verified), a sidecar newer than the row is taken into
the catalog (`applySidecar`) and counted in `sidecars_applied`. Each decision is applied at the end
of the walk, in one transaction, only to a row still as the walk saw it.

## Rebuild

`POST /api/storage/rebuild {working?, picked?}` (default: the configured roots). Native roots must
be `ROOT/originals/<sub>` (`400 root_invalid`, `reason` `outside_root`/`not_absolute`/`overlap`),
carry the marker of their role (`409 marker_missing`) of this library (`409 root_foreign`), and be
online (`503 root_offline`). `409 job_running` beside any storage job, import, backup, restore or
rebuild. The job (`catalog_rebuild`) lists both roots, reads every original once (hash, sidecar,
first decode; renditions written then), and builds `state/catalog/rebuild/candidate.db` with one
asset per SHA-256, the copy chosen and names de-clashed (`-2`) as Go does. The candidate's schema is
copied from the running catalog (checked equal; `schema_migrations` and `user_version` copied);
settings: `library_id`, `root.working`, `root.picked`, and `root.backup`/`config` when set. A root
that cannot be listed to the end, or loses its marker, fails the job; a cancelled or failed job
leaves no candidate. The complete candidate is recorded in `rebuild.json` (id, paths, SHA-256,
size, assets); the whole report (Go's keys and order) is `report.json`. The job's result is the
report; over 1 MiB its lists are cut and `"truncated"` gives their full counts.

`POST /api/storage/rebuild/install {rebuild_id, replace}`: `404 rebuild_not_found`, `409
library_exists` without `"replace": true`. As a restore, the running catalog is never swapped: the
job closes the writer gate, refuses when a writer job runs, checks the candidate again (size,
SHA-256, `integrity_check`, `library_id`) and writes `install.json` (phase `staged`); writes are
then refused until the restart. The result is `{"rebuild_id", "library_id", "assets",
"replaced": null, "staged": true, "restart_required": true}`.

### Start-up hook (integration)

`storage_rebuild_recover(app *)` (st_rebuild.h) must be called by main.c right after
`backup_recover`, with `a->db == NULL`; non-zero means do not start. It checks a staged candidate
again (a failure renames the journal `install.rejected-<stamp>.json` and keeps the catalog), moves
`okphotos.db` (with `-wal`/`-shm`) to `okphotos.db.replaced-<stamp>` and the candidate into place
(no replacing rename, fsyncs), completing an interrupted install forward; any other state stops the
start without touching anything. main.c calls it (after `backup_recover`); a daemon without
the call would answer install with `501 not_implemented` and stage nothing. When a restore
journal (`state/snapshots/restore.json`) and an install journal are both present, main.c
installs neither and does not start (logged; nothing is touched): the user removes the one
not wanted with the daemon stopped.

## Go library (`--state`; `st_rebuild_go.c`)

The same two endpoints and job (`st_rebuild.c`) on okphotosd's layout, served with or without a
library (main.c routes them to the storage module before the library exists), plus
`GET /api/storage/rebuild` (a native addition; okphotosd answers 405): the complete candidate with
its whole report, an install journal a kill left (`install_pending`), and how the last install
ended. Tests:
`native/tests/state_rebuild.sh`, opt-in `native/compat/state/rebuild.sh` and
`native/compat/okdisk/rebuild.sh` (okphotosd's own `rebuild-catalog` is the oracle: report and rows
equal; okphotosd reopens the result with no conversion).

**Roots.** `working`/`picked` default to config.json's (the authority; it outlives the catalog).
A local root is a clean absolute path outside STATE and CACHE (`400 root_invalid`: `not_absolute`,
`inside_state`, `overlap`) whose marker `.okphotos/root.json` names the role; an `okdisk://` root
is used only when the operator authorized its endpoint (`--okdisk`, `--okdisk-from-config`), else
`503 root_offline` without a connection. The library is the catalog's when there is one, else the
one both markers name (`409 marker_missing`, `409 root_foreign`). An okdisk root is read through a
client carrying the marker's identity, so the server guards every call; every download is checked
against the server's length and SHA-256; an original is fetched once into an unlinked private
file of the temp directory. Nothing on a root is written, renamed or removed.

**Candidate.** `STATE/catalog/rebuild/candidate.db`, made as okphotosd makes a catalog
(`app_go_new_catalog`: every shipped migration, WAL, `library_id`), the settings copies of
config.json with the tier paths given, rows by `im_go_insert_asset` (Tx.InsertAsset column for
column) from the import's first decode (`im_go_describe`: renditions and embedded JPEGs in CACHE),
sidecar marks/keywords/edit as `metaFor`, RAW+JPEG stacks, one asset per SHA-256 with the copy in
the tier its flag asks for, `-2` names. The closed file is private (0600), checkpointed (no `-wal`)
and synced; `rebuild.json` (okphotosd's fields plus `sha256`, `size`, `assets`, `unread`) is written
last. `unread` counts files that could not be read or catalogued (the candidate is then *partial*;
a file at the top of a root or an empty file is not one). A `rebuild.json` with no `unread`, or one
that is not a whole number >= 0, is never taken for a complete scan (`GET /api/storage/rebuild`
shows `unread: null`, `complete: false`). A root that goes offline, a cancel or a
failure leaves no candidate. A job result over 1 MiB has its lists cut (`truncated` gives the
counts); `report.json` is always whole. A candidate okphotosd built (no `sha256`) is not installed
by this daemon (`404 rebuild_not_found`); okphotosd can install either.

**Install** `POST /api/storage/rebuild/install {rebuild_id, replace, accept_partial}` is always
explicit (`rebuild_id` of the candidate that was shown; `accept_partial` is a native addition) and
always done by the running daemon: same process, same endpoint, no restart. It re-checks the file
(private, size, SHA-256, `integrity_check`, WAL header, `library_id`, photo count) and that both
roots are online as this library's (`root_offline`/`root_foreign` otherwise). What is never
installed: an unfinished candidate (no `rebuild.json`: `404 rebuild_not_found`), a damaged or
changed one (`snapshot_invalid`), and by default a partial one - `409 conflict`, `reason:
"partial_scan"`, `unread` (null when the candidate records no count) - even when there is no
catalog at all.

- *No catalog* (lost): the writer gate is closed, the candidate is renamed to
  `catalog/okphotos.db` with `RENAME_NOREPLACE` (one atomic step; a kill before it leaves the
  candidate, after it the library) and opened exactly as at start (`app_go_install_library`; a
  file the open refuses is moved back); config.json gets the two tier paths, the modules start,
  `assets`/`folders`/`settings` events are published. The job ends `done` with okphotosd's result
  (`replaced: null`). A partial candidate is installed here only with `"accept_partial": true`
  (nothing is replaced; the report names what is missing, the job logs a warning). Nothing else
  makes a catalog: a lost catalog is never replaced by an empty or new one unasked.
- *A catalog exists*: only with `"replace": true` (`409 library_exists`), a complete scan
  (`accept_partial` does not apply), the configured roots, the same library and schema, and not
  an empty candidate over a catalog with photos. The job then replaces the catalog live
  (app.h "Live catalog maintenance", the path a restore takes, EXISTING.md "Restore"):
  1. `app_maint_begin`: no write request, no other job of any kind, no reading request (they
     answer 503 `unavailable`, "catalog rebuild in progress"; static files, events and jobs stay
     served). The job fails `job_running` with nothing changed when a writer job (import,
     storage, backup) is queued or running, or when requests or other jobs do not end in 30 s;
  2. `catalog_state` (a digest of the rows and revisions the user's work leaves: photos,
     folders, collections, keywords, edits, imports, operations, backups) is recorded in
     `install.json` (`staged`), and `app_maint_catalog_close` checkpoints and closes the catalog;
  3. the install a start runs on that journal (`rbgo_recover`, shared with
     `storage_rebuild_go_recover`): the candidate and the catalog are checked again (the shipped
     schema, the library, `catalog_state` unchanged), the previous catalog is kept as
     `okphotos.db.replaced-<stamp>` by a hard link (there is a whole catalog at every instant; a
     filesystem without hard links rejects the install) and the candidate renamed over
     `okphotos.db`; the journal goes, `last-install.json` says `installed`;
  4. `app_maint_catalog_open` opens the new catalog with the start's checks, config.json's
     copies are written into it, and `app_maint_end` restarts the modules on it and publishes
     `assets`/`folders` (reason `restore`), `settings`, cache, plan and a `root` event per root.
  The job ends `done` with okphotosd's result, `replaced` naming the kept file. A candidate the
  re-check refuses leaves the catalog untouched and served (`install.rejected-<stamp>.json`,
  `last-install.json` `rejected`, job `failed` `snapshot_invalid`). A new catalog that does not
  open is taken out again: its side files removed, the kept previous catalog renamed back over
  it in one step, reopened and served by the same process (job `failed`; the candidate is gone -
  rebuild again). If neither opens, or the file state is not certain, nothing is served until a
  restart (503), whose recovery reads the journal: never a guess, never another catalog.
- *A kill inside the install* leaves the journal. The next start of THIS daemon
  (`storage_rebuild_go_recover`, under STATE/lock, after any restore journal, before the catalog
  is opened) completes it from any point, after checking the candidate again, the shipped schema,
  and that `catalog_state` is unchanged: okphotosd knows nothing of the journal, so if it served
  the library in between and anything changed, the install is refused and the catalog stays
  (`install.rejected-<stamp>.json`, `last-install.json` `rejected`). Any other combination of
  files stops the start with nothing touched. While such a journal is pending
  `GET /api/storage/rebuild` shows `install_pending` and another install answers `409 conflict`.

**Rollback** is the kept file: with the daemon stopped, move `okphotos.db.replaced-<stamp>` back to
`okphotos.db` (no `-wal` is beside either). Originals, sidecars, CACHE renditions and STATE/inbox
are never deleted by a rebuild or an install.

**Limits.** A catalog that is present but damaged is refused at start before any endpoint exists:
with the daemon stopped rename it to `okphotos.db.replaced-<anything>` (kept, never opened) and
rebuild as for a lost catalog. No `rebuild-catalog` command line. The install waits for no job
(`job_running`: try again when the import, storage or backup job ended). A new catalog holds
what the roots and sidecars say: collections, saved filters, unapplied marks and whatever else
only the replaced catalog recorded are gone from the served catalog (they stay in the kept
`okphotos.db.replaced-*`), which is why `replace` must be asked for. No SSD copy of the originals
read (`local_state` `none`, as the native root's rebuild). A symbolic link or special file on a
local root is skipped silently (as fsx's Walk), not listed.

**Integration.** main.c: `app_go_new_catalog` / `app_go_install_library` (go_setup.h; the library
creation uses them too, and a restore into an empty STATE can: check the file, close the writer
gate, call `app_go_install_library`), the rebuild routes before the library exists, and
`storage_rebuild_go_recover` in `go_prepare` after `backup_go_recover`. go_layout.c: `go_select`
accepts `rebuild/` and `okphotos.db.replaced-*` in a catalog-less `STATE/catalog`. The live
replace of an OPEN catalog is the one shared path of app.h (`app_maint_begin`,
`app_maint_catalog_close`, `app_maint_catalog_open`, `app_maint_end`; native/live.c): the restore
and the rebuild install both use it, each under its own journal (`snapshots/restore.json`,
`catalog/rebuild/install.json`; at a start a restore journal is handled first, and a restore
installed first changes `catalog_state`, so a rebuild journal left beside it is then refused; both
pending at once stops the start).

Exact commands (from the repository root; all data generated under `build/`):

```
make native-check                                    # includes native/tests/state_rebuild.sh
B=$PWD/build/okphotos-native H=$PWD/build/native/okphotos-native-hooks
BIN=$B HOOKS_BIN=$H bash native/tests/state_rebuild.sh
GOPROXY=off GOTOOLCHAIN=local make daemon            # build/okphotosd: the oracle of the next one
BIN=$B HOOKS_BIN=$H bash native/compat/state/rebuild.sh
```

## Differences from Go (known)

- No SSD cache copy of an adopted or rebuilt original (`local_state` `none`): files are read in
  place, once.
- A rebuild job's result over 1 MiB has its lists cut (the full report is `report.json`).
- A native root's (`--root`) install is staged and needs a restart (and the hook above);
  `replaced` is known only then (logged). A Go library's (`--state`) install is live.
- `accept_partial` (install) and `unread` (report, `rebuild.json`, `GET /api/storage/rebuild`) are
  native additions; okphotosd installs any complete candidate file it finds.
- Go's case-insensitive JSON keys are matched ASCII-only; a sidecar string with `\u0000` or
  invalid UTF-8 is `invalid` (Go would accept it).
- `native/tests/storage.sh` checks the Go contracts: install without `rebuild_id` 400, of an
  unknown candidate 404, a rebuild 202 and its job `done`; adopt applies are covered by
  `native/tests/reconcile.sh`, which also restarts into a staged install and checks the
  restore/install conflict.
