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
make native-check            # native/tests/*.sh with BIN=..., from the repo root; no-op if unchanged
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
| `tests/host.sh` | the binary over HTTP with curl/jq/sqlite3 in its own scratch roots |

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

## Gaps (known)

- Not verified against a real OkCore 0.3 yet: only compiled and run against a temporary
  0.2-based shim in `build/` (GET paths). Write methods, bodies, `ok_res_sse` streaming, the 16
  stream limit and the job runner's JSON shapes are untested; `tests/host.sh` covers them for
  0.3 (`NATIVE_SHIM=1` skips them, only for such a shim).
- Response headers come from the host: 0.2 sends `no-store`, `nosniff`, `Referrer-Policy`,
  `CORP` but not the CSP or COOP of docs/API.md 1.3, and answers a foreign Host with
  `403 forbidden` before the app's `421 bad_host`.
- `ok_jobs_json` shapes are normalised with JSON1 (list or `{"jobs":[]}`; job or
  `{"job","log"}`); job ids are `j_<n>` or `<n>`. The hello event uses `id: 0`.
- No `--log-requests`, no `rebuild-catalog`, no library endpoints until the modules land
  (404 instead of 501 `not_implemented`). Roots report `unset`/`offline` like Go's base status.
