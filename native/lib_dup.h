/* lib_dup.h - the files of POST /api/assets/duplicate (native/library.c; Go: storageapi
 * DuplicateAssets + catalog.InsertDuplicateAssets + storage.Engine.StoreInbox).
 *
 * A batch is staged in ROOT/temp/dup-<16 hex>/ (same filesystem as the tier roots): every source
 * original is copied to <i>.part while hashing and must match the asset's size and FILE SHA-256
 * before the catalog is touched. Then, holding a->tier_mu and a->mu with ONE open write
 * transaction, library.c inserts the rows, dup_journal records the final paths (fsynced), each part
 * is hard-linked to <working root>/<want_path> (never replacing anything), the directories are
 * fsynced and the transaction commits. A failed link or commit unlinks the links made (only names
 * that are still the part's inode) and rolls back: all or nothing.
 *
 * Recovery (dup_recover, once before the first library request after a start): a journal whose
 * rows did not commit (no asset has the journalled rendition sha256) gets its links removed (again
 * only names that are the part's inode); committed ones are kept; the staging directory goes.
 */
#ifndef OKP_LIB_DUP_H
#define OKP_LIB_DUP_H

#include "app.h"

#include <stddef.h>
#include <stdint.h>

#define DUP_E_INTEGRITY (-2001) /* the copy's size or SHA-256 differs from the catalog's */

typedef struct dup_stage dup_stage;

/* Creates the staging directory for n files. 0, or a negative errno. */
int dup_begin(app *a, size_t n, dup_stage **out);
/* "d_<16 hex>": the batch id, recorded as the duplicates' import_id (as Go's inbox dir). */
const char *dup_id(const dup_stage *s);
/* Copies the original of file i (app_open_original: its tier root file or the SSD copy) to the
 * stage, hashing it, then fsyncs it. 0; -ENOENT no copy of the original; DUP_E_INTEGRITY; or
 * another negative errno. */
int dup_copy(dup_stage *s, size_t i, const char *tier, const char *stored_path, const char *file_sha_hex,
             const char *name, int64_t size, const unsigned char sha[32]);
/* The tier root of tier ("working" or "picked"), opened (confined) when its marker is ours:
 * fd >= 0; -ENOENT when the root is not set; another negative value when it is offline or not
 * confined. Takes a->mu briefly: call without it. */
int dup_tier_root(app *a, const char *tier);
/* Records dest[i] (relative to the working root) and rend_hex[i] for every file, fsynced, before
 * any link. 0 or a negative errno. */
int dup_journal(dup_stage *s, const char *const *dest, const char *const *rend_hex);
/* Links part i to dest below rootfd (parents created). 0, -EEXIST (a file is there: nothing
 * replaced), or another negative errno. */
int dup_link(dup_stage *s, int rootfd, size_t i, const char *dest);
/* fsyncs the parent directories of the links made. 0 or a negative errno. */
int dup_sync(dup_stage *s, int rootfd);
/* Removes the links made (each only while it is still the part's inode). */
void dup_unlink_all(dup_stage *s, int rootfd);
/* Removes the stage (parts, journal, directory) and frees s. */
void dup_end(dup_stage *s);

/* See above. Takes a->tier_mu and a->mu itself; logs what it did. A Go layout: staging
 * directories STATE/inbox/d_<16 hex> whose import_id no asset has (a batch that never committed)
 * are removed; committed ones stay for the storage engine. */
void dup_recover(app *a);

/* ---- a served Go library (storageapi DuplicateAssets) ----------------------------------------
 * The duplicate is not linked into the working root here: its verified copy waits in
 * STATE/inbox/<import_id>/<file sha>.<ext> (import_id d_<16 hex>, one directory per duplicate),
 * the row is inserted with tier '' and local_state 'inbox' and handed to the storage engine
 * (a queued store operation), exactly as okphotosd does. */

/* 1 when the storage engine serves this library (its recovery ran), else 0. */
int dup_go_storage_ready(app *a);
/* Stages one source: STATE/inbox/<id>/ (0700) gets the original (app_open_original) copied to a
 * private .dup-*.part while hashed, checked against size and the FILE sha, fsynced and renamed
 * to <file_sha_hex>.<ext>; id gets "d_<16 hex>" and rel "<id>/<sha>.<ext>". 0; DUP_E_INTEGRITY;
 * or app_open_original's negative errno (nothing is left behind on failure). */
int dup_go_stage(app *a, const char *tier, const char *stored_path, const char *file_sha_hex, const char *file_name,
                 int64_t size, const unsigned char sha[32], char id[24], char *rel, size_t relcap);
/* Queues the store operation of a new duplicate row (storage.Engine.StoreInbox) from rel, in
 * the caller's open transaction (a->mu held). 0 or -1. */
int dup_go_queue_store_locked(app *a, int64_t asset_id, const char *rel);
/* Removes a staging directory made by dup_go_stage (a batch that did not commit). */
void dup_go_unstage(app *a, const char *id);

#ifdef APP_TEST_HOOKS
void dup_kill_point(const char *point);
#else
#define dup_kill_point(point) ((void)0)
#endif

#endif
