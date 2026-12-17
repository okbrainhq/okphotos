# Native OkPhotos daemon (Linux and macOS, C, OkCore 0.4)

`build/okphotos-native` is the Go-free OkPhotos daemon: one C program on the
OkCore host (consumed only as a binary SDK), linked with `libokphoto`, the system SQLite,
zlib, libcurl and POSIX threads (plus Metal/Foundation frameworks on macOS when `METAL=1`).
It is opt-in on Linux (`make build`, `make test`, `make ci`, the Go `okphotosd`, and the OkCore
pilot `pilot/` are unchanged); on macOS, plain `make build` and `make macos-app` also bundle
`build/okphotos-native` alongside `build/okphotosd` in `build/OKPhotos.app` (defaulting to Go;
explicit `make build BACKEND=go` skips it). The root `Makefile` only includes `native/native.mk`
and, after it, `native/dist.mk` (which remains Linux x86_64 only).

```
make native                  # build/okphotos-native
make native-init ROOT=DIR    # create a NEW native root at DIR (DIR must not exist)
make native-run [NATIVE_PORT=N]   # fresh root under build/native/run/, served; first line is the URL
make native-check            # native/tests/*.sh with BIN=... HOOKS_BIN=..., from the repo root; no-op if unchanged
make native-dist             # build/okphotos-native-linux-x86_64.tar.gz (+ .sha256): the Go-free package
make native-dist-check       # package twice (byte-identical), then smoke-test a fresh relocated extraction
```

None of these runs Go, npm or the network (checked with a logging `go` shim first on `PATH` and
as `GO`: zero calls for a cold `native-check` and for `native-dist-check`).

The program: `okphotos-native --root DIR [--port N]` prints `http://127.0.0.1:PORT/` as its
first stdout line (port 0 = any). `okphotos-native init --root DIR`, `okphotos-native --version`.
Exit statuses: 0 ok (also after SIGINT/SIGTERM), 1 failure, 2 usage, 3 root locked.

## SDK

`NATIVE_SDK` (and `OKCORE_SDK`) defaults to the vendored in-tree OkCore 0.4.2 SDK at
`third_party/okcore/<os>-<arch>/` (never a sibling `../okcore/build/sdk` or a stale
`build/okcore-*` directory). All four platforms (`darwin-arm64`, `darwin-x86_64`, `linux-x86_64`,
and `linux-aarch64`) are vendored from OkCore 0.4.2 (`77381a9`); the Linux SDKs were cross-built
with Zig cc 0.14.1 targeting `gnu.2.28` glibc (not musl). See `third_party/okcore/README.md` for
pinned digests and refresh instructions.

Every build verifies the SDK through `third_party/okcore/verify-sdk.sh` **before** executing
anything from the SDK (`bin/ok-embed`, `bin/ok-sdk`) or compiling/linking `libokcore.a`:

1. Checks that the SHA-256 of `<SDK>/SHA256SUMS` equals the per-platform pin in
   `third_party/okcore/sdk.mk` (or an explicit `NATIVE_SDK_SHA256` / `OKCORE_SDK_SHA256` override;
   empty or malformed is refused).
2. Verifies every file in the SDK byte-for-byte against `SHA256SUMS` (no missing, modified,
   unlisted/spurious files, empty directories, or symlinks), plus executable bits on `bin/ok-embed`
   and `bin/ok-sdk`, `VERSION` 0.4+, required headers (`include/ok/jobs.h`), and matching `HOST`.

Explicit local SDK overrides remain supported (including on unshipped or custom platforms):

```
SHA=$( (sha256sum < /path/to/okcore-sdk/SHA256SUMS 2>/dev/null || shasum -a 256 < /path/to/okcore-sdk/SHA256SUMS) | cut -c1-64 )
make build BACKEND=c OKCORE_SDK=/path/to/okcore-sdk NATIVE_SDK_SHA256="$SHA"
make native-check NATIVE_SDK=/path/to/okcore-sdk NATIVE_SDK_SHA256="$SHA"
```

The package's
`NOTICES` records the same hash. `main.c` refuses to compile against an older `<ok/ok.h>`. The 0.3 API used: `ok_config.write_handler` and
`.max_upload` (POST/PUT/PATCH/DELETE), `ok_req_body_fd`/`ok_req_body_size`, `ok_res_sse`, and
`<ok/jobs.h>` (`ok_jobs_new/free/json/cancel/subscribe`).

libcurl >= 7.85 is required (`pkg-config libcurl` on Linux; `pkg-config` if installed, else macOS
system `curl-config`, checked with the SDK): the OKDisk v1 client
`native/od_*.c` (native/OKDISK.md) used for operator-authorized `okdisk://` roots of a Go
library (native/EXISTING.md). On Linux the package needs `libcurl.so.4` from the system; on macOS
`build/okphotos-native` links only system libraries (`/usr/lib/libsqlite3.dylib`, `libz`, `libcurl`,
`libSystem`, Metal/Foundation).

## Root

This section is the native root (`--root`). An existing library of the Go daemon is served in
place with `--state DIR [--cache DIR] [--temp DIR] [--okdisk URI]...` instead (exclusive with
`--root`; nothing is converted - only a catalog of an older release is upgraded, under the
library's lock; restore and catalog rebuild are installed live): native/EXISTING.md,
native/RECONCILE.md.

```
ROOT/OKPHOTOS-NATIVE-v1        marker: "okphotos-native-root v1", "library_id <32 hex>", "created_at <TS>"
ROOT/state/lock                flock, one daemon per root (pid inside, informational)
ROOT/state/catalog/okphotos.db the production catalog: every internal/catalog/migrations file,
                               applied as catalog.Migrate does (same schema_migrations rows,
                               sha256, user_version), WAL, settings.library_id = the marker's
ROOT/cache/ temp/ originals/ export/ inbox/ backup/
```

`init` refuses an existing path, builds under `DIR.partial.<pid>` and renames it into place
without replacing anything. Serving refuses a root that is not private (owner only, mode
`go-rwx`), contains a symlink at any of these paths, lacks a directory, has another marker, or a
catalog whose `library_id` differs from the marker, records an edited migration or a newer
schema. Missing migrations are applied on start.

## Layout and module contract

| File | What |
|---|---|
| `app.h` | `app` (root, `db`, `mu`, `jobs` + resolved paths), the module handler contract, `common.c` helpers |
| `main.c` | CLI, root checks, init, lock, catalog + migrations, guards, embedded UI, `/api/status`, `/api/events`, `/api/jobs*`, dispatch, signals |
| `common.c` | `app_body` (JSON1-validated object bodies), `app_error`, `app_error_param`, `app_json`, `app_json_str` |
| `native.mk` | build with content stamps; `native/*.c` by wildcard |
| `tests/*.sh` | the real binaries (`BIN`, and `HOOKS_BIN` built with `APP_TEST_HOOKS` for crash points) over HTTP on fresh roots below `$TMPDIR` (native-check: `build/native/tmp`); `e2e.sh` runs import, list, view, develop, verify, restart |
| `tests/mkdng.c` | synthetic developable DNGs for the tests (core/tests/base_build.h; no real photo) |

Modules are `native/{library,develop,import,storage,backup}.c` with
`int <name>_handle(app *, const ok_request *, ok_response *)`: return 1 not handled, 0 handled,
-1 internal (500). Adding the file is enough: `native.mk` defines `APP_HAVE_<NAME>` for
`main.c` and recompiles only `main.c` and the new file. Every use of `a->db` holds `a->mu`.

Dispatch order per request: guards (Host, Origin, Sec-Fetch-Site, OPTIONS, `X-OKPhotos: 1` for
writes), 503 while stopping, `/` and `/static/*` (the 100+ files of `internal/server/static`,
byte for byte, Go's types, `no-store`), system endpoints, modules, then 405/404 as Go does.

Events: a relay thread per stream writes `hello` (status + queued/running jobs), copies the job
runner's subscription, adds `: hb` after 15 s between frames; at most 16 streams (503 beyond);
all end on shutdown before `ok_jobs_free`.

## Start-up and shutdown

`serve_root` (main.c), in this order, before anything listens:

1. the root: private directory, marker, every sub-directory private and no symlink; then the
   `state/lock` flock (a second daemon exits 3). The catalog file is NOT required yet: a restore
   interrupted between moving the old catalog aside and installing the new one leaves none;
2. `backup_recover` with no catalog open: a restore a crash interrupted (its journal is left) is
   installed after checking the staged copy again (hash, SQLite integrity, the marker's
   `library_id`, no symlink), or its interrupted install is completed/undone; an uncertain state
   stops the start (exit 1). A restore that was not interrupted is installed by its own job,
   live ("Tier files, restore and simultaneous writers");
3. the catalog: present and private, migrated, its `library_id` equal to the marker's; for a
   restored catalog `backup_reconcile_check` (below): work recorded before the restore stops the
   start (exit 1, nothing cleared);
4. the job runner, then `import_recover` (upload leftovers, imports a stop interrupted are
   queued again) and `storage_recover` (operations; on failure only storage answers 503; a
   restored catalog gets its reconcile verify when both tier roots are online).

Signals during the start-up end it between steps. Shutdown: new requests get 503, event
streams end, the host stops (handlers in flight finish), the job gate closes and the runner
cancels and joins every job, then the catalog is closed and the lock released. A server loop
that ends without SIGINT/SIGTERM is logged ("ended without a stop request") and exits 1 after
the same orderly shutdown.

## Tier files, restore and simultaneous writers

`app.h` ("Tier files") is the contract all modules share: an asset of tier `working` or
`picked` is `<tier root>/<stored_path>`, the tier roots being `ROOT/originals/<sub>` with
markers (`PUT /api/storage/roots`). Import writes there, storage moves and verifies there,
Develop and export read there (`app_open_original`, never a stand-in image when the core can
decode RAW files). `a->tier_mu` serialises a file change with its catalog row (import's insert
+ link, storage's operation steps) against verify's re-check of a file before it reports it.

Restore replaces the catalog of the running daemon, in the same process and on the same
endpoint, only while nothing uses it (`app.h` "Live catalog maintenance", `live.c`): the job
fetches and checks the snapshot, then closes the writer gate (write requests answer 503, writer
jobs of `app_writer_kinds`, `storage_ops` included, are not submitted, the automatic worker
stays out), waits up to 30 s for the write requests in progress, requires that no other job is
queued or running, closes the reader gate (catalog requests answer 503; static files, events
and jobs stay served), writes the journal (`state/snapshots/restore.json`), closes the catalog
(verifying `PRAGMA wal_checkpoint(TRUNCATE)` returns `busy=0, log=0, checkpointed=0` and no
`-wal`/`-shm` files remain, reattaching the previous catalog on refusal) and runs the install a
start runs on such a journal (`bk_install`: the staged copy checked
again, the previous catalog renamed aside, the copy renamed into place and completed). The
restored catalog is opened with the start's checks, the modules restart on it (import scans and
develop sessions dropped, `storage_recover` and its reconcile verify) and everything is served
again; the job ends `done`. A crash anywhere leaves a journal the next start completes or undoes
(step 2 above). An install that cannot be completed is rolled back to the previous catalog; if
no catalog opens at all the daemon answers 503 until it is restarted. A refusal, timeout, cancel or failure opens
the gate again (and restarts the storage runner); once the journal is written it stays closed
until the restart.

After a restore (`app.h` "restore reconcile"), the catalog is older than the tier files:
- A snapshot that recorded work in progress (a running import, a live storage operation, a
  running or paused verify, an imported original not yet stored) is refused as
  `snapshot_invalid` before staging, by `?validate=1`, and again before install; restore needs a
  snapshot taken while the library was idle.
- The install records `restore.reconcile_needed` with the restored catalog's largest ids. A
  start that finds live work at or below them refuses to serve (put back
  `okphotos.db.replaced-*` with the daemon stopped, or restore an idle snapshot).
- Until a complete quick or deep verify of BOTH tier roots, started after the restore, finds
  nothing, `409 reconcile_needed` answers sync-plan apply, repair plans of older verifies,
  `ops/retry`, `trash/empty`, `POST /api/import` and `/import/in-place`; the operation runner
  runs only repair batches (other operations stay queued). Findings keep it held: apply the
  verify's repair plan, then verify again. `GET /api/backup` reports `reconcile_needed`.

Modules call the job runner through `app_jobs_submit`/`app_jobs_publish` (main.c's gate), so no
call reaches it while `ok_jobs_free` runs. Job objects follow docs/API.md 2.3 (`j_00042` ids,
`progress`, `error`, `result` from the final progress message), also in `job` events; the
runner's own `ready` frame is not relayed.

## Go-free package (`make native-dist`)

`native/dist.mk` packs `build/okphotos-native-linux-x86_64.tar.gz` (reproducible: sorted names,
mtimes = `SOURCE_DATE_EPOCH` or the commit time, owner 0, `gzip -n`) with `.sha256` beside it:
`bin/okphotos-native` (stripped; no Go runtime, no test hooks: the crash points exist only in
the hooks build of `native-check`), `bin/okphotos-native-launch`, `README`, `LICENSE.md`,
`NOTICES` (SDK version, `libokcore.a` and manifest hashes, the system libraries), `VERSION`,
the camera profile sources and `SHA256SUMS`. It needs glibc, `libsqlite3.so.0` and `libz.so.1`
from the system, nothing else. Use, after `sha256sum -c okphotos-native-linux-x86_64.tar.gz.sha256`:

```
tar -xzf okphotos-native-linux-x86_64.tar.gz
okphotos-native-linux-x86_64/bin/okphotos-native-launch [--base DIR] [--port N]
```

Each launch creates a NEW private root `DIR/root-<UTC time>-<pid>` (default `roots/` in the
unpacked directory, mode 700; a symlinked `DIR` is refused) and serves it on 127.0.0.1 only; the
first stdout line is the URL, Ctrl-C or SIGTERM stops it (exit 0). To keep a library across
starts, create it once (`bin/okphotos-native init --root DIR`) and serve it with
`bin/okphotos-native --root DIR`. `native-dist-check` runs `native/dist/smoke.sh`: checksum from a
copy, archive entries, a fresh extraction moved to a path with a space, `SHA256SUMS`, two
launches from `/` with an empty environment on port 0 (UI bytes, `/api/status`, Host guard,
127.0.0.1-only listener), SIGTERM, exit 0.

## Safety notes

- Start-up stops between steps on SIGINT/SIGTERM and never listens before the root, lock,
  restore recovery, catalog and module recovery are done; a second signal exits at once (1).
- SIGPIPE is ignored (a client that goes away is an `EPIPE`, not a death); the program starts no
  other program. SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT write `okphotos-native: fatal signal N` to
  stderr and then take their default action.
- Test hooks (`BK_CRASH_AT`, `BK_HOLD_AT`/`BK_HOLD_FILE`, `BK_DRAIN_MS`,
  `OKPHOTOS_IMPORT_KILL_AT`, `OKPHOTOS_STORAGE_KILL_AT` (`KIND:STEP:before|after`),
  `OKPHOTOS_TEST_MOUNTINFO`, `OKPHOTOS_TEST_RUNNER_HOLD`, `OKPHOTOS_TEST_SLOW_WRITE`,
  `OKPHOTOS_TEST_HOST_STOP_MS`) are compiled only with `-DAPP_TEST_HOOKS`
  (`build/native/okphotos-native-hooks`); the daemon and the package ignore these variables.
- `init` creates the root under `DIR.partial.<pid>` (mode 700) and renames it without
  replacing anything; serving refuses a root that is not private or contains a symlink.
- `native/tests/storage.sh` checks every SIGTERM stop ends with status 0, reports a daemon
  that ended by itself (exit status or signal, with its log's tail) at the first failed request,
  and fails on a logged fatal signal; 24 parallel repeats on the final SDK passed.

## Gaps (known)

- A Develop render carries `X-OKPhotos-Width/Height/Format/Scale` but not `X-OKPhotos-Seq`
  (the OkCore 0.3 limit of 4 `X-` headers; 0.4 allows 16, the develop module still sends four).
- Response headers come from the host: no CSP or COOP of docs/API.md 1.3; a foreign Host may be
  refused by the host before the app's `421 bad_host`.
- Job objects have no `created_at`/`started_at`/`finished_at` or `refs` (the runner keeps none),
  and a result longer than the runner's 255-byte message is summarised by its module.
- The reconcile after a restore does not take over sidecars newer than the restored catalog
  (`sidecars_applied` is 0) and `adopt` is 501, so `sidecar_stale`, `misplaced` or `unknown`
  findings after a restore keep storage actions and imports held (fail closed) until resolved
  by hand (remove or move the files, or put the previous catalog back). Snapshots taken during
  an import or with blocked/retrying operations cannot be restored. A writer job that a job
  submits while a restore is installing is refused (a restore starts only when no job runs).
- No `--log-requests`, no `rebuild-catalog` (storage answers 501 `not_implemented`).
- Not supported in a native root (each refused or answered explicitly, never faked): an existing
  Go library is never migrated into a native root (serve it in place: native/EXISTING.md); the previews
  root (role `previews`) is refused (`503 root_offline`); repair `adopt` of unknown or misplaced
  files, export by `filter` (send `ids`) and `POST /api/assets/duplicate` answer 501; restoring
  a snapshot of an older schema is refused; missing renditions are not generated (stale or 404).
- The temp directory setting (`PUT /api/storage/temp`, `OKPHOTOS_TEMP`) is stored and reported
  by `GET /api/storage/temp`, but imports always stage in `ROOT/temp`.
- No `assets`/`folders`/`plan`/develop SSE events (clients refetch); a root without working and
  picked roots answers `GET /api/storage/plan` with `503 root_offline`, as API.md 8.2 says.
- Offline tarball packaging (`make native-dist`, `make native-dist-check`) is Linux x86_64 only
  (refused on macOS). On macOS, `build/OKPhotos.app` bundles both Go (`okphotosd`, default) and
  C (`okphotos-native`), switchable via the **Backend** menu bar submenu (`macos/README.md`);
  `OKPhotos.app` launches `okphotos-native` with `--okdisk-mac-app` and a private per-launch
  capability pipe (`--okdisk-roots-cap-fd`), so owner-configured saved `okdisk://` roots work
  automatically on launch/switch/offline recovery and new roots can be saved via **Open OKPhotos**
  (standalone CLI keeps default-deny; see `native/EXISTING.md` and `macos/README.md`). No launchd/systemd
  auto-start integration, and no upgrade path between package versions other than serving the
  same root with a newer binary.
- macOS platform notes: confined storage opens (`st_fs.c`) walk segment by segment below the open
  root fd with `O_NOFOLLOW` and `st_dev` verification (Darwin has no `openat2` syscall); exclusive
  renames use `renameatx_np(..., RENAME_EXCL)`; anonymous temp files use `O_CREAT|O_EXCL|O_NOFOLLOW`
  + immediate `unlinkat`; `SQLITE_FCNTL_PERSIST_WAL=0` is set on read-write SQLite connections to
  match Linux WAL sidecar cleanup; default Go-layout state/cache paths follow `~/Library/Application Support/OKPhotos`
  and `~/Library/Caches/OKPhotos`, and import volume discovery enumerates `/Volumes`.
- `LICENSE.md` at the repository root is the single word "MIT" (no copyright line or licence
  text); it is packaged as is.
