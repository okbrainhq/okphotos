# Paired thumbnail benchmark: C pilot vs Go reference

An opt-in, offline benchmark that serves the same `/img/thumb/{sha}/{rev}` bytes from the C
pilot (`build/okphotos-grid`) and from the production Go handlers (`goref/`), then times them
with the OkCore SDK's `ok-compare.mjs`. Nothing in `make build`/`test`/`ci` runs it.

```
sh pilot/compare/run.sh
```

Options (environment): `COMPARE_ASSETS` (fixture size, default 300), `COMPARE_ROUNDS` (6),
`COMPARE_REQUESTS` (200), `COMPARE_CONC` (`1,4`), `OKCORE_SDK` (default `build/okcore-0.3.0`),
`OKCORE_SDK_SRC` (local SDK to fetch from, default `../okcore/build/sdk`, the sibling checkout),
`GO`. Needs `make`, `cc`, Go, `node`, `curl`, `jq`, `sqlite3`, `sha256sum`.

## What it does

1. Fetches the SDK into `build/okcore-0.3.0` if missing (`ok-sdk fetch`, read-only source; an
   existing copy is never overwritten), then requires it to verify against its `SHA256SUMS`, be
   version 0.2.x or 0.3.x (anything else, e.g. 0.1 or 0.4, is refused) and include `bin/ok-compare.mjs` — otherwise it stops before building (a stale
   copy without the comparator must be removed by hand). Builds the core, the grid and `goref`
   (`GOTOOLCHAIN=local GOPROXY=off`).
2. Seeds a fresh pilot root (`pilot/fixture/seed.sh`, synthetic images from the core, production
   catalog schema) in a private `mktemp -d` directory `build/compare/run.XXXXXX/`. Cleanup only
   ever removes that directory, and only once this run has created it.
3. Picks the eligible thumbnails from the C catalog: `kind = jpeg`, not trashed or damaged, the
   original present with its catalog SHA-256 and size, and a cache file at the **current**
   `edit_rev`. Stale, missing, trashed and non-JPEG assets are left out (counts are printed). At
   least one eligible thumbnail must be over 16 KiB (`DSCF0005`, 29 KiB). Only those files are
   copied to a fresh input directory for `goref`, which seeds a real Go catalog and cache.
4. Starts both servers on `127.0.0.1:0` (Go stops when the script's pipe closes), checks the
   same file system for both, the Go manifest against the C fixture (sha, rev, size, SHA-256),
   and every path on both servers: 200, `image/jpeg`, immutable current-rev `ETag`, no
   `X-OKPhotos-Stale`/`-Rev`, body SHA-256 equal to the fixture file.
5. Runs `node "$OKCORE_SDK/bin/ok-compare.mjs" --c PORT --go PORT --paths FILE --rounds 6
   --requests 200 --concurrency 1,4`.
6. Fails unless the tool reports `ok`, no errors and equal bytes; prints p95 and req/s per
   concurrency (with the per-round range), stops both servers (each must exit 0) and removes the
   run directory. The full JSON stays in `build/compare/results/<time>.<pid>.txt`.

Any failing step exits non-zero after cleanup; Ctrl-C/SIGTERM exits 130 after cleanup.

## Reading the numbers

- `ok-compare` opens a new connection per request for both servers (OkCore always closes;
  Go keep-alive is not measured).
- Synthetic thumbnails are small (8–30 KiB, median about 12 KiB); only one is over 16 KiB.
- Loopback and a warm page cache: this measures request handling, not disk. The machine is
  shared, so compare the per-round ranges and repeat runs before drawing conclusions.
