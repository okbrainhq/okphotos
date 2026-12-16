/* st_util.h - storage helpers: string builder, JSON reader, SHA-256, time, errors.
 * Part of the native storage port (docs/STORAGE.md, docs/API.md 8). No I/O on roots here. */
#ifndef ST_UTIL_H
#define ST_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* ---- string builder (aborts nothing: on OOM `oom` is set and appends become no-ops) ---- */
typedef struct sb {
    char *p;
    size_t n, cap;
    int oom;
} sb;

void sb_init(sb *b);
void sb_free(sb *b);
void sb_putn(sb *b, const char *s, size_t n);
void sb_puts(sb *b, const char *s);
void sb_printf(sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_jstr(sb *b, const char *s);        /* JSON string literal, NULL -> null */
void sb_jstrn(sb *b, const char *s, size_t n);
char *sb_take(sb *b);                       /* NUL-terminated, caller frees; NULL on OOM */

/* ---- JSON reader (a small tree; strict RFC 8259, depth-limited) ---- */
typedef enum { SJ_NULL, SJ_BOOL, SJ_NUM, SJ_STR, SJ_ARR, SJ_OBJ } sj_type;
typedef struct sj {
    sj_type t;
    int b;             /* SJ_BOOL */
    double num;        /* SJ_NUM */
    int is_int;        /* SJ_NUM without fraction/exponent that fits long long */
    long long i;
    char *s;           /* SJ_STR (NUL-terminated; embedded NUL refused) */
    size_t n;          /* SJ_ARR / SJ_OBJ element count */
    struct sj *v;      /* elements */
    char **k;          /* SJ_OBJ keys */
} sj;

sj *sj_parse(const char *text, size_t len);   /* NULL on any error */
void sj_free(sj *v);
const sj *sj_get(const sj *obj, const char *key);
int sj_has_only(const sj *obj, const char *const *keys, const char **bad); /* 1 ok */

/* ---- SHA-256 ---- */
typedef struct st_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t fill;
} st_sha256;
void st_sha256_init(st_sha256 *c);
void st_sha256_update(st_sha256 *c, const void *data, size_t n);
void st_sha256_final(st_sha256 *c, uint8_t out[32]);
void st_hex(const uint8_t *in, size_t n, char *out); /* out: 2n+1 */
int st_unhex(const char *in, uint8_t *out, size_t n); /* 0 ok */

/* ---- time ---- */
void st_fmt_time(time_t t, char out[32]);          /* 2006-01-02T15:04:05Z */
void st_fmt_date(time_t t, char out[16]);          /* 2006-01-02 */
void st_fmt_stamp(time_t t, char out[32]);         /* 20061202T150405Z */
time_t st_parse_time(const char *s);               /* -1 on error */
int64_t st_now_ms(void);
void st_random_hex(char *out, size_t nbytes);      /* 2*nbytes hex + NUL */

/* ---- query strings ---- */
/* 1 when every key of the raw query is in `allowed` (NULL-terminated); *bad gets the first
 * unknown key (static copy). Empty query: 1. */
int st_query_keys_ok(const char *query, const char *const *allowed, char *bad, size_t badcap);

#endif
