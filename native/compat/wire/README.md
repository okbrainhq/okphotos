# Wire compatibility suite: okphotos-native (C) against okphotosd (Go)

A repeatable black-box comparison of the two real Linux daemons over HTTP. The Go daemon is the
**test reference only**: it is built and run here, never linked into or required by the native
program (the native build runs with a `go` that fails if called).

```
sh native/compat/wire/run.sh [REF]      # from the repository root; REF defaults to main
```

Output (all generated, ignored by git): `build/compat-wire/out/`

| File | What |
|---|---|
| `gaps.json` | the compact, machine-readable gap report: summary, route status map, one line per drifting case |
| `report.json` | everything: every case with its differences, routes, normalisation evidence, shutdown statuses |
| `routes.json` | the routes parsed from the Go source of REF |

Exit status: `0` every case matched exactly and no route is missing, `3` drift or missing
routes (reports written), `1` setup failure, `2` usage.

## Isolation

- Two fresh source trees of REF (`git archive`) under `build/compat-wire/src-go` and
  `src-native`. They are built apart on purpose: Go 1.27's cgo checks scan every object below the
  `-L` directory (`build/`), and fail on the native objects or a `TMPDIR` placed there.
- `HOME`, `TMPDIR`, `GOCACHE`, `GOPATH` below `build/compat-wire/`; `GOPROXY=off`,
  `GOTOOLCHAIN=local`, `GOENV=off`, proxies unset, `umask 077`.
- The only read outside the repository is the OkCore SDK, fetched only when
  `build/okcore-$OKCORE_VERSION` is missing: `make -C $OKCORE_SDK_SRC fetch DEST=$PWD/build/okcore-$OKCORE_VERSION`.
  `OKCORE_VERSION` defaults to `0.3.0` (the release `native/native.mk` pins). Another release,
  e.g. `OKCORE_VERSION=0.4.0 sh native/compat/wire/run.sh HEAD`, must pass `ok-sdk verify`; its
  manifest hash is then passed as `NATIVE_SDK_SHA256` (or give `NATIVE_SDK_SHA256` yourself).
  `NATIVE_SDK=DIR` picks a copy elsewhere (its `VERSION` names the release).
- Two fresh runtime trees with one layout, `build/compat-wire/run/{go,native}`:
  `state/ cache/ temp/ originals/{working,picked}/ backup/ export/ inbox/shoot/`. Go gets
  `--state/--cache/--temp`; the native root comes from its own `init`. Storage roots are
  `originals/working`, `originals/picked` and `backup` in both (the native engine confines them
  there).
- The fixture is generated: three synthetic DNGs with embedded previews
  (`native/tests/mkdng.c` + `okphotoctl export`) and one `okphotoctl` synthetic JPEG. No user
  data, no sample drive.
- Both daemons listen on port 0 of `127.0.0.1`; the runner talks only to those numeric ports.
  SIGTERM ends both; their exit statuses are compared too (`report.json` `shutdown`).

## Routes and coverage

`wire.py` parses every explicit route of the Go source: the `planned` endpoint index of
`internal/server/routes.go`, every `.Handle("METHOD", "/pattern", …)` call and every
`{"METHOD", "/pattern", handler}` route table outside `_test.go` files, and `GET /` plus
`GET /static/{file...}` (`serveStatic`). A route is "registered" when a handler is installed (else
Go answers 501). Each request is attributed to a route with Go's own matching rules (literal
segments win, also across methods; HEAD uses GET).

Per route: `success` and `rejected` counts as `ok/total` and a status:

| Status | Meaning |
|---|---|
| `verified` | every case matched exactly, success **and** rejection exercised |
| `verified_systemic` | as above except systemic header drift (below) |
| `verified_semantic` | same status, error code, shape and JSON values; only key order / encoding differ |
| `…_partial` | as the status, but only successes or only rejections were exercised |
| `drift` | at least one case differs semantically |
| `missing` | no case exercises the route (a coverage gap) |

## What is compared

For every case, exactly: the status; the error code (`error`); every response header except
the framing `Content-Length`/`Transfer-Encoding` (presence and value); for JSON bodies the
shape (type tree), the values, the key order and the bytes; for other bodies the bytes (length +
sha256); for job-starting cases the final job object (`wait`). Event streams (`GET /api/events`)
are read during three windows (hello, synchronous mutations, marks/keywords/collections/trash) and
compared by headers, event sequence (`event[:reason]`) and event data.

A header difference found identically in at least 80% of all cases is **systemic**: it is listed
once in `summary.systemic` (with its count) and a case whose only differences are systemic gets
the verdict `systemic` (not `match`). Nothing is dropped.

## Normalisation

Only classes with recorded evidence are normalised (`report.json` `normalisation.classes` holds
the evidence, `applied` the counts); everything else is compared raw.

| Class | Evidence | Replaced by |
|---|---|---|
| `instance:tree`, `instance:port`, `instance:pid` | the two daemons' values differ (launcher/URL) | `<TREE>`, `<PORT>`, `<PID>` (own values only) |
| `instance:library_id` | both random 128-bit ids, read after the first `PUT /api/storage/roots` | `<LIBRARY_ID>` |
| `clock` | the reference's `Date` changes for the same request 1.1 s apart | RFC 3339 values → `<TIME…>` keeping the fraction length and zone form; HTTP dates → `<HTTP-DATE>` |
| `fs_free` | `statvfs` free blocks of the shared filesystem changed during the run | `free_bytes`, `free_bytes_hint`, `free`, `available_bytes`, `inbox_free` |
| `token:<class>` (job, scan, session, …) | an `evidence` case repeats an earlier request and the id changed **on both** daemons | `<class#n>`, numbered by first appearance within one case |
| `derived:<class>` (vcopy_sha, duration_ms) | as tokens, for values read at a case's `derived` path | `<class#n>` (exact values) / `<MS>` for `ms` keys |

Not normalised (and so reported) on purpose: plan ids (content hashes), session ids unless a
reopen shows a new one on both sides, snapshot names, sizes and hashes, job progress counts,
messages. A class without evidence leaves its values raw.

## Cases

`cases.py` is the ordered request sequence (see its header for the keys): guards (Host, Origin,
Sec-Fetch-Site, OPTIONS, `X-OKPhotos`, 404/405, 413, raw traversal, HTTP/1.0), static files,
status and the dev chart, jobs, the no-library phase, roots (each `root_invalid` reason, marker
missing, set), then with a library: folders, filters, collections, keywords, settings, assets,
presets, export presets, Develop rejections, storage (plan, apply, ops, cache, temp, verify, trash,
rebuild, previews), backup; then the fixture import (scan, items, scan thumbnails, import) and
everything on real assets: lists, facets, renditions, marks, keywords, collections, trash, move,
virtual copies, duplicate, edits and history, paste, Develop sessions (render rgba8/jpeg,
histogram, WB pick, prefetch, close), export, plan/apply/verify/trash-empty, final status.
`idle` steps wait until neither daemon has a queued or running job, so a comparison never depends
on job timing. Two consecutive runs give identical per-case verdicts.

Adding a case: append it to `cases.py`; a new route in the Go source appears as `missing` until
a case reaches it.

## Remaining gaps (OkCore 0.4.1, after the jobs/events/reconcile integration)

Measured on the committed integration HEAD (`OKCORE_VERSION=0.4.1`, `NATIVE_SDK=build/okcore-0.4.1`):
82/82 routes exercised, 0 missing; 301 cases: 4 match, 196 systemic only, 8 bytes, 93 drift
(36 routes drift). The only systemic header left is `Connection: close` (292 cases): the OkCore host
closes every connection; CSP, COOP and `Date` now match (`html_isolation = OK_HTML_POLICY_BLOB`).

| Class | Cases | Why (not fixed here) |
|---|---|---|
| message texts of 400/409 | ~36 | per-handler wording (roots, settings, temp, import, backup); codes and statuses match |
| status: host guards | 3 | OkCore answers a foreign Host 403 (Go 421) and HTTP/1.0 505 |
| status: `/api/dev/chart` | 4 | not implemented natively |
| status: no-library phase | 6 | a native root always has a library (`init`), Go has none before roots are set |
| status: `/api/fs/list` | 3 | native confines listing to its root (safety), Go lists any path |
| `Allow` on 405 | 5 | the host's Allow lists every method; Go sends none |
| job progress (done/total/message) | 8 | modules report fewer steps than Go (probe 9, backup 6), probe speeds, snapshot bytes |
| events | 3 | no poller loops: Go's periodic `root`/`plan`/`cache` and `assets:storage` events, `plan` after library marks; job events lag the runner by up to 100 ms |
| shapes/values | ~20 | layout (temp in `ROOT/temp`), inbox staging (`inbox_min_free`, inbox bytes), verify `unreadable`, rebuild `staged`/`restart_required` extras, renditions bytes |
