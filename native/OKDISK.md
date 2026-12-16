# OKDisk v1 client in C (`native/od_*`)

A dependency-light Linux client for `okdisk://` storage roots: the C counterpart of the OKDisk half
of `internal/fsx` (`okdisk.go`, `previews.go`, `path.go`, `marker.go`, `Verify`). Same requests,
same query encoding, same identity guard, same response checks and error mapping, and SHA-256
verification of every downloaded byte. Contract: `docs/STORAGE.md` section 5 (Direct LAN roots,
Shared previews).

| File | Contents |
|---|---|
| `od_client.h` | the public API (the only header consumers include) |
| `od_internal.h` | private declarations |
| `od_util.c` | SHA-256, UTF-8, fsx path/URI rules, Go-compatible URL escaping, small JSON reader/writer |
| `od_http.c` | client lifecycle, libcurl transport, watchdog, cancel, header checks, error mapping |
| `od_ops.c` | marker/init, stat, get, put, replace, hash/verify, mkdir/rmdir/rename/remove, walk |
| `od_batch.c` | batch reads: strict incremental `multipart/mixed` reader, fallback to single reads |
| `tests/okdisk_client.sh` | protocol fixture + driver (below) |

## Build and link

Needs **libcurl >= 7.85** (headers and library, found with `pkg-config libcurl`) and pthreads;
nothing else (no OpenSSL: SHA-256 is built in; no JSON library).

```sh
cc -std=c11 -D_GNU_SOURCE -pthread -Inative $(pkg-config --cflags libcurl) \
   app.c native/od_util.c native/od_http.c native/od_ops.c native/od_batch.c \
   $(pkg-config --libs libcurl)          # = -lcurl on this system (libcurl 8.23)
```

**Integration note:** `native/native.mk` compiles and links every `native/*.c` into
`okphotos-native`, so with these files present the daemon link needs `-lcurl`
(`$(shell pkg-config --libs libcurl)` appended to `NATIVE_LIBS`, and `--cflags` to `NATIVE_CC`
where the headers are not in the default path). `native.mk` is deliberately left unchanged here.

## Use

```c
#include "od_client.h"

od_config cfg = {
    .uri = "okdisk://192.0.2.7:8773/Photos/working", /* from the owner's configuration only */
    .library_id = lib,                               /* 32 lowercase hex */
    .role = "working",                               /* working|picked|backup|previews */
    .stall_ms = 0,                                   /* 0 = 30 s, the fsx watchdog default */
    .numeric_host_only = 1,                          /* optional: refuse DNS names */
};
od_client *c;
od_err e = od_open(&cfg, &c);              /* validation only: no I/O, no DNS */
e = od_check_dir(c);                       /* root exists and is a directory (<= 5 s) */
e = od_online(c);                          /* OD_OK, OD_EMARKER_MISSING, OD_EFOREIGN, ... */
e = od_init(c, &marker);                   /* only after the owner confirmed initialisation */
e = od_mkdir(c, "2026/2026-12 Kyoto");
e = od_put_fd(c, "2026/2026-12 Kyoto/L1000123.DNG", fd, size);
e = od_get_fd(c, "2026/2026-12 Kyoto/L1000123.DNG", out_fd, sha, &n);
e = od_verify(c, rel, asset_sha, asset_size);
switch (od_err_class(e)) {
case OD_CLASS_OFFLINE:   /* wait for the root; keep the operation's place */
case OD_CLASS_RETRYABLE: /* retry with backoff */
case OD_CLASS_PERMANENT: /* report; od_strerror(e), od_last_detail(c) */
default: break;
}
od_close(c);
```

Functions: `od_open/close/cancel`, `od_strerror`, `od_err_class`, `od_last_detail`,
`od_last_errno`; helpers `od_uri_parse`, `od_rel_valid`, `od_is_part_name`, `od_sha256`, `od_hex`;
root `od_check_dir`, `od_marker_read`, `od_online`, `od_init`; files `od_stat`, `od_stat_file`,
`od_get_cb/fd/mem`, `od_put_cb/fd/mem`, `od_replace_mem`, `od_hash`, `od_verify`, `od_mkdir`,
`od_rmdir`, `od_rename`, `od_remove`, `od_walk`, `od_batch`. Semantics are documented in
`od_client.h`.

**Threads.** Calls on one client are serialized by its mutex and reuse its connection; use one
client per concurrent transfer (fsx's transfer limit is the caller's job). Callbacks (walk, batch,
sink, source) must not call into the same client (`OD_EBUSY`; other clients are fine) and must not
close it. `od_cancel` from any thread aborts the call in progress (and calls already waiting for
the client) with `OD_ECANCELED`; the transfer's connection is closed and the client stays usable.

## Wire contract (as `internal/fsx`)

- `http://<endpoint>/_okdisk/v1/<op>?<query>` with header `X-OKDisk-API: 1`. The query is
  `url.Values.Encode` (sorted keys, `QueryEscape`): `library`, `path`, `role`, `root`, `to`.
  `root` is the decoded share/dir from the URI.
- Identity (`library`, `role`) is sent on every request except the three inspections: `stat` of
  the root (`path=`), `file` of `.okphotos/root.json`, and `init`. The server guards everything
  else and answers `offline` for a wrong identity, so a wrong root never reads as "missing".
- GET `stat|file|hash|walk` want 200; POST `put|replace|mkdir|rmdir|rename|remove|init` want 204;
  POST `batch` (JSON body, `Content-Type: application/json`) wants 200.
- Every response must carry exactly one `X-OKDisk-API: 1`, or it is `OD_EPROTO`. Another 2xx is
  `OD_EPROTO`. Error bodies are `{"error":code}` (<= 64 KiB): `missing`→`OD_ENOENT`,
  `offline`→`OD_EOFFLINE`, `exists`→`OD_EEXIST`, `invalid`→`OD_EBADPATH`, `readonly`→`OD_EROFS`,
  `corrupt`→`OD_EMISMATCH`, `io`→`OD_EIO` (`OD_ERENAME` for rename); anything else `OD_EPROTO`.
- `file`: one `Content-Length` (no chunked), `X-Content-SHA256` (64 lowercase hex, first value);
  the marker is at most 64 KiB. Length short → `OD_ESHORTREAD`; hash differs → `OD_EMISMATCH`.
- `put`/`replace`: exact `Content-Length`; the final bytes are released only after the source
  reports EOF, so a short or long source aborts the request (`OD_ESHORTWRITE`) and the server never
  sees a complete body. No `Expect: 100-continue`, no chunked uploads. Temp names (`.x.part-N`) are
  refused; the server stages privately.
- `walk`: NDJSON `{"path","size","mtime"}` lines and a final `{"done":true}`. A record is checked
  (UTF-8, safe name, under `rel`, size >= 0, integer mtime, valid rel) before the callback sees it;
  `.okphotos/` is skipped only for a root walk. No `done`: `OD_ESHORTREAD`.
- `batch`: <= 128 items per request, `{"paths":[...]}` or the shorter `{"directory","names"}`;
  response `multipart/mixed` read incrementally with the fsx limits (8 KiB lines, 32 KiB / 64 part
  header lines, 16 MiB payload + 2 MiB overhead per response, strict `X-OKDisk-Index`,
  `X-OKDisk-Path` = `url.PathEscape(rel)`, `Content-Length`, `X-Content-SHA256` or
  `X-OKDisk-Error`). Items are delivered as they arrive; a bad stream fails the call after the
  items already delivered. An `invalid` answer means an older server: single verified reads.
- JSON is read like `encoding/json` into the fsx structs: keys case-insensitive, `null` leaves or
  clears a field, integers must be integers, trailing data is an error.

## Security

- The only endpoint is the one in the configured URI, validated by the fsx rules (`od_uri_parse`
  = `fsx.ValidRootLocation`: no userinfo, query, fragment, backslash, `%2F`, empty/dot segments or
  trailing slash; port 1..65535, default 8773). Never build a URI from request data without
  `od_uri_parse`, and only accept roots the owner configured.
- Plain HTTP for a trusted LAN, as fsx: libcurl is restricted to `http`, never follows redirects,
  never uses a proxy (`CURLOPT_PROXY ""` and `NOPROXY *`, so `http_proxy`/`ALL_PROXY` are
  ignored), no netrc, cookies, credentials or content decoding.
- Paths are validated before any I/O (`OD_EBADPATH`) and escaped by the client; the marker and
  `.okphotos/` (except trash and probe) are unreachable through the file API.

## Errors and timeouts

`stall_ms` (default 30 s) is a progress watchdog like fsx's: any received or sent byte resets it;
callbacks run outside it. `connect_ms` bounds TCP connect. `od_check_dir` has a 5 s total limit
(fsx `resolveTimeout`). Classes match `fsx.Classify`: offline (`OD_EOFFLINE`, `OD_EPROTO`,
`OD_EMARKER_MISSING`, `OD_EFOREIGN`, `OD_ESTALLED`), retryable (`OD_EIO`, `OD_ESHORTREAD`,
`OD_ESHORTWRITE`), permanent (the rest, including `OD_ECANCELED`). An interrupted mutation can
have committed: recover through normal operation recovery, as with fsx.

## Tests

```sh
sh native/tests/okdisk_client.sh                       # ASan/UBSan when available
OKDISK_SAN=-fsanitize=thread sh native/tests/okdisk_client.sh
KEEP=1 sh native/tests/okdisk_client.sh                # keep build/okdisk-client-test.*/
```

The script writes an in-memory OKDisk v1 fixture (`python3 -I`, stdlib only) and a C driver under
`build/okdisk-client-test.*`, binds `127.0.0.1` on an ephemeral port, sets proxy variables that
would break any proxied request, and runs ~360 checks: URI/path/part-name rules, escaping, SHA-256
vectors, the fsx `exerciseDisk` sequence, identity guard and foreign/missing/bad markers, fd I/O
with short/long sources, batch (directory form, 128-item chunks, fallback, 16 multipart faults),
replace, error mapping, redirects, malformed stat/hash/walk replies, stall, cancel, concurrent use,
and refused connections. The fixture logs every request; the script fails on protocol violations
(identity on inspections, missing header, wrong method/content type, `Expect`, unsorted query),
a followed redirect, more than one connection for the main sequence, or an upload the server
received in full after a short source. No real data, no other network.

## Not covered here (gaps)

- No per-root state machine or marker cache: `od_online` always reads the marker (fsx caches it
  for `MarkerTTL` and tracks online/offline/stalled/foreign). Callers keep that state.
- No transfer semaphore, `Probe`, `FreeSpace` (unsupported on OKDisk in fsx too) or `RemovePart`
  (a no-op on OKDisk in fsx). The batch fallback reads sequentially (fsx uses bounded workers).
- DNS names are resolved by libcurl at connect time; set `numeric_host_only` to refuse them.
- libcurl may resend a request once on a reused connection that died before any response byte
  (as Go may for idle connections); uploads then fail instead of being resent.
- Tested against the generated fixture only; the integration worker tests the Go/C daemons.
