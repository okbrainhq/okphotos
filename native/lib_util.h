/* lib_util.h - helpers of the native library API (native/library.c): a per-request arena, a JSON
 * writer byte-compatible with Go's encoding/json, request-body members read through SQLite JSON1,
 * bound-argument lists, UTF-8 and Unicode simple case folding (internal/catalog.Fold), SHA-256,
 * base64url, FNV-1a and the API error object (docs/API.md 1.5, 11). Not thread-shared: every
 * object here belongs to one request. */
#ifndef OKP_LIB_UTIL_H
#define OKP_LIB_UTIL_H

#include <sqlite3.h>
#include <stddef.h>
#include <stdint.h>

/* ---- arena: every allocation of one request, freed at once ------------------------------- */
typedef struct lib_arena_block lib_arena_block;
typedef struct lib_arena {
    lib_arena_block *head;
    int oom;
} lib_arena;
void *ar_alloc(lib_arena *ar, size_t n);                       /* zeroed; NULL sets oom */
char *ar_strndup(lib_arena *ar, const char *s, size_t n);      /* NUL-terminated copy */
char *ar_strdup(lib_arena *ar, const char *s);
char *ar_printf(lib_arena *ar, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ar_free(lib_arena *ar);

/* ---- growable byte buffer, JSON writer (Go encoding/json output) -------------------------- */
typedef struct jbuf {
    char *p;
    size_t n, cap;
    int err; /* allocation failure: the content is incomplete */
} jbuf;
void jb_free(jbuf *b);
void jb_put(jbuf *b, const char *s, size_t n);
void jb_puts(jbuf *b, const char *s);
void jb_ch(jbuf *b, char c);
void jb_printf(jbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *jb_cstr(jbuf *b); /* NUL-terminated view ("" on error) */
/* A JSON string as Go writes it: <, >, & as < > &, U+2028/9 escaped, invalid
 * UTF-8 as �, \b \f \n \r \t, other controls \u00XX. */
void jb_str(jbuf *b, const char *s, size_t n);
void jb_s(jbuf *b, const char *s);          /* jb_str of a C string */
void jb_s_or_null(jbuf *b, const char *s);  /* "" (or NULL) -> null */
void jb_i64(jbuf *b, long long v);
void jb_f64(jbuf *b, double v);             /* Go's float64 encoding (shortest, 'f' or 'e') */
void jb_bool(jbuf *b, int v);
void jb_key(jbuf *b, int *first, const char *key); /* ,"key": */
void jb_ids(jbuf *b, const int64_t *ids, size_t n); /* [1,2,3] */

/* ---- API errors --------------------------------------------------------------------------- */
typedef struct lib_err {
    int status;       /* 0: no error */
    const char *code; /* static */
    char msg[640];
    char *param;      /* malloc'd; "param" member when set */
    int64_t *ids;     /* malloc'd; "ids" member when nids > 0 */
    size_t nids;
    int root_set;     /* "root" member: root[0] ? string : null */
    char root[16];
} lib_err;
void err_set(lib_err *e, int status, const char *code, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void err_param(lib_err *e, const char *param);              /* adds "param" */
void err_ids(lib_err *e, const int64_t *ids, size_t n);     /* adds "ids" */
void err_bad_request(lib_err *e, const char *param, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void err_bad_filter(lib_err *e, const char *param, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void err_db(lib_err *e, sqlite3 *db, int rc, const char *where); /* 503 busy / 500 internal */
void err_free(lib_err *e);
/* The error body with Go's member order (map keys sorted): error, ids, message, param, root. */
void err_json(const lib_err *e, jbuf *b);
/* Go's %q of a short name, for messages. */
void lib_quote(char *out, size_t cap, const char *s);

/* ---- bound arguments ---------------------------------------------------------------------- */
typedef struct larg {
    char t; /* 'i' int64, 'd' double, 's' text, 'b' blob, 'n' null */
    long long i;
    double d;
    const void *p;
    int n;
} larg;
typedef struct largs {
    larg *v;
    size_t n, cap;
    int err;
} largs;
void la_i(largs *a, long long v);
void la_d(largs *a, double v);
void la_s(largs *a, const char *s);          /* borrowed: must outlive the statement */
void la_sn(largs *a, const char *s, int n);
void la_b(largs *a, const void *p, int n);
void la_null(largs *a);
void la_cat(largs *a, const largs *b);
void la_free(largs *a);
int la_bind(sqlite3_stmt *st, const largs *a);

/* ---- SQLite helpers (the caller holds app.mu) ---------------------------------------------- */
/* Each returns 0 on success, 1 for "no row" where that applies, or an SQLite error code (> 1
 * after being mapped through err_db by the caller). */
int db_prep(sqlite3 *db, const char *sql, const largs *a, sqlite3_stmt **st);
int db_exec(sqlite3 *db, const char *sql, const largs *a, long long *changes);
int db_int(sqlite3 *db, const char *sql, const largs *a, long long *out);          /* 1 = no row */
int db_text(sqlite3 *db, lib_arena *ar, const char *sql, const largs *a, char **out); /* 1 = no row */
#define DB_NOROW 1
/* Placeholders "?,?,?" for n values, arena-allocated. */
char *ar_marks(lib_arena *ar, size_t n);

/* ---- request bodies through SQLite JSON1 -------------------------------------------------- */
enum { JT_NULL, JT_TRUE, JT_FALSE, JT_INT, JT_REAL, JT_TEXT, JT_ARRAY, JT_OBJECT };
typedef struct jmem {
    const char *key; /* member name (objects) */
    int type;
    long long i;     /* JT_INT */
    int int_ok;      /* JT_INT that fits int64 (Go: int / int64) */
    const char *s;   /* JT_TEXT: the decoded string; JT_ARRAY/JT_OBJECT: the JSON text */
    int sn;
} jmem;
/* The members of an object or the elements of an array, in document order (duplicates kept). */
int json_items(sqlite3 *db, lib_arena *ar, const char *json, jmem **out, size_t *n);
/* json_valid (RFC 8259) and json_type of a text: "object", "array", ... or NULL. */
const char *json_top_type(sqlite3 *db, const char *json, int *valid);

/* ---- UTF-8, folding ----------------------------------------------------------------------- */
int u8_valid(const char *s, size_t n);
size_t u8_runes(const char *s, size_t n); /* invalid bytes count one each, as Go */
/* strings.TrimSpace (unicode.IsSpace) of s[0..n): adjusts s and n. */
void u8_trim_space(const char **s, size_t *n);
/* internal/catalog.Fold: arena copy of the simple-case-folding key of s. */
char *lib_fold(lib_arena *ar, const char *s, size_t n);
char *lib_foldn(lib_arena *ar, const char *s, size_t n, size_t *outn); /* key length in *outn (may hold NUL) */

/* ---- hashing, encoding, time -------------------------------------------------------------- */
void lib_sha256(const void *const *parts, const size_t *lens, size_t nparts, unsigned char out[32]);
void lib_hex(const unsigned char *p, size_t n, char *out); /* 2n chars + NUL */
int lib_unhex(const char *s, size_t n, unsigned char *out);
char *lib_b64url(lib_arena *ar, const unsigned char *p, size_t n);       /* RawURLEncoding */
int lib_unb64url(lib_arena *ar, const char *s, size_t n, unsigned char **out, size_t *outn);
uint64_t lib_fnv64a(const void *p, size_t n);
void lib_base36(uint64_t v, char out[16]);
void lib_now(char out[24]); /* "2006-01-02T15:04:05Z" (UTC, second precision) */
int lib_random(void *p, size_t n);

#endif
