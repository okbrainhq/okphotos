/* common.c - shared helpers of the native daemon: request bodies and JSON replies (app.h). */
#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Strict UTF-8 (no overlongs, no surrogates, at most U+10FFFF) and no NUL byte. */
static int utf8_ok(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c == 0) return 0;
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len;
        unsigned min, cp;
        if (c >= 0xC2 && c <= 0xDF) len = 2, min = 0x80, cp = c & 0x1F;
        else if (c >= 0xE0 && c <= 0xEF) len = 3, min = 0x800, cp = c & 0x0F;
        else if (c >= 0xF0 && c <= 0xF4) len = 4, min = 0x10000, cp = c & 0x07;
        else return 0;
        if (n - i < len) return 0;
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += len;
    }
    return 1;
}

/* "application/json", optionally followed by parameters (";charset=utf-8"), case-insensitive. */
static int json_media_type(const char *ct)
{
    static const char want[] = "application/json";
    size_t n = sizeof want - 1;
    if (strncasecmp(ct, want, n) != 0) return 0;
    ct += n;
    while (*ct == ' ' || *ct == '\t') ct++;
    return *ct == '\0' || *ct == ';';
}

/* 1 when `json` is one well-formed JSON object (RFC 8259, SQLite JSON1), 0 when not, -1 on an
 * SQLite failure. A private in-memory connection: no shared state, no lock. */
static int json_is_object(const char *json, size_t len)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK)
        goto done;
    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1) AND json_type(?1) = 'object'", -1, &st, NULL) != SQLITE_OK)
        goto done;
    if (sqlite3_bind_text(st, 1, json, (int)len, SQLITE_STATIC) != SQLITE_OK) goto done;
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) ok = sqlite3_column_int(st, 0) ? 1 : 0;
    else if (rc == SQLITE_ERROR) ok = 0; /* json_type raises "malformed JSON" */
done:
    sqlite3_finalize(st);
    sqlite3_close(db);
    return ok;
}

int app_body(const ok_request *req, char **out, size_t limit)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    *out = NULL;
    if (!req) {
        errno = EINVAL;
        return -1;
    }
    if (limit == 0) limit = APP_MAX_BODY;
    int fd = ok_req_body_fd(req); /* borrowed, seekable; -1 when there is no body */
    size_t size = fd < 0 ? 0 : ok_req_body_size(req);
    if (fd < 0 || size == 0) {
        errno = ENODATA;
        return -1;
    }
    char ct[256];
    int hc = ok_req_header(req, "Content-Type", ct, sizeof ct);
    if (hc != OK_PARAM_OK || !json_media_type(ct)) {
        errno = ENOTSUP;
        return -1;
    }
    if (size > limit || size > (size_t)0x7fffffff) {
        errno = EFBIG;
        return -1;
    }
    char *buf = malloc(size + 1);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }
    size_t got = 0;
    while (got < size) { /* pread: the fd's offset is not ours to rely on or move */
        ssize_t n = pread(fd, buf + got, size - got, (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            errno = EIO;
            return -1;
        }
        got += (size_t)n;
    }
    buf[size] = '\0';
    if (!utf8_ok((const unsigned char *)buf, size)) {
        free(buf);
        errno = EINVAL;
        return -1;
    }
    int ok = json_is_object(buf, size);
    if (ok != 1) {
        free(buf);
        errno = ok == 0 ? EINVAL : ENOMEM;
        return -1;
    }
    *out = buf;
    return 0;
}

int app_body_error(ok_response *res, int err)
{
    switch (err) {
    case ENOTSUP:
        return app_error(res, 415, "unsupported_media_type", "the request body must be sent with Content-Type: application/json");
    case EFBIG:
        return app_error(res, 413, "too_large", "request body is larger than 1 MiB");
    case ENODATA:
        return app_error(res, 400, "invalid_json", "the request needs a JSON object body");
    case EINVAL:
        return app_error(res, 400, "invalid_json", "the request body must be one JSON object");
    case ENOMEM:
        return app_error(res, 503, "unavailable", "out of memory; try again");
    default:
        return app_error(res, 400, "invalid_json", "cannot read the request body");
    }
}

char *app_json_str(const char *s)
{
    if (!s) return strdup("null");
    size_t len = strlen(s);
    size_t need = ok_json_escape(NULL, 0, s, len);
    if (need == (size_t)-1 || need > ((size_t)-1) / 2) {
        errno = EINVAL;
        return NULL;
    }
    char *out = malloc(need + 3);
    if (!out) return NULL;
    out[0] = '"';
    ok_json_escape(out + 1, need + 1, s, len);
    out[need + 1] = '"';
    out[need + 2] = '\0';
    return out;
}

int app_error_param(ok_response *res, int status, const char *code, const char *msg,
                    const char *param)
{
    char *c = app_json_str(code ? code : "internal_error");
    char *m = app_json_str(msg ? msg : "");
    char *p = param ? app_json_str(param) : NULL;
    int rc = -1;
    if (c && m && (!param || p)) {
        size_t n = strlen(c) + strlen(m) + (p ? strlen(p) : 0) + 64;
        char *body = malloc(n);
        if (body) {
            if (p) snprintf(body, n, "{\"error\":%s,\"message\":%s,\"param\":%s}", c, m, p);
            else snprintf(body, n, "{\"error\":%s,\"message\":%s}", c, m);
            rc = app_json(res, status, body);
            free(body);
        }
    }
    free(c);
    free(m);
    free(p);
    return rc;
}

int app_error(ok_response *res, int status, const char *code, const char *msg)
{
    return app_error_param(res, status, code, msg, NULL);
}

int app_json(ok_response *res, int status, const char *json)
{
    if (!res || !json) {
        errno = EINVAL;
        return -1;
    }
    return ok_res_bytes(res, status, "application/json", json, strlen(json));
}
