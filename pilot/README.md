# OkCore C pilot: a read-only OKPhotos thumbnail grid

An isolated, opt-in experiment: can the OKPhotos library grid be served by a small C program on
the OkCore host (a sibling project, consumed only as a binary SDK) instead of the Go daemon? `build/okphotos-grid` serves the
embedded web UI, `GET /api/status`, `GET /api/assets` and `GET /img/thumb/{sha}/{rev}` from the
production catalog schema and cache layout, read-only, on `127.0.0.1` only.

Nothing in the product depends on it: `make build`, `make test` and `make ci` do not touch
`pilot/`, and the daemon is unchanged. The root `Makefile` only includes `pilot/pilot.mk`.

```
make okcore-pilot      # build/okphotos-grid
make okcore-run        # seed build/okcore-pilot/root if needed, serve it; first line is the URL
make okcore-check      # unit + HTTP integration tests (a no-op when nothing changed)
make okcore-fixture OKCORE_FIXTURE=/abs/new/dir [OKCORE_ASSETS=500]   # a fixture for benchmarks
```

`okcore-run` takes `OKCORE_PORT=N` (default 0, an ephemeral port) and `OKCORE_ROOT=DIR` (another
pilot root). The program itself: `build/okphotos-grid --root DIR [--port N]`. It prints
`http://127.0.0.1:PORT/` as its first stdout line and stops cleanly (exit 0) on SIGINT/SIGTERM.

## SDK

The pilot needs the OkCore SDK **0.2.0 or newer** (`ok_config.workers`, `ok_config.fallback`
for `/img/thumb/...`, `OK_MAX_BYTES` = 2 MiB response bodies, `ok_req_header`, `ok_res_cache`,
`ok_res_not_modified`, `ok_res_header`; 0.1's 16 KiB limit is smaller than real thumbnails).
`OKCORE_SDK` defaults to the vendored in-tree OkCore 0.4.2 SDK at
`third_party/okcore/<os>-<arch>/` (pinned in `third_party/okcore/sdk.mk`; see
`third_party/okcore/README.md`).

Every build checks the pinned `SHA256SUMS` digest and verifies every file in the SDK through
`third_party/okcore/verify-sdk.sh` **before** running `ok-embed` or linking `libokcore.a`, and
refuses a 0.1 SDK (`pilot/src/main.c` also fails to compile against one). To use a different
verified local SDK (for example an older 0.2.x or 0.3.x copy), pass both the path and its
manifest SHA-256 explicitly:

```
SHA=$( (sha256sum < /path/to/okcore-sdk/SHA256SUMS 2>/dev/null || shasum -a 256 < /path/to/okcore-sdk/SHA256SUMS) | cut -c1-64 )
make okcore-pilot OKCORE_SDK=/path/to/okcore-sdk OKCORE_SDK_SHA256="$SHA"
```

The build relinks only when the *contents* of the SDK (`SHA256SUMS`), the sources or the web
files change, or the SDK path or the compiler flags (cksum stamps in `pilot.mk`, not mtimes).

Build and run need only `cc`, `make` and the system `libsqlite3` (the daemon's existing
dependency); the fixture and tests add the `sqlite3` CLI, `sha256sum`, `curl` and `jq`. No Go,
Python, npm or network.

## Layout

| Path | What |
|---|---|
| `src/grid.c`, `src/grid.h` | host-agnostic logic: open a pilot root, catalog connection pool, the three endpoints, JSON |
| `src/main.c` | OkCore glue: routes, fallback, 4 workers, signals, the URL line |
| `web/` | the UI (`index.html`, `app.js`, `app.css`), embedded with `ok-embed` beside the SDK's `ok/ok.css` and `ok/ok.js` |
| `fixture/seed.sh` | makes a fresh pilot root |
| `tests/unit.c` | `grid_serve` without sockets: bytes, statuses, errors, cache metadata, If-None-Match, cross-site, paging, 12 threads, refusals |
| `tests/run.sh` | the real binary over HTTP with curl: static files, bytes, HEAD, cache headers, 304, errors, guards, 16 concurrent clients, clean stops |
| `pilot.mk` | the make targets |

## Pilot root and fixture

The grid serves only a **pilot root**, a directory made by `fixture/seed.sh`:

```
ROOT/OKCORE-PILOT-ROOT            marker; first line "okphotos-okcore-pilot-root v1"
ROOT/state/catalog/okphotos.db    the production catalog schema (every internal/catalog/migrations
                                  file applied as catalog.Migrate does, same schema_migrations rows)
ROOT/state/inbox/i_00001/<sha>.*  originals of the inbox assets
ROOT/cache/thumbs/ab/cd/<sha>-<rev>.jpg    thumbnails, docs/STORAGE.md 4
ROOT/fixture.tsv                  expectations for the tests (never read by the server)
```

`seed.sh` refuses an existing directory, builds under `ROOT.partial.<pid>` and renames at the
end, and makes every file read-only (directories stay writable so `make clean` works). All
images come from the C core: `okphotoctl export` of its synthetic test chart. No photos, sample
drives or user state are read. The fixed 12 cases are:

| Asset | Case | `GET /img/thumb/{sha}/{rev}` |
|---|---|---|
| `DSCF0001`–`0004.JPG` | JPEG originals: landscape, portrait, square, panorama (unknown capture time) | 200 |
| `DSCF0005.JPG` | detailed chart, thumbnail at quality 97: **29 KiB** (> 16 KiB) | 200 |
| `L1000006.DNG` | RAW on the (unconfigured) working root, edited: `edit_rev` 2, thumbnail rev 2 rendered with its edit (rotated) | 200 |
| `L1000007.DNG` | RAW, `edit_rev` 3, only a rev-2 thumbnail cached (stale) | 503 `unavailable`, `root: "working"` |
| `DSCF0008.JPG` | no thumbnail in the cache | 503 `unavailable`, `root: null` |
| `MVI_0009.MOV` | video (placeholder bytes) | 404 `no_preview` |
| `SCAN0010.TIF` | TIFF scan (`other`/`tiff`), a real 8-bit TIFF original | 200 |
| `DSCF0011.JPG` | trashed: not listed, thumbnail still served (as Go does) | 200 |
| `DSCF0012.JPG` | rejected, red label | 200 |

Assets 13..N are generated JPEGs with unique sizes and varied exposure, white balance and
saturation. Thumbnails use the production edge (384 px) and quality (85) except the one above:
the synthetic chart compresses far better than a photograph (real 384 px q85 thumbnails are
commonly 20–40 KiB), so quality 97 is how the fixture exercises bodies above 16 KiB.

The RAW rows have no original anywhere: their SHA-256 is that of a fixed placeholder string
(only the catalog identity and the thumbnail matter here). The video's "original" is a short
text file.

## Supported

Only `GET` and `HEAD` (OkCore answers other methods with 405). Cross-site requests are refused as
in docs/API.md 1.2: OkCore checks `Host` (`127.0.0.1:PORT`/`localhost:PORT`) and `Origin` for
every path (`403 {"error":"forbidden"}`); for the dynamic paths the grid also refuses an `Origin`
other than `http://127.0.0.1:PORT`/`http://localhost:PORT` (`403 origin_not_allowed`) and any
`Sec-Fetch-Site` other than `same-origin`/`none` (`403 cross_site_request`), before routing. The
embedded static files are served by OkCore without the `Sec-Fetch-Site` check (they are public
UI code, `Cross-Origin-Resource-Policy: same-origin`).

- **`/`, `/index.html`, `/app.js`, `/app.css`, `/ok/ok.css`, `/ok/ok.js`**: the embedded UI.
- **`GET /api/status`**: `app`, `version`, `api`, `pid`, `started_at`, `port`, and `library`
  with `library_id`, `schema`, `assets`, `picked`, `trashed`, `inbox {count, bytes}` computed by
  the same queries as the daemon; plus `server: "okcore-pilot"` and `okcore` (SDK version). Not
  present: `state_dir`, `cache_dir`, `core`, `roots`, `pending_ops`, `held_demotions`,
  `running_jobs`, `last_backup_at`.
- **`GET /api/assets?limit=&after=`**: the default scope and order of docs/API.md 3
  (`trashed=0`, `stacks=collapse`, `sort=captured_at:asc` then id; unknown capture times first),
  `limit` 1–1000 (default 200), keyset paging with `next`, `matched`/`total` on the first page
  and `null` after, `query: ""`. Items are the API.md 4.1 summary **without** `tier`,
  `want_tier`, `local`, `pending` and the virtual-copy fields (storage state is not part of the
  grid); every other field has the daemon's name, type and value (checked against the Go daemon
  on the same fixture: identical JSON for those fields and the same order). Filters, `sort`,
  `fields` and any other parameter are `400 bad_request` with `param`. The `after` cursor is the
  last item's id (opaque to clients, like the daemon's, but not interchangeable with them).
- **`GET /img/thumb/{sha}/{rev}`**: `sha` 64 lowercase hex, `rev` a non-negative decimal int64
  (else `400 bad_request`, `param`), no query parameters, unknown sha `404 asset_not_found`. The
  body is the exact cache file `thumbs/ab/cd/<sha>-<edit_rev>.jpg`, `image/jpeg`, the same bytes
  the Go daemon serves for a cache hit (no new cache format; checked byte for byte against
  `okphotosd` on a copy of the fixture). A miss is `404 no_preview` for videos and non-TIFF
  "other" files, else `503 unavailable` with `root` (the asset's tier, or `null` in the inbox).
  An entry that exists but cannot be read, or is larger than 2 MiB, is `503 unavailable`.
- **Errors** have the daemon's shape `{"error": code, "message": text[, "param"|"root"]}`; other
  paths are `404 not_found`; `/img/preview/...` and `/img/embedded/...` are `501 not_implemented`.

## Revisions, ETag, staleness

`/img/thumb/{sha}/{rev}` follows the daemon (`internal/server/libraryapi/images.go`). The cache key
always comes from the catalog's `edit_rev` (`cur`), never from the URL.

- **`rev == cur`**: `200`, `ETag: "t-<sha>-<cur>"`,
  `Cache-Control: private, max-age=31536000, immutable` (the URL's bytes never change).
- **`If-None-Match`** listing that tag (comma-separated, `W/` ignored) or `*`, with `rev == cur`:
  `304` with the same ETag and Cache-Control, no body, decided from the catalog alone (as in Go:
  even if the cache file is gone). GET and HEAD alike.
- **`rev != cur`** (client behind or ahead): `200` with the *current* rendition,
  `Cache-Control: no-store`, `ETag: "t-<sha>-<cur>"`, `X-OKPhotos-Rev: <cur>`.
  Difference: Go answers a matching `If-None-Match` here with a no-store 304; OkCore's 304 is
  always immutable, so the pilot sends the full 200 instead (always allowed; browsers never send
  a validator for a no-store response).
- **Errors** (and every JSON response) are `no-store` without ETag.
- An `If-None-Match` sent twice, longer than 2 KiB or with bytes outside visible ASCII is
  ignored (full 200).
- **Stale renditions are not served** (scope). When the current revision is not cached the daemon
  serves an older one with `X-OKPhotos-Stale: 1`; the pilot answers `503 unavailable`.
- **Nothing is generated.** The daemon renders a missing thumbnail on demand from the original;
  the pilot is read-only and answers 503.
- **No `Accept-Ranges`/`Range`** (neither has them).

## Safety rules

- The root must contain the marker; the root itself and every path below it that the grid opens
  (`state`, `state/catalog`, `okphotos.db`, `cache`, `cache/thumbs`, `ab`, `cd`, the file) are
  opened one component at a time with `O_NOFOLLOW`: a symlink anywhere is refused (for the root
  and the catalog) or treated as a cache miss (for a thumbnail, as the Go cache index skips
  non-regular files). Parents of the root path itself may be symlinks.
- File names are built only from the catalog's sha and `edit_rev`; request paths are never used
  as file paths. Every request value is bounded (sha 64, rev 19 digits, limit 4 digits, after 19
  digits, bodies 2 MiB).
- The catalog is opened through the already-validated descriptor (`/proc/self/fd/N`, Linux) with
  `mode=ro&immutable=1` and `PRAGMA query_only`: no locks, journal or WAL. A catalog with an
  `okphotos.db-wal` beside it is refused (it is a live library, not a sealed fixture). The pilot
  never writes anything.
- Immutable inputs are a requirement: changing a pilot root while the grid runs is unsupported
  (SQLite's `immutable` assumes it).

## UI

Responsive thumbnail grid (`auto-fill` columns; S/M/L sizes), kind, edit revision, pick/reject
badges, stars and colour labels, skeleton while loading, per-tile "No preview"/"Unavailable"
states with the server's message, empty and error states with Retry, infinite paging, a detail
dialog. Keyboard: Tab reaches the grid (one tab stop, roving `tabindex`), arrows/PageUp/PageDown/
Home/End move, Enter opens, ←/→ step inside the dialog, Esc closes and restores focus; skip link;
every tile has an accessible name. Themes from the SDK kit (`OK`, `Studio`) scoped to the app's
`.ok-scope` root; size and theme persist in `localStorage`. No external assets or fonts.

## Tests

`make okcore-check` builds the core's `okphotoctl` if needed (it does not run the core's tests),
seeds `build/okcore-pilot/root` (40 assets) when the seeder, the migrations or `okphotoctl`
changed, then runs `tests/unit.c` and `tests/run.sh`. All of that is decided by content (cksum
stamps), so an edit that keeps an old mtime (`cp -p`, `touch -r`, a checkout) still rebuilds and
retests. The pass stamp is removed before the tests and written only after both passed: a failure
reruns next time. With nothing changed it is a no-op (about 0.05 s). To force a rerun:
`rm build/okcore-pilot/check.stamp`.

`tests/run.sh GRID ROOT` works on any pilot root, e.g. a large benchmark fixture. It talks only
to the grid's numeric `127.0.0.1` ephemeral port (`curl -q --noproxy 127.0.0.1 -g`).

## Benchmarking against the Go daemon

Make one fixture and give each server its own copy (the daemon writes to its state: WAL,
`PRAGMA optimize`, `lock`, and missing thumbnails it generates):

```
make core daemon okcore-pilot                       # okphotoctl, okphotosd (Go), okphotos-grid
B=$HOME/data/okphotos-bench                          # a real disk; /tmp is tmpfs here
make okcore-fixture OKCORE_FIXTURE=$B/root OKCORE_ASSETS=2000     # ~0.08 s per asset
cp -R $B/root $B/go && chmod -R u+w $B/go
build/okphotos-grid --root $B/root --port 0                                         # C
build/okphotosd --state $B/go/state --cache $B/go/cache --temp $B/go/tmp --port 0   # Go
```

Then use the URLs of `$B/root/fixture.tsv` rows with status 200 (`/img/thumb/<sha>/<rev>`) and
`/api/assets?limit=N`. Tradeoffs to keep in mind:

- **Same bytes, same cache headers.** Bodies, `ETag`, `Cache-Control` and the 304 path match
  (README "Revisions"). Use a client that does not cache and sends no `If-None-Match`, or measure
  the 304 path separately on both.
- **Connections.** OkCore closes every connection (`Connection: close`); Go keeps them alive.
  Compare with keep-alive off on both, or report both modes.
- **Non-200 rows differ by design**: Go regenerates `DSCF0008`'s thumbnail (on the first request,
  then it is a hit) and serves `L1000007`'s stale rev 2; the pilot answers 503. Leave them out.
- **List work differs**: Go's summary also computes `pending` (an `ops` subquery) and storage
  fields; its status adds root and backup state.
- **Serving path**: the pilot opens and reads each file into memory and OkCore copies it into
  the response (4 workers, one SQLite connection each); Go streams from the file with
  goroutine-per-connection concurrency. Warm the page cache (or drop it) the same way for both.
- **Machine load**: this machine is shared; repeat runs and report spread.

## Not done / TODO

- Verified on the real OkCore 0.2.0 SDK (`make okcore-check`): fallback gets HEAD and unmatched
  paths, 4 workers, 29 KiB bodies, headers/304, clean stops.
- Stale renditions (`X-OKPhotos-Stale`), on-demand generation, keep-alive (OkCore closes every
  connection).
- Previews, embedded JPEGs, filters, sorts, folders, facets, marks: not in the pilot.
- macOS: the catalog is opened via `/proc/self/fd`, so the pilot is Linux-only as specified.
