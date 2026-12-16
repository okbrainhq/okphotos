/* okphotos-grid: the OKPhotos read-only thumbnail grid on OkCore (pilot/README.md).
 *
 *   okphotos-grid --root DIR [--port N]
 *
 * Serves the embedded UI and GET/HEAD /api/status, /api/assets and /img/thumb/{sha}/{rev} from a
 * pilot root made by pilot/fixture/seed.sh, on 127.0.0.1 only. Prints its URL as the first
 * stdout line and runs until SIGINT/SIGTERM.
 */
#include <ok/ok.h>

#include "assets.h"
#include "grid.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if OK_VERSION_MAJOR == 0 && OK_VERSION_MINOR < 2
#error "okphotos-grid needs OkCore SDK 0.2.0 or newer (ok_config.workers, .fallback, OK_MAX_BYTES)"
#endif
_Static_assert(GRID_MAX_BODY <= OK_MAX_BYTES, "a thumbnail must fit one OkCore response");
_Static_assert(GRID_ETAG_MAX <= OK_MAX_ETAG, "a thumbnail tag must fit ok_res_cache");

#ifndef OKG_VERSION
#define OKG_VERSION "0.1.0-dev"
#endif

/* Dynamic handlers run on this many OkCore workers, each with its own catalog connection. */
#define WORKERS 4u

/* Header `name` into buf: NULL when absent; when present but unreadable, `bad` (grid.h). */
static const char *header(const ok_request *req, const char *name, char *buf, size_t cap, const char *bad)
{
    int rc = ok_req_header(req, name, buf, cap);
    return rc == OK_PARAM_OK ? buf : rc == OK_PARAM_MISSING ? NULL : bad;
}

static int on_request(const ok_request *req, ok_response *res, void *user)
{
    char origin[256], site[64], inm[2048];
    grid_request in = {
        ok_req_path(req),
        ok_req_query(req),
        header(req, "Origin", origin, sizeof origin, ""),
        header(req, "Sec-Fetch-Site", site, sizeof site, ""),
        header(req, "If-None-Match", inm, sizeof inm, NULL),
    };
    grid_reply r;
    if (grid_serve(user, &in, &r) != 0) return -1; /* 500 */
    int rc = r.status == 304 ? ok_res_not_modified(res, r.etag)
                             : ok_res_bytes(res, r.status, r.mime, r.body, r.len);
    grid_reply_free(&r);
    if (rc == 0 && r.status == 200 && r.etag[0]) rc = ok_res_cache(res, r.etag, r.immutable);
    if (rc == 0 && r.cur_rev[0]) rc = ok_res_header(res, "X-OKPhotos-Rev", r.cur_rev);
    return rc;
}

static int usage(void)
{
    fprintf(stderr, "usage: okphotos-grid --root DIR [--port N]   (N in 0..65535, 0 = ephemeral)\n");
    return 2;
}

int main(int argc, char **argv)
{
    static const ok_route routes[] = {
        {"/api/status", on_request},
        {"/api/assets", on_request},
    };
    const char *root = NULL;
    unsigned port = 0;
    char err[512];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            char *end;
            const char *s = argv[++i];
            errno = 0;
            unsigned long v = strtoul(s, &end, 10);
            if (s[0] < '0' || s[0] > '9' || *end || errno || v > 65535) return usage();
            port = (unsigned)v;
        } else {
            return usage();
        }
    }
    if (!root || !root[0]) return usage();

    grid_info info = {OKG_VERSION, ok_version(), 0, WORKERS};
    grid *g = grid_open(root, &info, err, sizeof err);
    if (!g) {
        fprintf(stderr, "okphotos-grid: %s\n", err);
        return 1;
    }

    ok_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = port;
    cfg.routes = routes;
    cfg.route_count = OK_COUNTOF(routes);
    cfg.assets = ok_embedded_assets;
    cfg.asset_count = OK_EMBEDDED_ASSET_COUNT;
    cfg.user = g;
    cfg.workers = WORKERS;
    cfg.fallback = on_request; /* /img/thumb/{sha}/{rev} and the JSON 404 for everything else */

    ok_app *app = ok_app_open(&cfg);
    if (!app) {
        fprintf(stderr, "okphotos-grid: cannot listen on 127.0.0.1:%u: %s\n", port, strerror(errno));
        grid_close(g);
        return 1;
    }
    grid_set_port(g, ok_app_port(app));
    if (ok_app_stop_on_signals(app) != 0) {
        fprintf(stderr, "okphotos-grid: cannot install signal handlers: %s\n", strerror(errno));
        ok_app_free(app);
        grid_close(g);
        return 1;
    }
    if (printf("http://127.0.0.1:%u/\n", ok_app_port(app)) < 0 || fflush(stdout) != 0) {
        ok_app_free(app);
        grid_close(g);
        return 1;
    }
    int rc = ok_app_run(app);
    if (rc != 0) fprintf(stderr, "okphotos-grid: server error: %s\n", strerror(errno));
    ok_app_free(app);
    grid_close(g);
    return rc == 0 ? 0 : 1;
}
