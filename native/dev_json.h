/* dev_json.h - a small strict JSON reader and a growable string writer for the native Develop
 * module (native/develop.c). The reader keeps the source span of every value, so params
 * documents pass through to okp_params_parse byte for byte and members can be copied between
 * documents without re-encoding (paste, presets). */
#ifndef OKP_NATIVE_DEV_JSON_H
#define OKP_NATIVE_DEV_JSON_H

#include <stddef.h>

typedef enum dj_type { DJ_NULL, DJ_BOOL, DJ_NUM, DJ_STR, DJ_ARR, DJ_OBJ } dj_type;

typedef struct dj dj;
struct dj {
    dj_type     t;
    const char *raw;    /* the value's bytes in the parsed buffer                             */
    size_t      rawlen;
    int         b;      /* DJ_BOOL                                                             */
    double      num;    /* DJ_NUM                                                              */
    int         is_int; /* DJ_NUM: an integer lexeme (no fraction or exponent) that fits i    */
    long long   i;
    char       *s;      /* DJ_STR: decoded UTF-8, NUL-terminated (may hold NUL: use slen)      */
    size_t      slen;
    size_t      n;      /* DJ_ARR, DJ_OBJ: number of items / members                           */
    dj        **items;
    char      **keys;   /* DJ_OBJ: decoded member names, NUL-terminated                        */
};

/* Parses exactly one JSON value (surrounding white space allowed) from buf[0..len). The tree
 * points into buf, which must outlive it. NULL on malformed JSON, nesting deeper than 64, or
 * out of memory (*oom set when given). */
dj  *dj_parse(const char *buf, size_t len, int *oom);
void dj_free(dj *v);

/* The last member named key of an object (Go's encoding/json keeps the last), or NULL. */
dj *dj_get(const dj *obj, const char *key);
int dj_is_null(const dj *v); /* NULL pointer or JSON null */

/* ---- writer --------------------------------------------------------------------------- */

typedef struct ds {
    char  *p;
    size_t n, cap;
    int    oom;
} ds;

void ds_free(ds *d);
void ds_putn(ds *d, const char *s, size_t n);
void ds_puts(ds *d, const char *s);
void ds_putc(ds *d, char c);
void ds_printf(ds *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* A JSON string literal with quotes, escaped as Go's encoding/json does (<, >, & and
 * U+2028/U+2029 as \u escapes; invalid UTF-8 becomes U+FFFD). */
void ds_jstr(ds *d, const char *s, size_t n);
void ds_jstrz(ds *d, const char *s);
/* A float32 value in the shortest form that reads back as the same float32 (as Go writes a
 * float32), without an exponent for ordinary magnitudes. */
void ds_f32(ds *d, float f);
/* NUL-terminated result, or NULL after an allocation failure. Ownership stays with d. */
const char *ds_cstr(ds *d);

/* ---- helpers -------------------------------------------------------------------------- */

int  dj_utf8_valid(const char *s, size_t n);
long dj_utf8_count(const char *s, size_t n); /* runes; -1 if invalid */

#endif
