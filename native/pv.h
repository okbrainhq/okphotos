/* pv.h - shared previews on the previews root of a served Go library (native/pv_publish.c).
 * Contract: docs/STORAGE.md 5 "Shared previews (previews root)", docs/API.md 8.9; reference
 * internal/sharedpreview (format.go, engine.go) and internal/fsx/previews.go.
 *
 * Shared objects live at the stable paths thumbnails/<ab>/<sha64>.jpg and previews/<ab>/<sha64>.jpg
 * of the previews root (a local directory or an authorized okdisk:// root), each a JPEG with the
 * APP15 "OKPREV" v1 freshness marker (asset SHA-256, kind, edit_rev, format version, payload
 * hash). The local CACHE keeps clean JPEGs (thumbs|previews/ab/cd/<sha>-<rev>.jpg).
 *
 * Only for APP_LAYOUT_GO; the native layout has no previews root. */
#ifndef OKPHOTOS_NATIVE_PV_H
#define OKPHOTOS_NATIVE_PV_H

#include <stddef.h>
#include <stdint.h>

#include "app.h"

/* POST /api/storage/previews/build (job previews_build) and POST /api/storage/previews/warm.
 * backup_handle forwards /api/storage/previews/... of a Go layout here. Returns 1 for any other
 * path (nothing set), 0 with a response, -1 on an internal failure. Takes a->mu itself. */
int pv_handle(app *a, const ok_request *req, ok_response *res);

/* Queues the shared thumbnail and preview of asset_id for publication from the local CACHE
 * renditions (as okphotosd's SchedulePreviews after an import or a saved edit). Thread-safe and
 * non-blocking: it records the id (deduplicated, bounded) and starts one background job
 * (kind previews_publish) when none drains the queue. A no-op in the native layout, for ids
 * <= 0, and once the daemon stops. Call it without holding a->mu or a->tier_mu. */
void pv_schedule(app *a, long long asset_id);

/* On-demand shared rendition lookup for GET /img/thumb and /img/preview (APP_LAYOUT_GO only).
 * Joins a matching in-flight warm/shared fetch for (root_gen, kind, sha, rev) or performs a
 * bounded coalesced batch read from the configured previews root, verifying the APP15 OKPREV
 * freshness marker and current catalog identity before atomically publishing to local CACHE.
 * Returns 1 when verified bytes were written to local CACHE (caller reopens cache), or 0 when
 * unset, missed, stale, corrupt, offline, or timed out (caller falls back to original render).
 * Must be called without holding a->mu or a->tier_mu. */
int pv_fetch_rendition(app *a, long long id, const char *sha_hex, int preview, long long rev);

/* ---- the APP15 OKPREV v1 marker (internal/sharedpreview/format.go) ------------------------- */

enum { PV_KIND_THUMB = 1, PV_KIND_PREVIEW = 2 };
#define PV_FORMAT_VERSION 1

typedef struct pv_meta {
    uint8_t sha[32];    /* the asset's SHA-256 (assets.sha256, the rendition key) */
    int kind;           /* PV_KIND_* */
    long long edit_rev; /* >= 0 */
    unsigned version;   /* format version (PV_FORMAT_VERSION when written) */
} pv_meta;

/* Results: 0, or one of these. */
enum { PV_FMT_CORRUPT = -1, PV_FMT_STALE = -2, PV_FMT_NOMEM = -3, PV_FMT_INVALID = -4 };

/* WrapJPEG: raw must be a structurally valid JPEG (SOI..SOS..EOI, a baseline, extended or
 * progressive SOF with positive dimensions); an OKPREV segment in it is replaced. The marker
 * goes right after SOI, or after an immediate APP0. *out is malloc'd. */
int pv_wrap(const uint8_t *raw, size_t n, const pv_meta *m, uint8_t **out, size_t *outn);
/* InspectJPEG: checks the framing, the marker and the payload hash; *clean (malloc'd) is the
 * JPEG without the marker. PV_FMT_STALE: a valid JPEG without the marker or of another format
 * version; PV_FMT_CORRUPT otherwise. */
int pv_inspect(const uint8_t *data, size_t n, pv_meta *m, uint8_t **clean, size_t *cleann);
/* UnwrapJPEG: pv_inspect, then kind, sha and edit_rev must match (else PV_FMT_STALE). */
int pv_unwrap(const uint8_t *data, size_t n, int kind, const uint8_t sha[32], long long rev, uint8_t **clean,
              size_t *cleann);
/* isValidRawJPEG (a local rendition that may be published). */
int pv_valid_raw(const uint8_t *data, size_t n);

#endif
