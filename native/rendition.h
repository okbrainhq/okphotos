/* rendition.h - renditions made on demand for the image endpoints of docs/API.md 5 (library.c),
 * after internal/develop/renditions.go (develop.Renditions, the libraryapi.Renditions hook of the
 * Go daemon). See rendition.c for what is produced and how.
 *
 * Both functions read the asset (taking a->mu briefly), never hold a->mu while decoding or
 * rendering, publish the entry atomically under a->cache_dir (ROOT/cache, the path library.c serves) and
 * return a file descriptor of the published entry open for reading at offset 0 (the caller
 * closes it), or -1 when it could not be produced (logged; nothing is left behind). The caller
 * maps a failure as libraryapi renditionError does for an error of the hook: 503 unavailable
 * with the asset's root (stale renditions first, for thumbnails and previews).
 */
#ifndef OKPHOTOS_NATIVE_RENDITION_H
#define OKPHOTOS_NATIVE_RENDITION_H

#include "app.h"

#include <stdint.h>

/* The thumbnail (preview 0: 384 px, q85) or preview (preview 1: 2048 px, q90) of asset `id` at
 * edit revision `rev`, written to cache/{thumbs,previews}/ab/cd/<sha>-<rev>.jpg. Fails when the
 * asset's edit_rev is no longer rev (newer pixels must never go under an older URL). file_sha:
 * the content hash of the file that holds the pixels (a virtual copy's master's file, a
 * duplicate's file_sha256), 64 lowercase hex, as library.c's lookup found it. */
int rendition_render(app *a, int64_t id, const char *file_sha, int preview, int64_t rev);

/* Same as rendition_render, but always renders from the original (never consults the shared
 * previews root). Used by pv_ensure after it already verified a shared-preview miss so it cannot
 * recurse into shared preview reads. */
int rendition_render_local(app *a, int64_t id, const char *file_sha, int preview, int64_t rev);

/* The camera-embedded JPEG of asset `id`'s original, unchanged, written to
 * cache/embedded/ab/cd/<file_sha>.jpg. */
int rendition_embedded(app *a, int64_t id, const char *file_sha);

#endif
