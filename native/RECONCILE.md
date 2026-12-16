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
report when it fits OkCore's 255-byte message, else its counts with `"truncated": true`.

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

## Differences from Go (known)

- No SSD cache copy of an adopted or rebuilt original (`local_state` `none`): files are read in
  place, once.
- A rebuild job's result over 255 bytes is summarised (the full report is `report.json`).
- The install needs a restart (and the hook above); `replaced` is known only then (logged).
- Go's case-insensitive JSON keys are matched ASCII-only; a sidecar string with `\u0000` or
  invalid UTF-8 is `invalid` (Go would accept it).
- `native/tests/storage.sh` checks the Go contracts: install without `rebuild_id` 400, of an
  unknown candidate 404, a rebuild 202 and its job `done`; adopt applies are covered by
  `native/tests/reconcile.sh`, which also restarts into a staged install and checks the
  restore/install conflict.
