/* go_setup.h - the first start of an okphotosd (Go) layout by the native daemon
 * (native/EXISTING.md "First start on a new STATE").
 *
 * `okphotos-native --state DIR --cache DIR` on a STATE that does not exist yet, or is empty, does
 * what okphotosd's first start does and nothing more, in okphotosd's own formats (no native
 * marker, no new file kind): STATE and CACHE private (0700, config.PrepareDir), STATE/lock with
 * the flock taken (config.Lock), STATE/jobs and STATE/snapshots, the CACHE kind directories
 * (thumbs, previews, originals, proxies, embedded, tmp) and STATE/config.json with the defaults
 * (config.Open: the same bytes, the same first-start inbox reserve). No catalog: the daemon then
 * serves "library": null, as okphotosd does, until PUT /api/storage/roots creates the library
 * (`config_only` saves just the folders). A STATE that holds anything else and no config.json is
 * refused: an unknown directory is never adopted. Both --state and --cache must be given
 * explicitly for anything to be created; the Go defaults are never created implicitly.
 */
#ifndef OKPHOTOS_NATIVE_GO_SETUP_H
#define OKPHOTOS_NATIVE_GO_SETUP_H

#include <stddef.h>

#include "go_layout.h"

/* Before go_select. When STATE has no config.json: checks and creates as above with the lock
 * held throughout; *lockfd then is the held STATE/lock (the caller keeps it) and *created says
 * whether anything was made. When STATE already has config.json nothing is done (*lockfd = -1).
 * 0, or -1 with err (*locked = 1 when another daemon holds STATE/lock). */
int go_setup(const go_opts *o, int *lockfd, int *created, int *locked, char *err, size_t errcap);

/* main.c: the library of a served Go layout that had none ("library": null at start). */
struct app;
/* 1 while the served Go layout has no library yet (no catalog open). */
int app_go_no_library(void);
/* libraryapi.Create for PUT /api/storage/roots: a NEW catalog STATE/catalog/okphotos.db with every
 * shipped migration and settings.library_id = id (made under a temporary name, then renamed into
 * place without replacing anything), STATE/inbox, then the catalog is opened as at start
 * (go_catalog_open) and the modules' start-up runs. Never touches an existing catalog. Called
 * with no lock of a held. 0, or -1 with err. */
int app_go_create_library(struct app *a, const char id[33], char *err, size_t errcap);
/* main.c: mark the current PUT /api/storage/roots request as having configured roots on an open,
 * recovered Go library (after app_go_create_library and go_store_update succeeded), so serve()
 * starts the policy worker once-only (and wakes it on root changes) after releasing op_mu and
 * the writer gate. */
void app_go_policy_ready(void);

#endif /* OKPHOTOS_NATIVE_GO_SETUP_H */
