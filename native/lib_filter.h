/* lib_filter.h - the filter grammar of docs/API.md 3 (internal/catalog/filter.go and query.go):
 * strict query-string decoding, parsing, canonical(query), compilation to SQL over "assets a"
 * with bound arguments, the keyset cursor, and the SQL of pages, counts and facets. */
#ifndef OKP_LIB_FILTER_H
#define OKP_LIB_FILTER_H

#include "lib_util.h"

typedef struct lstr {
    const char *p;
    size_t n;
} lstr;

/* Decoded query parameters in order (url.Values with the order of first appearance kept). */
typedef struct qvals {
    lstr *key, *val;
    size_t n;
} qvals;

/* The API's parseQuery (internal/server/libraryapi/assets.go): '&'-separated pairs, form
 * decoding; a pair that is not valid form encoding (or contains ';') is 400 (bad_filter for a
 * filter parameter when filter is set, else bad_request). Then any name that is neither a filter
 * parameter (when filter is set) nor in extra (NULL-terminated) is 400 bad_request. */
int q_parse_api(lib_arena *ar, const char *raw, int filter, const char *const *extra, qvals *out, lib_err *e);
/* url.ParseQuery for the string form of a filter (saved filters): errors are bad_filter "query". */
int q_parse_string(lib_arena *ar, const char *raw, qvals *out, lib_err *e);
/* Values of name, in order; returns the count (0 when absent). */
size_t q_get(const qvals *q, const char *name, const lstr **vals, lib_arena *ar);
int q_has(const qvals *q, const char *name);
int filter_param_name(const char *p, size_t n);

typedef struct lrange {
    int has_lo, has_hi;
    long long lo, hi; /* thousandths */
} lrange;

typedef struct lib_filter {
    long long folder;
    int recursive, expand, trashed;
    int rating_set;
    const char *rating_op; /* "eq" | "ge" | "le" */
    int rating_n;
    const char **flag, **label, **tier, **kind; /* NULL = absent; enum values in table order */
    size_t nflag, nlabel, ntier, nkind;
    int pending, edited, damaged; /* -1 absent, else 0/1 */
    lstr *camera, *lens; /* NULL = absent; byte order, may hold "" */
    size_t ncamera, nlens;
    char from[11], to[11];
    lrange *iso, *focal, *aperture; /* NULL = absent */
    long long *keyword, *collection; /* NULL = absent; ascending, unique */
    size_t nkeyword, ncollection;
    lstr q; /* trimmed; n == 0 = absent */
    const char *sort_key; /* captured_at | name | rating | imported_at */
    int desc;
} lib_filter;

int filter_parse(lib_arena *ar, const qvals *q, lib_filter *f, lib_err *e);
/* ParseFilterString: the string form (no leading '?', only filter parameters). */
int filter_parse_string(lib_arena *ar, const char *s, lib_filter *f, lib_err *e);
char *filter_canonical(lib_arena *ar, const lib_filter *f);

typedef struct lcond {
    const char *field; /* facet name or NULL */
    char *sql;
    largs args;
} lcond;

typedef struct lib_compiled {
    lcond scope[4];
    size_t nscope;
    lcond *conds;
    size_t nconds, capconds;
    int no_hint;
} lib_compiled;

/* Validates folder, keyword and collection ids against the catalog (bad_filter) and builds the
 * conditions. Returns 0, or -1 with e set (bad_filter or a catalog error). */
int filter_compile(sqlite3 *db, lib_arena *ar, const lib_filter *f, lib_compiled *c, lib_err *e);
void compiled_free(lib_compiled *c);

/* SQL builders (arena strings; args appended to *args). */
char *sql_page(lib_arena *ar, const lib_filter *f, const lib_compiled *c, const char *key, int has_cursor,
               const largs *cursor_args, long long limit, largs *args);
char *sql_ids(lib_arena *ar, const lib_filter *f, const lib_compiled *c, long long limit, largs *args);
char *sql_count(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args);
char *sql_total(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args);
/* The main facet scan; mask_col[i] is the aggregate column (after the 5 group columns) of
 * facet i of FACET_NAMES, mask_col_full the one of the full filter. */
char *sql_facets(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args, int mask_col[12], int *mask_col_full);
char *sql_date_facet(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args);

extern const char *const FACET_NAMES[12];

/* Keyset cursors (query.go): base64url of {"k":key,"i":id,"h":fnv64a-base36(canonical)}. */
typedef struct lcursor {
    int key_is_int;
    long long ki;
    const char *ks;
    size_t ksn;
    long long id;
} lcursor;
char *cursor_encode(lib_arena *ar, sqlite3_value *key, long long id, const char *canonical);
int cursor_decode(sqlite3 *db, lib_arena *ar, const char *s, size_t n, const char *canonical, const char *key, lcursor *out);
/* The cursor's values in the order of the sort columns. */
void cursor_args(const lcursor *c, const char *key, int folder_scope, largs *args);

/* The ids a filter matches in its sort order, at most max (Catalog.AssetIDs without the count of
 * a truncated list): the export scope of POST /api/export {"filter"}. The caller holds app.mu.
 * *ids is malloc'd (NULL when none). 0, or -1 with e set (bad_filter from compile, or a catalog
 * error through err_db). */
int lib_filter_ids(sqlite3 *db, lib_arena *ar, const lib_filter *f, long long max, long long **ids, size_t *n, lib_err *e);

#endif
