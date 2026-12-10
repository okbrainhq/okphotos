/*
 * json.c - a small JSON reader (RFC 8259) producing a DOM.
 *
 * Used for develop params and, later, profile tables. Strict: one value, no trailing bytes, no
 * duplicate keys, bounded depth and size. Every read is bounds-checked against the input length;
 * the input need not be NUL-terminated. This file is a fuzz target (core/tests/fuzz_params.c).
 */
#include "okp_internal.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct chunk chunk;
struct chunk {
    chunk *next;
    size_t used, cap;
    /* payload follows */
};

struct okp__json_doc {
    chunk *chunks;
};

typedef struct parser {
    const char    *p;
    size_t         n, i;
    okp__json_doc *doc;
    okp_err       *err;
    int            status;
} parser;

static void *doc_alloc(okp__json_doc *doc, size_t size)
{
    size = (size + 15u) & ~(size_t)15u;
    chunk *c = doc->chunks;
    if (!c || c->cap - c->used < size) {
        size_t cap = size > 4096 ? size : 4096;
        c = malloc(sizeof *c + cap);
        if (!c) return NULL;
        c->next = doc->chunks;
        c->used = 0;
        c->cap = cap;
        doc->chunks = c;
    }
    void *out = (char *)(c + 1) + c->used;
    c->used += size;
    return out;
}

void okp__json_free(okp__json_doc *doc)
{
    if (!doc) return;
    chunk *c = doc->chunks;
    while (c) {
        chunk *next = c->next;
        free(c);
        c = next;
    }
    free(doc);
}

static int fail(parser *ps, int status, const char *what)
{
    if (ps->status == OKP_OK) {
        ps->status = status;
        if (status == OKP_E_NOMEM) okp__fail(ps->err, status, "JSON: out of memory");
        else okp__fail(ps->err, status, "JSON: %s at byte %zu", what, ps->i);
    }
    return status;
}

static void skip_ws(parser *ps)
{
    while (ps->i < ps->n) {
        char c = ps->p[ps->i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        ps->i++;
    }
}

static okp__json *new_node(parser *ps, okp__json_type type)
{
    okp__json *node = doc_alloc(ps->doc, sizeof *node);
    if (!node) {
        fail(ps, OKP_E_NOMEM, "");
        return NULL;
    }
    memset(node, 0, sizeof *node);
    node->type = type;
    return node;
}

static int hex4(parser *ps, unsigned *out)
{
    if (ps->n - ps->i < 4) return fail(ps, OKP_E_FORMAT, "truncated \\u escape");
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        char c = ps->p[ps->i++];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return fail(ps, OKP_E_FORMAT, "bad \\u escape");
    }
    *out = v;
    return OKP_OK;
}

/* Parses a string token (the opening quote is at ps->i). Returns a NUL-terminated copy. */
static const char *parse_string(parser *ps, size_t *len_out)
{
    size_t start = ++ps->i; /* skip the quote */
    /* The decoded form is never longer than the encoded form. */
    size_t end = start;
    while (end < ps->n && ps->p[end] != '"') {
        if (ps->p[end] == '\\') end++;
        end++;
    }
    if (end >= ps->n) {
        ps->i = ps->n;
        fail(ps, OKP_E_FORMAT, "unterminated string");
        return NULL;
    }
    char *out = doc_alloc(ps->doc, end - start + 1);
    if (!out) {
        fail(ps, OKP_E_NOMEM, "");
        return NULL;
    }
    size_t o = 0;
    while (ps->i < ps->n) {
        unsigned char c = (unsigned char)ps->p[ps->i];
        if (c == '"') {
            ps->i++;
            out[o] = '\0';
            *len_out = o;
            return out;
        }
        if (c < 0x20) {
            fail(ps, OKP_E_FORMAT, "control character in string");
            return NULL;
        }
        if (c != '\\') {
            out[o++] = (char)c;
            ps->i++;
            continue;
        }
        ps->i++;
        if (ps->i >= ps->n) break;
        char e = ps->p[ps->i++];
        switch (e) {
        case '"':  out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; break;
        case '/':  out[o++] = '/'; break;
        case 'b':  out[o++] = '\b'; break;
        case 'f':  out[o++] = '\f'; break;
        case 'n':  out[o++] = '\n'; break;
        case 'r':  out[o++] = '\r'; break;
        case 't':  out[o++] = '\t'; break;
        case 'u': {
            unsigned cp;
            if (hex4(ps, &cp) != OKP_OK) return NULL;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                unsigned lo;
                if (ps->n - ps->i < 2 || ps->p[ps->i] != '\\' || ps->p[ps->i + 1] != 'u') {
                    fail(ps, OKP_E_FORMAT, "lone surrogate");
                    return NULL;
                }
                ps->i += 2;
                if (hex4(ps, &lo) != OKP_OK) return NULL;
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    fail(ps, OKP_E_FORMAT, "bad surrogate pair");
                    return NULL;
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                fail(ps, OKP_E_FORMAT, "lone surrogate");
                return NULL;
            }
            if (cp == 0) {
                fail(ps, OKP_E_FORMAT, "NUL in string");
                return NULL;
            }
            /* A \uXXXX escape is 6 input bytes and at most 3 output bytes; a pair is 12 and 4. */
            if (cp < 0x80) {
                out[o++] = (char)cp;
            } else if (cp < 0x800) {
                out[o++] = (char)(0xC0 | (cp >> 6));
                out[o++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out[o++] = (char)(0xE0 | (cp >> 12));
                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[o++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[o++] = (char)(0xF0 | (cp >> 18));
                out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[o++] = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default:
            ps->i--;
            fail(ps, OKP_E_FORMAT, "bad escape");
            return NULL;
        }
    }
    fail(ps, OKP_E_FORMAT, "unterminated string");
    return NULL;
}

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static okp__json *parse_number(parser *ps)
{
    size_t start = ps->i, i = ps->i;
    if (i < ps->n && ps->p[i] == '-') i++;
    if (i >= ps->n || !is_digit(ps->p[i])) {
        ps->i = i;
        fail(ps, OKP_E_FORMAT, "bad number");
        return NULL;
    }
    if (ps->p[i] == '0') {
        i++;
    } else {
        while (i < ps->n && is_digit(ps->p[i])) i++;
    }
    if (i < ps->n && ps->p[i] == '.') {
        i++;
        if (i >= ps->n || !is_digit(ps->p[i])) {
            ps->i = i;
            fail(ps, OKP_E_FORMAT, "bad number");
            return NULL;
        }
        while (i < ps->n && is_digit(ps->p[i])) i++;
    }
    if (i < ps->n && (ps->p[i] == 'e' || ps->p[i] == 'E')) {
        i++;
        if (i < ps->n && (ps->p[i] == '+' || ps->p[i] == '-')) i++;
        if (i >= ps->n || !is_digit(ps->p[i])) {
            ps->i = i;
            fail(ps, OKP_E_FORMAT, "bad number");
            return NULL;
        }
        while (i < ps->n && is_digit(ps->p[i])) i++;
    }
    size_t len = i - start;
    char tmp[64];
    if (len >= sizeof tmp) {
        fail(ps, OKP_E_FORMAT, "number too long");
        return NULL;
    }
    memcpy(tmp, ps->p + start, len);
    tmp[len] = '\0';
    errno = 0;
    double v = strtod(tmp, NULL);
    if (!isfinite(v)) {
        fail(ps, OKP_E_FORMAT, "number out of range");
        return NULL;
    }
    okp__json *node = new_node(ps, OKP__JSON_NUMBER);
    if (!node) return NULL;
    node->number = v;
    ps->i = i;
    return node;
}

static int match(parser *ps, const char *word)
{
    size_t len = strlen(word);
    if (ps->n - ps->i < len || memcmp(ps->p + ps->i, word, len) != 0) return 0;
    ps->i += len;
    return 1;
}

static okp__json *parse_value(parser *ps, int depth)
{
    skip_ws(ps);
    if (ps->i >= ps->n) {
        fail(ps, OKP_E_FORMAT, "unexpected end of input");
        return NULL;
    }
    if (depth > OKP__JSON_MAX_DEPTH) {
        fail(ps, OKP_E_FORMAT, "nesting too deep");
        return NULL;
    }
    char c = ps->p[ps->i];
    if (c == '{' || c == '[') {
        int is_obj = c == '{';
        char close = is_obj ? '}' : ']';
        okp__json *node = new_node(ps, is_obj ? OKP__JSON_OBJECT : OKP__JSON_ARRAY);
        if (!node) return NULL;
        ps->i++;
        skip_ws(ps);
        if (ps->i < ps->n && ps->p[ps->i] == close) {
            ps->i++;
            return node;
        }
        okp__json *tail = NULL;
        for (;;) {
            const char *key = NULL;
            if (is_obj) {
                skip_ws(ps);
                if (ps->i >= ps->n || ps->p[ps->i] != '"') {
                    fail(ps, OKP_E_FORMAT, "expected a member name");
                    return NULL;
                }
                size_t klen;
                key = parse_string(ps, &klen);
                if (!key) return NULL;
                for (okp__json *it = node->child; it; it = it->next) {
                    if (strcmp(it->key, key) == 0) {
                        fail(ps, OKP_E_FORMAT, "duplicate member name");
                        return NULL;
                    }
                }
                skip_ws(ps);
                if (ps->i >= ps->n || ps->p[ps->i] != ':') {
                    fail(ps, OKP_E_FORMAT, "expected ':'");
                    return NULL;
                }
                ps->i++;
            }
            okp__json *child = parse_value(ps, depth + 1);
            if (!child) return NULL;
            child->key = key;
            if (tail) tail->next = child;
            else node->child = child;
            tail = child;
            node->len++;
            skip_ws(ps);
            if (ps->i >= ps->n) {
                fail(ps, OKP_E_FORMAT, "unexpected end of input");
                return NULL;
            }
            if (ps->p[ps->i] == ',') {
                ps->i++;
                continue;
            }
            if (ps->p[ps->i] == close) {
                ps->i++;
                return node;
            }
            fail(ps, OKP_E_FORMAT, "expected ',' or a closing bracket");
            return NULL;
        }
    }
    if (c == '"') {
        size_t len;
        const char *s = parse_string(ps, &len);
        if (!s) return NULL;
        okp__json *node = new_node(ps, OKP__JSON_STRING);
        if (!node) return NULL;
        node->str = s;
        node->len = len;
        return node;
    }
    if (c == '-' || is_digit(c)) return parse_number(ps);
    if (match(ps, "true") || match(ps, "false")) {
        okp__json *node = new_node(ps, OKP__JSON_BOOL);
        if (node) node->boolean = c == 't';
        return node;
    }
    if (match(ps, "null")) return new_node(ps, OKP__JSON_NULL);
    fail(ps, OKP_E_FORMAT, "unexpected character");
    return NULL;
}

int okp__json_parse(const char *text, size_t n, okp__json_doc **doc_out, okp__json **root_out,
                    okp_err *err)
{
    okp__err_clear(err);
    if (!text || !doc_out || !root_out) return okp__fail(err, OKP_E_INVALID, "JSON: NULL argument");
    if (n > OKP__JSON_MAX_BYTES) return okp__fail(err, OKP_E_FORMAT, "JSON: document larger than %u bytes", OKP__JSON_MAX_BYTES);
    okp__json_doc *doc = calloc(1, sizeof *doc);
    if (!doc) return okp__fail(err, OKP_E_NOMEM, "JSON: out of memory");
    parser ps = {text, n, 0, doc, err, OKP_OK};
    okp__json *root = parse_value(&ps, 0);
    if (root) {
        skip_ws(&ps);
        if (ps.i != ps.n) {
            fail(&ps, OKP_E_FORMAT, "trailing data");
            root = NULL;
        }
    }
    if (!root) {
        okp__json_free(doc);
        return ps.status != OKP_OK ? ps.status : okp__fail(err, OKP_E_INTERNAL, "JSON: parser failed");
    }
    *doc_out = doc;
    *root_out = root;
    return OKP_OK;
}

const okp__json *okp__json_get(const okp__json *obj, const char *key)
{
    if (!obj || obj->type != OKP__JSON_OBJECT) return NULL;
    for (const okp__json *it = obj->child; it; it = it->next) {
        if (strcmp(it->key, key) == 0) return it;
    }
    return NULL;
}
