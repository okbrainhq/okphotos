/* md_original.h - the original of an asset for reading in a served Go library (app.h
 * app_open_original, Go layout). See md_original.c for the order of the sources and the guards.
 *
 * After internal/develop CacheSource.acquire + storageapi FetchOriginal/InboxOriginal of the Go
 * daemon: the inbox copy of an asset not stored yet, else the SSD copy CACHE/originals/ab/cd/
 * <file sha>.<ext>, else the file fetched once from its tier root (a local directory, or an
 * authorized okdisk:// root over the OKDisk client) and checked against the catalog's size and
 * file SHA-256 before anything reads it. */
#ifndef OKPHOTOS_NATIVE_MD_ORIGINAL_H
#define OKPHOTOS_NATIVE_MD_ORIGINAL_H

#include "app.h"

struct od_client;

/* Cooperative cancellation for an in-flight original fetch (including immediate wakeup of an
 * active OKDisk libcurl transfer via od_cancel). */
typedef struct md_cancel {
    pthread_mutex_t mu;
    int cancelled;
    struct od_client *od;
} md_cancel;

void md_cancel_init(md_cancel *c);
void md_cancel_destroy(md_cancel *c);
void md_cancel_request(md_cancel *c);
int  md_cancel_requested(md_cancel *c);

/* app_open_original for a->layout == APP_LAYOUT_GO (same arguments and results; see app.h).
 * Never holds a->mu (or any other lock of the app) during a read of a root or the network. */
int md_open_original_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name);

/* Same as md_open_original_go, with optional cooperative cancellation (-ECANCELED when cancelled). */
int md_open_original_go_ex(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name,
                           md_cancel *cancel);

/* Local-only lookup for a->layout == APP_LAYOUT_GO: opens inbox or SSD copy (CACHE/originals)
 * without touching tier roots or the network. Returns fd or -ENOENT / -errno. */
int md_open_original_local_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name);

/* Availability check for a->layout == APP_LAYOUT_GO (never contacts OKDisk):
 *   1 = original is immediately available locally (inbox, SSD cache, or online local tier root)
 *   2 = not local, but an authorized okdisk:// tier root holds a row (probe remotely in background)
 *   0 = not available (offline, foreign, unauthorized, or missing) */
int md_original_local_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name);

/* Remote availability check for a->layout == APP_LAYOUT_GO: probes the authorized okdisk:// tier
 * root holding this file. Returns 1 when online, 0 otherwise. */
int md_original_probe_remote_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name);

#endif
