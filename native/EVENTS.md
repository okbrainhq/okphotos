# Native jobs and events: wire parity with the Go daemon

`native/wire_json.{c,h}`, `native/wire_events.{c,h}` and `native/wire_jobs.{c,h}` give the native
daemon the jobs and `GET /api/events` of `okphotosd`, byte for byte: docs/API.md 1.8, 2 and 2.3 as
implemented by `internal/jobs`, `internal/server/events` and `internal/server/sse.go`. They are
compiled into `build/okphotos-native` and integrated: `main.c` follows the steps below
(`app_jobs_submit_refs`, the registry in `ROOT/state/jobs`, the hub, `/api/jobs*`, `/api/events`,
shutdown order), and the modules set refs, units, results, error codes and publish their events
with the constructors (see "Modules"; what is still missing is listed at the end).
`native/compat/events/` checks them against the real Go packages and the real OkCore 0.3 SDK.
No new OkCore API is needed: everything uses the 0.3.0 SDK as pinned in `native.mk`.

## What the native daemon gets

| Before (main.c today) | With the wire layer (as Go) |
|---|---|
| `created_at`, `started_at`, `finished_at` always `null`; `refs` always `{}` | times observed by the registry (RFC 3339 seconds); `refs` given at submission, sorted keys |
| `unit` always `steps` | `wire_job_unit` (Go's units per kind, below) |
| result only when it fits the runner's 255-byte message | `wire_job_result`: any object up to 1 MiB (the message convention still works) |
| failed without a `code: ` prefix gives code `failed` (not a contract code) | Go's rules: the module's code, else `internal_error`; `interrupted` when the daemon stops |
| a stop reports running/queued jobs `cancelled` | `failed` `{"error":"interrupted","message":"the daemon stopped while the job ran"}` |
| jobs forgotten at restart, ids restart at `j_00001` | history in `ROOT/state/jobs` (Go's layout, last 500), ids continue, unfinished ones `interrupted` |
| `GET /api/jobs` oldest first; `j_42`/`42` accepted as ids | newest first; only the exact id (`404 job_not_found` otherwise, as Go) |
| no job log (`"log": []` always) | `wire_job_log`; `?log_after`, `log_next`, tail 200, pages of 1000, cap 100000 lines |
| event ids of the runner; a `cancelling` change is sent as a job event | one id counter per process; job event only when the Job object changed |
| no `retry: 2000` before `hello`; hello id `0` | `retry: 2000`, hello with the id taken at subscribe |
| job progress at the runner's 10/s; module events unthrottled and unchecked | Go's policies (table below); payloads checked against Go's structs |
| internal `storage_ops` job listed and sent like a contract kind | tracked for `app_jobs_active` only; never listed, sent, stored or found by id |
| up to 16 relay threads, each holding a runner subscription | one hub thread; one runner subscription in total |

Nothing is invented: a time the registry did not observe is `null`, a job event is sent only for a
change of the job object, and module events are sent only when a module publishes them. A
payload that does not have exactly Go's members (names, order, JSON types, enum values) is
refused with `EINVAL` and logged, never sent.

## Events (`wire_events.h`)

Stream: `retry: 2000\n\n`, then `id: N\nevent: hello\ndata: {"api":1,"server_time":TS,"status":STATUS,"jobs":[Job…]}\n\n`,
then `id: N\nevent: NAME\ndata: JSON\n\n` frames and `: hb\n\n` after 15 s without one. Ids are one
counter for the life of the process; a stream's hello id is taken when it subscribes, so every
event queued to it has a larger id. No replay. At most 16 streams (`503 unavailable` "too many
event streams are open (at most 16)"). Each stream queues at most 256 events; beyond that, or
when its reader accepts no byte for 30 s, it is ended (the browser reconnects and gets a new
hello). One hub thread writes every stream through a non-blocking socket pair handed to
`ok_res_sse`; publishing never blocks.

| Event | Policy (Go `events.policies`) | Key / final | Constructor |
|---|---|---|---|
| `job` | 1 per 250 ms per job, latest wins, coalesced | job id / terminal state | registry only |
| `op` | at most 10 per second in total, rest dropped | | `wire_ev_op` |
| `batch` | 1 per s per batch, coalesced | batch_id / `phase` `done` | `wire_ev_batch` |
| `plan` | 1 per s, coalesced | | `wire_ev_plan` |
| `root` | coalesced | role | `wire_ev_root` |
| `cache` | 1 per 2 s, coalesced | | `wire_ev_cache` |
| `backup` | coalesced | / `state` not `running` | `wire_ev_backup` |
| `import` | 1 per 500 ms per import, coalesced | import_id / `phase` `store` or `done` | `wire_ev_import` |
| `assets` | never throttled | | `wire_ev_assets` |
| `folders` | 1 per s, coalesced | | `wire_ev_folders` |
| `develop` | coalesced | session / `ready` or `failed` | `wire_ev_develop` |
| `settings` | coalesced | | `wire_ev_settings` |

"Coalesced": in a stream's queue a newer event of the same name and key replaces the queued one
(and goes last). A final event skips the interval and drops the held one. `wire_events_publish_json`
takes a ready payload instead of a constructor and checks it the same way. Go quirk kept: an
`assets` event with an empty id list sends `"ids": null` ("many"), so pass the ids you changed or
`NULL` on purpose.

## Jobs (`wire_jobs.h`)

`wire_jobs_submit` replaces `ok_jobs_submit` and returns the job's number (`j_%05lld`). The
runner stays the scheduler; a trampoline records start and outcome:

- `fn` returned 0: `done` (even after a cancel request, as Go and the runner do);
- the daemon is stopping (`app_stopping`): `failed`, `interrupted` (also queued jobs the stop drops);
- a cancel was requested: `cancelled`, `error: null`;
- else `failed` with `wire_job_fail`'s code, else a final message `code: text` (`[a-z_]+`), else
  `internal_error` with the last message (logged).

The result is `wire_job_result`'s object, else a final message that is one JSON object
(`result {…}` or `{…}`); such a message is never shown as `progress.message`. A cancelled or
failed job keeps a result it set (Go's partial result). The outcome is recorded after the
module's `destroy` ran, so a job shows its end only once its slots are free. Records follow Go's
store: `<id>.json` = `{"seq":N,"job":Job,"log_lines":N}` (atomic, fsync), `<id>.log` = one
`{"t","level","msg"}` per line; Go's `jobs.Manager` loads the native history and the reverse (checked).

## Integration (call sites for the owners of main.c, app.h and the modules)

main.c (in this order):

1. `#include "wire_events.h"` and `"wire_jobs.h"`. `app_jobs_submit` already runs inside the jobs
   gate: in it replace `ok_jobs_submit(jobs, kind, fn, arg, destroy)` by
   `wire_jobs_submit(jobs, kind, refs, fn, arg, destroy)`, and declare in app.h
   `long long app_jobs_submit_refs(ok_jobs *, const char *kind, const char *refs_json, fn, arg, destroy);`
   with `app_jobs_submit` = it with `refs` `NULL` (same writer-gate rules).
2. `serve_root` step 4, right after `a->jobs = ok_jobs_new(...)` and before `import_recover`:
   ```c
   wire_jobs_ops ops = {a->jobs, gated_json, gated_cancel, gated_subscribe, app_stopping, logf_};
   char *jd = path_join(a->state_dir, "jobs");           /* ROOT/state/jobs, created 0700 */
   if (!jd || wire_jobs_open(jd, &ops) != 0 || wire_events_start(&(wire_events_opts){.logf = logf_}) != 0)
       -> "cannot start the job registry: %s", exit 1
   ```
3. `app_jobs_publish(jobs, event, json)` becomes `return wire_events_publish_json(event, json);`
   (keep the jobs gate check so it fails with ECANCELED after the stop).
4. `app_jobs_active(a, kinds)` becomes `return wire_jobs_active(kinds);` (also counts `storage_ops`).
5. `status_json`: `running_jobs` = `wire_jobs_running()` (drop the `jobs_array` call).
6. `handle_jobs`: keep `check_query`/`query_list`/`query_int`, then
   `wire_jobs_list(states, kinds, (int)limit, &body)` and `app_json(res, 200, body)`.
7. `handle_job`: decode the segment, `wire_jobs_get(id, after, &body)`: 1 -> `job_not_found`
   ("no job " + id), -1 -> 500 "cannot read the job log; see the daemon log". Drop `job_id()`.
8. `handle_job_cancel`: after the body check, `wire_jobs_cancel(id, &body, st)`: 0 -> 200 body,
   1 -> 404, 2 -> `409 job_finished` "job ID has already ended (STATE)".
9. `handle_events` (HEAD and the query check stay):
   ```c
   unsigned long long hid; wire_sub *s = wire_events_subscribe(&hid);
   if (!s) return app_error(res, 503, "unavailable", errno == EAGAIN
              ? "too many event streams are open (at most 16)" : "the daemon is shutting down");
   status_json(a, &st); jobs = wire_jobs_active_json();
   hello = wire_events_hello_data(APP_API_VERSION, time(NULL), st, jobs);   /* on failure: wire_events_unsubscribe(s) */
   fd = wire_events_stream(s, hello); rc = ok_res_sse(res, fd); close(fd);
   ```
   Delete `relay`, `relay_*`, `MAX_STREAMS`, `HEARTBEAT_MS`, `g_streams*`, `JOB_NORM_SELECT`,
   `jobs_array`, `job_reply`, `jobs_json` (and `g_stop_pipe` if nothing else uses it).
10. Shutdown: where the stop pipe is written and the relays awaited, call `wire_jobs_quiesce();
    wire_events_stop();` before `jobs_close()`; after `ok_jobs_free(a->jobs)` call `wire_jobs_close()`.
    Jobs finishing inside `ok_jobs_free` still get their records written (`interrupted`).

Modules (owners; each line is a call site today):

| Where | Change |
|---|---|
| import.c:272 `app_jobs_publish(..., "import", full)` | publishes the job RESULT as an `import` event: wrong shape, refused once integrated. Use `wire_ev_import` with `import_id`, `job_id`, `phase` `copy`/`store`/`done`, file and byte counts, `stored`, `inbox_paused` where the import changes phase and per copied file (the hub limits it to 2/s) |
| im_job_result (import.c:266), dev_export.c:867, st_verify.c:633, backup.c:2771 | `wire_job_result(job, full)` before the final `ok_job_progress`: results over 255 bytes are lost today (export `files`, verify findings, backup snapshot) |
| dev_export.c:731, st_roots.c:300, st_ops.c:1698/2243, st_verify.c (err), im_run.c failures | `wire_job_fail(job, code, ...)` with the docs/API.md 11 code, else `internal_error` is reported |
| import.c:648 (scan), import.c:258/962 (import), st_roots.c:320 (probe), st_ops.c apply resume | `app_jobs_submit_refs` with `{"scan_id"}`, `{"import_id"[, "scan_id"]}` (a resumed import only `import_id`), `{"role"}`, `{"batch_id"}` |
| units (Go): import, import_scan, import_in_place, trash_empty, storage_apply, catalog_rebuild `files`; export, previews_build `assets`; verify `assets` (deep: `bytes`); backup, restore, probe `steps` | `wire_job_unit(job, ...)` at the job's start |
| job logs | `wire_job_log(job, "info"/"warn"/"error", ...)` where Go's tasks log (Infof/Warnf/Errorf) |
| 409 `job_running` `job_id` | `wire_jobs_unfinished(kind)` gives the running job's number |
| other events | publish with the constructors where Go does (internal/server/libraryapi: assets, folders; internal/storage: op, batch, plan, root, trash; storageapi/cacheapi: cache; internal/backup: backup; internal/develop: develop; storageapi/settings: settings) and only for a change the module made |

## Known differences (not visible as wrong data)

- A job is first sent `queued`, then `running` when a worker takes it (Go sends `running` at once
  when it can start). Progress reaches the hub through the runner's subscription (throttled there
  to 10/s), so events lag the work by up to 100 ms more than Go's.
- The registry sees progress as the runner publishes it (coalesced to 10/s): `progress.message`
  is the last item the runner published, so an item replaced within 100 ms by the final result
  message is not seen (the message is then the one before, or ""). Go records every call.
- Internal kinds take a number: visible ids may skip one (`j_00003`, `j_00005`); ids are opaque.
- `ROOT/state/jobs` is new in a native root: README "Root" should list it; backup snapshots do not
  include it (Go's do not either).

## Tests

`sh native/compat/events/run.sh` from the repository root (needs the SDK at `build/okcore-0.4.2`
and a Go toolchain; writes only below `build/wire-compat`, serves only on 127.0.0.1):

1. differential (`cases.c` vs `oracle.go`, `//go:build ignore`): 3 x 400 random cases of string
   escaping (invalid UTF-8, controls, HTML characters, U+2028/9), embedded JSON valid and broken,
   Job objects, log lines, every event payload, hello data and whole streams of a new hub
   (retry, hello, ids, coalescing, op drops): byte-identical;
2. `unit.c`: hub limits, framing, throttle timings, op rate, coalescing, overflow, heartbeat,
   stalled and departed readers, stop; the registry on the real runner through every outcome,
   cancel of queued/running/finished jobs, internal kinds, refs, log paging, a stop, a crash and
   restart, pruning to 500;
3. the history written by C loads identically in Go's `jobs.Manager`, and Go's rewrite in C;
4. `host.c` behind the real OkCore host, driven by curl: SSE framing and job events through a
   job's life, GET/list/cancel bodies and codes, 16 streams then 503, module events and a refused
   wrong shape.

`SAN=1` builds with ASan and UBSan (clean); the unit binary is also TSan-clean.
