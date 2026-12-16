# Native OkPhotos daemon (Linux, C, OkCore 0.3)

`build/okphotos-native` is the foundation of a Go-free OkPhotos daemon: one C program on the
OkCore host (consumed only as a binary SDK), linked with `libokphoto`, the system SQLite and
POSIX threads. It is opt-in and independent: `make build`, `make test`, `make ci`, the Go
`okphotosd` (its flags, defaults and `var/` state) and the OkCore pilot (`pilot/`) are unchanged;
the root `Makefile` only includes `native/native.mk`.

```
make native                  # build/okphotos-native
make native-init ROOT=DIR    # create a NEW native root at DIR (DIR must not exist)
make native-run [NATIVE_PORT=N]   # fresh root under build/native/run/, served; first line is the URL
make native-check            # native/tests/*.sh with BIN=... HOOKS_BIN=..., from the repo root; no-op if unchanged
```

The program: `okphotos-native --root DIR [--port N]` prints `http://127.0.0.1:PORT/` as its
first stdout line (port 0 = any). `okphotos-native init --root DIR`, `okphotos-native --version`.
Exit statuses: 0 ok (also after SIGINT/SIGTERM), 1 failure, 2 usage, 3 root locked.

## SDK

`NATIVE_SDK` defaults to `$(abspath build/okcore-0.3.0)` (ignored by git), a verified offline copy:

```
make -C /path/to/okcore/build/sdk fetch DEST=$PWD/build/okcore-0.3.0
```

Every build checks it (`VERSION` 0.3+, `include/ok/jobs.h`, `ok-sdk verify`); `main.c` refuses
to compile against an older `<ok/ok.h>`. The 0.3 API used: `ok_config.write_handler` and
`.max_upload` (POST/PUT/PATCH/DELETE), `ok_req_body_fd`/`ok_req_body_size`, `ok_res_sse`, and
`<ok/jobs.h>` (`ok_jobs_new/free/json/cancel/subscribe`).

## Root

Only a native root is served; there is no `--state`, `--cache` or `--temp` (refused, status 2).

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
2. `backup_recover` with no catalog open: installs a restore staged by `POST /api/backup/restore`
   after checking it again (hash, SQLite integrity, the marker's `library_id`, no symlink), or
   completes/undoes an install a crash interrupted; an uncertain state stops the start (exit 1);
3. the catalog: present and private, migrated, its `library_id` equal to the marker's;
4. the job runner, then `import_recover` (upload leftovers, imports a stop interrupted are
   queued again) and `storage_recover` (operations; on failure only storage answers 503).

Signals during the start-up end it between steps. Shutdown: new requests get 503, event
streams end, the host stops (handlers in flight finish), the job gate closes and the runner
cancels and joins every job, then the catalog is closed and the lock released.

## Tier files, restore and simultaneous writers

`app.h` ("Tier files") is the contract all modules share: an asset of tier `working` or
`picked` is `<tier root>/<stored_path>`, the tier roots being `ROOT/originals/<sub>` with
markers (`PUT /api/storage/roots`). Import writes there, storage moves and verifies there,
Develop and export read there (`app_open_original`, never a stand-in image when the core can
decode RAW files). `a->tier_mu` serialises a file change with its catalog row (import's insert
+ link, storage's operation steps) against verify's re-check of a file before it reports it.

Restore never swaps the catalog of a running daemon: the job fetches and checks the snapshot
and stages it (`state/snapshots/restore.json`); from then on writes answer 503 until the daemon
is restarted, and the next start installs it before the catalog is opened.

Modules call the job runner through `app_jobs_submit`/`app_jobs_publish` (main.c's gate), so no
call reaches it while `ok_jobs_free` runs. Job objects follow docs/API.md 2.3 (`j_00042` ids,
`progress`, `error`, `result` from the final progress message), also in `job` events; the
runner's own `ready` frame is not relayed.

## Gaps (known)

- OkCore 0.3 sends at most 4 `X-` headers per response: a Develop render carries
  `X-OKPhotos-Width/Height/Format/Scale` (what the UI reads) but not `X-OKPhotos-Seq`.
- Response headers come from the host: no CSP or COOP of docs/API.md 1.3; a foreign Host may be
  refused by the host before the app's `421 bad_host`.
- Job objects have no `created_at`/`started_at`/`finished_at` or `refs` (the runner keeps none),
  and a result longer than the runner's 255-byte message is summarised by its module.
- Restore needs a restart to take effect (by design, see above); the API's live swap is not
  offered.
- No `--log-requests`, no `rebuild-catalog` (storage answers 501 `not_implemented`).
