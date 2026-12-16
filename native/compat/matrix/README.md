# Mixed-backend acceptance matrix (opt-in)

`run.sh` runs the real OkPhotos and OkDisk daemons, Go and C, against each other through the
application APIs. It does not diff HTTP replies, it does not use a client driver or `--fixture`,
and it never fakes a server answer. It is not part of any `make` target.

```sh
# 1. binaries: any explicit builds, or build.sh (git archive of tracked sources, offline)
OKPHOTOS_REV=HEAD OKDISK_REPO=/abs/okdisk OKDISK_REV=main OKCORE_SDK=/abs/okcore-0.4.1 \
  bash native/compat/matrix/build.sh                 # -> build/compat-matrix/bin/bin.env
# 2. the matrix (about 2 minutes); add POOL=1 for a 2-store shared pool
. build/compat-matrix/bin/bin.env && bash native/compat/matrix/run.sh
. build/compat-matrix/bin/bin.env && POOL=1 bash native/compat/matrix/run.sh
```

**Inputs.** `OKPHOTOS_GO` (okphotosd), `OKPHOTOS_C` (okphotos-native), `OKDISK_GO` (okdiskd),
`OKDISK_C` (okdisk-native) and `OKDISK_CLI` (okdiskctl). All are absolute paths and all are
required. `FIXTURE_SRC` is an OkPhotos tree with `native/tests/mkdng.c`; it defaults to this
checkout. `SEQ` is the step list as DISK/PHOTOS pairs, by default `go/go c/go c/c go/c go/go`. It
must start with `go/go`, and each step changes exactly one server. `POOL` defaults to `0` (a plain
`photos` directory on one store); `POOL=1` creates a served, writable shared directory (pool)
`photos` across two private stores via the Go admin routes (`POST /api/stores` x2, `POST /api/dirs`
with `"mode":"shared"`) and builds the share ACL from the actual shared pool ID. `WORK` defaults to
`build/compat-matrix`. `KEEP=1` keeps the tree. `SOFT=1` records failed comparisons and goes on, so
a single run lists every failure. No revision is pinned, so a later rerun only needs new binaries.

**Setup (fresh, synthetic, private).** Everything goes in a new `WORK/run.XXXXXX` (mode 0700),
including HOME and TMPDIR. Daemons run with `env -i`, with proxies pointed at a dead port, on
127.0.0.1 only. okdiskd sets up the OkDisk side: one store, a directory `photos` and a directory
`other`, and the WebDAV share (`PUT /api/share`) as writable on a fixed loopback port. The share's
ACL is `* * none` then `127.0.0.1 photos rw`. `okphotos/{working,picked,backup,previews}` are
created with WebDAV MKCOL. okphotosd then makes the library: `PUT /api/storage/roots` sets all four
roots to `okdisk://127.0.0.1:PORT/photos/okphotos/ROLE` with `create_markers`, and the
`.okphotos/root.json` identity markers are checked over WebDAV.

**Startup adapters (the only differences between backends).** okdisk-native gets `--existing`.
Each daemon's URL is parsed from its own first line. okphotos-native gets
`--okdisk okdisk://127.0.0.1:PORT/photos`, its explicit endpoint authorisation. Both
`okphotos-native` and `okdisk-native` reuse the Go daemon's own `--state`, `--cache` and
`--service-dir`.

**Every step** (both servers live; only one server restarts per swap):

- **Swap.** Wait until no storage operation is live or failed and no job is running, then stop the
  server with SIGTERM (exit 0). When OkDisk is swapped, OkPhotos keeps running and has to report
  the roots offline and then online again. The swap also checks the stored state:
  - OkDisk: inode and schema of each SQLite file, and the bytes of `service.json`,
    `.okdisk-service` (and `pools.json` when `POOL=1`).
  - OkPhotos: catalog inode, `user_version`, schema and `config.json` bytes. These must be the
    same before the stop and after the new start, so nothing was converted or rewritten.
- **Continuity, before any new write.** The API views must be identical to the previous step's:
  - every asset summary: id, sha, name, folder, marks, tier, edit/meta revisions, pending, develop;
  - every asset detail: stored path, import id, keywords, collections, stack;
  - folders, and roots with their markers.
- **Verify all** (`verify_all`):
  - The share config and running state match, WebDAV `PROPFIND /` exposes only `/photos/` (ACL and
    pool members hidden), `/other/` is refused, and when `POOL=1` the logical pool routes
    (`/api/pools`, `/api/pools/<id>`, `/api/pools/check`, `/api/status`, `/admin/files/v1/dirs`,
    `/admin/files/v1/dirs/<id>/browse`) match the shared pool ID while member IDs return `404`.
  - The markers are byte-identical (WebDAV + direct `stat` with identity).
  - For every asset, direct `hash` and `file` with OkPhotos' identity equal the catalog sha and
    source bytes, plain WebDAV bytes equal the source file, and the OkDisk admin logical route
    `/admin/files/v1/dirs/<id>/files/...` (and `/files` listing) returns the same bytes and ID.
  - A foreign library id gets `503 offline`.
  - Every current thumbnail is fresh: no `X-OKPhotos-Stale` or `X-OKPhotos-Rev` header.
  - Every stored edit has its latest revision and params.
  - The latest backup snapshot is listed and `backup/catalog/latest.json` plus verified shared
    previews (`OKPREV`) are read over WebDAV.
- **New work** (`exercise`):
  - Import a JPEG and a camera-like DNG (synthetic: mkdng with an embedded preview) onto the
    share: stored on working, bytes and hash checked.
  - Add a keyword, then stars and a label, which picks the photo. Apply the plan: it is promoted
    to the picked root and released from working.
  - Edit the DNG: the edit is stored, renders as a JPEG, and the new-revision thumbnail differs
    from rev 0.
  - Back up the catalog: the snapshot is the latest and valid, and `latest.json` is read over
    WebDAV.
  - Build the shared previews: no failures, and the new objects carry `OKPREV`.
  - Run a deep verify: no findings, complete, nothing unreadable.
  - Then verify all again.

**Outcome.** Exit 0 means everything passed. Exit 1 means the workflow broke: the run stops at once
and prints the step, the request, the last body and the daemons' log tails, and keeps the tree.
Exit 3 means only gaps were recorded. A **gap** is either:

- okphotos-native answering a documented `503 unavailable` (native/EXISTING.md "What is served"),
  or
- a previews build reporting `unrendered` renditions.

Gaps never pass silently: they are listed at the end and in `WORK/last-report.txt`.

## Last results (2026-12-16)

Tested with okphotos ab0654c and okdisk eb4babf (git archives), OkCore SDK 0.4.1, and
`SEQ=go/go c/go c/c go/c go/go`, using `SOFT=1` to see every failure. 282 checks passed and 2
failed. The 12 recorded gaps are the 5 unique entries in the table below; most recur in more than
one step.

| Kind | Where | What |
|---|---|---|
| FAIL | photos=c, disk=c and disk=go | The deep verify on okdisk roots ends `complete:false` with `unreadable` 5 (disk=c) or 6 (disk=go). Every sidecar on an okdisk tier gets "cannot be read (Bad file descriptor); not judged". `native/st_verify.c` `check_sidecar` calls `st_sc_read(rootfd, …)` with the local root fd, which is -1 for okdisk:// tiers, so there is no okdisk read path. The failure does not depend on the OkDisk backend. |
| GAP | photos=c | `/img/thumb/…` gives 503: library renditions are not served for a Go layout. |
| GAP | photos=c | `/api/assets/{id}/edit` (GET/PUT) and `/api/develop/open` give 503: develop does not serve a Go layout, so no edit, render or edited thumbnail. |

Everything else passed in every step:

- the swaps with the other server live;
- the same IDs and data across swaps, and no stale reads;
- the edits okphotosd made are intact after the okphotos-native steps;
- imports, marks, keywords, promotion, backup and previews done by okphotos-native, seen by
  okphotosd;
- no conversion of either app's state.

An earlier run used a DNG without an embedded preview. There okphotos-native's import left no
rev-0 renditions, so its previews build reported `unrendered` and published no shared thumbnail
for that photo. The fixture now carries a preview, as camera files do.

### `POOL=1` results (2026-12-16, okphotos ab0654c + okdisk eb4babf)

- `POOL=1 SEQ="go/go"`: 70 checks passed, 0 failed, 0 gaps (exit 0).
- `POOL=1` default `SEQ="go/go c/go c/c go/c go/go"`: step 1 (`go/go`) passed; step 2 (`c/go`)
  passed the live swap, `pools.json`/DB immutability, catalog continuity, all logical pool admin
  routes, member hiding (`404`), WebDAV/direct reads and ID checks, then failed at step 2 writes
  (`mkdir working:Step2: read-only file system`, `replace previews:...: read-only file system`)
  because `okdisk-native` at `eb4babf` still serves pools read-only on WebDAV/direct API.
- `POOL=1 SOFT=1 SEQ="go/go go/c go/go"`: 276 checks passed, 1 failed (known `okphotos-native` deep
  verify `unreadable=3`), 6 gaps (known `okphotos-native` 503 on thumbs/edit/develop).
- Default plain `POOL=0 SOFT=1 SEQ="go/go c/go c/c go/c go/go"`: 450 checks passed, 2 failed, 12
  gaps (same known `okphotos-native` items only).
