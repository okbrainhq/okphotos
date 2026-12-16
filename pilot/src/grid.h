/* grid: the OKPhotos read-only thumbnail grid behind the OkCore pilot (pilot/README.md).
 *
 * Host-agnostic: grid_serve maps one GET/HEAD (raw path, raw query and three request headers) to
 * a status, a MIME type, a body and the cache metadata of a thumbnail. main.c hands that to
 * OkCore; the unit tests call it directly. Only the pure helpers of <ok/ok.h> (ok_query_param,
 * ok_json_escape) are used here.
 *
 * Safe for concurrent grid_serve calls (a fixed pool of read-only SQLite connections).
 */
#ifndef OKPHOTOS_PILOT_GRID_H
#define OKPHOTOS_PILOT_GRID_H

#include <stddef.h>

/* Largest response body grid_serve produces: OK_MAX_BYTES of OkCore 0.2 (main.c checks). A
 * thumbnail above it is answered 503 unavailable, as an unreadable cache entry. */
#define GRID_MAX_BODY (2u * 1024u * 1024u)

/* GET /api/assets page size (docs/API.md 1.7). */
#define GRID_LIMIT_DEFAULT 200
#define GRID_LIMIT_MAX 1000

/* First line of ROOT/OKCORE-PILOT-ROOT; written by pilot/fixture/seed.sh. */
#define GRID_MARKER_NAME "OKCORE-PILOT-ROOT"
#define GRID_MARKER_LINE "okphotos-okcore-pilot-root v1"

/* Oldest catalog schema the queries need (migration 0004 added copy_of and file_sha256). */
#define GRID_MIN_SCHEMA 4

typedef struct grid grid;

/* Longest thumbnail tag: "t-" + 64 hex + "-" + 19 digits (fits OK_MAX_ETAG, main.c checks). */
#define GRID_ETAG_MAX 86

typedef struct grid_request {
    const char *path;          /* raw, undecoded */
    const char *query;         /* raw, "" (or NULL) when none */
    /* Header values; NULL when absent. Origin and Sec-Fetch-Site that are present but unreadable
     * (sent twice, invalid bytes, too long) must be passed as "": they are refused. An unreadable
     * If-None-Match is passed as NULL: the full reply is sent. */
    const char *origin;
    const char *fetch_site;
    const char *if_none_match;
} grid_request;

typedef struct grid_reply {
    int status;       /* 200, 304, 400, 403, 404, 500, 501, 503 */
    const char *mime; /* static string; NULL for 304 */
    char *body;       /* malloc'd (NULL when len is 0); grid_reply_free releases it */
    size_t len;
    /* Thumbnails only (status 200 or 304; "" and 0 otherwise, so errors are never cached): */
    char etag[GRID_ETAG_MAX + 1]; /* opaque tag t-<sha>-<rev> WITHOUT quotes */
    int immutable;                /* 1: private, max-age=31536000, immutable; 0: no-store */
    char cur_rev[21];             /* X-OKPhotos-Rev value when the URL's rev is not current */
} grid_reply;

typedef struct grid_info {
    const char *version; /* OKPhotos version string reported by /api/status */
    const char *okcore;  /* OkCore SDK version reported by /api/status */
    unsigned port;       /* bound port, reported by /api/status */
    unsigned conns;      /* catalog connections (concurrent requests), 1..64 */
} grid_info;

/* Open a pilot root read-only: checks the marker, refuses symlinks below ROOT, opens
 * ROOT/state/catalog/okphotos.db (immutable) and ROOT/cache/thumbs. On failure returns NULL and
 * writes a message into err[errcap]. */
grid *grid_open(const char *root, const grid_info *info, char *err, size_t errcap);

/* Late setting of the bound port (known only after the host binds). Call before serving. */
void grid_set_port(grid *g, unsigned port);

/* Answer one GET/HEAD request. Returns 0 with *out set, or -1 when out of memory (nothing to
 * free). */
int grid_serve(grid *g, const grid_request *req, grid_reply *out);

void grid_reply_free(grid_reply *r);

/* Not while any grid_serve is running. NULL is a no-op. */
void grid_close(grid *g);

/* Tests only, process-wide, not while any grid_serve is running: walk 1 opens thumbnails by the
 * per-component O_NOFOLLOW walk (as on kernels without openat2), 0 tries openat2 first again.
 * Returns the previous state: 1 openat2 was used, -1 the walk, 0 no thumbnail opened yet. */
int grid_test_resolve(int walk);

#endif
