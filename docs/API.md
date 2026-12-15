# OKPhotos HTTP API (contract)

This file is a **contract** (PLAN.md sections 8 and 8.1). The server packages (C1–C4) implement it
and the UI packages (D1–D6) are built against it, independently. Change it only in a commit whose
message starts with `contract:`.

API version: **1** (`"api": 1` in `GET /api/status`).

## Contents

1. [Conventions](#1-conventions)
2. [System: status, events, jobs, diagnostics](#2-system-c1)
3. [Filters (8.1)](#3-filters)
4. [Library](#4-library-c2)
5. [Images](#5-images-c2)
6. [Develop](#6-develop-c3)
7. [Import](#7-import-c4)
8. [Storage](#8-storage-c4)
9. [Backup](#9-backup-c4)
10. [Settings](#10-settings-c4)
11. [Error codes](#11-error-codes)
12. [Endpoint index and owners](#12-endpoint-index-and-owners)
13. [Decisions beyond PLAN.md](#13-decisions-beyond-planmd)

---

## 1. Conventions

### 1.1 Transport

- `okphotosd --state DIR [--cache DIR] [--port 8780]` listens on `127.0.0.1:<port>` only. Plain
  HTTP/1.1. There is no authentication, no cookie and no CORS header, ever.
- Paths: `/` and `/static/*` serve the embedded UI; `/api/*` is JSON (plus two binary responses);
  `/img/*` serves JPEG renditions. Anything else is `404 not_found`.
- `HEAD` is accepted wherever `GET` is and returns the same headers with no body.
- A path that names a literal endpoint belongs to that endpoint under every method: a wrong
  method is `405 method_not_allowed`, never another endpoint whose pattern has a `{name}`
  segment there. `GET /api/assets/keywords` is `405` (the endpoint is `POST`), not
  `GET /api/assets/{id}` with the id `keywords`.

### 1.2 Guards

Checked on **every** request, in this order. The first failure ends the request.

| # | Check | Failure |
|---|---|---|
| 1 | `Host` is exactly `127.0.0.1:<port>` or `localhost:<port>` | `421 bad_host` |
| 2 | `Origin`, if present, is `http://127.0.0.1:<port>` or `http://localhost:<port>` | `403 origin_not_allowed` |
| 3 | `Sec-Fetch-Site`, if present, is `same-origin` or `none` | `403 cross_site_request` |
| 4 | Any method other than `GET`/`HEAD` carries the header `X-OKPhotos: 1` | `403 header_required` |

`OPTIONS` is never allowed: `405 method_not_allowed`. There is no preflight support because there
is no cross-origin access. (Whether a foreign-`Host` `OPTIONS` gets 405 or 421 is not part of the
contract.)

The UI's fetch wrapper sends `X-OKPhotos: 1` on every request. `GET` is exempt because `<img>` and
`EventSource` cannot set headers. No `GET` endpoint changes state.

### 1.3 Response headers

On every response, including errors and static files:

```
Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; connect-src 'self'; img-src 'self' blob:; form-action 'none'; frame-ancestors 'none'; base-uri 'none'
X-Content-Type-Options: nosniff
Cross-Origin-Opener-Policy: same-origin
Cross-Origin-Resource-Policy: same-origin
Referrer-Policy: no-referrer
```

`Cache-Control: no-store` on all JSON, static and binary frame responses. The only cacheable
responses are the image renditions of section 5.

### 1.4 Requests

- A request body is a single JSON **object**, sent with `Content-Type: application/json`
  (else `415 unsupported_media_type`) and at most 1 MiB (else `413 too_large`). Malformed JSON, a
  non-object, or trailing data is `400 invalid_json`.
- Unknown top-level body fields are rejected: `400 bad_request` with `param` naming the field.
- A missing required field, a wrong type or an out-of-range value is `400 bad_request` with
  `param` naming the field (dotted for nested fields, for example `view.out_w`).
- Query parameters not defined for an endpoint are rejected the same way. Filter parameters use
  `bad_filter` instead (section 3).

### 1.5 Responses and errors

- Success is `200` with a JSON object, or `202` when a job was started (the body then always has
  `job_id`). There are no `204` responses and no bare arrays.
- Errors: HTTP status plus

  ```json
  {"error": "bad_request", "message": "limit must be between 1 and 1000", "param": "limit"}
  ```

  `error` is a stable snake_case code (section 11). `message` is English text for display. Extra
  fields depend on the code and are listed with it.
- Until the package that owns an endpoint has landed, the endpoint returns `501 not_implemented`.
  The UI's mock API (WP-D1) implements this document.
- Before a library exists (`"library": null` in status), endpoints that need the catalog return
  `409 no_library`. Exceptions: `/api/status`, `/api/events`, `/api/jobs*`, `/api/dev/chart`,
  `/api/fs/list`, `/api/import/sources`, `/api/settings`, `GET` and `PUT /api/storage/roots`,
  `GET /api/storage/cache` (the first-run screen shows free space, PLAN 6.2; every kind then
  reports 0), `GET /api/backup/snapshots`, `POST /api/backup/restore`, `POST /api/storage/rebuild`
  and `POST /api/storage/rebuild/install` (8.8). The probe needs a
  configured root and therefore a library (8.1).
- The `not_implemented` error carries `owner`: the work package that will implement the endpoint.

### 1.6 Types

| Type | Encoding |
|---|---|
| asset, folder, keyword, collection, preset, saved filter, op, batch id | JSON integer (catalog rowid, below 2^53) |
| `library_id` | 32 lowercase hex characters (16 random bytes), as in the root markers (STORAGE.md 3.1) |
| job, session, scan, plan, import id | opaque string, `[A-Za-z0-9_-]{1,64}` |
| `sha` | 64 lowercase hex characters: the SHA-256 of the original file |
| `rev` | integer; in image URLs it is the asset's `edit_rev` |
| timestamp | RFC 3339 UTC string with `Z`, second precision or finer: `"2026-12-10T07:40:07Z"` |
| `captured_at` | **exception**: camera wall-clock time with no zone, `"2026-12-03T09:14:22"`, or `null`. It is not converted. `captured_offset` carries the EXIF offset (`"+09:00"`) when the file has one |
| size | integer bytes |
| library folder path | relative, `/`-separated, no leading or trailing slash: `"2026/2026-12 Kyoto"` |
| filesystem path | absolute OS path |
| boolean query value | `1` or `0` |

Fields documented as nullable are always present with value `null`; they are not omitted.

### 1.7 Pagination

List endpoints that page use keyset pagination:

- `limit`: 1 to 1000, default 200.
- `after`: an opaque cursor taken from the previous response's `next`. A cursor is valid only with
  the same endpoint, filter and sort; otherwise `400 bad_request` with `param: "after"`.
- The response has `next`: a cursor string, or `null` when there are no more items.

### 1.8 Jobs

Long work runs as a job (import scan, import, add in place, apply, verify, probe, empty trash,
backup, restore, export, catalog rebuild; the kinds are listed in 2.3). The starting endpoint returns
`202 {"job_id": "…", …}`. Progress arrives over SSE (`job` events) and can be polled with
`GET /api/jobs/{id}`. At most one job of each of these kinds runs at a time:
`storage_apply`, `storage_verify`, `previews_build`, `backup`, `restore`, `import`, `import_in_place`,
`trash_empty`, `catalog_rebuild`; a second request returns `409 job_running` with `job_id` of the running one.
Other kinds (`import_scan`, `storage_probe`, `export`) may run several at once. Jobs have no
pause: a deep verify is paused by cancelling it (the next one continues where it stopped, 8.6),
an apply can only be cancelled (8.3).

---

## 2. System (C1)

### GET /api/status

Implemented in WP-00. Never needs a library.

```json
{
  "app": "okphotos",
  "version": "0.1.0-dev",
  "api": 1,
  "pid": 41234,
  "started_at": "2026-12-10T07:40:07Z",
  "port": 8780,
  "state_dir": "/home/me/data/okphotos/state",
  "cache_dir": "/home/me/data/okphotos/cache",
  "core": {"version": "0.1.0-dev", "abi": 1, "stub": true, "caps": ["synthetic", "params"]},
  "library": null
}
```

`core.caps` lists the parts of the C core that are real (`okp_capabilities` in `okphoto.h`):
`synthetic`, `params`, `container`, `decode`, `profiles`, `base`, `render`, `simd`, `geometry`,
`jpeg`, `export`. `core.stub` is `true` until all of them are present, that is, while some part
of the core is still a WP-00 stub.
`library` is `null` until the roots have been set once (section 8.1) or a backup was restored.
After that:

```json
"library": {
  "library_id": "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3",
  "schema": 1,
  "assets": 33634,
  "picked": 3184,
  "trashed": 0,
  "inbox": {"count": 0, "bytes": 0},
  "roots": [
    {"role": "working", "path": "/mnt/okdisk/photos", "state": "online"},
    {"role": "picked",  "path": "/mnt/okdisk/photos-picked", "state": "online"},
    {"role": "backup",  "path": "/mnt/okdisk/okphotos-backup", "state": "offline"},
    {"role": "previews", "path": null, "state": "unset"}
  ],
  "pending_ops": 12,
  "held_demotions": 1,
  "running_jobs": 1,
  "last_backup_at": "2026-12-10T03:00:41Z"
}
```

`assets` counts the assets that are not in the trash and `trashed` those that are. `picked` counts
the assets not in the trash whose **actual** tier is `picked` (stored on the picked root), not the
pick flag: a photo picked but not yet promoted is not counted, and `assets - picked - inbox.count`
is roughly what the working root holds. `inbox` counts the assets not yet stored on a root
(actual tier `inbox`, trashed ones included) and their bytes.
`pending_ops` counts operations in the current plan plus non-terminal rows in `ops`.
Root `state` values are defined in 8.1.

### GET /api/events

Server-Sent Events. `Content-Type: text/event-stream`, `Cache-Control: no-store`. One stream per
tab; the server allows 16 concurrent streams and answers `503 unavailable` beyond that.

Framing: every event has `id` (a decimal integer that increases by at least 1 per event for the
lifetime of the daemon process), `event` (a name from the table) and a single-line JSON `data`.
A comment line `: hb` is sent whenever 15 seconds pass without an event.

```
id: 1842
event: job
data: {"job":{"id":"j_00042","kind":"import","state":"running","progress":{"done":120,"total":850,"unit":"files","message":"L1000243.DNG"},"created_at":"2026-12-10T07:41:00Z","started_at":"2026-12-10T07:41:00Z","finished_at":null,"error":null,"result":null}}

```

**No replay.** `Last-Event-ID` is ignored. Every connection starts with a `hello` event carrying a
snapshot; after a reconnect the client must refetch whatever it displays (asset pages, plan, ops).
Events are notifications, not a log: bursts are coalesced and throttled as stated below.

| Event | `data` | Sent when |
|---|---|---|
| `hello` | `{"api":1,"server_time":TS,"status":STATUS,"jobs":[Job…]}` where `STATUS` is the body of `GET /api/status` and `jobs` are the queued and running jobs | first event of every connection |
| `job` | `{"job": Job}` (2.3) | a job is created, changes state, or makes progress (at most 4 per second per job; the terminal state is always sent) |
| `op` | `{"op": Op}` (8.4) | a storage operation changes `state` or `step` (at most 10 per second in total; dropped ones are covered by `batch`) |
| `batch` | `{"batch_id":N,"job_id":ID\|null,"total":N,"done":N,"failed":N,"running":N,"retrying":N,"blocked":N,"bytes_done":N,"bytes_total":N,"phase":"copy"\|"release"\|"done"}` | once per second while a batch runs, and when it ends. `retrying` and `blocked` count the operations of the batch in those states (8.4) |
| `plan` | `{"plan_id":ID,"counts":{"promote":N,"demote":N,"move":N,"sidecar_put":N,"trash":N},"held_demotions":N,"bytes":N}` | the diff of desired and actual state changed (at most once per second) |
| `root` | `{"role":ROLE,"path":PATH,"state":STATE,"since":TS,"error":TEXT\|null}` | a root changes state (8.1) |
| `cache` | the body of `GET /api/storage/cache` (8.5), same shape | cache or inbox usage changed (at most once per 2 seconds) |
| `backup` | `{"state":"idle"\|"running"\|"failed","last":Snapshot\|null,"next_at":TS\|null,"error":{"error":CODE,"message":TEXT}\|null}`: the members of `GET /api/backup` (9) with the same names and types | a backup starts, ends or is rescheduled |
| `import` | `{"import_id":ID,"job_id":ID,"phase":"copy"\|"store"\|"done","files_done":N,"files_total":N,"bytes_done":N,"bytes_total":N,"stored":N,"inbox_paused":BOOL}` | twice per second during an import; `stored` counts files verified on the working root |
| `assets` | `{"reason":REASON,"ids":[N…]\|null,"folder_ids":[N…]}` | asset rows changed. `REASON` is `marks`, `edit`, `import`, `storage`, `trash`, `move`, `keywords`, `collections`, `thumbs` or `restore`. `ids` lists up to 500 changed assets; `null` means "many": refetch the folders in `folder_ids` (an empty `folder_ids` with `ids: null` means refetch everything) |
| `folders` | `{"reason":"create"\|"rename"\|"move"\|"delete"\|"import"\|"counts"\|"restore"}` | the folder tree or its counts changed (at most once per second). `counts`: only the counts changed (assets trashed, restored from the trash, moved between folders, or removed by Empty trash) |
| `develop` | `{"session":ID,"state":"fetching"\|"decoding"\|"ready"\|"failed","error":TEXT\|null,"full_res":BOOL}` | a Develop session's base image changes state (6.2), or `full_res` changes while it is `ready` (the original of a session opened from a proxy became available, or turned out to be offline) |
| `settings` | `{}` | settings were changed; refetch `GET /api/settings` |

### 2.3 Jobs

```json
{
  "id": "j_00042",
  "kind": "import",
  "state": "running",
  "progress": {"done": 120, "total": 850, "unit": "files", "message": "L1000243.DNG"},
  "created_at": "2026-12-10T07:41:00Z",
  "started_at": "2026-12-10T07:41:00Z",
  "finished_at": null,
  "error": null,
  "result": null,
  "refs": {"import_id": "i_00007", "scan_id": "sc_0009"}
}
```

| Field | Meaning |
|---|---|
| `kind` | `import_scan`, `import`, `import_in_place`, `storage_apply`, `storage_verify`, `storage_probe`, `previews_build`, `trash_empty`, `backup`, `restore`, `export`, `catalog_rebuild` |
| `state` | `queued` → `running` → `done` \| `failed` \| `cancelled` |
| `progress` | `total` is `0` while unknown. `unit` is `files`, `bytes`, `assets` or `steps`. `message` is a short current item, may be empty |
| `error` | `null`, or `{"error": CODE, "message": TEXT}` when `failed` |
| `result` | `null` until `done`; then an object whose shape is given with the endpoint that starts the job. A `cancelled` or `failed` job may carry a partial result of the same shape |
| `refs` | what the job works on, set when it is created and never changed; `{}` when nothing applies. `import_scan`: `scan_id`. `import`: `import_id`, and `scan_id` when it was started by `POST /api/import` (a job that resumes an import after a restart has only `import_id`). `storage_probe`: `role`. `storage_apply`: `batch_id` on a job the daemon started to follow a batch after a restart (the apply request answers `batch_id` itself) |

Jobs and their logs are persisted under STATE. A job that was `running` when the daemon died is
reported as `failed` with error code `interrupted` after restart; resumable work (import, apply)
continues from the catalog, as a new job: an `import` job with the same `refs.import_id`, a
`storage_apply` job with `refs.batch_id` for each batch that had not finished.

**GET /api/jobs** `?state=&kind=&limit=` → `{"jobs": [Job…]}`. Newest first. `state` and `kind`
are comma lists. `limit` 1 to 500, default 100. No cursor; old jobs are pruned (the last 500 are
kept).

**GET /api/jobs/{id}** → `{"job": Job, "log": [{"t": TS, "level": "info"|"warn"|"error", "msg": TEXT}…], "log_next": N}`.
`?log_after=N` returns log lines with index ≥ N (default: the last 200 lines). `log_next` is the
index to pass next time. `404 job_not_found`.

**POST /api/jobs/{id}/cancel** (no body, or `{}`) → `{"job": Job}`. Cancellation is a request: the
returned job may still be `running`; the terminal state arrives as a `job` event. A job that
already ended returns `409 job_finished`. `404 job_not_found`. Cancelling `storage_apply` stops
after the operations in flight; nothing is rolled back and nothing is lost (PLAN 6.7).

### GET /api/dev/chart

Diagnostics (WP-00): the synthetic test chart rendered by the C core through cgo.

| Query | Range | Default |
|---|---|---|
| `w`, `h` | 16 to 4096 | 960, 640 |
| `exposure` | −5 to +5 (EV) | 0 |

Returns a raw frame (6.3). Out of range or not a number: `400 bad_request` with `param`.

---

## 3. Filters

One grammar selects assets for the grid, filmstrip, loupe navigation, select-all, facet counts,
saved filters and export. A filter is a set of URL query parameters. `canonical(query)` below is
what the server stores in a saved filter and echoes as `query` in list responses.

### 3.1 Combination rules

- Different parameters combine with **AND**.
- **List parameters** (`flag`, `label`, `tier`, `camera`, `lens`, `kind`, `keyword`,
  `collection`) take one or more values; values combine with **OR**. Values are written as a comma
  list, `flag=pick,none`, or by repeating the parameter, `flag=pick&flag=none`. Both forms are
  equivalent and may be mixed. In `camera` and `lens`, a literal comma is written `\,` and a
  literal backslash `\\`. Duplicate values are ignored.
- **Single parameters** (everything else) may appear once. A repeat is `400 bad_filter`.
- An empty value (`flag=`) is `400 bad_filter`, except for `camera`, `lens` (below) and `q`
  (ignored when empty or only whitespace).
- Parameter names and enum values are lowercase and case-sensitive.
- Every violation returns `400 bad_filter` with `param` set to the parameter name and a `message`
  that states the accepted syntax. Nothing is partially applied.

### 3.2 Scope parameters

| Parameter | Syntax | Meaning | Default |
|---|---|---|---|
| `folder` | folder id | Only assets in this folder. Unknown id: `bad_filter` | whole library |
| `recursive` | `1` \| `0` | Include all folders below `folder`. Ignored without `folder` | `0` |
| `stacks` | `collapse` \| `expand` | `collapse` returns stack tops and unstacked assets only; `expand` returns every asset | `collapse` |
| `trashed` | `1` \| `0` | `1` selects only assets with `trashed_at` set (the trash view); `0` only the others | `0` |

### 3.3 Filter parameters

| Parameter | Kind | Syntax | Matches |
|---|---|---|---|
| `rating` | single | `eq:N` \| `ge:N` \| `le:N`, N an integer 0 to 5 | by star rating; `eq:0` is "unrated" |
| `flag` | list | `pick`, `none`, `reject` | the flag |
| `label` | list | `red`, `yellow`, `green`, `blue`, `purple`, `none` | the colour label |
| `tier` | list | `working`, `picked`, `inbox` | the **actual** tier; `inbox` is an imported file not yet verified on a root |
| `pending` | single | `1` \| `0` | `1`: desired and actual storage state differ (a planned operation), or the asset has a non-terminal row in `ops`. `0`: neither |
| `camera` | list | model strings, exact and case-sensitive | `assets.model`. An empty element matches assets with no model |
| `lens` | list | lens strings, exact and case-sensitive | `assets.lens`. An empty element matches assets with no lens data |
| `kind` | list | `raw`, `jpeg`, `video`, `other` | the asset kind (TIFF and HEIC are `other`) |
| `edited` | single | `1` \| `0` | `1`: the asset has a stored edit (`params` not `null`, 6.1), even one equal to the defaults; `0`: it has none. Same as the asset's `edited` field |
| `damaged` | single | `1` \| `0` | the damaged mark (PLAN 6.7) |
| `from` | single | `YYYY-MM-DD` | capture date ≥ this day |
| `to` | single | `YYYY-MM-DD` | capture date ≤ this day (inclusive: the whole day) |
| `iso` | single | range of integers | ISO value |
| `focal` | single | range of decimals | focal length in mm, as recorded |
| `aperture` | single | range of decimals | f-number |
| `keyword` | list | keyword ids | has any of the keywords |
| `collection` | list | collection ids | is in any of the collections |
| `q` | single | text, at most 200 characters after trimming | case-insensitive substring of the file name **or** of the folder path. No wildcards; `%` and `_` are literal |
| `sort` | single | `KEY` or `KEY:asc` or `KEY:desc`; KEY is `captured_at`, `name`, `rating`, `imported_at` | order; default `captured_at:asc` |

Details:

- **Ranges**: `MIN..MAX`, `MIN..`, `..MAX`, or a single number `N` meaning `N..N`. Both ends are
  inclusive. `..` alone, `MIN > MAX`, negative numbers and non-numbers are `bad_filter`. Decimals
  use `.` and at most 3 fraction digits. An asset whose value is unknown (stored as 0 or null)
  never matches a range.
- **Dates** are compared with the date part of `captured_at`, which is camera wall-clock time.
  There is no timezone conversion. `from` after `to` is `bad_filter` with `param: "to"`. An asset
  with no capture time never matches when `from` or `to` is present. Dates must be real calendar
  dates (`2026-02-30` is `bad_filter`).
- **Unknown ids** in `keyword` or `collection` are `bad_filter`.
- **Sort and tie-break**: rows are ordered by the sort key, then by `id`, both in the direction of
  the sort. `name` compares ASCII case-insensitively. `captured_at` nulls order before every date
  (first in `asc`, last in `desc`). The order is total and stable, which is what makes the
  `after` cursor valid.
- Capture time is not reliable as the only order (PLAN 8.1); the UI always offers `sort=name`.

Useful combinations: "picked but never starred" is `flag=pick&rating=eq:0`; "starred, then
unpicked" is `rating=ge:1&flag=none`; "waiting for promotion" is `tier=working&flag=pick`.

### 3.4 Canonical form

`canonical(query)`: only scope and filter parameters and `sort` (never `after`, `limit`,
`fields`); parameters in the order of tables 3.2 then 3.3; each list parameter once, as a comma
list, enum values in table order, strings in byte order, ids ascending; defaults omitted
(`recursive=0`, `stacks=collapse`, `trashed=0`, `sort=captured_at:asc`, empty `q`); `sort` always
with its direction; values encoded as `application/x-www-form-urlencoded` (space as `+`, every
byte other than `A-Z a-z 0-9 - _ . ~` percent-encoded) **except `:` and `,`, which are written
literally**: `rating=ge:3&flag=pick,none&camera=LEICA+Q2`. Requests may use either form, since
`%3A` and `%2C` decode to the same characters: `rating=ge%3A3` and `rating=ge:3` are the same
filter. A comma inside a `camera` or `lens` value is the escape `\,` (encoded `%5C,`). Ranges
are written `MIN..MAX`, `MIN..` or `..MAX` with trailing fraction zeros dropped, and as the bare
number `N` when both ends are equal (`iso=800..800` → `iso=800`, `focal=24.40..` →
`focal=24.4..`). `recursive` appears only as `recursive=1` together with `folder`; without
`folder` it is still validated (`1` or `0`) and then ignored. Two queries
select the same assets in the same order exactly when their canonical forms are equal.

### 3.5 Where a filter is accepted

As query parameters: `GET /api/assets`, `GET /api/assets/ids`, `GET /api/assets/facets`.
As a query **string** in a JSON field: saved filters (`query`), `POST /api/export` (`filter`).
In the string form a leading `?` is not allowed and `bad_filter` is returned the same way.

---

## 4. Library (C2)

### 4.1 Asset object

The **summary** form is used in lists; the **detail** form (`GET /api/assets/{id}`) adds the
fields in the second block.

```json
{
  "id": 4211,
  "sha": "9f2c4e…64 hex…",
  "kind": "raw",
  "name": "L1000123.DNG",
  "folder_id": 17,
  "size": 85012480,
  "captured_at": "2026-12-03T09:14:22",
  "imported_at": "2026-12-05T18:02:11Z",
  "model": "LEICA Q2",
  "lens": "SUMMILUX 1:1.7/28 ASPH.",
  "iso": 200, "shutter": 0.004, "aperture": 1.7, "focal": 28,
  "width": 8368, "height": 5584, "orientation": 1,
  "rating": 3, "flag": "pick", "label": "none",
  "damaged": null,
  "tier": "working",
  "want_tier": "picked",
  "local": "cached",
  "pending": {"kind": "promote", "state": "planned", "op_id": null},
  "edited": false,
  "edit_rev": 0,
  "meta_rev": 5,
  "stack": {"id": 88, "top": true, "count": 2},
  "embedded": {"width": 8368, "height": 5584},
  "develop": {"ok": true, "reason": null},
  "trashed_at": null
}
```

Detail-only fields:

```json
{
  "folder": "2026/2026-12 Kyoto",
  "make": "LEICA CAMERA AG",
  "captured_offset": "+09:00",
  "stored_path": "2026/2026-12 Kyoto/L1000123.DNG",
  "want_path": "2026/2026-12 Kyoto/L1000123.DNG",
  "stored_verified_at": "2026-12-05T18:04:40Z",
  "sidecar_rev_stored": 4,
  "source_path": "/run/media/me/CARD/DCIM/100LEICA/L1000123.DNG",
  "import_id": "i_00007",
  "keywords": [{"id": 3, "name": "temple"}],
  "collections": [{"id": 2, "name": "Portfolio"}],
  "stack_members": [4211, 4212]
}
```

In the detail form `captured_offset`, `stored_path` and `stored_verified_at` are `null` while
unknown or not stored (an asset in the inbox), `import_id` is `null` for an asset that was not
imported (added in place or rebuilt), `sidecar_rev_stored` is always an integer (`0` before any
sidecar), and `stack_members` lists the stack's ids top first, or only the asset's own id when it
is not stacked. `keywords` and `collections` are `[]` when empty.

| Field | Values and meaning |
|---|---|
| `kind` | `raw`, `jpeg`, `video`, `other` |
| `captured_at` | camera wall clock (1.6) or `null` |
| `model`, `lens` | strings as recorded, trimmed; `""` when unknown. A placeholder a camera writes for "no lens" (Sony's `----` on adapted manual lenses, WP-S0 report) is stored as `""`. These are the values `camera=` and `lens=` match |
| `iso`, `shutter` (seconds), `aperture` (f-number), `focal` (mm) | numbers; `0` when unknown |
| `width`, `height` | pixel size of the image as stored, before `orientation` is applied; `0` when unknown |
| `orientation` | EXIF orientation 1 to 8 |
| `rating` | 0 to 5 |
| `flag` | `pick`, `none`, `reject` |
| `label` | `none`, `red`, `yellow`, `green`, `blue`, `purple` |
| `damaged` | `null` or `"truncated"`. (Empty files are never imported.) |
| `tier` | actual: `working`, `picked`, `inbox` (not yet stored on a root). A trashed asset keeps the tier of the root whose `.okphotos/trash/` holds it |
| `want_tier` | desired: `working`, `picked`. Derived from `flag` by the server only (4.5) |
| `local` | where an SSD copy of the original is: `inbox`, `cached`, `none` |
| `pending` | `null`, or the storage operation the asset is waiting for. `kind`: `store`, `promote`, `demote`, `move`, `sidecar_put`, `trash`. `state`: `planned` (in the plan, not applied), `held` (a demotion waiting for approval), or an op state of 8.4 (`queued`, `running`, `retrying`, `blocked`, `failed`). `op_id` is set once a row exists in `ops`. When several apply, the first of `store`, `trash`, `promote`, `demote`, `move`, `sidecar_put` is reported (the precedence of STORAGE.md 7.3) |
| `edited` | the asset has a stored edit (6.1). This is what the `edited` filter tests |
| `edit_rev` | bumps on every develop params change; the `rev` of image URLs |
| `meta_rev` | bumps on any mark, keyword or edit change |
| `stack` | `null`, or `{id, top, count}`. `top` is true for the member shown when collapsed (the RAW of a RAW+JPEG pair) |
| `embedded` | `null`, or the pixel size of the camera-embedded JPEG (`/img/embedded/{sha}`) |
| `develop` | `{"ok": true, "reason": null}`, or `ok: false` with `reason`: `jpeg`, `tiff`, `video`, `other`, `unsupported_raw` (a RAW format without a v1 decoder, PLAN 7.1), `damaged` |
| `trashed_at` | timestamp or `null` |

Image URLs are derived, not sent: `/img/thumb/{sha}/{edit_rev}`, `/img/preview/{sha}/{edit_rev}`,
`/img/embedded/{sha}` (section 5).

### 4.2 Folders

**GET /api/folders** → the whole tree as a flat list ordered by `path`.

```json
{
  "folders": [
    {"id": 1,  "parent_id": null, "name": "2026", "path": "2026", "count": 0, "count_recursive": 1702},
    {"id": 17, "parent_id": 1, "name": "2026-12 Kyoto", "path": "2026/2026-12 Kyoto", "count": 850, "count_recursive": 1702}
  ],
  "total": 33634
}
```

`count` is the number of non-trashed assets directly in the folder, `count_recursive` includes all
folders below, `total` is the library. Counts are of assets, not stacks.

**POST /api/folders**. One body shape per `op`:

| `op` | Other fields | Effect |
|---|---|---|
| `create` | `parent_id` (id or `null` for the top level), `name` | new empty folder |
| `rename` | `id`, `name` | renames; every asset below gets a new `want_path` |
| `move` | `id`, `parent_id` (id or `null`) | moves the folder and everything below; new `want_path`s |
| `delete` | `id` | only a folder with no assets (trashed ones included) and no subfolders |

Response: `{"folder": Folder, "affected_assets": N}` (`folder` is the deleted folder's last state
for `delete`). Renames and moves are catalog changes; files move on the roots when the resulting
`move` operations are applied (8.3).

Name rules: 1 to 255 bytes of UTF-8, no `/`, no control characters, not `.` or `..`, no leading
`.`, no leading or trailing space. Violations: `400 bad_request`, `param: "name"`.
Errors: `404 folder_not_found`; `409 folder_exists` (a sibling has the same name, compared
case-insensitively); `409 folder_not_empty` (delete); `400 bad_request` with `param: "parent_id"`
when a folder is moved into itself or a descendant.

### 4.3 Asset lists

**GET /api/assets** `?<scope>&<filter>&sort=&after=&limit=`

```json
{
  "items": [ /* Asset summaries */ ],
  "next": "eyJrIjoi…",
  "matched": 812,
  "total": 5000,
  "query": "folder=17&recursive=1&rating=ge:3"
}
```

- `matched`: assets selected by scope and filter. `total`: assets selected by the scope alone
  (`folder`, `recursive`, `stacks`, `trashed`). Both are computed on the first page only; on a
  request with `after` they are `null`.
- `query` is `canonical(query)` (3.4).
- Errors: `bad_filter` (3.1), `bad_request` for `after` and `limit`.

**GET /api/assets/ids** `?<scope>&<filter>&sort=` → every matching id, in order. This is what the
virtualised grid, the scrollbar, loupe navigation and select-all use.

```json
{"ids": [4211, 4212, 4215], "matched": 3, "total": 5000, "query": "…"}
```

There is no paging. The response is capped at 1,000,000 ids; `"truncated": true` is added if the
cap was hit (`matched` still reports the real count).

**POST /api/assets/batch** `{"ids": [N…]}` (1 to 1000 ids) → `{"items": [Asset summaries…]}` in the
order requested. Unknown ids are skipped, so `items` may be shorter. More than 1000 ids:
`400 bad_request`, `param: "ids"`.

**GET /api/assets/{id}** → `{"asset": Asset detail}`. `404 asset_not_found`.

### 4.4 Facets

**GET /api/assets/facets** `?<scope>&<filter>&fields=`

`fields` is a comma list of facet names; default all. Facet names: `rating`, `flag`, `label`,
`tier`, `kind`, `edited`, `damaged`, `pending`, `camera`, `lens`, `date`, `iso`.

```json
{
  "matched": 812,
  "total": 5000,
  "facets": {
    "rating":  {"0": 4100, "1": 12, "2": 40, "3": 500, "4": 300, "5": 48},
    "flag":    {"pick": 900, "none": 4050, "reject": 50},
    "label":   {"none": 4990, "red": 10, "yellow": 0, "green": 0, "blue": 0, "purple": 0},
    "tier":    {"working": 4200, "picked": 800, "inbox": 0},
    "kind":    {"raw": 4000, "jpeg": 1000, "video": 0, "other": 0},
    "edited":  {"0": 4700, "1": 300},
    "damaged": {"0": 4993, "1": 7},
    "pending": {"0": 4900, "1": 100},
    "camera":  [{"value": "LEICA Q2", "count": 700}, {"value": "ILCE-7CM2", "count": 112}],
    "lens":    [{"value": "", "count": 112}, {"value": "SUMMILUX 1:1.7/28 ASPH.", "count": 700}],
    "date":    [{"value": "2026-12-03", "count": 420}, {"value": "2026-12-04", "count": 392}],
    "iso":     [{"value": 100, "count": 300}, {"value": 1600, "count": 12}]
  }
}
```

Rules:

- **A facet ignores its own parameter.** The counts of facet F are computed with every scope and
  filter parameter applied **except** the one(s) F stands for: `rating`→`rating`, `flag`→`flag`,
  `label`→`label`, `tier`→`tier`, `kind`→`kind`, `edited`→`edited`, `damaged`→`damaged`,
  `pending`→`pending`, `camera`→`camera`, `lens`→`lens`, `date`→`from` and `to`, `iso`→`iso`.
  So each count answers "how many photos would this value give with the other filters as they are".
- Enum facets are objects with **every** value present, zero included. The `rating` facet counts
  exact ratings; the UI sums them for ≥ and ≤.
- `camera`, `lens`, `date`, `iso` are arrays of the values that occur, with non-zero counts,
  ordered by value ascending (`date` by day; assets with no capture time are counted under
  `"value": null`, listed first; unknown ISO is `0`). `""` stands for "no model" / "no lens data".
- `matched` and `total` are as in 4.3, with the full filter applied.
- Facets honour `stacks` like the list does. `sort` is accepted and ignored.

### 4.5 Marks

**POST /api/assets/marks**. All writes go through `catalog.SetMarks` (PLAN 6.13, rule R5), in one
transaction: either every asset is updated or none.

Uniform form: the same change for all `ids`.

```json
{"ids": [4211, 4215], "rating": 3}
```

Per-asset form: used by undo, which restores different values per asset.

```json
{"items": [{"id": 4211, "rating": 0, "flag": "none"}, {"id": 4215, "rating": 2, "flag": "pick"}]}
```

| Field | Type | Meaning |
|---|---|---|
| `ids` | array of 1 to 50,000 asset ids | uniform form. Exactly one of `ids`, `items` |
| `items` | array of 1 to 50,000 `{id, rating?, flag?, label?}` | per-asset form; `rating_delta` is not allowed in items |
| `rating` | integer 0 to 5 | set the stars |
| `rating_delta` | `1` or `-1` | raise or lower each asset's stars by one, clamped to 0..5 (`]` and `[`). Not together with `rating` |
| `flag` | `pick`, `none`, `reject` | set the flag |
| `label` | `none`, `red`, `yellow`, `green`, `blue`, `purple` | set the colour label |
| `with_stack` | boolean, default `true` | uniform form only: also apply to every other member of each asset's stack, so a RAW+JPEG pair keeps the same marks and tier. A member reached twice (named in `ids` and added through its stack) is changed once. Not accepted in the `items` form (`400 bad_request`): there each item names exactly the asset it changes, as the `assets` list of a response does |

At least one of `rating`, `rating_delta`, `flag`, `label` is required (per item in the per-asset
form). A duplicate id is `400 bad_request` (`param: "ids"` or `"items"`). An unknown id is `404 asset_not_found` with `ids`
listing the unknown ones; nothing is applied.

Rules applied by the server, per asset:

- **R1 Stars pick.** If the write carries a rating (`rating` or `rating_delta`) and **no**
  `flag`, and the resulting rating is ≥ 1 and **not lower** than the asset's rating before the
  write, the flag becomes `pick`. This holds for a rejected photo, and also when the rating value
  stays the same (pressing `3` on a 3-star photo).
- **R2 Pick is sticky.** A rating write that lowers the stars or clears them to 0 never changes
  the flag, whatever the flag is (invariant I7), **even on an unpicked photo**. So lowering 4 → 3
  on a photo that was unpicked on purpose leaves it unpicked, and lowering never turns a reject
  into a pick. This is a deliberate reading of PLAN R1 versus I7 (section 13, item 7; STORAGE.md
  12.1): raising or setting stars with no flag picks, lowering or clearing never touches the flag.
- **R3 Only an explicit flag unpicks.** `flag: "none"` or `flag: "reject"` clears the pick and
  leaves the stars alone.
- **R4 The tier follows the flag.** After the write, `want_tier` is `picked` exactly when `flag`
  is `pick`, except for a damaged asset, whose `want_tier` stays `working`.
- **Undo.** A write that carries **both** `rating` and `flag` stores exactly those two values; R1
  does not fire. The UI restores the `prev` values of the response this way.
- `label` never affects the flag or the tier.
- `meta_rev` bumps on every asset whose marks changed; an asset whose values end up unchanged
  keeps its `meta_rev` and is still listed in the response.

| Action on a photo in the working tier | Request | Stars | Flag | `want_tier` | Next plan |
|---|---|---|---|---|---|
| Press `3` | `{"rating":3}` | 3 | pick | picked | promote |
| Then press `0` | `{"rating":0}` | 0 | pick | picked | nothing new; it stays picked |
| Then press `U` | `{"flag":"none"}` | 0 | none | working | demote, held (8.3) |
| Press `P` with no stars | `{"flag":"pick"}` | 0 | pick | picked | promote |
| Press `4` on a rejected photo | `{"rating":4}` | 4 | pick | picked | promote |
| Press `3`, then `U`, before any apply | `{"rating":3}`, `{"flag":"none"}` | 3 | none | working | nothing |
| Undo of the first row | `{"rating":0,"flag":"none"}` | 0 | none | working | nothing |
| Press `[` on an unpicked 4-star photo | `{"rating_delta":-1}` | 3 | none | working | nothing (R2) |
| Press `]` on an unpicked 3-star photo | `{"rating_delta":1}` | 4 | pick | picked | promote (R1) |
| Press `2` on an unpicked 4-star photo | `{"rating":2}` | 2 | none | working | nothing (R2) |

Response `200`:

```json
{
  "changed": 2,
  "assets": [
    {"id": 4211, "rating": 3, "flag": "pick", "label": "none", "damaged": null,
     "meta_rev": 6, "tier": "working", "want_tier": "picked",
     "pending": {"kind": "promote", "state": "planned", "op_id": null},
     "prev": {"rating": 0, "flag": "none", "label": "none"}}
  ]
}
```

`assets` has one entry per affected asset, stack members added by `with_stack` included, in
request order (added members directly after the asset that brought them in). `changed` counts
entries whose marks differ from `prev`.

The *Next plan* column of the table above names the **tier** operation. Every write that changes a
mark also bumps `meta_rev`, so the sidecar on the root is out of date: where the column says
"nothing", the response reports `"pending": {"kind": "sidecar_put", "state": "planned", "op_id":
null}` for a stored asset, and the `plan` event counts it under `sidecar_put` (STORAGE.md 7.3
row 6). "Nothing new" (press `0` before the promotion was applied) leaves the `promote` in place.
An asset whose values end up unchanged keeps its `pending` as it was. An `assets` event with
`reason: "marks"` (listing the assets that changed) and a `plan`
event follow on SSE.

### 4.6 Trash, moving, virtual copies and duplicating assets

**POST /api/assets/trash** `{"ids": [N…], "trashed": true, "with_stack": true, "with_copies": false}` → sets or clears
`trashed_at` (desired state). `ids` 1 to 50,000; `with_stack` defaults to `true`, `with_copies` defaults to `false`.

Response: `{"assets": [{"id": N, "trashed_at": TS|null, "meta_rev": N, "pending": Pending|null, "deleted"?: true}]}`.

Trashed assets leave every list unless `trashed=1` is given. Deleting standalone virtual copies removes
only their catalog rows (`"deleted": true`) without touching the underlying file. Trashing a master that
still has non-trashed virtual copies fails with `409 has_virtual_copies` (listing surviving virtual copy `ids`) unless `"with_copies": true` is passed, in which case the master and its virtual
copies are trashed together (and restored together when the master is restored). The file moves to
`.okphotos/trash/` on its root when the `trash` operation is applied (8.3). Clearing `trashed`
before that cancels the operation; after it, a `move` operation (from the trash path back to
`want_path`, STORAGE.md 8.4) brings the file back. Files are
removed only by "Empty trash" (8.7). `404 asset_not_found` as in 4.5.

**POST /api/assets/move** `{"ids": [N…], "folder_id": N, "with_stack": true}` → sets `want_path`
to the target folder, keeping file names. Moving a master relocates its virtual copies with it; moving a
virtual copy independently fails with `409 virtual_copy`. Response:
`{"assets": [{"id": N, "folder_id": N, "name": TEXT, "want_path": PATH, "pending": Pending|null}]}`.
A name already used in the target folder (case-insensitive) by a different asset: `409 conflict`
with `ids` listing the colliding assets; nothing is applied. `404 folder_not_found`.

**POST /api/assets/virtual-copy** `{"ids": [N…]}` → creates one virtual copy per requested asset in the
same folder, sharing the underlying original file with independent edits, marks, keywords, renditions
and export names (`<stem> (Copy N).<ext>`). Copying a virtual copy links `copy_of` directly to the root
master while snapshotting the requested copy's edits and marks. Response: `{"assets": [AssetSummary…]}`.

**POST /api/assets/duplicate** `{"ids": [N…]}` → creates an independent file copy on disk in the same
folder (`<stem> copy.<ext>`, `<stem> copy 2.<ext>`, …) with the source asset's current edits, marks and
keywords. Works on both originals and virtual copies. Response: `{"assets": [AssetSummary…]}`. `503 root_offline`
if the source original is not locally available and its storage root is offline.

### 4.7 Saved filters

**GET /api/filters** → `{"filters": [{"id": 4, "name": "Keepers", "query": "rating=ge:3&sort=name:asc", "created_at": TS, "updated_at": TS}]}`,
ordered by name.

**POST /api/filters** `{"name": TEXT, "query": TEXT}` creates; with `"id": N` it replaces name and
query of that filter. `name` is 1 to 100 characters, unique case-insensitively
(`409 conflict`). `query` is parsed as a filter (3.5) and stored as `canonical(query)`; an invalid
one is `400 bad_filter`. Response: `{"filter": {…}}`. `404 filter_not_found` for an unknown `id`.

**DELETE /api/filters/{id}** → `{"deleted": 4}`. `404 filter_not_found`.

### 4.8 Keywords and collections

Not listed in PLAN section 8, but the `keyword` and `collection` filters and the Library panels
need them.

| Endpoint | Body | Response |
|---|---|---|
| `GET /api/keywords` | | `{"keywords": [{"id": 3, "name": "temple", "count": 41}]}` ordered by name |
| `POST /api/assets/keywords` | `{"ids": [N…], "add": ["temple", "night"], "remove": [3]}` | `{"keywords": [{"id","name","count"}…for add and remove], "assets": [{"id": N, "meta_rev": N}]}` |
| `GET /api/collections` | | `{"collections": [{"id": 2, "name": "Portfolio", "count": 120, "created_at": TS}]}` |
| `POST /api/collections` | `{"name": TEXT}` or `{"id": N, "name": TEXT}` (rename) | `{"collection": {…}}` |
| `POST /api/collections/{id}/assets` | `{"add": [N…], "remove": [N…]}` | `{"collection": {…}, "added": N, "removed": N}` |
| `DELETE /api/collections/{id}` | | `{"deleted": 2}` (assets are untouched) |

`ids` in `/api/assets/keywords` and `add`/`remove` in `/api/collections/{id}/assets` take 1 to
50,000 asset ids in total. `add` in `/api/assets/keywords` takes names (created when new; 1 to 100
characters, matched case-insensitively); `remove` takes ids. A keyword with no assets left is deleted. Keyword changes
bump `meta_rev` (they are written to the sidecar); collection membership does not. Errors:
`404 keyword_not_found`, `404 collection_not_found`, `404 asset_not_found`, `409 conflict` for a
duplicate collection name.

---

## 5. Images (C2)

All three return `image/jpeg`. Errors are JSON as everywhere else. `sha` must be 64 lowercase hex
characters and `rev` a non-negative integer, else `400 bad_request`. Unknown `sha`:
`404 asset_not_found`.

| Endpoint | Content | Size | Orientation |
|---|---|---|---|
| `GET /img/thumb/{sha}/{rev}` | thumbnail | long edge ≤ 384 px | upright: EXIF orientation and the edit's rotate, flip and crop applied |
| `GET /img/preview/{sha}/{rev}` | rendered preview | long edge ≤ 2048 px | upright, as above |
| `GET /img/embedded/{sha}` | the camera-embedded JPEG, bytes unchanged | camera-defined (4.1 `embedded`) | **not** rotated: the client applies the asset's `orientation` |

Behaviour of `thumb` and `preview`:

- `rev` equal to the asset's current `edit_rev`: `200` with
  `Cache-Control: private, max-age=31536000, immutable`. The rendition is generated on demand if it
  is not in the cache; the request waits for it.
- Any other `rev` (the client is behind or ahead): `200` with the **current** rendition,
  `Cache-Control: no-store` and `X-OKPhotos-Rev: <current edit_rev>`.
- The current rendition cannot be produced now (original not on the SSD and its root offline, or a
  render failed) but an older one exists: `200` with the older one, `Cache-Control: no-store`,
  `X-OKPhotos-Stale: 1` (and `X-OKPhotos-Rev: <current edit_rev>`).
- Every rendition carries a strong `ETag` naming its content (kind, `sha`, and `rev` for `thumb`
  and `preview`); a request whose `If-None-Match` lists it gets `304` with the same
  `Cache-Control` and `ETag` and no body. Range requests are not supported (`Accept-Ranges` is not
  sent; a `Range` header is ignored).
- Nothing can be served: `404 no_preview` (the asset kind has no preview: video, HEIC, …) or
  `503 unavailable` (it would exist if the root were online; extra `root`: the role holding the
  original, `working` or `picked`, or `null` for an asset in the inbox).

Import can use the embedded JPEG for unedited RAW files. Missing edited renditions are rendered
on demand from the original using the saved parameters; reset uses the image defaults. When an
optional `previews` root is configured (8.1, 8.9), each open library session checks the local
disposable SSD cache first, then the shared `previews` root (`thumbnails/<ab>/<sha64>.jpg` ≤ 384 px
and `previews/<ab>/<sha64>.jpg` ≤ 2048 px, verifying and stripping the embedded `APP15` freshness
marker into the local cache without changing cache keys, bytes, or image URLs). Original fallback
rendering runs only when `previews` is unset or on a genuine shared miss (missing, stale, or
corrupt)—never when the `previews` root is offline, stalled, interrupted, cancelled, or fails with
a transport/I/O error (an older cached rendition is served stale if present, otherwise
`503 unavailable`). After import and saved edits, shared thumbnail and preview updates run
asynchronously. TIFF scans (kind `other`, `develop.reason`
`tiff`) have thumbnails and previews rendered from the image by the core at import (upright,
colour converted from the scan's ICC profile; `docs/PIPELINE.md` 19.6); they have no embedded
JPEG (`/img/embedded` gives `404 no_preview`).

`embedded`: `200` with `Cache-Control: private, max-age=31536000, immutable` (the bytes are a
function of `sha`), and the same `ETag` and `If-None-Match` rule. `404 no_preview` when the file
has none (4.1 `embedded: null`);
`503 unavailable` when the cached copy was evicted and the root is offline.

---

## 6. Develop (C3)

Develop params are the object defined in `docs/PARAMS.md`. That file is the only definition of the
fields, ranges and defaults. The API treats params as strict: an unknown key or an out-of-range
value is `400 bad_params` with `field` naming it (dotted, for example `wb.temp`); omitted keys
mean the **generic** defaults of PARAMS.md. Wherever the server returns `params` it is the
canonical form (generic defaults omitted, PARAMS.md section 5).

An asset either has a **stored edit** or it has none (`params: null`, `edited: false`). With no
stored edit it is rendered with its **image defaults** (`defaults` in 6.2), which differ from the
generic defaults for a camera crop or a Leica Q2 camera preview (PARAMS.md 7). The client
starts every new edit from the image defaults and always sends the complete params.

### 6.1 Stored edit

**GET /api/assets/{id}/edit** →

```json
{"id": 4211, "edit_rev": 3, "meta_rev": 9, "params": {"v": 1, "exposure": 0.35, "wb": {"mode": "custom", "temp": 5200, "tint": 8}}, "updated_at": "2026-12-09T20:11:02Z"}
```

For an asset with no stored edit, `params` and `updated_at` are `null`.

**PUT /api/assets/{id}/edit**

```json
{"params": {"v": 1, "exposure": 0.5}, "base_rev": 3, "label": "Exposure"}
```

| Field | Meaning |
|---|---|
| `params` | required; the **complete** new edit (not a patch), or `null` to remove the stored edit (Reset: the asset goes back to its image defaults and `edited` becomes false). `{"v": 1}` is a stored edit that equals the generic defaults; it overrides both camera crop and camera preview defaults |
| `base_rev` | optional; if present and not equal to the current `edit_rev`: `409 edit_conflict` with `edit_rev` and `params` of the stored edit |
| `label` | optional history label, at most 60 characters (for example the control that changed); default `"Edit"` |

Response: the same shape as `GET`, with the new `edit_rev` and normalised `params`. If the
normalised params equal the stored ones nothing changes and the current state is returned.
Otherwise `edit_rev` and `meta_rev` bump, a history entry is appended, and `assets` (`reason:
"edit"`) and `plan` events follow. Optional Develop brush `layers` (PARAMS.md 2.1) are validated,
canonicalised, stored in the catalog, edit history and `.okp` sidecars, and rendered by Develop,
histogram and export endpoints. Errors: `404 asset_not_found`, `400 bad_params`,
`409 unsupported_file` when the asset's `develop.ok` is false (extra `reason`).

**GET /api/assets/{id}/edit/history** `?limit=` (1 to 500, default 100) →
`{"items": [{"rev": 3, "at": TS, "label": "Exposure", "params": {…}}…]}`, newest first. Restoring
a history step is a `PUT` of its `params`.

### 6.2 Sessions

**POST /api/develop/prefetch** `{"asset_ids":[4212,4213,4214]}` → `204 No Content` when the
best-effort warmup finishes. Send one to three distinct positive integer IDs in predicted
filmstrip order (invalid lists: `400`). Abort stale requests. This is a hint, not a session:
it does not change edits, session limits or recency, or publish Develop events. It reuses a
matching SSD proxy or acquires the original through the normal cache (including a fetch from
an online root on a miss), and warms the preview for the current edit or image defaults.
Missing, unavailable or undevelopable photos and work over budget may be skipped. A foreground
open can share work in flight; aborting the hint does not cancel that open. Always use `open`
for authoritative state and defaults.

**POST /api/develop/open** `{"id": 4211}` → opens (or returns the existing) session for the asset
and starts warming its preview base image.

```json
{
  "session": "s_7f3a",
  "id": 4211,
  "sha": "9f2c4e…",
  "edit_rev": 3,
  "params": {"v": 1, "exposure": 0.35},
  "defaults": { /* every PARAMS.md field with this image's default value */ },
  "size": {"width": 8368, "height": 5584},
  "full": {"width": 8368, "height": 5584},
  "base": {"scale": 4, "width": 2092, "height": 1396, "state": "decoding"},
  "capabilities": {
    "develop": true,
    "reason": null,
    "lens": {"distortion": true, "vignette": false, "ca": true},
    "wb_as_shot": {"temp": 5150, "tint": 6},
    "full_res": true
  }
}
```

| Field | Meaning |
|---|---|
| `session` | id for render and histogram calls; `null` when `capabilities.develop` is false |
| `params` | the stored edit (as 6.1), or `null` when there is none |
| `defaults` | the full default params for this image, nothing omitted (`okp_params_default`); provisional while `base.state` is `fetching` — repeat open for the same asset before starting an edit |
| `size` | the **developed** size in pixels at full resolution with the stored edit: after orientation, rotate, flip and crop. A view rectangle `w` of 1 covers `size.width` pixels at 1:1. The client recomputes it from `full` and the crop while the crop changes |
| `full` | the developed size ignoring `crop` (rectangle and angle): what a `no_crop` view covers |
| `base.scale` | downscale factor of the preview base: 1, 2, 4 or 8 |
| `base.width`, `base.height` | pixel size of the preview base (uncropped, upright) |
| `base.state` | `fetching` (the original is being copied from its root into the cache), `decoding`, `ready`, `failed`. Changes arrive as `develop` events |
| `capabilities.develop` | `false` with `reason` (`jpeg`, `tiff`, `video`, `other`, `unsupported_raw`, `damaged`) when the asset cannot be developed; then `session`, `defaults`, `size`, `full`, `base` are `null` and `lens`, `wb_as_shot` are `null`, `full_res` is `false`. The response is still `200` |
| `capabilities.lens` | which corrections this file has data for (PLAN 7.1: files without lens data have all three `false`; per the WP-S0 report a Q2 DNG has distortion and CA but no vignetting data, as in the example); a `lens.*` param set to `true` without data is a no-op |
| `capabilities.wb_as_shot` | the as-shot white balance as temperature and tint, for the WB controls |
| `capabilities.full_res` | 1:1 rendering is available (false while only the stub or a proxy is present). A session opened from a proxy (WP-E3) reports local availability immediately; a remote-only original is reported via the `develop` event once the background poll confirms its root is online |

**Proxies** (WP-E3, docs/PIPELINE.md 20). When the asset has a proxy (`CACHE/proxies`) holding
its preview base for the stored edit's lens switches, `open` uses it: `base.state` becomes
`ready` without the original being read or its root being touched, and `defaults`, `size`,
`capabilities.lens` and `wb_as_shot` are the original's. Renders, the histogram and the picker
give the same bytes as from the original. The original is opened (and fetched) only when a
request needs it: a view finer than the proxy's scale, or lens switches the proxy was not built
with. If its root is offline then, a view finer than the proxy's but not 1:1 renders from the
proxy (`X-OKPhotos-Scale` says so), and a 1:1 view (scale 1), the histogram or the picker with
other lens switches answer `503 root_offline` at once. Edits are stored as usual. A proxy is
written in the background for a selected preview built from an original (not for an unused prediction); it never
delays a frame. Without a proxy, an original that is not on the SSD with its root offline is
`503 root_offline` as below.

A session is closed by `POST /api/develop/close`, after 10 minutes without a call, or when more
than 4 sessions are open (least recently used first). Calls on a closed session return
`404 session_gone`; the client reopens. Errors of `open`: `404 asset_not_found`;
`503 root_offline` (extra `root`) when the original is not on the SSD and its root is offline.

**POST /api/develop/close** `{"session": "s_7f3a"}` → `{"closed": true}` (also for an unknown
session).

### 6.3 Render

**POST /api/develop/render**

```json
{
  "session": "s_7f3a",
  "seq": 42,
  "params": {"v": 1, "exposure": 0.5},
  "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": 1024, "out_h": 683, "flags": []},
  "fmt": "rgba8"
}
```

| Field | Type | Meaning |
|---|---|---|
| `session` | string | required |
| `seq` | integer ≥ 0 | required; the client increases it with every render of the session |
| `params` | object or `null` | develop params to render with; `null` means the stored edit, or the image defaults when there is none |
| `view.x`, `view.y`, `view.w`, `view.h` | numbers | a rectangle in normalised [0,1] coordinates of the **developed** image (after crop, rotate, flip). `w`, `h` > 0; `x + w` ≤ 1; `y + h` ≤ 1 |
| `view.out_w`, `view.out_h` | integers 1 to 8192 | output size in pixels. The rectangle is resampled to exactly this size; the client keeps the aspect ratio |
| `view.flags` | array of strings, default `[]` | `"no_crop"`: render ignoring `crop` and `crop.angle` (the crop tool); the rectangle is then relative to the uncropped image |
| `fmt` | `"rgba8"` (default) or `"jpeg"` | output encoding |
| `quality` | integer 1 to 100, default 85 | `jpeg` only |

**Raw frame response** (`fmt: "rgba8"`, and `GET /api/dev/chart`): `200`,
`Content-Type: application/octet-stream`, `Cache-Control: no-store`. The body is exactly
`width × height × 4` bytes: RGBA, 8 bits per channel, sRGB-encoded, alpha 255, rows top to bottom,
no row padding. Headers:

| Header | Value |
|---|---|
| `X-OKPhotos-Width`, `X-OKPhotos-Height` | pixel size; equal to `out_w`, `out_h` |
| `X-OKPhotos-Format` | `rgba8` |
| `X-OKPhotos-Seq` | the request's `seq` (not on `/api/dev/chart`) |
| `X-OKPhotos-Scale` | the base scale the frame was rendered from: `1`, `2`, `4` or `8` (not on `/api/dev/chart`) |

`fmt: "jpeg"` returns `image/jpeg` with the same `X-OKPhotos-*` headers except `Format: jpeg`.

**Latest wins.** The client keeps at most one render in flight and one pending per session. The
server keeps, per session, the highest `seq` it has seen: a request with a lower `seq` than that,
or one that is running or waiting when a higher `seq` arrives, ends with `409 superseded` (the
running render is cancelled in the C core). Aborting the HTTP request also cancels the render.

A render waits while `base.state` is `fetching` or `decoding`. If the base is not ready after
30 seconds: `503 not_ready`. If the base `failed`: `422 decode_failed` with the core's message.

Errors: `404 session_gone`, `400 bad_params` (`field`), `400 bad_request` (`param`, for example
`view.out_w`), `409 superseded`, `503 not_ready`, `422 decode_failed`, `503 root_offline` (extra
`root`; a session opened from a proxy whose view needs the original, 6.2).

### 6.4 Histogram and white-balance picker

**POST /api/develop/histogram** `{"session": "s_7f3a", "seq": 42, "params": {…}|null}` →

```json
{"seq": 42, "bins": 256, "pixels": 2920432, "r": [/* 256 integers */], "g": […], "b": […], "luma": […]}
```

The histogram is of the whole developed image (after crop) at the preview base scale, in output
(sRGB-encoded) values; it does not depend on a view. Bin 0 and bin 255 are the clipped counts.
`seq` follows the same latest-wins rule as render, on a separate counter. Errors as 6.3.

**POST /api/develop/wb-pick** — the WB picker (`W`, PLAN 9): the white balance that makes the
sampled point neutral.

```json
{"session": "s_7f3a", "params": {"v": 1, "exposure": 0.5}, "x": 0.42, "y": 0.61, "flags": []}
```

| Field | Meaning |
|---|---|
| `params` | object or `null`, as in render; it fixes the geometry the point refers to |
| `x`, `y` | numbers 0 to 1: the point in normalised coordinates of the developed image, as `view` in 6.3 |
| `flags` | as `view.flags` in 6.3 (`"no_crop"` when picking in the crop tool) |

The server averages a 5 × 5 pixel square of the preview base around the point, before any user
white balance, and converts it to a temperature and tint with the profile's maths (WP-A3) for the
`profile` of `params` (C API `okp_base_wb_pick`, docs/PIPELINE.md section 16.10). The square is
clipped to the image at its edges. Only the geometry (crop, rotate, flip, with `flags`) and
`profile` of `params` are used; their white balance, exposure and other sliders play no part.
Response `200`:

```json
{"wb": {"mode": "custom", "temp": 5180, "tint": 7}, "reason": null}
```

`wb` is ready to put into `params.wb`; `temp` and `tint` are clamped to the PARAMS.md ranges and
are not rounded (they are float32 values, so sending them back reproduces the pick exactly). When
the sample cannot be used, `wb` is `null` and `reason` is `clipped` (a channel of a sampled pixel
is at the white level) or `too_dark` (a channel of the sample has too little light, or the point
is outside the image, where a crop angle shows black). Errors as 6.3 except `superseded` (there is
no `seq`); `x`, `y` outside 0..1 or `flags` other than `"no_crop"` are `400 bad_request` with
`param`.

### 6.5 Paste, sync and presets

Parameter groups, used by paste, sync and presets. Each global PARAMS.md field (except `v`)
belongs to one group. Develop brush `layers` (PARAMS.md 2.1) are **photo-local** and belong to no
group (not even `["all"]`): paste/sync never copies `layers` from the source and always preserves
each target's own `layers`, presets strip `layers` when saved, and `"layers"` in `groups` is
rejected (`400 bad_request`, `param: "groups"`).

| Group | Fields |
|---|---|
| `profile` | `profile`, `look` |
| `wb` | `wb` |
| `tone` | `exposure`, `contrast`, `highlights`, `shadows`, `whites`, `blacks` |
| `curve` | `curve` |
| `presence` | `texture`, `clarity`, `dehaze` |
| `color` | `vibrance`, `saturation` |
| `hsl` | `hsl` |
| `crop` | `crop`, `rotate`, `flip_h` |
| `lens` | `lens` |
| `sharpen` | `sharpen` |

**POST /api/edits/paste**

```json
{"from": 4211, "to": [4212, 4215], "groups": ["wb", "tone", "color"]}
```

| Field | Meaning |
|---|---|
| `from` | asset id whose stored edit is the source. Exactly one of `from`, `params` |
| `params` | a params object as the source (applying a preset, or the UI's unsaved state) |
| `to` | 1 to 10,000 target asset ids |
| `groups` | non-empty list of group names, or `["all"]`. Every field of these groups is copied over the target's edit (a field the source omits counts as its generic default, so a group is always copied whole); the target's other fields are kept |

A `from` asset with no stored edit is pasted from its image defaults (6.2 `defaults`). A target
with no stored edit starts from its image defaults; the result is stored as its edit.

Response: `{"updated": [{"id": 4212, "edit_rev": 2, "meta_rev": 7}], "skipped": [{"id": 4215, "reason": "unsupported_file"}]}`.
`skipped` reasons: `unsupported_file` (the target's `develop.ok` is false), `unchanged`. One history
entry per updated asset, labelled `"Paste"`. Errors: `404 asset_not_found` (extra `ids`),
`400 bad_params`, `400 bad_request` (`param: "groups"`).

**GET /api/presets** → `{"presets": [{"id": 1, "name": "Warm contrast", "groups": ["wb", "tone"], "params": {"v": 1, …}, "created_at": TS}]}`
ordered by name. `params` holds only fields of the listed groups.

**POST /api/presets** `{"name": TEXT, "groups": […], "params": {…}}` creates; with `"id"` it
replaces (`404 preset_not_found` for an unknown `id`). Fields of `params` outside `groups` are
dropped. Name: 1 to 100 characters, unique case-insensitively (`409 conflict`). `400 bad_params`,
`400 bad_request` (`param: "groups"`). Response `{"preset": {…}}`.

**DELETE /api/presets/{id}** → `{"deleted": 1}`. `404 preset_not_found`.

Applying a preset is `POST /api/edits/paste` with the preset's `params` and `groups`.

### 6.6 Export

**GET /api/export/gpu** → `{"available": true}` if the daemon can initialize its optional GPU
backend. This probes the server, not the browser, and does not guarantee any photo is eligible.

**POST /api/export** → `202 {"job_id": "j_00050"}` (job kind `export`).

```json
{
  "ids": [4211, 4215],
  "dest": "/home/me/Pictures/export/kyoto",
  "format": "jpeg",
  "quality": 90,
  "subsampling": "420",
  "long_edge": 3000,
  "colorspace": "srgb",
  "sharpen": "screen",
  "metadata": "all",
  "on_conflict": "suffix"
}
```

| Field | Type, default | Meaning |
|---|---|---|
| `ids` | asset ids, 1 to 50,000 | what to export. Exactly one of `ids`, `filter` |
| `filter` | filter query string (3.5) | export everything it selects, in its order |
| `dest` | absolute path, required | output directory; created if missing. Must not be inside a storage root, STATE or CACHE (`400 bad_request`, `param: "dest"`) |
| `format` | `jpeg` (default), `tiff8`, `tiff16` | |
| `gpu` | boolean, default `true` | JPEG only: allow supported GPU lens correction with CPU fallback; `false` forces CPU for this job |
| `reencode` | boolean, default `false` | force rendering even for untouched Leica Q2 JPEGs |
| `quality` | 1 to 100, default 90 | rendered JPEG only |
| `subsampling` | `444` or `420`, default `420` | JPEG only |
| `long_edge` | 0 or 16 to 65535, default 0 | resize so the long edge is this many pixels; 0 keeps full size. Never enlarges |
| `colorspace` | `srgb` (default) | the only v1 value; an sRGB ICC profile (v2.1, generated by the core) is embedded |
| `sharpen` | `none`, `screen` (default), `print` | output sharpening (pipeline stage 14, after the resize): `screen` is the edit's own `sharpen` params; `print` the same with `amount` × 1.5 (at most 150) and `radius` × 1.5 (at most 3); `none` none |
| `metadata` | `all` (default), `no_gps`, `none` | EXIF written to the output: the source's camera, lens, exposure and capture time (with UTC offsets), copyright and artist, and its GPS position unless `no_gps`; orientation 1 (the pixels are upright), the output's size, `Software`. Never maker notes, serial numbers or a thumbnail. `none` writes no EXIF (the ICC profile stays) |
| `on_conflict` | `suffix` (default), `skip`, `replace` | when the output file name exists: add `-2`, `-3`, …; skip; or replace |
| `naming` | object, optional | Lightroom-like output naming: `{template, custom_text, seq_start, seq_pad}`. Tokens: `{original}`, `{custom}`, `{date}`, `{date:YYYYMMDD}`, `{seq}` / `{seq:1..6}`. Default is `{original}` (asset stem + output extension). Path separators, control characters, `.` / `..` / leading `.`, unknown tokens and names over 255 bytes are refused (`400 bad_request`) |

**Export presets.** Saved, reusable export settings (stored in the catalog; photo ids and filter scopes are never persisted):

**GET /api/export/presets** → `{"presets": [{id, name, ask_dest, dest, format, gpu, reencode, quality, subsampling, long_edge, colorspace, sharpen, metadata, on_conflict, naming, created_at, updated_at}]}` ordered by name.

**POST /api/export/presets** creates a preset, or replaces the one with `"id"` (`404 preset_not_found`). Name: 1 to 100 characters, unique case-insensitively (`409 conflict`). When `ask_dest` is `true`, `dest` is cleared and never cached; when `false`, `dest` must be an absolute path outside storage roots, STATE and CACHE. Response `{"preset": {…}}`.

**DELETE /api/export/presets/{id}** → `{"deleted": 1}`. `404 preset_not_found`.

**Camera JPEG passthrough.** With no saved edit, a full-frame Leica Original default, orientation
1 and no crop, a full-size JPEG export (`long_edge: 0`, `metadata: all`, sharpening other than
`print`, `reencode: false`) copies the embedded JPEG unchanged. Its own metadata, compression
and colour tags are preserved instead of the encoding/EXIF rules above. Select `reencode: true`
for generated EXIF and explicit quality or subsampling. Privacy filters always force rendering.

Rendered formats: `jpeg` is baseline JPEG with optimised Huffman tables; `tiff8` and `tiff16` are
uncompressed baseline RGB TIFF (8 or 16 bits per sample), with the same ICC profile and EXIF.
Every format is the developed image at full resolution unless `long_edge` reduces it (Lanczos
in linear light). What the core does is specified in `docs/PIPELINE.md` section 19.

Output names are the asset name with the extension replaced (`.jpg`, `.tif`). Assets whose
`develop.ok` is false are skipped and reported. A repeated id in `ids` is exported once. `dest` is
cleaned (`/a//b/../c/` is `/a/c`) and the result's `dest` is the cleaned path. Exported files and
the folders the export creates get the permissions of the user's umask at daemon start (a file
`0644` and a folder `0755` with umask `022`; the daemon's own files stay private), folders that
exist are left as they are. The job's progress `unit` is `assets`. Errors: `400 bad_request` (`param`),
`400 bad_filter` (in `filter`), `404 asset_not_found` (extra `ids`), `403 fs_denied` and
`400 fs_not_dir` for `dest`. Job result:

```json
{"dest": "/home/me/Pictures/export/kyoto", "exported": 2, "skipped": [{"id": 4215, "reason": "unsupported_file"}], "failed": [{"id": 4230, "error": "root_offline", "message": "…"}], "files": ["L1000123.jpg"]}
```

`files` lists at most the first 1000 output names. The daemon also reports `elapsed_ms` (job
execution including I/O, excluding initial queue time), `gpu_requested` (acceleration allowed),
`gpu_accelerated` (outputs with at least one GPU tile), and `copied` (embedded JPEGs copied
without rendering). The other successful outputs were rendered entirely on CPU.

---

## 7. Import (C4)

One flow (PLAN 6.14): choose a source directory and a destination folder, scan, review, import.
The source is opened read-only and never changed.

**Ignored names.** The scan, the import and add in place skip every file and directory whose name
starts with `.`. This covers the macOS AppleDouble companions `._*` (4 KB metadata files beside
real photos; the sample drive has 478 of them, among them `._*.jpg` and `._*.arw`, which would
otherwise show up as broken JPEGs and RAWs: WP-S0 report), `.DS_Store`, `.Trashes`,
`.Spotlight-V100`, and on a tier root `.okphotos/` and `.part-` files. Ignored files are not
listed, not counted in `counts` and never read; the scan reports how many there were
(`ignored`). The scan also skips any directory below `source` that is a storage root, STATE or
CACHE. Add in place additionally skips sidecars (`*.okp`): they are read as the sidecar of the
file beside them, never catalogued as assets.

### GET /api/fs/list

`?path=&files=` → one directory of the machine's filesystem, for the source browser and for
choosing root paths.

| Query | Meaning | Default |
|---|---|---|
| `path` | absolute directory path | the user's home directory |
| `files` | `1` to include files, `0` for directories only | `0` |

```json
{
  "path": "/run/media/me/CARD/DCIM",
  "parent": "/run/media/me/CARD",
  "in_root": null,
  "entries": [
    {"name": "100LEICA", "path": "/run/media/me/CARD/DCIM/100LEICA", "dir": true, "size": null, "mtime": "2026-12-03T10:00:00Z", "readable": true}
  ],
  "truncated": false
}
```

Entries are ordered directories first, then by name (ASCII case-insensitive). Names starting with
`.` are omitted. At most 5000 entries are returned (`truncated: true` beyond that). `parent` is
`null` at `/`. `in_root` is `null`, or `{"role": ROLE, "folder": PATH}` when `path` is a storage
root or inside one: `role` is `working`, `picked` or `backup`, `folder` is `path` relative to that
root (`""` at the root itself). The scan object uses the same shape. Symlinks are listed by what they point to and are not resolved in
`path`. Errors: `400 bad_request` (`param: "path"`, not absolute or not clean);
`404 fs_not_found`; `403 fs_denied`; `400 fs_not_dir`.

### GET /api/import/sources

Shortcuts for the source chooser.

```json
{
  "sources": [
    {"kind": "card",  "label": "CARD (64 GB)", "path": "/run/media/me/CARD", "fs_type": "exfat", "read_only": false, "total_bytes": 63999836160, "free_bytes": 1200000000},
    {"kind": "drive", "label": "Archive", "path": "/mnt/archive", "fs_type": "exfat", "read_only": true, "total_bytes": 1000169537536, "free_bytes": 8000000000},
    {"kind": "home",  "label": "Home", "path": "/home/me", "fs_type": null, "read_only": false, "total_bytes": null, "free_bytes": null}
  ]
}
```

`kind`: `card` (removable volume with a `DCIM` directory), `drive` (other removable or external
volume), `home`, `recent` (source of one of the last 5 imports). Storage roots are never listed.

### POST /api/import/scan

```json
{"source": "/run/media/me/CARD/DCIM", "dest_folder": "2026/2026-12 Kyoto"}
```

| Field | Meaning |
|---|---|
| `source` | absolute path of a readable directory. Scanned recursively, read-only |
| `dest_folder` | library folder path (1.6); created by the import if it does not exist. The source's subfolders are kept below it. `""` means the top level |

→ `202 {"scan_id": "sc_0009", "job_id": "j_00041"}` (job kind `import_scan`; its result is the
scan object below). Errors: `400 bad_request` (`param`), `404 fs_not_found`, `403 fs_denied`,
`400 fs_not_dir`, `409 source_in_state` when `source` is inside STATE, CACHE, the backup root or
the previews root.

If `source` is inside a tier root the scan still runs, and the scan object's `in_root` tells the
UI to offer "add in place" (`POST /api/import/in-place`) instead of copying.

### GET /api/import/scan/{scan_id}

```json
{
  "scan_id": "sc_0009",
  "state": "done",
  "source": "/run/media/me/CARD/DCIM",
  "dest_folder": "2026/2026-12 Kyoto",
  "in_root": null,
  "counts": {"total": 870, "new": 850, "duplicate": 12, "damaged": 5, "collision": 3},
  "ignored": 14,
  "bytes": {"total": 72000000000, "to_import": 70500000000},
  "space": {"inbox_free": 103000000000, "inbox_min_free": 20000000000, "fits": true},
  "folders": [
    {"rel": "", "new": 0, "duplicate": 0, "damaged": 0, "collision": 0, "bytes": 0},
    {"rel": "100LEICA", "new": 850, "duplicate": 12, "damaged": 5, "collision": 3, "bytes": 70500000000}
  ]
}
```

| Field | Meaning |
|---|---|
| `state` | `running`, `done`, `failed`, `cancelled`. While `running`, counts grow |
| `in_root` | `null`, or `{"role": "working", "folder": "2026/2026-12 Kyoto"}` when the source is inside a tier root (same shape as in `GET /api/fs/list`; a source inside the backup root is refused at `POST /api/import/scan`) |
| `counts` | every file found has exactly one status (below); `total` is their sum. Ignored names (above) are not files found |
| `ignored` | number of files skipped by name (`._*` and other names starting with `.`) |
| `bytes.to_import` | bytes of the files that would be copied |
| `space.fits` | `false` when `to_import` exceeds what the inbox can hold at once; the import still works, paced by the inbox high-water mark (PLAN 6.5), and the UI says so |
| `folders` | one entry per source directory that contains files, `rel` relative to `source` |

A scan is kept for 1 hour after it finishes, or until it is imported. Unknown or expired:
`404 scan_not_found`.

**GET /api/import/scan/{scan_id}/items** `?status=&folder=&after=&limit=` → the files, ordered by
`rel`. While the scan runs the list only grows at its end, still in `rel` order: `index` values
are stable and a cursor stays valid, so a client can page on from where it stopped.

```json
{
  "items": [
    {"index": 0, "rel": "100LEICA/L1000123.DNG", "name": "L1000123.DNG", "size": 85012480, "mtime": "2026-12-03T09:14:24Z",
     "kind": "raw", "status": "new", "damaged": null, "duplicate_of": null, "dest_name": "L1000123.DNG", "import": true, "preview": true}
  ],
  "next": null
}
```

| Field | Meaning |
|---|---|
| `status` | `new`; `duplicate` (the same bytes are already in the active library or earlier in this scan: skipped); `collision` (destination name taken: imported under `dest_name` with a `-2` suffix); `damaged` |
| `damaged` | `null`, `"empty"` (zero length: reported, **not** imported) or `"truncated"` (imported, flagged, never promoted) |
| `duplicate_of` | asset id for `duplicate`, else `null` |
| `dest_name` | file name the asset will get |
| `import` | whether the file will be copied if not excluded: `false` for `duplicate` and for `damaged: "empty"` |
| `preview` | whether `GET /img/scan/{scan_id}/{index}` can return a thumbnail |

Only non-trashed originals count towards duplicate detection, including independent physical copies.
Trash still reserves names, so a re-import into the same folder can be a `collision` rather than `new`.

Status precedence when several apply: empty → `damaged`; else same bytes in the active library, or in a
file earlier in this scan (files are taken in `rel` order) → `duplicate`; else truncated →
`damaged`; else name clash (with an asset in the destination folder, or with a file earlier in
this scan that lands in the same folder, compared case-insensitively) → `collision`; else `new`.
A truncated file whose name clashes is `damaged` and still gets a suffixed `dest_name`. The same
rules are in STORAGE.md 13.
`status` (query) is a comma list of statuses; `folder` is a `rel` directory (exact, not recursive).

The scan may decide `duplicate` without reading whole files (for example from the recorded
`source_path`, size and mtime of an earlier import). The import always decides by SHA-256 while
copying, so a file reported `new` that turns out to be a duplicate is skipped and counted in the
job result.

**GET /img/scan/{scan_id}/{index}** → `image/jpeg`, long edge ≤ 384 px, upright, made from the
source file's embedded preview (or the file itself for a JPEG). `Cache-Control: no-store`.
`404 no_preview`, `404 scan_not_found`.

### POST /api/import

```json
{"scan_id": "sc_0009", "exclude": ["100LEICA/L1000200.DNG", "101LEICA/"]}
```

`exclude` (default `[]`) lists `rel` paths to leave out; an entry ending in `/` excludes that
source directory and everything below it. Unknown entries are `400 bad_request`
(`param: "exclude"`). The catalog has no files outside folders: when `dest_folder` is `""` and the
source has files at its top level that would be imported, the answer is `400 bad_request` with
`param: "dest_folder"` (choose a destination folder, or exclude those files).

→ `202 {"job_id": "j_00042", "import_id": "i_00007"}` (job kind `import`). The scan must be
`done` (`409 scan_not_ready`). Errors: `404 scan_not_found`, `409 job_running`. An offline
working root is **not** an error: import copies to the inbox, and the store operations wait for
the root.

Progress: `job` and `import` events; new assets appear through `assets` events with
`reason: "import"`. Job result:

```json
{
  "import_id": "i_00007",
  "dest_folder_id": 17,
  "imported": 853,
  "duplicates": 12,
  "excluded": 2,
  "damaged": [{"rel": "100LEICA/L1000400.DNG", "damaged": "truncated", "asset_id": 5100}, {"rel": "100LEICA/L1000401.DNG", "damaged": "empty", "asset_id": null}],
  "collisions": [{"rel": "100LEICA/L1000001.DNG", "dest_name": "L1000001-2.DNG", "asset_id": 5101}],
  "failed": [{"rel": "100LEICA/L1000777.DNG", "error": "read_error", "message": "input/output error"}]
}
```

An import interrupted by a daemon restart resumes as a new job with the same `import_id`
(`refs.import_id`, 2.3). Cancelling an import job (`POST /api/jobs/{id}/cancel`) ends the import
**for good**: the files not copied yet are left out (counted in `excluded`), the files already
copied to the inbox are catalogued and stored (one of them may be the only copy), and the job ends
`cancelled` with that partial result. Only a daemon stop leaves an import to be resumed.
While the import waits at the inbox high-water mark, its `import` events say `inbox_paused` and a
`cache` event follows every change of `inbox.paused` (8.5).

### POST /api/import/in-place

```json
{"folder": "2026/2026-12 Kyoto", "tier": null}
```

Catalogues files that are already under a tier root, put there outside the app (PLAN 6.10).
`folder` is a library folder path (`""` for the whole root); `tier` is `working`, `picked` or
`null` for both. Nothing is copied to a root or moved; each new file is read once into the cache.
Names are ignored as stated at the top of this section. After a scan whose `in_root` is set, the
UI sends `folder` and `role` from it as `folder` and `tier`.

→ `202 {"job_id": "j_00043"}` (job kind `import_in_place`). Job result:
`{"added": 40, "known": 810, "damaged": […as above…], "failed": […]}`; each entry of `damaged` and
`failed` also has `root` (`working` or `picked`), and its `rel` is the path below that root.
`known` counts files the catalog already has at that place and files with the bytes of an asset
of the library (not catalogued twice). Errors: `503 root_offline`
(extra `root`), `409 job_running`, `400 bad_request` (`param`).

---

## 8. Storage (C4)

### 8.1 Roots

Each root string can be a clean absolute local path **or** `okdisk://host[:port]/Share[/prefix]`
(default 8773). This applies to Settings, backup/restore and catalog rebuild. Use an existing
share name and existing folder. The daemon, not the browser, contacts OKDisk. `/api/fs/list`
remains local-only. Direct roots follow the same explicit `create_markers` confirmation as
local folders. See [direct LAN roots](STORAGE.md#direct-lan-roots).

Root object:

```json
{
  "role": "working",
  "path": "/mnt/okdisk/photos",
  "state": "online",
  "since": "2026-12-10T07:40:09Z",
  "error": null,
  "marker": {"library_id": "5f0c2a9e…", "role": "working", "created_at": "2026-12-01T10:00:00Z"},
  "assets": 30450,
  "bytes": 2100000000000,
  "free_bytes_hint": 800000000000,
  "transfers": 2,
  "probe": null
}
```

| `state` | Meaning |
|---|---|
| `unset` | no path configured for this role (`path` is `null`) |
| `online` | marker present and matching this library |
| `offline` | the path or its marker cannot be read. Nothing is written; nothing is reported missing |
| `foreign` | a marker of another library, or of another role, is there. Refused |
| `stalled` | a call on this root exceeded the watchdog; no new calls start until one completes |

`assets` and `bytes` come from the catalog (assets whose actual tier is this root; `0` for
`backup` and `previews`). `free_bytes_hint` is what the filesystem reports and may be meaningless on a network
mount; `null` when unknown. `probe` is the last probe result (below) or `null`. `since` is when
`state` last changed; `error` is `null` or a short text saying why the root is not `online`
(`"marker missing"`, `"stalled in Put for 30 s"`); the `root` event (2) carries the same members.

**GET /api/storage/roots** → `{"library_id": ID|null, "roots": [Root, Root, Root, Root]}`, always the
four roles in the order `working`, `picked`, `backup`, `previews` (`previews` is optional and has
`path: null`, `state: "unset"` when not configured).

**PUT /api/storage/roots**

```json
{"working": "/mnt/okdisk/photos", "picked": "/mnt/okdisk/photos-picked", "backup": "/mnt/okdisk/okphotos-backup", "previews": "okdisk://nas:8773/Photos/previews", "create_markers": true}
```

`working`, `picked`, and `backup` are required; `previews` is optional (omit to preserve the
configured value, pass `null` to unset it, or pass a valid local path or dedicated `okdisk://`
URI—existing 3-root callers remain compatible). Rules, each violation `400 root_invalid` with
`param` (the role) and `reason`:

| `reason` | Rule |
|---|---|
| `not_absolute` | clean absolute path or valid OKDisk URI |
| `not_found`, `not_dir`, `not_writable` | an existing, writable directory |
| `marker_unreadable` | an existing marker must be readable and parse as a supported marker |
| `overlap` | configured root paths are different and none contains another |
| `inside_state` | not inside STATE, CACHE or temp dir, and none of those inside a root |

Markers:

- A path whose marker matches this library and role is accepted.
- A path with **no** marker is accepted only with `"create_markers": true`; the marker
  `.okphotos/root.json` is then written. Without the flag: `409 marker_missing` with `roles`. The
  UI asks the owner to confirm that the folder is really mounted before sending the flag, because
  an unmounted mount point looks like an empty directory.
- A path with another library's or another role's marker: `409 root_foreign` with `roles`.
- With no library yet, the first successful call creates it (`library_id`, catalog). Passing
  `"config_only": true` (only valid when no library exists yet, and cannot be combined with
  `create_markers`) validates and saves just the three storage paths into `config.json` without
  creating a catalog, writing markers, or probing—so existing catalog backups can be listed and
  restored after losing `var/`. Similarly, if all three folders already carry valid markers of one
  existing library, only the configured paths are saved so an empty catalog is never created over
  an existing library. With a library, changing a role's path is allowed when the new path already
  carries the matching marker (the mount point moved), or, for a path without a marker, only if no
  asset is stored on that tier; otherwise `409 root_in_use`.
- A path that is the same as the configured one is not checked again (its root may be offline
  right now); only new or changed paths must exist, be writable and carry or get the marker.
- Errors are reported in this order: `400` (`bad_request`, `root_invalid`), then
  `409 root_foreign`, `409 root_in_use`, `409 marker_missing`; nothing is written on these validation errors.
- If marker creation fails after confirmation, `500 internal_error` names the role in `param`.
  The daemon logs the path and underlying error. The configured paths are unchanged; retrying
  reuses the library ID and any matching markers already created.

Response: as `GET`, plus `"probe_jobs": [{"role": "working", "job_id": "j_00045"}]`. A `root`
event follows for each changed root. For every root whose path was set or changed and that is
`online` afterwards, the server starts a probe (PLAN 6.4: "when a root is added"), listed in
`probe_jobs` (`[]` when nothing changed). The probe results are not in the response or in `root`
events: each is the result of its job and, once the job is done, the root's `probe` in `GET`.

The daemon checks every root's marker every few seconds, so `state` (and a `root` event) follows a
root that is unmounted or comes back while nothing uses it.

**POST /api/storage/roots/probe** `{"role": "working"}` → `202 {"job_id": "…"}` (job kind
`storage_probe`). Only a configured root is probed: the probe writes files, and `fsx` writes
nothing under a path without this library's marker (STORAGE.md 3.1, I8). The probe works inside
`.okphotos/probe-<id>/` under the root and removes it afterwards. Errors: `503 root_offline`
(extra `root`) when the root is not `online`, `400 bad_request` (`param: "role"`). Job result,
also stored as the root's `probe`:

```json
{
  "path": "/mnt/okdisk/photos", "role": "working", "at": "2026-12-10T08:00:12Z", "ok": true,
  "steps": [
    {"name": "mkdir", "ok": true, "ms": 40, "error": null},
    {"name": "put_small", "ok": true, "ms": 55, "error": null},
    {"name": "put_large", "ok": true, "ms": 9100, "error": null, "bytes": 67108864},
    {"name": "fetch_small", "ok": true, "ms": 30, "error": null},
    {"name": "fetch_large", "ok": true, "ms": 4200, "error": null, "bytes": 67108864},
    {"name": "mtime", "ok": false, "ms": 20, "error": "mtime not preserved"},
    {"name": "rename", "ok": true, "ms": 35, "error": null},
    {"name": "remove", "ok": true, "ms": 60, "error": null},
    {"name": "free_space", "ok": true, "ms": 2, "error": null}
  ],
  "write_mbps": 7.0, "read_mbps": 15.2, "free_bytes_hint": 800000000000
}
```

`ok` requires `mkdir`, `put_*`, `fetch_*` (hashes equal), `rename` and `remove` to pass; `mtime`
and `free_space` are informational. A step after a failed required step is omitted.

### 8.2 Plan

**GET /api/storage/plan** → the diff of desired and actual state (PLAN 6.6), computed now.
`?plan_id=<plan_id>` returns a stored **repair** plan made by verify (8.6) instead; an unknown or
expired one is `409 plan_stale` with `current_plan_id: null`; the id of the current sync plan
returns the sync plan. The query parameter has the same name as in `…/plan/items` and in the
apply body. While the working or the picked root is not configured (a library without roots,
such as one restored before its roots are set) there is no sync plan: `503 root_offline` with
`root` the first such role, here, in `…/plan/items` and in apply.

```json
{
  "plan_id": "p_5c1e09a2b7d4f310",
  "kind": "sync",
  "computed_at": "2026-12-10T08:10:00Z",
  "policy": {"apply": "manual", "auto_demote": false},
  "groups": [
    {"kind": "promote",     "count": 12, "bytes": 1020149760, "held": false, "blocked": 0},
    {"kind": "demote",      "count": 1,  "bytes": 85012480,   "held": true,  "blocked": 0},
    {"kind": "move",        "count": 0,  "bytes": 0,          "held": false, "blocked": 0},
    {"kind": "sidecar_put", "count": 40, "bytes": 120000,     "held": false, "blocked": 0},
    {"kind": "trash",       "count": 2,  "bytes": 170024960,  "held": false, "blocked": 0}
  ],
  "totals": {"count": 55, "bytes": 1275307200},
  "roots": [{"role": "working", "state": "online"}, {"role": "picked", "state": "online"}],
  "in_flight": {"store": 3, "ops": 0, "batch_id": null}
}
```

- `plan_id` is a digest of the plan's operations: the same diff gives the same id. It changes
  whenever the diff changes (a `plan` event announces that).
- A `sync` plan always lists the five groups in this order. `bytes` is the size of the originals
  involved (sidecar sizes for `sidecar_put`). `blocked` counts operations that cannot run now
  (their root is not `online`).
- `held` is `true` for the `demote` group unless the setting `auto_demote` is on, and always
  `true` for `forget` in a repair plan. A held group is applied only when the apply request names
  it in `kinds` (8.3); that is the manual approval of PLAN 6.6. Every other group is `false`.
- A promote or demote includes the sidecar write for that asset; `sidecar_put` counts only assets
  whose sidecar is out of date and that are not moving between tiers.
- Picking and unpicking before an apply, or many edits to one photo, leave at most one operation
  per asset and kind.
- `in_flight` reports work that is not part of the plan: `store`, the non-terminal `store`
  operations of imports (never batched); `ops`, every other non-terminal operation (`queued`,
  `running`, `retrying`, `blocked`), whether of the batch being applied or left from an earlier
  one; and `batch_id`, the batch currently being applied, if any. An asset with a non-terminal
  operation gets no new operation in the plan until that one ends (STORAGE.md 7.4), so nothing
  is counted twice: `pending_ops` in status is `totals.count + in_flight.store + in_flight.ops`.
- A `repair` plan has groups of kinds `restore`, `adopt`, `forget`, `remove_part`,
  `release_duplicate` (8.6), with the same fields.

**GET /api/storage/plan/items** `?plan_id=&kind=&after=&limit=` → the operations of one group.

```json
{
  "items": [
    {"asset_id": 4211, "sha": "9f2c4e…", "name": "L1000123.DNG", "kind": "promote", "size": 85012480,
     "src": {"root": "working", "path": "2026/2026-12 Kyoto/L1000123.DNG"},
     "dst": {"root": "picked",  "path": "2026/2026-12 Kyoto/L1000123.DNG"},
     "held": false, "blocked": null}
  ],
  "next": null
}
```

`plan_id` and `kind` are required. `src` or `dst` is `null` where an operation has none
(`sidecar_put` has only `dst`; `trash` has `src` and a `dst` inside `.okphotos/trash/`; repair
items for unknown files have `asset_id: null` and `sha: null`). `blocked` is `null` or
`"root_offline"`. If `plan_id` is no longer the current plan: `409 plan_stale` with
`current_plan_id`.

### 8.3 Apply

**POST /api/storage/apply**

```json
{"plan_id": "p_5c1e09a2b7d4f310", "kinds": ["promote", "sidecar_put", "trash", "move", "demote"]}
```

| Field | Meaning |
|---|---|
| `plan_id` | required; the plan the owner reviewed |
| `kinds` | optional list of group kinds to apply. Default: every group of the plan whose `held` is `false` (8.2). Naming a held group (`demote`, or `forget` in a repair plan, 8.6) is its manual approval (PLAN 6.6) |

The server recomputes the plan. If its id differs from `plan_id`: `409 plan_stale` with
`current_plan_id`, and nothing starts; the UI shows the new plan. Otherwise the selected
operations become one batch:

→ `202 {"job_id": "j_00044", "batch_id": 31}` (job kind `storage_apply`).

Operations whose root is not online stay queued in the batch as `blocked` and run when it returns.
Errors: `409 plan_stale`, `409 job_running`, `409 plan_empty` (nothing selected),
`400 bad_request` (`param: "kinds"`).

Job result:

```json
{"batch_id": 31, "ops": 54, "done": 52, "failed": 1, "blocked": 1, "skipped": 0, "retrying": 0, "bytes": 1190295680,
 "by_kind": {"promote": {"done": 12, "failed": 0}, "sidecar_put": {"done": 39, "failed": 1}, "trash": {"done": 1, "failed": 0}}}
```

The job is `done` when no operation of the batch can make progress now: each one is `done`,
`failed`, `skipped`, `cancelled`, `blocked` or `retrying`. Blocked and retrying operations
continue outside the job (including the release phase of their batch) and are visible in 8.4 and
in the plan's `in_flight.ops`.

Under the `scheduled` and `idle` policies (section 10) the daemon applies by itself with the
default `kinds`; demotions are included only when `auto_demote` is on (then `demote` is not held).

### 8.4 Operations

Op object:

```json
{
  "id": 9120, "batch_id": 31, "kind": "promote", "asset_id": 4211, "name": "L1000123.DNG",
  "src": {"root": "working", "path": "2026/2026-12 Kyoto/L1000123.DNG"},
  "dst": {"root": "picked",  "path": "2026/2026-12 Kyoto/L1000123.DNG"},
  "step": "verify", "state": "running", "attempts": 1,
  "next_try_at": null, "last_error": null,
  "bytes": 85012480, "updated_at": "2026-12-10T08:12:30Z"
}
```

| Field | Values |
|---|---|
| `kind` | `store`, `promote`, `demote`, `move`, `sidecar_put`, `trash`, and the repair kinds of 8.6 |
| `state` | `queued`; `running`; `retrying` (failed with a retryable error, waiting for `next_try_at`); `blocked` (its root is offline or stalled); `done`; `failed` (needs attention; `last_error` says why); `skipped` (no longer wanted when its turn came, for example the photo was unpicked again); `cancelled` (the batch was cancelled before the op started). These are the values of `ops.state` (STORAGE.md section 8) |
| `step` | the next step of the op's state machine, with the names of STORAGE.md section 8. `store`: `mkdir`, `put`, `verify`, `commit`, `unpin`. `promote`/`demote`: `local`, `mkdir`, `put`, `verify`, `commit`, `sidecar`, `recheck`, `release`, `done`. `sidecar_put`: `build`, `remove`, `put`, `commit`. `move` and `trash`: `mkdir`, `rename`, `rename_sidecar`, `commit`. Repair kinds (8.6, STORAGE.md 8.7): `restore`: `local`, `check`, `put`, `verify`, `commit`. `adopt`: `check`, `adopt`. `forget`: `check`, `commit`. `remove_part`: `remove`. `release_duplicate`: `verify`, `check`, `release` |
| `last_error` | `null`, or `{"error": CODE, "message": TEXT}` with codes such as `io_error`, `no_space`, `timeout`, `hash_mismatch`, `rename_refused`, `dest_exists`, `source_missing` |
| `batch_id` | `null` for `store` operations |

**GET /api/storage/ops** `?state=&kind=&batch=&asset=&after=&limit=` →
`{"items": [Op…], "next": CURSOR|null, "counts": {"queued": 0, "running": 2, "retrying": 0, "blocked": 1, "failed": 1}}`.
Newest first (by id descending). `state` and `kind` are comma lists; default `state` is every
state. `counts` covers all non-terminal and failed operations regardless of the filters. Finished
operations are kept for 30 days.

**POST /api/storage/ops/retry** `{"ids": [9120]}` or `{"all_failed": true}` → `{"retried": 1}`.
Puts `failed` operations back to `queued`. `404 op_not_found`; an id whose operation is not
`failed`: `409 conflict` with `ids`. Nothing is changed on any error.

### 8.5 Cache

**GET /api/storage/cache**

```json
{
  "kinds": [
    {"kind": "thumbs",    "bytes": 660000000,   "count": 33634, "cap_bytes": null,          "pinned_bytes": 0,          "evictable": false},
    {"kind": "previews",  "bytes": 9000000000,  "count": 21000, "cap_bytes": 20000000000,   "pinned_bytes": 0,          "evictable": true},
    {"kind": "embedded",  "bytes": 4000000000,  "count": 900,   "cap_bytes": 10000000000,   "pinned_bytes": 0,          "evictable": true},
    {"kind": "originals", "bytes": 61000000000, "count": 760,   "cap_bytes": 100000000000,  "pinned_bytes": 850124800,  "evictable": true},
    {"kind": "proxies",   "bytes": 0,           "count": 0,     "cap_bytes": 20000000000,   "pinned_bytes": 0,          "evictable": true}
  ],
  "inbox": {"bytes": 0, "count": 0, "min_free_bytes": 20000000000, "paused": false},
  "disks": {
    "state": {"path": "/home/me/data/okphotos/state", "free_bytes": 103000000000, "total_bytes": 500000000000},
    "cache": {"path": "/home/me/data/okphotos/cache", "free_bytes": 103000000000, "total_bytes": 500000000000}
  }
}
```

Always these five kinds in this order. Thumbnails are never evicted. The inbox is not a cache: it
is listed for the usage display and cannot be evicted (invariant I5). `inbox.paused` is true while
an import waits at the high-water mark; a `cache` event is sent whenever it changes, and whenever
usage changes (at most once per 2 seconds), so a paused import's explanation stays current.

**POST /api/storage/cache/evict** `{"kinds": ["originals", "previews"], "target_bytes": 0}` →
`{"freed_bytes": 60149875200, "by_kind": {"originals": 60149875200, "previews": 0}}`.
Evicts least recently used, unpinned entries of each listed kind until the kind's usage is at most
`target_bytes` (default 0: everything unpinned). `thumbs` in `kinds`: `400 bad_request`.

**GET /api/storage/temp** → effective temporary var storage directory (`effective_path`,
`configured_path`, `default_path`, `source`: `cli` | `env` | `config` | `default`, `override_env`,
`override_flag`, `overridden`, `restart_required`, `writable`, `fallback_reason`, `free_bytes`,
`total_bytes`, `scope`). Precedence is `--temp` CLI flag > `OKPHOTOS_TEMP` environment variable >
`temp_dir` saved in `STATE/config.json` > default `<CACHE>/tmp`.

**PUT /api/storage/temp** `{"path": "/abs/local/tmp"}` (or `{"path": null}` to reset to the
default) → validates that `path` is a clean absolute existing writable local directory that does
not overlap any storage root or managed `STATE`/`CACHE` data directory, saves it in
`STATE/config.json`, applies it immediately to new runtime temporary files when not overridden by
CLI/env (without deleting or moving existing files), and returns the same shape as `GET`.
Errors: `400 bad_request` (`param: "path"`).

### 8.6 Verify

**POST /api/storage/verify** `{"depth": "quick", "roles": ["working", "picked"]}` →
`202 {"job_id": "…"}` (job kind `storage_verify`). `depth` is `quick` (names and sizes) or `deep`
(also re-hashes originals; long, throttled, resumable: a cancelled deep verify continues from
where it stopped the next time). `roles` defaults to both tiers. `503 root_offline` when a listed
root is not online; `409 job_running`. Nothing on a root is changed by verify. Assets in the trash
(their file is under `.okphotos/trash/`, which verify does not walk) are not checked. Progress
`unit`: `assets` for a quick verify, `bytes` (hashed) for a deep one. A cancelled verify carries
its partial result with `complete: false`.

Job result:

```json
{
  "depth": "quick", "checked": 33634, "bytes_hashed": 0,
  "findings": {"missing": 1, "unknown": 3, "size_mismatch": 0, "hash_mismatch": 0, "leftover_part": 2, "both_tiers": 1, "sidecar_stale": 4, "misplaced": 0},
  "plan_id": "r_20261210T081500Z_12",
  "complete": true,
  "sidecars_applied": 0
}
```

`misplaced` counts assets whose recorded copy is missing while a file with their name and size is
elsewhere on a tier root (repair `adopt`, re-pointing the asset once the hash agrees).
`sidecars_applied` counts sidecars newer than the catalog whose metadata was taken over (only in
the verify after a restore, STORAGE.md 11). `complete` is `false` in the partial result of a
cancelled or failed job and for a deep verify that ended its slice; a root that is offline or goes
away during the verify ends the job `failed` with `root_offline` and nothing is reported for it.

`plan_id` is `null` when there are no findings. Otherwise it names a stored **repair plan**, read
with `GET /api/storage/plan?plan_id=` and `…/plan/items`, and applied with `POST /api/storage/apply`
like any plan. Its groups:

| Kind | For finding | Effect when applied |
|---|---|---|
| `restore` | `missing`, `size_mismatch`, `hash_mismatch`, when an intact SSD copy exists (cache or inbox) | moves a bad copy, if any, to `.okphotos/trash/`, writes the file to its tier again and verifies it |
| `forget` | `missing`, `size_mismatch`, `hash_mismatch` with no intact copy anywhere | removes the asset from the catalog (a bad copy on the root is left where it is). **Held**: applied only when `kinds` names it, like `demote` |
| `adopt` | `unknown` (a file on a tier root that the catalog does not have) | adds it in place (as `POST /api/import/in-place` would) |
| `remove_part` | `leftover_part` | removes a `.part-` file that no live operation owns |
| `release_duplicate` | `both_tiers` | verifies the copy in the asset's `want_tier` and removes the other one |

Repair items (`…/plan/items`) have two more members: `finding` (the finding it repairs) and
`detail` (text or `null`). `src` and `dst`: `restore` has `dst` (the recorded place, written
again); `adopt` has `src` (the file found) and, for `misplaced`, `dst` (the asset's recorded
place); `forget` has `src` (the recorded place); `remove_part` has `src`; `release_duplicate` has
`src` (the extra copy, removed) and `dst` (the copy kept). A group is applied once: applying the
same plan again with only applied groups is `409 plan_empty`.

`sidecar_stale` findings need no repair kind: they show up as `sidecar_put` in the normal plan.
A repair plan is stale (`409 plan_stale`, `current_plan_id: null`) once a newer verify of the same
roots finished or 24 hours passed.

### 8.7 Trash

**POST /api/storage/trash/empty** `{"confirm": true}` → `202 {"job_id": "…"}` (job kind
`trash_empty`). Removes every file under `.okphotos/trash/` on both tier roots and deletes the
catalog rows of trashed assets whose `trash` operation has completed. A tier root that is not
online is skipped, and its trashed assets stay until a later run. Without `"confirm": true`:
`400 bad_request`. `409 job_running`. Job result: `{"files": 2, "assets": 2, "bytes": 170024960}`. Because the
server behind the folder may keep its own recycle bin, the UI never says the space was freed.

Listing the trash is `GET /api/assets?trashed=1`; restoring is `POST /api/assets/trash` with
`"trashed": false` (4.6).

### 8.8 Catalog rebuild

The rebuild of PLAN 6.10 and STORAGE.md 11, for a library whose catalog is lost or damaged and
that has no usable backup: a candidate catalog is built from the two tier roots and the sidecars
on them, the owner reviews its report, and then it is installed as the catalog. Both endpoints
work with or without a library (1.5); the first-run screen offers it beside "Restore from backup".
Nothing on a root is written by either.

**POST /api/storage/rebuild** `{"working": PATH, "picked": PATH}` → `202 {"job_id": "…"}` (job
kind `catalog_rebuild`). Both paths are optional and default to the configured roots (`400
bad_request` with `param` when one is neither given nor configured). Each must be an absolute,
clean path to a directory (`400 root_invalid`) carrying the marker of its role (`409
marker_missing`); both markers must name the same library, and the existing library when there is
one (`409 root_foreign` with `roles`); both must be online (`503 root_offline`). `409 job_running`
while a `catalog_rebuild`, `import`, `import_in_place`, `storage_apply`, `storage_verify`,
`trash_empty`, `backup` or `restore` job runs. The job reads every original under both roots once
(through the SSD cache; progress `unit` `files`, `total` twice the number of files: each is read,
then catalogued) and builds the candidate under STATE; a previous candidate that was not installed
is discarded. The library, if any, keeps working meanwhile and is not changed. Job result (the
report):

```json
{
  "rebuild_id": "rb_20261210T081500.123Z",
  "library_id": "5f0c…32 hex…",
  "working": "/mnt/okdisk/okphotos-working",
  "picked": "/mnt/okdisk/okphotos-picked",
  "assets": 33634, "by_tier": {"working": 31002, "picked": 2632},
  "folders": 412, "stacks": 380, "edited": 1250, "sidecars_used": 4120,
  "no_sidecar": [{"root": "picked", "path": "2026/Kyoto/L1000123.DNG", "reason": "no sidecar", "asset_id": 17}],
  "damaged": [], "duplicates": [], "renamed": [], "failed": [],
  "not_recovered": ["collections and collection membership (sidecars do not carry them)", "…"]
}
```

| Member | Meaning |
|---|---|
| `assets`, `by_tier`, `folders`, `stacks` | what the candidate holds |
| `edited`, `sidecars_used` | photos whose current edit, and whose marks, keywords and edit, came from their sidecar (as stored: a starred photo unpicked on purpose stays unpicked) |
| `no_sidecar` | photos catalogued without a usable sidecar (`reason`: `no sidecar`, or why it was not used): no stars, label or edit; `pick` in the picked root, `none` in the working root |
| `damaged` | truncated photos (catalogued, never promoted) and empty files (not catalogued) |
| `duplicates` | further copies of a photo already catalogued from another place; left on the root for the next verify (`both_tiers` or `unknown`) |
| `renamed` | a name that clashed (case-insensitively) with another photo of the folder in the other tier: catalogued with a `-2` suffix, which the next apply gives the file |
| `failed` | files that could not be catalogued (unreadable, at the top of a root, …) |
| `not_recovered` | text lines: what a rebuild cannot bring back (STORAGE.md 11) |

Each file entry is `{"root", "path", "reason", "asset_id"?}`; `asset_id` is the id in the
candidate. A cancelled or failed job leaves no candidate. A daemon killed during the job leaves
an unfinished candidate that cannot be installed; the next rebuild removes it.

**POST /api/storage/rebuild/install** `{"rebuild_id": "rb_…", "replace": false}` →
`202 {"job_id": "…"}` (job kind `catalog_rebuild`). `replace` must be `true` when a library
exists (`409 library_exists`). `404 rebuild_not_found` when `rebuild_id` is not the latest
complete candidate (a newer rebuild replaced it, it was installed, or its job did not finish).
`409 job_running` as above. The job installs the candidate as a restore installs a snapshot (9):
from the swap until the new catalog is open, catalog endpoints answer `503 unavailable`; the
previous catalog, if any, is kept beside it as `okphotos.db.replaced-<time>`; the two tier paths
are written to `config.json` (the backup root and the settings are kept), and the daemon sends the
events of a restore (`assets` and `folders` with `reason: "restore"`, `settings`, a `root` event
per root). Job result:
`{"rebuild_id": "rb_…", "library_id": ID, "assets": 33634, "replaced": "okphotos.db.replaced-20261210T081500Z"}`
(`replaced` is `null` when there was no catalog). Afterwards the normal plan shows only what the
roots do not reflect (sidecars to write for photos that had none, renames of clashing names, held
demotions of damaged photos found in the picked root); a quick verify reports the duplicates.

The same rebuild runs with the daemon stopped as `okphotosd rebuild-catalog [--state DIR]
[--cache DIR] [--working DIR] [--picked DIR] [--dry-run] [--replace] [--json]`: it prints the
report (with `--json` the result above without `rebuild_id`, plus `installed`), then installs the
candidate, or with `--dry-run` removes it. It refuses to replace an existing catalog without
`--replace` (exit status 4, before anything is read) and exits 3 while a daemon holds STATE.

### 8.9 Shared previews

Optional shared rendition endpoints backed by the per-session shared preview engine when the
`previews` root (8.1) is configured. See [STORAGE.md](STORAGE.md#shared-previews-previews-root)
for OKDisk server prerequisites (`previews` role, `/_okdisk/v1/batch`, `/_okdisk/v1/replace`),
dedicated `okdisk://` setup, in-JPEG freshness metadata, fallback rules, and share-level retention.

**POST /api/storage/previews/build** `{}` → `202 {"job_id": "…"}` (job kind `previews_build`,
exclusive and cancellable via `POST /api/jobs/{id}/cancel`). Backfills missing or stale shared
thumbnails (≤ 384 px) and rendered previews (≤ 2048 px) on the `previews` root ("Build Missing
Previews" in Settings). Safely rerunnable: already-current shared objects are skipped, while
missing or stale ones may read originals from the tier roots to render and publish updates.
Errors: `400 bad_request` (unknown fields), `409 no_library`, `409 job_running` (`job_id`),
`503 root_offline` (`root: "previews"`).

**POST /api/storage/previews/warm** `{"ids": [4211, 4212]}` → `200 {"ok": true}`. Cancellable
best-effort viewport hint (aborting the HTTP request cancels in-flight warm work) for up to 64
asset IDs. Warms shared **thumbnails only** into the local disposable SSD cache via coalesced
shared reads and never reads or renders originals. Safe no-op when `previews` is unset or offline.

---

## 9. Backup (C4)

Snapshot object:

```json
{"name": "okphotos-20261210T030000Z.db.gz", "at": "2026-12-10T03:00:00Z", "size": 48200100,
 "sha256": "c0ffee…", "schema": 1, "assets": 33634, "state": "ok", "latest": true}
```

`state`: `ok` (listed in the backup root and verified when written), `local` (staged under STATE
by a running backup, not yet verified on the backup root), `missing` (recorded in the catalog but
not found on the root),
`unverified` (found on the root without a catalog record). `GET /api/backup` reads only the
catalog and reports `ok`, `local` and `missing` (`missing` once a listing of the root found the
file gone; these are the values of `backups.state`, STORAGE.md 10). `GET /api/backup/snapshots`
reads the root and reports `ok`, `missing` and `unverified`; with no library every snapshot it
finds is `unverified`, and restore checks it. `latest` marks the one `catalog/latest.json` points
at. `schema` and `assets` are the manifest's `schema_version` and `asset_count`. `sha256`,
`schema` and `assets` are `null` for an `unverified` snapshot that neither the catalog nor the
manifest describes (the listing does not read snapshot files).

**GET /api/backup**

```json
{
  "state": "idle",
  "error": null,
  "root": {"role": "backup", "path": "/mnt/okdisk/okphotos-backup", "state": "online"},
  "schedule": {"mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false},
  "retention": {"daily": 7, "weekly": 4, "monthly": 12},
  "last": { /* Snapshot */ },
  "last_attempt_at": "2026-12-10T03:00:00Z",
  "next_at": "2026-12-11T03:00:00Z",
  "snapshots": [ /* Snapshot…, newest first */ ]
}
```

`state`: `idle`, `running`, `failed` (the last attempt failed; `error` has `{error, message}`).
`schedule` and `retention` are changed through settings (section 10). The list comes from the
catalog's `backups` table and does not touch the backup root.

**POST /api/backup/run** (no body, or `{}`) → `202 {"job_id": "…"}` (job kind `backup`). Job
result: `{"snapshot": Snapshot, "pruned": ["okphotos-20261101T030000Z.db.gz"]}`. If the backup
root is not online nothing is taken or staged: the job ends `failed` with `root_offline`, and the
backup is retried (with the retry backoff of STORAGE.md 5.1, and at the next trigger) with a fresh
snapshot. Scheduled backups skipped this way start no job; `GET /api/backup` and the `backup`
event report them as `failed` with `root_offline`. `409 job_running`.

**GET /api/backup/snapshots** `?root=&validate=` → `{"root": PATH, "library_id": ID|null, "snapshots": [Snapshot…]}`
read from the backup root itself (its `latest.json` and directory listing). `root` is an absolute
path or OKDisk URI and defaults to the configured backup root when present in `config.json`
(required when neither a library nor a configured backup root exists). With `validate=1`, each
snapshot file is validated read-only (hash, gzip CRC/length, SQLite integrity, schema version,
and `library_id`) using temporary var storage, populating `valid`, `error` (when invalid),
`sha256`, `schema`, and `assets`, with `latest` marking the newest valid snapshot. `404 fs_not_found`,
`409 marker_missing` when the path has no marker, `409 root_foreign` when its marker is not a
`backup` marker (or, with a library, belongs to another library), `503 root_offline` when the
configured backup root is offline.

**POST /api/backup/restore**

```json
{"root": "/mnt/okdisk/okphotos-backup", "snapshot": "okphotos-20261210T030000Z.db.gz", "replace": false, "keep_settings": true}
```

| Field | Meaning |
|---|---|
| `root` | backup root path; optional when a library or configured backup root exists (defaults to the configured one) |
| `snapshot` | snapshot name, or `null` for the newest one whose gzip stream and SQLite integrity check pass |
| `replace` | must be `true` to replace an existing library's catalog; otherwise `409 library_exists` |
| `keep_settings` | optional boolean, default `true`: preserve current `config.json` settings and already-configured storage root paths instead of overwriting them from the snapshot (unset root paths are still filled from the snapshot) |

→ `202 {"job_id": "…"}` (job kind `restore`). The job fetches and verifies the snapshot, installs
it as the catalog (the previous catalog file is kept beside it as `okphotos.db.replaced-<time>`),
takes the root paths and settings recorded in it (STORAGE.md 7.1, `settings` table) into
`config.json`, and starts a quick verify. Job result:
`{"snapshot": Snapshot, "library_id": ID, "assets": 33634, "verify_job_id": "…"}`;
`verify_job_id` is `null` when a tier root is not online: the restored library keeps needing that
verify, and the daemon starts it at its next start when both tier roots are online (or verify both
roots from Storage; the first complete verify of both does the reconcile, STORAGE.md 11). The backup
root the restore came from (`root`, when given) replaces the backup path recorded in the snapshot.

While the snapshot is fetched and checked the library works as before. From the moment the checked
snapshot is swapped in until the restored catalog is open, catalog endpoints return
`503 unavailable` (and `GET /api/status` reports `"library": null`). The event stream,
`GET /api/status`, `GET /api/jobs` and `GET /api/jobs/{id}` keep answering throughout, so a client
follows the restore job by polling it. After it, clients get a new `hello`-equivalent
state by refetching; the daemon sends `assets` with `reason: "restore"`, `ids: null,
folder_ids: []`, a `folders` event with `reason: "restore"`, a `settings` event and a `root`
event per root. Errors: `404 snapshot_not_found`, `422 snapshot_invalid` (also for a snapshot
whose `library_id` differs from the backup root's marker), `409 library_exists`,
`409 job_running` (also while an `import`, `import_in_place`, `storage_apply`, `storage_verify`,
`trash_empty`, `backup` or `catalog_rebuild` job runs: a restore waits for none of them), and the errors of
`GET /api/backup/snapshots` for `root`.

---

## 10. Settings (C4)

**GET /api/settings** → the whole settings object. **PUT /api/settings** takes any subset of it
and merges recursively (objects merge, other values replace); it returns the whole object and
emits a `settings` event. An unknown key or invalid value: `400 bad_request` with a dotted
`param` (for example `apply.policy`).

```json
{
  "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
  "auto_demote": false,
  "verify": "hash",
  "transfers_per_root": 2,
  "watchdog_seconds": 30,
  "cache": {
    "originals_cap_bytes": 0,
    "previews_cap_bytes": 1000000000,
    "embedded_cap_bytes": 0,
    "proxies_cap_bytes": 1000000000,
    "inbox_min_free_bytes": 20000000000
  },
  "backup": {
    "schedule": {"mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false},
    "retention": {"daily": 7, "weekly": 4, "monthly": 12}
  },
  "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60}
}
```

| Key | Values | Default |
|---|---|---|
| `apply.policy` | `manual`, `scheduled` (daily at `apply.at`), `idle` (after `apply.idle_minutes` without API input) | `manual` |
| `apply.at` | `HH:MM`, local time of the machine | `02:00` |
| `apply.idle_minutes` | 1 to 1440 | 15 |
| `auto_demote` | boolean: let `scheduled` and `idle` applies include demotions | `false` |
| `verify` | `hash` (fetch and compare SHA-256) or `size` (weak) | `hash` |
| `transfers_per_root` | 1 to 8 | 2 |
| `watchdog_seconds` | 5 to 600 | 30 |
| `cache.*_cap_bytes` | ≥ 0 (0 = on-demand only; deleted immediately when unpinned) | originals `0`, previews `1 GB`, embedded `0`, proxies `1 GB` |
| `cache.inbox_min_free_bytes` | ≥ 1 GiB: checked before each copy | ¼ of free STATE space when config.json is first created, bounded to 1 GiB–20 GB; 20 GB if unavailable |
| `backup.schedule.mode` | `daily` (at `at`), `interval` (every `interval_minutes`, 15 to 10080), `off` | `daily` |
| `backup.schedule.at` | `HH:MM`, local time; used by `daily` | `03:00` |
| `backup.schedule.interval_minutes` | 15 to 10080, or `null`; required (not `null`) with `interval` | `null` |
| `backup.schedule.after_apply` | boolean: also back up after each applied batch | `false` |
| `backup.retention.daily/weekly/monthly` | 1 to 365 / 0 to 520 / 0 to 1200 | 7 / 4 / 12 |
| `deep_verify.mode` | `off`, `nightly` (one slice of `slice_minutes` at `at`, PLAN 6.10) | `off` |
| `deep_verify.at` | `HH:MM`, local time | `01:00` |
| `deep_verify.slice_minutes` | 5 to 600 | 60 |

Root paths are not settings; they are set through `PUT /api/storage/roots`. Settings exist before
a library does (they live in `config.json`). Once a library exists, every change is also copied
into the catalog (STORAGE.md 7.1), so a backup snapshot carries the settings and root paths and
restore brings them back.

Changes take effect at once. `transfers_per_root` and `watchdog_seconds` reopen the roots (the
storage engine stops between steps and resumes; an apply job running then ends, and its batch
continues under a new `storage_apply` job, 2.3). `cache.inbox_min_free_bytes` applies to imports
started after the change. The PUT is always followed by a `settings` event.

---

## 11. Error codes

`param`, `field` and the other extras are top-level members of the error object.

| Code | Status | Extra | Meaning |
|---|---|---|---|
| `bad_host` | 421 | | `Host` is not `127.0.0.1:<port>` or `localhost:<port>` |
| `origin_not_allowed` | 403 | | foreign `Origin` |
| `cross_site_request` | 403 | | `Sec-Fetch-Site` is not `same-origin` or `none` |
| `header_required` | 403 | | a non-GET request without `X-OKPhotos: 1` |
| `method_not_allowed` | 405 | | wrong method for the path, or `OPTIONS` |
| `not_found` | 404 | | no such path |
| `invalid_json` | 400 | | body is not one JSON object |
| `unsupported_media_type` | 415 | | body without `Content-Type: application/json` |
| `too_large` | 413 | | body over 1 MiB |
| `bad_request` | 400 | `param` | missing, mistyped, unknown or out-of-range field or query parameter |
| `bad_filter` | 400 | `param` | invalid filter (section 3); `param` is the filter parameter name |
| `bad_params` | 400 | `field` | develop params rejected (PARAMS.md); `field` is the dotted key |
| `conflict` | 409 | varies | a uniqueness or state conflict with no more specific code |
| `not_implemented` | 501 | `owner` | the endpoint's package has not landed; `owner` names it (section 12) |
| `unavailable` | 503 | `root`? | temporarily impossible: shutting down, restore in progress, too many event streams, a rendition that needs an offline root |
| `internal_error` | 500 | | a bug or an unexpected failure; details are in the daemon log |
| `no_library` | 409 | | no catalog yet (1.5) |
| `library_exists` | 409 | | restore, or the install of a rebuilt catalog, without `replace: true` |
| `asset_not_found` | 404 | `ids`? | unknown asset id or `sha` |
| `folder_not_found` | 404 | | |
| `folder_exists` | 409 | | sibling folder with the same name (case-insensitive) |
| `folder_not_empty` | 409 | | delete of a folder with assets or subfolders |
| `has_virtual_copies` | 409 | `ids` | trashing an original with surviving virtual copies without `with_copies: true` |
| `virtual_copy` | 409 | `ids` | operation not allowed directly on a virtual copy (e.g. moving without its master) |
| `trashed` | 409 | `ids` | operation cannot run on a trashed photo (e.g. virtual copy or duplicate) |
| `filter_not_found`, `preset_not_found`, `keyword_not_found`, `collection_not_found` | 404 | | |
| `no_preview` | 404 | | no rendition exists for this asset or scan item |
| `unsupported_file` | 409 | `reason` | the asset cannot be developed (4.1 `develop.reason`) |
| `edit_conflict` | 409 | `edit_rev`, `params` | `base_rev` does not match the stored edit |
| `session_gone` | 404 | | unknown or closed Develop session |
| `superseded` | 409 | | a newer render or histogram request replaced this one |
| `not_ready` | 503 | | the session's base image is still being fetched or decoded |
| `decode_failed` | 422 | | the C core could not decode or render the file; `message` is the core's |
| `job_not_found` | 404 | | |
| `job_finished` | 409 | | cancel of a job that already ended |
| `job_running` | 409 | `job_id` | a job of this exclusive kind is already running |
| `interrupted` | (job error only) | | the daemon stopped while the job ran |
| `fs_not_found` | 404 | | filesystem path does not exist |
| `fs_denied` | 403 | | filesystem path is not readable |
| `fs_not_dir` | 400 | | filesystem path is not a directory |
| `source_in_state` | 409 | | import source inside STATE, CACHE, the backup root or the previews root |
| `scan_not_found` | 404 | | unknown or expired scan |
| `scan_not_ready` | 409 | | import of a scan that is not `done` |
| `root_invalid` | 400 | `param`, `reason` | a root path breaks a rule of 8.1 |
| `marker_missing` | 409 | `roles`? | a root path has no marker and `create_markers` was not set |
| `root_foreign` | 409 | `roles` | a root path carries another library's or role's marker |
| `root_in_use` | 409 | `roles` | a root path cannot be changed while assets are stored there |
| `root_offline` | 503 | `root` | the operation needs a root that is not `online` |
| `plan_stale` | 409 | `current_plan_id` | the plan changed since it was fetched |
| `plan_empty` | 409 | | apply selected no operations |
| `op_not_found` | 404 | | |
| `snapshot_not_found` | 404 | | |
| `snapshot_invalid` | 422 | | snapshot fails its hash, gzip or SQLite integrity check |
| `rebuild_not_found` | 404 | | no complete rebuilt catalog with this `rebuild_id` (8.8) |

Codes that appear only inside objects (`Op.last_error`, job `error`, per-item `failed` lists):
`io_error`, `read_error`, `no_space`, `timeout`, `hash_mismatch`, `rename_refused`, `dest_exists`,
`source_missing`, `cancelled`, `interrupted`, plus any code of the table.

---

## 12. Endpoint index and owners

Until the owning package lands, each endpoint returns `501 not_implemented`. `+` marks endpoints
that are not in the PLAN section 8 list (section 13).

| Method and path | Section | Owner |
|---|---|---|
| `GET /`, `GET /static/*` | 1.1 | WP-00, C1 |
| `GET /api/status` | 2 | WP-00, C1 |
| `GET /api/dev/chart` + | 2 | WP-00 |
| `GET /api/events` | 2 | C1 |
| `GET /api/jobs`, `GET /api/jobs/{id}` +, `POST /api/jobs/{id}/cancel` | 2.3 | C1 |
| `GET /api/folders`, `POST /api/folders` | 4.2 | C2 |
| `GET /api/assets`, `GET /api/assets/{id}` | 4.3 | C2 |
| `GET /api/assets/ids` +, `POST /api/assets/batch` + | 4.3 | C2 |
| `GET /api/assets/facets` | 4.4 | C2 |
| `POST /api/assets/marks` | 4.5 | C2 |
| `POST /api/assets/trash` +, `POST /api/assets/move` +, `POST /api/assets/virtual-copy` +, `POST /api/assets/duplicate` + | 4.6 | C2 |
| `GET /api/filters`, `POST /api/filters`, `DELETE /api/filters/{id}` | 4.7 | C2 |
| `GET /api/keywords` +, `POST /api/assets/keywords` + | 4.8 | C2 |
| `GET /api/collections` +, `POST /api/collections` +, `POST /api/collections/{id}/assets` +, `DELETE /api/collections/{id}` + | 4.8 | C2 |
| `GET /img/thumb/{sha}/{rev}`, `GET /img/preview/{sha}/{rev}`, `GET /img/embedded/{sha}` | 5 | C2 |
| `GET /api/assets/{id}/edit`, `PUT /api/assets/{id}/edit` | 6.1 | C3 |
| `GET /api/assets/{id}/edit/history` + | 6.1 | C3 |
| `POST /api/develop/prefetch`, `POST /api/develop/open`, `POST /api/develop/close` + | 6.2 | C3 |
| `POST /api/develop/render` | 6.3 | C3 |
| `POST /api/develop/histogram` | 6.4 | C3 |
| `POST /api/develop/wb-pick` + | 6.4 | C3 |
| `POST /api/edits/paste` | 6.5 | C3 |
| `GET /api/presets`, `POST /api/presets`, `DELETE /api/presets/{id}` + | 6.5 | C3 |
| `GET /api/export/presets`, `POST /api/export/presets`, `DELETE /api/export/presets/{id}` | 6.6 | C3 |
| `GET /api/export/gpu`, `POST /api/export` | 6.6 | C3 |
| `GET /api/fs/list` | 7 | C4 |
| `GET /api/import/sources` | 7 | C4 |
| `POST /api/import/scan`, `GET /api/import/scan/{scan_id}` +, `GET /api/import/scan/{scan_id}/items` + | 7 | C4 |
| `GET /img/scan/{scan_id}/{index}` + | 7 | C4 |
| `POST /api/import`, `POST /api/import/in-place` | 7 | C4 |
| `GET /api/storage/roots`, `PUT /api/storage/roots`, `POST /api/storage/roots/probe` | 8.1 | C4 |
| `GET /api/storage/plan`, `GET /api/storage/plan/items` + | 8.2 | C4 |
| `POST /api/storage/apply` | 8.3 | C4 |
| `GET /api/storage/ops`, `POST /api/storage/ops/retry` + | 8.4 | C4 |
| `GET /api/storage/cache`, `POST /api/storage/cache/evict`, `GET /api/storage/temp` +, `PUT /api/storage/temp` + | 8.5 | C4 |
| `POST /api/storage/verify` | 8.6 | C4 |
| `POST /api/storage/trash/empty` + | 8.7 | C4 |
| `POST /api/storage/rebuild` +, `POST /api/storage/rebuild/install` + | 8.8 | C4, B7 |
| `POST /api/storage/previews/build` +, `POST /api/storage/previews/warm` + | 8.9 | C4 |
| `GET /api/backup`, `POST /api/backup/run`, `POST /api/backup/restore` | 9 | C4 |
| `GET /api/backup/snapshots` + | 9 | C4 |
| `GET /api/settings` +, `PUT /api/settings` + | 10 | C4 |

---

## 13. Decisions beyond PLAN.md

Shapes the plan left open and what was chosen. Each can be revisited in a `contract:` commit.

1. **`X-OKPhotos: 1` is required on every non-GET/HEAD request**, not only on mutations, so
   `POST /api/develop/render` needs it too. GET is exempt because `<img>` and `EventSource` cannot
   send it.
2. **`captured_at` has no timezone** (camera wall clock, unconverted). It is the one timestamp
   that is not RFC 3339 UTC. `from`/`to` compare against its date part.
3. **Filter lists** accept comma lists and repeated parameters alike; `\,` escapes a comma in
   `camera` and `lens`; single-valued parameters may not repeat. `pending=0` is accepted beside
   the plan's `pending=1`. Ranges accept a bare number as `N..N`. `sort` direction defaults to
   `asc`.
4. **Extra scope parameters** `stacks` (default `collapse`: only stack tops are listed) and
   `trashed` (default `0`). In `collapse` mode a non-top stack member is hidden even when the
   filter would match it and not its top (for example `kind=jpeg` on RAW+JPEG pairs); the UI
   switches to `expand` for such filters.
5. **`GET /api/assets/ids` and `POST /api/assets/batch`** were added beside keyset pagination: a
   virtualised 100,000-photo grid needs random access and select-all needs every id.
6. **Counts on the first page only**: `matched` and `total` are `null` on pages requested with
   `after`.
7. **Marks**: `rating_delta` for `[` and `]`; a per-asset `items` form so undo can restore mixed
   values in one transaction; the response carries `prev` for undo; `with_stack` defaults to
   `true` in the uniform form (not accepted in `items`) so a RAW+JPEG pair shares marks and tier.
   **R1 versus I7, deliberately:** PLAN R1 ("a write that sets rating ≥ 1 picks") and I7 ("no
   write that lowers a rating changes the flag") overlap for a lowering write that still leaves
   stars. I7 wins. Raising or setting stars on a write with no flag picks (an unchanged value
   counts as setting); **lowering or clearing stars never changes the flag, even on an unpicked
   photo** (`[` on an unpicked 4-star photo leaves it unpicked at 3). STORAGE.md 12 says the same.
8. **Trash, move, keywords, collections, settings, edit history, preset delete, develop close,
   WB picker, job detail, ops retry, plan items, scan result, scan thumbnails, backup snapshot
   listing** are endpoints the plan's list does not have but its features (6.3, 6.6, 6.10, 6.14,
   section 9) need. They are marked `+` in section 12. `POST /api/folders` also has a `delete`
   op (empty folders only) beside the plan's create, rename and move.
9. **Image `rev` mismatch** serves the current rendition with `no-store` instead of failing, and
   a stale rendition is served (flagged) when the current one cannot be produced offline.
   `thumb` and `preview` are upright; `embedded` is the camera's bytes and the client applies
   `orientation`.
10. **Import scan is a job** with a pollable scan object and paged items, because deciding
    duplicates on a 65 GB card is not instant. Each file has one status with a fixed precedence;
    the import itself always decides duplicates by hash.
11. **`plan_id` is a digest of the diff**; apply recomputes the plan and refuses a different one
    with `plan_stale`. Demotions are approved by naming `demote` in `kinds`; there is no
    per-asset approval.
12. **Verify produces a stored repair plan** applied through the same apply endpoint, with repair
    kinds `restore`, `forget` (held), `adopt`, `remove_part`, `release_duplicate`.
13. **Root setup** needs all three paths in one `PUT`; markers are written only with
    `create_markers: true`; the first successful `PUT` creates the library.
14. **Op states and step names** (8.4) are those of STORAGE.md section 8, which is where they
    are defined. WP-B4 may refine the step names in a contract commit to both files.
15. **SSE has no replay**: every connection starts with `hello`, and clients refetch after a
    reconnect. Job changes use one `job` event carrying the whole job object instead of one event
    name per transition.
16. **Restore on a new install** takes the backup root path in the request, and
    `GET /api/backup/snapshots?root=` lists what is there before any library exists.
17. **Export** takes `ids` or a `filter` string, writes to a local directory outside the storage
    roots, and offers only `srgb` in v1.
18. **Catalog rebuild** (8.8) is two jobs of one kind: building a candidate with its report, and
    installing it after review. The candidate is kept under STATE between the two, so a large
    library is read only once; the command line `okphotosd rebuild-catalog` does both with the
    daemon stopped.
19. **Unknown body fields and query parameters are rejected** (`bad_request` with `param`), to
    catch client mistakes early.
20. **Develop render waits for the base** up to 30 s (`not_ready` after that) and reports the base
    scale used in `X-OKPhotos-Scale`.
21. **Stored edit or none.** `params: null` means "no stored edit"; the asset is then rendered
    with its image defaults. `PUT` with `params: null` is Reset. Stored params are absolute
    (relative to the generic defaults), so a later change to how image defaults are computed
    never changes the meaning of an existing edit or sidecar.
22. **`core.caps`** in `GET /api/status` lists the real parts of the C core.
23. **Import ignores names starting with `.`** (section 7), above all the macOS AppleDouble
    `._*` files the WP-S0 census found beside real photos. The scan reports their number as
    `ignored`. Directories below the source that are a storage root, STATE or CACHE are skipped,
    and a source inside the backup root is refused.
24. **The probe runs only on a configured root.** Probing an arbitrary path would write into a
    directory without this library's marker (STORAGE.md 3.1, I8), possibly an empty mount
    point. `PUT /api/storage/roots` starts a probe for each root it adds or changes.
25. **`held` follows `auto_demote`**: the `demote` group is held unless `auto_demote` is on;
    `forget` is always held. Apply's default `kinds` are the groups that are not held, under every
    policy.
26. **An asset with a live operation gets nothing new in the plan** until that operation ends,
    so operations left `blocked` or `retrying` after an apply job are never duplicated; they are
    counted in `in_flight.ops`.
27. **`edited` means "has a stored edit"** (`params` not `null`), in the asset object and in the
    filter alike, so a stored `{"v": 1}` is edited.
28. **Settings and root paths are copied into the catalog** so that restore brings them back
    from a snapshot (PLAN 6.2 keeps them in `config.json`, which stays authoritative).
29. **Clarifications made by WP-C2** (questions raised by WP-D1): the canonical query keeps `:` and
    `,` literal and requests may use either encoding (3.4); `library.picked` in status is the
    actual picked tier, not the pick flag (2); a literal path segment belongs to its endpoint under
    every method, so a wrong method is `405`, not another endpoint (1.1); a marks write that
    changes a value reports `sidecar_put` where the marks table says "nothing" (4.5); renditions
    carry strong `ETag`s and answer `If-None-Match` with `304` (5); the nullable members of the
    asset detail (4.1).
30. **Clarifications made by WP-C4** (questions raised by WP-B5, B6, D4 and D5): the job object
    carries `refs` (the scan, import, batch or role it works on), so a resumed import is known
    from its first `job` event (2.3); cancelling an import ends it for good, only a daemon stop
    leaves it resumable (7); `POST /api/import` refuses top-level files with dest `""` as
    `param: "dest_folder"` (7); scan items only grow at the end (7); a `cache` event follows
    every change of `inbox.paused` (8.5); the `batch` event counts `retrying` and `blocked` (2);
    PUT of roots leaves unchanged paths unchecked and reports errors in a fixed order (8.1);
    the restore's 503 window is the swap, and status, jobs and events answer throughout (9);
    jobs have no pause (1.8); verify progress units (8.6); settings take effect at once (10).
