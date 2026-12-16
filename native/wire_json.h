/* wire_json.h - JSON bytes exactly as the Go daemon's encoding/json writes them (native/EVENTS.md).
 *
 * The wire layer (wire_events.c, wire_jobs.c) builds every event and job object with these, so a
 * native reply is byte for byte what okphotosd sends for the same values:
 *   - strings: '"' '\\' escaped, \b \f \n \r \t short forms, other controls \u00XX (lowercase),
 *     '<' '>' '&' U+2028 U+2029 as < > &    , invalid UTF-8 bytes each
 *     replaced by U+FFFD (Go 1.27 json.Marshal of a string);
 *   - embedded JSON (a job result, refs, an Op): validated strictly (RFC 8259) and compacted
 *     with the HTML escapes, as json.Marshal does with a json.RawMessage;
 *   - timestamps: RFC 3339 UTC, whole seconds ("2026-12-10T07:40:07Z"), and the millisecond
 *     log-line form ("2026-12-10T07:40:07.12Z", RFC3339Nano with trailing zeros dropped).
 * Self-contained (libc only); no lock, no global state. */
#ifndef OKPHOTOS_NATIVE_WIRE_JSON_H
#define OKPHOTOS_NATIVE_WIRE_JSON_H

#include <stddef.h>
#include <time.h>

/* A growable byte buffer. Any failed allocation sets oom; later appends are no-ops and
 * wire_buf_take returns NULL, so callers check once at the end. */
typedef struct wire_buf {
    char *p;
    size_t n, cap;
    int oom;
} wire_buf;

void wire_buf_init(wire_buf *b);
void wire_buf_free(wire_buf *b);
void wire_buf_put(wire_buf *b, const char *s, size_t n);
void wire_buf_puts(wire_buf *b, const char *s);
void wire_buf_printf(wire_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* The contents as a malloc'd NUL-terminated string (the buffer is emptied), or NULL after a
 * failed allocation (the buffer is freed either way). */
char *wire_buf_take(wire_buf *b);

/* Append s[0..n) as a Go JSON string, with the quotes. s may hold any bytes. */
void wire_json_strn(wire_buf *b, const char *s, size_t n);
/* As wire_json_strn for a NUL-terminated string; NULL appends null. */
void wire_json_str(wire_buf *b, const char *s);
/* Append a Go RFC 3339 second timestamp in quotes, or null when t <= 0. */
void wire_json_time(wire_buf *b, time_t t);
/* "2026-12-10T07:40:07Z" into out (21 bytes with the NUL). */
void wire_time(time_t t, char out[21]);
/* A log line time (Unix milliseconds): RFC3339Nano of a millisecond time, trailing zeros of the
 * fraction dropped, with the quotes. */
void wire_json_time_ms(wire_buf *b, long long unix_ms);

/* Validate src[0..n) as one JSON value (RFC 8259: no comments, no trailing commas, no leading
 * zeros, no NaN; surrounding whitespace allowed) and append it compacted with the HTML escapes,
 * as Go's json.Marshal(json.RawMessage(src)). Returns 0, or -1 (src invalid; nothing appended).
 * The nesting depth is limited to 10000 as Go's scanner limits it. */
int wire_json_compact(wire_buf *b, const char *src, size_t n);

/* 1 when src[0..n) is valid JSON (as wire_json_compact accepts it), else 0. */
int wire_json_valid(const char *src, size_t n);

/* The JSON type of the value at the start of s (after whitespace): 'o' object, 'a' array, 's'
 * string, 'n' number, 'b' true/false, 'z' null, or 0. */
int wire_json_type(const char *s);

/* Members of a VALID compact JSON object (as written by wire_json_compact). Iterate with
 *   wire_member m; const char *p = NULL;
 *   while ((p = wire_json_next(obj, p, &m)) != NULL) { ... }
 * key/klen: the raw key bytes between the quotes (escapes not decoded); val/vlen: the value's
 * JSON text. Returns NULL at the end (or when obj is not an object). */
typedef struct wire_member {
    const char *key;
    size_t klen;
    const char *val;
    size_t vlen;
} wire_member;
const char *wire_json_next(const char *obj, const char *pos, wire_member *m);

/* The value of member `key` (plain ASCII, no escapes) of a valid compact object, or NULL. */
const char *wire_json_get(const char *obj, const char *key, size_t *vlen);

/* A string member's raw content (between the quotes, undecoded) copied into out[cap] when it
 * has no backslash escape and fits; returns 0, else -1. */
int wire_json_get_str(const char *obj, const char *key, char *out, size_t cap);

/* Decode the JSON string v[0..n) (with its quotes, valid) into raw bytes appended to b: escapes
 * resolved, surrogate pairs joined, a lone surrogate escape becomes U+FFFD (as Go decodes it).
 * 0, or -1 when v is not a string. */
int wire_json_unstr(wire_buf *b, const char *v, size_t n);

/* An integer member (JSON number without fraction or exponent, |v| < 2^63); 0 or -1. */
int wire_json_get_int(const char *obj, const char *key, long long *v);

#endif /* OKPHOTOS_NATIVE_WIRE_JSON_H */
