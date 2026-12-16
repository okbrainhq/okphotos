/* st_adopt.h - cataloguing files found on a tier root without copying them: the adopt repair of
 * a verify plan and the catalog rebuild (internal/reconcile/catalogue.go, STORAGE.md 11).
 *
 * Each file is read once (hashed on the way, never written), its sidecar read (st_sidecar.h),
 * described by the import's first decode (im_describe: metadata, preview and thumbnail), and
 * recorded where it was found in one catalog transaction: the folder, the row with the sidecar's
 * marks, keywords and edit (or the defaults), the edit as the one entry of its history, and a
 * RAW+JPEG stack with a partner in the folder. Nothing on any root is written, renamed or removed.
 *
 * Identity: an asset is its SHA-256. A file whose bytes a catalogued asset already has is a
 * duplicate (left alone, never catalogued twice); a misplaced asset is re-pointed only when the
 * file found hashes to it. The file is checked to be the one that was hashed (same inode, size,
 * mtime) under a->tier_mu right before its row is committed. */
#ifndef ST_ADOPT_H
#define ST_ADOPT_H

#include "st_internal.h"
#include "st_sidecar.h"
#include "im.h"

/* The catalog a cataloguer writes: the daemon's (db = a->db, mu = &a->mu, tier_mu =
 * &a->tier_mu) or a rebuild candidate (its own connection, mu and tier_mu NULL). */
typedef struct st_cat {
    sqlite3 *db;
    pthread_mutex_t *mu, *tier_mu;
    const char *approot;     /* ROOT, for renditions (cache/thumbs, cache/previews) */
    ok_job *job;             /* cancellation, may be NULL */
    int no_insert;           /* an existing Go library: never a new row (okphotosd's cataloguer adds
                                photos); a file that would be one is ST_CAT_REFUSED, with "okphotosd's"
                                in the message. Known, re-pointed and duplicate files are unchanged. */
} st_cat;

/* One file read from a root. */
typedef struct st_found {
    char role[16];
    char *rel;
    uint8_t sha[32];
    int64_t size;
    dev_t dev;
    ino_t ino;
    struct timespec mtime;
    int fmt;
    im_meta m;
    uint8_t *pv, *th;        /* renditions (NULL: none) */
    size_t pn, tn;
} st_found;

void st_found_free(st_found *f);

/* Reads role:rel below rootfd once: hash, size, and (when describe) metadata and renditions.
 * 0, or a negative error (-ENOENT, ST_E_TYPE, ST_E_CANCEL, -EIO ...). */
int st_cat_fetch(st_cat *c, int rootfd, const char *role, const char *rel, int describe, st_found *f);

enum { ST_CAT_ADDED, ST_CAT_KNOWN, ST_CAT_REPOINTED, ST_CAT_DUPLICATE, ST_CAT_EMPTY, ST_CAT_CONFLICT,
       ST_CAT_CHANGED, ST_CAT_REFUSED };
const char *st_cat_status_name(int status);

typedef struct st_cat_out {
    int status;
    long long asset_id;
    int damaged;             /* truncated */
    char message[200];       /* conflict / refused / changed */
} st_cat_out;

/* An extra statement run inside the cataloguer's transaction before COMMIT (the adopt operation
 * ends in the same transaction as the catalog change). NULL: none. */
typedef int (*st_cat_extra)(sqlite3 *db, const st_cat_out *out, void *user);

/* insertDescribed: f as a new asset named name (its file name unless a rebuild renamed it),
 * metadata from sr. rootfd (or -1 to skip the same-file check) is the root it was read from. */
int st_cat_insert(st_cat *c, int rootfd, const st_found *f, const char *name, const st_scread *sr, st_cat_out *out,
                  st_cat_extra extra, void *user);

/* adoptFile: catalogues role:rel (known, re-pointed to asset_id when it hashes to it, a
 * duplicate, empty, or added). Returns 0 with out filled, or a negative error (the file could
 * not be read or judged: nothing was recorded). */
int st_cat_adopt(st_cat *c, int rootfd, const char *role, const char *rel, long long asset_id, st_cat_out *out,
                 st_cat_extra extra, void *user);

#endif
