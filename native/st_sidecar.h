/* st_sidecar.h - reading sidecars back (docs/STORAGE.md 9; internal/storage/sidecar.go
 * ParseSidecar, internal/reconcile/catalogue.go readSidecar, metaFor, applySidecar).
 *
 * A sidecar is `<original>.okp` beside an original on a tier root. It is read only by the
 * reconcile (verify after a restore), the adopt repair and the catalog rebuild; it is never
 * rewritten or removed here. A sidecar that does not parse, has a newer version or describes
 * other bytes is reported ("invalid", "newer_version", "other_file", "unreadable") and not used.
 * Callers hold a->mu (or own the connection) for the _locked functions. */
#ifndef ST_SIDECAR_H
#define ST_SIDECAR_H

#include <sqlite3.h>
#include <stddef.h>
#include <stdint.h>

#define ST_SIDECAR_MAX (4 << 20) /* reconcile.maxSidecar: larger is "unreadable" */

/* A parsed sidecar (the fields of storage.Sidecar the reconcile uses). Strings are malloc'd;
 * NULL means JSON null or absent. */
typedef struct st_sc {
    char sha[65]; /* lowercase hex */
    long long size, meta_rev, edit_rev;
    int rating;
    char flag[8], label[8];
    char **keywords; /* nkw strings (a JSON null element is "") */
    size_t nkw;
    char *edit;      /* the edit value compacted (json.Compact), NULL for null/absent */
    char *captured_at, *captured_offset;
    char *imported_at;
} st_sc;

void st_sc_free(st_sc *s);

/* ParseSidecar plus validMarks: 0 ok (*out filled), else *problem is "invalid" or
 * "newer_version" and *out is empty. Unknown fields are ignored; keys match like Go's
 * encoding/json (case-insensitively, the last one wins). */
int st_sc_parse(const char *text, size_t n, st_sc *out, const char **problem);

/* What was found beside an original. */
typedef struct st_scread {
    int present;          /* a sidecar file is there */
    const char *problem;  /* NULL, or unreadable / invalid / newer_version / other_file */
    int usable;           /* sc is filled */
    st_sc sc;
} st_scread;

void st_scread_free(st_scread *r);

struct st_root;

/* readSidecar: the sidecar of the original at rel below the tier root rootfd (or tier root handle
 * root, local or authorized okdisk://), whose bytes hash to sha. Returns 0 (r filled), or a
 * negative error when it could not be judged (an I/O or offline error; the caller retries or
 * reports the file as unreadable, never as without sidecar). */
int st_sc_read(int rootfd, const char *orig_rel, const uint8_t sha[32], st_scread *r);
int st_sc_read_root(const struct st_root *root, const char *orig_rel, const uint8_t sha[32], st_scread *r);

/* metaFor: the stored metadata a new row gets from a usable sidecar (sc) or, without one, the
 * defaults (a file in the picked root gets flag pick, meta_rev 1). */
typedef struct st_meta {
    int rating;
    char flag[8], label[8];
    long long meta_rev, sidecar_rev_stored, edit_rev;
    const char *edit_json;               /* points into sc (NULL = none) */
    char *const *keywords;
    size_t nkw;
    const char *captured_at, *captured_offset; /* NULL = not from the sidecar */
    char imported_at[32];                /* "" = now; else catalog.FormatTime of the sidecar's */
    int from_sidecar;
} st_meta;

void st_meta_for(const char *role, const st_sc *sc, st_meta *m);

/* staleSidecarRev (internal/reconcile/catalogue.go). */
long long st_stale_sidecar_rev(long long meta_rev, int meta_default);

/* setKeywords: links the asset to the keywords by name (created when missing), meta_rev
 * untouched. SQLITE_OK or an SQLite error. */
int st_set_keywords_locked(sqlite3 *db, long long asset_id, char *const *names, size_t n, const char *now);

/* applySidecar: takes a sidecar newer than the row into it (marks as stored, keywords, edit;
 * meta_rev and sidecar_rev_stored become the sidecar's). Inside the caller's transaction.
 * SQLITE_OK or an SQLite error. */
int st_apply_sidecar_locked(sqlite3 *db, long long asset_id, const st_sc *sc, const char *now);

/* "is the rel a sidecar" (reconcile.isSidecar: suffix .okp, any case) and reconcile.ignoredRel
 * (a segment starting with '.'). */
int st_is_sidecar_rel(const char *rel);
int st_ignored_rel(const char *rel);

/* RFC 3339 (time.RFC3339 parse) to catalog.FormatTime ("2006-01-02T15:04:05Z", UTC). 0 ok. */
int st_rfc3339_utc(const char *s, char out[32]);
/* catalog.ValidCapturedAt: "" or YYYY-MM-DDTHH:MM:SS (a real date and time). */
int st_valid_captured_at(const char *s);

#endif
