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

/* app_open_original for a->layout == APP_LAYOUT_GO (same arguments and results; see app.h).
 * Never holds a->mu (or any other lock of the app) during a read of a root or the network. */
int md_open_original_go(app *a, const char *tier, const char *stored_path, const char *sha_hex, const char *name);

#endif
