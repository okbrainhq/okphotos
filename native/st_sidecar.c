/* st_sidecar.c - reading sidecars back (st_sidecar.h). Nothing here writes to a root. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_sidecar.h"
#include "st_internal.h"
#include "im.h" /* im_fold */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

void st_sc_free(st_sc *s) {
    if (!s) return;
    for (size_t i = 0; i < s->nkw; i++) free(s->keywords[i]);
    free(s->keywords);
    free(s->edit);
    free(s->captured_at);
    free(s->captured_offset);
    free(s->imported_at);
    memset(s, 0, sizeof *s);
}

void st_scread_free(st_scread *r) {
    if (r && r->usable) st_sc_free(&r->sc);
    if (r) memset(r, 0, sizeof *r);
}

/* ---- raw spans of the top-level members (for the edit value, kept as raw JSON) -------------- */

static const char *skip_ws(const char *p, const char *e) {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* p at '"': returns the position after the closing quote, or NULL. */
static const char *skip_str(const char *p, const char *e) {
    for (p++; p < e; p++) {
        if (*p == '\\') { p++; continue; }
        if (*p == '"') return p + 1;
    }
    return NULL;
}

/* Skips one JSON value (already validated by sj_parse). */
static const char *skip_val(const char *p, const char *e) {
    p = skip_ws(p, e);
    if (p >= e) return NULL;
    if (*p == '"') return skip_str(p, e);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; p < e; p++) {
            if (*p == '"') {
                p = skip_str(p, e);
                if (!p) return NULL;
                p--;
            } else if (*p == '{' || *p == '[') {
                depth++;
            } else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
        }
        return NULL;
    }
    while (p < e && !strchr(",}] \t\n\r", *p)) p++;
    return p;
}

/* The raw text of the last top-level member whose key equals key case-insensitively. */
static int raw_member(const char *t, size_t n, const char *key, const char **vs, const char **ve) {
    const char *p = skip_ws(t, t + n), *e = t + n;
    *vs = *ve = NULL;
    if (p >= e || *p != '{') return -1;
    p = skip_ws(p + 1, e);
    if (p < e && *p == '}') return 0;
    for (;;) {
        p = skip_ws(p, e);
        if (p >= e || *p != '"') return -1;
        const char *ks = p + 1, *kend = skip_str(p, e);
        if (!kend) return -1;
        size_t kl = (size_t)(kend - 1 - ks);
        p = skip_ws(kend, e);
        if (p >= e || *p != ':') return -1;
        const char *v = skip_ws(p + 1, e), *vend = skip_val(v, e);
        if (!vend) return -1;
        /* keys with escapes never equal "edit" here (Go would decode them first: a sidecar
         * that spells its key with escapes is read without its edit, never with another one) */
        if (kl == strlen(key) && !memchr(ks, '\\', kl) && !strncasecmp(ks, key, kl)) { *vs = v; *ve = vend; }
        p = skip_ws(vend, e);
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == '}') return 0;
        return -1;
    }
}

/* json.Compact: insignificant white space removed, nothing else changed. */
static char *compact(const char *s, const char *e) {
    char *o = malloc((size_t)(e - s) + 1), *q = o;
    if (!o) return NULL;
    int in = 0;
    for (const char *p = s; p < e; p++) {
        char c = *p;
        if (in) {
            *q++ = c;
            if (c == '\\' && p + 1 < e) *q++ = *++p;
            else if (c == '"') in = 0;
        } else if (c == '"') {
            in = 1;
            *q++ = c;
        } else if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            *q++ = c;
        }
    }
    *q = 0;
    return o;
}

/* ---- ParseSidecar ----------------------------------------------------------------------------- */

static int key_is(const char *k, const char *want) { return !strcasecmp(k, want); }

/* Go: a JSON string into a string field (null leaves it unchanged). -1 on a type error. */
static int take_str(const sj *v, char **dst) {
    if (v->t == SJ_NULL) return 0;
    if (v->t != SJ_STR) return -1;
    char *d = st_dup(v->s);
    if (!d) return -1;
    free(*dst);
    *dst = d;
    return 0;
}

/* a *string field: null sets it to nil */
static int take_pstr(const sj *v, char **dst) {
    if (v->t == SJ_NULL) { free(*dst); *dst = NULL; return 0; }
    return take_str(v, dst);
}

/* an int64 field: an integer literal (no fraction or exponent) that fits */
static int take_int(const sj *v, long long *dst) {
    if (v->t == SJ_NULL) return 0;
    if (v->t != SJ_NUM || !v->is_int) return -1;
    *dst = v->i;
    return 0;
}

static int in_list(const char *s, const char *const *l) {
    for (; *l; l++)
        if (!strcmp(s, *l)) return 1;
    return 0;
}
static const char *const flags[] = {"pick", "none", "reject", NULL};
static const char *const labels[] = {"none", "red", "yellow", "green", "blue", "purple", NULL};

int st_sc_parse(const char *text, size_t n, st_sc *out, const char **problem) {
    memset(out, 0, sizeof *out);
    *problem = "invalid";
    sj *root = sj_parse(text, n);
    if (!root || root->t != SJ_OBJ) { sj_free(root); return -1; }
    char *format = NULL, *sha = NULL, *name = NULL, *written = NULL, *flag = NULL, *label = NULL;
    long long version = 0, rating = 0;
    int bad = 0, edit_seen = 0, edit_null = 0;
    for (size_t i = 0; i < root->n && !bad; i++) {
        const char *k = root->k[i];
        const sj *v = &root->v[i];
        if (key_is(k, "format")) bad = take_str(v, &format);
        else if (key_is(k, "version")) bad = take_int(v, &version);
        else if (key_is(k, "sha256")) bad = take_str(v, &sha);
        else if (key_is(k, "size")) bad = take_int(v, &out->size);
        else if (key_is(k, "name")) bad = take_str(v, &name);
        else if (key_is(k, "meta_rev")) bad = take_int(v, &out->meta_rev);
        else if (key_is(k, "edit_rev")) bad = take_int(v, &out->edit_rev);
        else if (key_is(k, "imported_at")) bad = take_str(v, &out->imported_at);
        else if (key_is(k, "written_at")) bad = take_str(v, &written);
        else if (key_is(k, "captured_at")) bad = take_pstr(v, &out->captured_at);
        else if (key_is(k, "captured_offset")) bad = take_pstr(v, &out->captured_offset);
        else if (key_is(k, "edit")) { edit_seen = 1; edit_null = v->t == SJ_NULL; }
        else if (key_is(k, "keywords")) {
            for (size_t j = 0; j < out->nkw; j++) free(out->keywords[j]);
            free(out->keywords);
            out->keywords = NULL;
            out->nkw = 0;
            if (v->t == SJ_NULL) continue;
            if (v->t != SJ_ARR) { bad = 1; break; }
            if (v->n) {
                out->keywords = calloc(v->n, sizeof *out->keywords);
                if (!out->keywords) { bad = 1; break; }
            }
            for (size_t j = 0; j < v->n && !bad; j++) {
                const sj *e = &v->v[j];
                if (e->t != SJ_STR && e->t != SJ_NULL) { bad = 1; break; }
                out->keywords[j] = st_dup(e->t == SJ_STR ? e->s : "");
                if (!out->keywords[j]) bad = 1;
                out->nkw = j + 1;
            }
        } else if (key_is(k, "marks")) {
            if (v->t == SJ_NULL) continue;
            if (v->t != SJ_OBJ) { bad = 1; break; }
            for (size_t j = 0; j < v->n && !bad; j++) {
                const char *mk = v->k[j];
                const sj *mv = &v->v[j];
                if (key_is(mk, "rating")) bad = take_int(mv, &rating);
                else if (key_is(mk, "flag")) bad = take_str(mv, &flag);
                else if (key_is(mk, "label")) bad = take_str(mv, &label);
            }
        }
    }
    sj_free(root);
    if (!bad && edit_seen && !edit_null) {
        const char *vs, *ve;
        if (raw_member(text, n, "edit", &vs, &ve) || !vs) bad = 1;
        else if (!(out->edit = compact(vs, ve))) bad = 1;
    }
    int rc = -1;
    if (bad || !format || strcmp(format, "okphotos-sidecar")) goto out;
    if (version > 1) { *problem = "newer_version"; goto out; }
    if (version < 1) goto out;
    uint8_t raw[32];
    if (!sha || strlen(sha) != 64) goto out;
    for (char *c = sha; *c; c++) /* hex.DecodeString takes either case */
        if (*c >= 'A' && *c <= 'F') *c = (char)(*c - 'A' + 'a');
    if (st_unhex(sha, raw, 32)) goto out;
    st_hex(raw, 32, out->sha);
    /* validMarks */
    if (rating < 0 || rating > 5 || !flag || !label || !in_list(flag, flags) || !in_list(label, labels)) goto out;
    out->rating = (int)rating;
    snprintf(out->flag, sizeof out->flag, "%s", flag);
    snprintf(out->label, sizeof out->label, "%s", label);
    if (!out->imported_at && !(out->imported_at = st_dup(""))) goto out;
    rc = 0;
    *problem = NULL;
out:
    free(format); free(sha); free(name); free(written); free(flag); free(label);
    if (rc) st_sc_free(out);
    return rc;
}

static int sc_read_finish(int e, char *buf, size_t n, const uint8_t sha[32], st_scread *r) {
    if (e == -ENOENT) { free(buf); return 0; }
    /* permanent problems of the file itself (fsx.ClassPermanent in reconcile.readSidecar): not
     * usable, reported; offline / retryable / I/O errors are returned so callers never mistake
     * them for a missing or stale sidecar. */
    if (e == -EFBIG || e == ST_E_TYPE || e == -EISDIR || e == -ELOOP || e == -EACCES || e == -EPERM ||
        e == ST_E_BADPATH || e == -ENAMETOOLONG || e == ST_E_HASH || e == -EROFS) {
        free(buf);
        r->present = 1;
        r->problem = "unreadable";
        return 0;
    }
    if (e) { free(buf); return e; }
    r->present = 1;
    const char *problem = NULL;
    if (st_sc_parse(buf, n, &r->sc, &problem)) {
        free(buf);
        r->problem = problem;
        return 0;
    }
    free(buf);
    char hex[65];
    st_hex(sha, 32, hex);
    if (strcmp(hex, r->sc.sha)) { /* strings.EqualFold: both are lowercase hex here */
        st_sc_free(&r->sc);
        r->problem = "other_file";
        return 0;
    }
    r->usable = 1;
    return 0;
}

int st_sc_read(int rootfd, const char *orig_rel, const uint8_t sha[32], st_scread *r) {
    memset(r, 0, sizeof *r);
    char *rel = NULL;
    if (asprintf(&rel, "%s.okp", orig_rel) < 0) return -ENOMEM;
    char *buf = malloc(ST_SIDECAR_MAX + 1);
    if (!buf) { free(rel); return -ENOMEM; }
    size_t n = 0;
    int e = st_read_small(rootfd, rel, buf, ST_SIDECAR_MAX + 1, &n);
    free(rel);
    return sc_read_finish(e, buf, n, sha, r);
}

int st_sc_read_root(const st_root *root, const char *orig_rel, const uint8_t sha[32], st_scread *r) {
    memset(r, 0, sizeof *r);
    if (!st_tier_online(root)) return ST_E_OFFLINE;
    char *rel = NULL;
    if (asprintf(&rel, "%s.okp", orig_rel) < 0) return -ENOMEM;
    char *buf = malloc(ST_SIDECAR_MAX + 1);
    if (!buf) { free(rel); return -ENOMEM; }
    size_t n = 0;
    int e = st_t_read_small(root, rel, buf, ST_SIDECAR_MAX + 1, &n);
    free(rel);
    return sc_read_finish(e, buf, n, sha, r);
}

/* ---- times ------------------------------------------------------------------------------------ */

static int digits(const char *s, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 0;
}

static int days_in(int y, int m) {
    static const int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return d[m - 1];
}

/* "YYYY-MM-DDTHH:MM:SS" at s: fills tm; -1 when not a real date and time. */
static int parse_dt(const char *s, struct tm *tm) {
    int Y, M, D, h, mi, se;
    if (strlen(s) < 19 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':') return -1;
    if (digits(s, 4, &Y) || digits(s + 5, 2, &M) || digits(s + 8, 2, &D) || digits(s + 11, 2, &h) ||
        digits(s + 14, 2, &mi) || digits(s + 17, 2, &se))
        return -1;
    if (M < 1 || M > 12 || D < 1 || D > days_in(Y, M) || h > 23 || mi > 59 || se > 59) return -1;
    memset(tm, 0, sizeof *tm);
    tm->tm_year = Y - 1900;
    tm->tm_mon = M - 1;
    tm->tm_mday = D;
    tm->tm_hour = h;
    tm->tm_min = mi;
    tm->tm_sec = se;
    return 0;
}

int st_valid_captured_at(const char *s) {
    struct tm tm;
    return !*s || (strlen(s) == 19 && parse_dt(s, &tm) == 0);
}

int st_rfc3339_utc(const char *s, char out[32]) {
    struct tm tm;
    if (parse_dt(s, &tm)) return -1;
    const char *p = s + 19;
    if ((*p == '.' || *p == ',') && p[1] >= '0' && p[1] <= '9') {
        p++;
        while (*p >= '0' && *p <= '9') p++;
    }
    long off = 0;
    if (*p == 'Z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int hh, mm;
        if (strlen(p) < 6 || p[3] != ':' || digits(p + 1, 2, &hh) || digits(p + 4, 2, &mm) || hh > 23 || mm > 59) return -1;
        off = (hh * 3600L + mm * 60L) * (*p == '-' ? -1 : 1);
        p += 6;
    } else {
        return -1;
    }
    if (*p) return -1;
    time_t t = timegm(&tm) - off;
    struct tm u;
    if (!gmtime_r(&t, &u) || u.tm_year + 1900 < 0 || u.tm_year + 1900 > 9999) return -1;
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &u);
    return 0;
}

/* ---- metaFor, keywords, applySidecar ----------------------------------------------------------- */

void st_meta_for(const char *role, const st_sc *sc, st_meta *m) {
    memset(m, 0, sizeof *m);
    if (sc) {
        m->rating = sc->rating;
        snprintf(m->flag, sizeof m->flag, "%s", sc->flag);
        snprintf(m->label, sizeof m->label, "%s", sc->label);
        m->meta_rev = sc->meta_rev < 1 ? 1 : sc->meta_rev;
        m->sidecar_rev_stored = m->meta_rev;
        m->keywords = sc->keywords;
        m->nkw = sc->nkw;
        m->edit_rev = sc->edit_rev;
        m->from_sidecar = 1;
        if (sc->edit && sc->edit[0] == '{') {
            m->edit_json = sc->edit;
            if (m->edit_rev < 1) m->edit_rev = 1;
        }
        if (!m->edit_json) m->edit_rev = 0;
        if (sc->captured_at && st_valid_captured_at(sc->captured_at)) {
            m->captured_at = sc->captured_at;
            m->captured_offset = sc->captured_offset;
        }
        if (sc->imported_at && st_rfc3339_utc(sc->imported_at, m->imported_at)) m->imported_at[0] = 0;
        return;
    }
    snprintf(m->flag, sizeof m->flag, "%s", role && !strcmp(role, "picked") ? "pick" : "none");
    snprintf(m->label, sizeof m->label, "none");
    if (role && !strcmp(role, "picked")) m->meta_rev = 1; /* the plan writes its sidecar */
}

long long st_stale_sidecar_rev(long long meta_rev, int meta_default) {
    return meta_default || meta_rev == 0 ? meta_rev + 1 : 0;
}

static int step_done(sqlite3_stmt *s) {
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* strings.TrimSpace (ASCII white space, which is what keywords carry in practice) */
static char *trim_dup(const char *s) {
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || (s[n - 1] >= '\t' && s[n - 1] <= '\r'))) n--;
    return strndup(s, n);
}

int st_set_keywords_locked(sqlite3 *db, long long asset_id, char *const *names, size_t n, const char *now) {
    for (size_t i = 0; i < n; i++) {
        char *k = trim_dup(names[i]);
        if (!k) return SQLITE_NOMEM;
        if (!*k) { free(k); continue; }
        char *fold = im_fold(k);
        if (!fold) { free(k); return SQLITE_NOMEM; }
        sqlite3_stmt *s = NULL;
        int rc = sqlite3_prepare_v2(db, "INSERT INTO keywords(name, name_fold, created_at) VALUES(?,?,?) "
                                        "ON CONFLICT(name_fold) DO NOTHING", -1, &s, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(s, 1, k, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 2, fold, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
            rc = step_done(s);
        }
        if (rc == SQLITE_OK &&
            (rc = sqlite3_prepare_v2(db, "INSERT INTO asset_keywords(keyword_id, asset_id) SELECT id, ? FROM keywords "
                                         "WHERE name_fold = ? ON CONFLICT DO NOTHING", -1, &s, NULL)) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, asset_id);
            sqlite3_bind_text(s, 2, fold, -1, SQLITE_TRANSIENT);
            rc = step_done(s);
        }
        free(k);
        free(fold);
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

int st_apply_sidecar_locked(sqlite3 *db, long long id, const st_sc *sc, const char *now) {
    st_meta m;
    st_meta_for("", sc, &m);
    sqlite3_stmt *s = NULL;
    /* Tx.RestoreMarks: marks as stored (R5), want_tier from the flag (R4), meta_rev bumped */
    int rc = sqlite3_prepare_v2(db, "UPDATE assets SET rating = ?2, flag = ?3, label = ?4, "
                                    "want_tier = CASE WHEN ?3 = 'pick' AND damaged = 0 THEN 'picked' ELSE 'working' END, "
                                    "meta_rev = meta_rev + 1 WHERE id = ?1 AND NOT (rating = ?2 AND flag = ?3 AND label = ?4)",
                                -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_int64(s, 1, id);
    sqlite3_bind_int(s, 2, m.rating);
    sqlite3_bind_text(s, 3, m.flag, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 4, m.label, -1, SQLITE_TRANSIENT);
    if ((rc = step_done(s)) != SQLITE_OK) return rc;
    if ((rc = sqlite3_prepare_v2(db, "DELETE FROM asset_keywords WHERE asset_id = ?", -1, &s, NULL)) != SQLITE_OK) return rc;
    sqlite3_bind_int64(s, 1, id);
    if ((rc = step_done(s)) != SQLITE_OK) return rc;
    if ((rc = st_set_keywords_locked(db, id, m.keywords, m.nkw, now)) != SQLITE_OK) return rc;
    long long cur_rev = 0;
    char *cur_json = NULL;
    if ((rc = sqlite3_prepare_v2(db, "SELECT edit_rev, ifnull(edit_json, '') FROM assets WHERE id = ?", -1, &s, NULL)) != SQLITE_OK)
        return rc;
    sqlite3_bind_int64(s, 1, id);
    if (sqlite3_step(s) == SQLITE_ROW) {
        cur_rev = sqlite3_column_int64(s, 0);
        cur_json = st_col_dup(s, 1);
    }
    sqlite3_finalize(s);
    if (!cur_json) return SQLITE_ERROR;
    const char *want = m.edit_json ? m.edit_json : "";
    if (strcmp(want, cur_json)) {
        long long rev = m.edit_rev > cur_rev + 1 ? m.edit_rev : cur_rev + 1;
        rc = sqlite3_prepare_v2(db, "UPDATE assets SET edit_json = ?2, edit_updated_at = ?3, edit_rev = ?4 WHERE id = ?1", -1, &s, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, id);
            if (m.edit_json) {
                sqlite3_bind_text(s, 2, m.edit_json, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
            }
            sqlite3_bind_int64(s, 4, rev);
            rc = step_done(s);
        }
        if (rc == SQLITE_OK &&
            (rc = sqlite3_prepare_v2(db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?) "
                                         "ON CONFLICT(asset_id, rev) DO NOTHING", -1, &s, NULL)) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, id);
            sqlite3_bind_int64(s, 2, rev);
            sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s, 4, "From sidecar", -1, SQLITE_STATIC);
            if (m.edit_json) sqlite3_bind_text(s, 5, m.edit_json, -1, SQLITE_TRANSIENT);
            rc = step_done(s);
        }
    }
    free(cur_json);
    if (rc != SQLITE_OK) return rc;
    if ((rc = sqlite3_prepare_v2(db, "UPDATE assets SET meta_rev = ?2, sidecar_rev_stored = ?2 WHERE id = ?1", -1, &s, NULL)) != SQLITE_OK)
        return rc;
    sqlite3_bind_int64(s, 1, id);
    sqlite3_bind_int64(s, 2, m.meta_rev);
    return step_done(s);
}

int st_is_sidecar_rel(const char *rel) {
    size_t n = strlen(rel);
    return n >= 4 && !strcasecmp(rel + n - 4, ".okp");
}

int st_ignored_rel(const char *rel) {
    if (rel[0] == '.') return 1;
    for (const char *p = rel; (p = strchr(p, '/')); p++)
        if (p[1] == '.') return 1;
    return 0;
}
