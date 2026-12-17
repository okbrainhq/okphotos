/* st_roots.c - GET/PUT /api/storage/roots and POST /api/storage/roots/probe (API.md 8.1,
 * STORAGE.md 3 and 5.3). Root paths live in the catalog settings (root.working, root.picked,
 * root.backup, library_id), as STORAGE.md 7.1 keys them. The native engine accepts only roots
 * inside the library ROOT (tiers below ROOT/originals, the backup root at or below
 * ROOT/backup); the previews root (okdisk) is not supported and is refused. */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_internal.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void root_json(st_state *st, sb *b, const st_root *r, long long assets, long long bytes, int transfers) {
    char since[32];
    st_fmt_time(st_root_since(r), since);
    sb_puts(b, "{\"role\":");
    sb_jstr(b, r->role);
    sb_puts(b, ",\"path\":");
    sb_jstr(b, r->path[0] ? r->path : NULL);
    sb_printf(b, ",\"state\":\"%s\",\"since\":\"%s\",\"error\":", st_root_state_name(r->state), since);
    sb_jstr(b, r->error[0] ? r->error : NULL);
    sb_puts(b, ",\"marker\":");
    if (r->has_marker) {
        sb_puts(b, "{\"library_id\":");
        sb_jstr(b, r->marker.library_id);
        sb_puts(b, ",\"role\":");
        sb_jstr(b, r->marker.role);
        sb_puts(b, ",\"created_at\":");
        sb_jstr(b, r->marker.created_at[0] ? r->marker.created_at : NULL);
        sb_puts(b, "}");
    } else {
        sb_puts(b, "null");
    }
    sb_printf(b, ",\"assets\":%lld,\"bytes\":%lld,\"free_bytes_hint\":", assets, bytes);
    int64_t fr;
    if (r->state == ST_ONLINE && st_free_space(r->fd, &fr, NULL) == 0) sb_printf(b, "%lld", (long long)fr);
    else sb_puts(b, "null");
    sb_printf(b, ",\"transfers\":%d,\"probe\":", transfers);
    char key[48];
    snprintf(key, sizeof key, "native.probe.%s", r->role);
    pthread_mutex_lock(&st->a->mu);
    char *pr = r->path[0] ? st_setting_locked(st->a->db, key) : NULL;
    pthread_mutex_unlock(&st->a->mu);
    /* a stored probe belongs to the path it probed */
    sj *pj = pr ? sj_parse(pr, strlen(pr)) : NULL;
    const sj *pp = sj_get(pj, "path");
    if (pj && pp && pp->t == SJ_STR && !strcmp(pp->s, r->path)) sb_puts(b, pr);
    else sb_puts(b, "null");
    sj_free(pj);
    free(pr);
    sb_puts(b, "}");
}

static int roots_body(st_state *st, sb *b) {
    sqlite3 *db = st->a->db;
    long long cnt[2] = {0, 0}, bytes[2] = {0, 0};
    int transfers = 2;
    pthread_mutex_lock(&st->a->mu);
    char *lib = st_setting_locked(db, "library_id");
    sqlite3_stmt *s = NULL;
    int err = 0;
    if (sqlite3_prepare_v2(db, "SELECT tier, count(*), ifnull(sum(size),0) FROM assets WHERE tier IN ('working','picked') "
                               "AND copy_of IS NULL GROUP BY tier", -1, &s, NULL) == SQLITE_OK) {
        while (sqlite3_step(s) == SQLITE_ROW) {
            int i = !strcmp((const char *)sqlite3_column_text(s, 0), "picked");
            cnt[i] = sqlite3_column_int64(s, 1);
            bytes[i] = sqlite3_column_int64(s, 2);
        }
    } else err = -1;
    sqlite3_finalize(s);
    char *cfg = st_setting_locked(db, "config");
    pthread_mutex_unlock(&st->a->mu);
    sj *cj = cfg ? sj_parse(cfg, strlen(cfg)) : NULL;
    const sj *tp = sj_get(cj, "transfers_per_root");
    if (tp && tp->t == SJ_NUM && tp->is_int && tp->i >= 1 && tp->i <= 8) transfers = (int)tp->i;
    sj_free(cj);
    free(cfg);
    if (err) { free(lib); return -1; }
    sb_puts(b, "{\"library_id\":");
    sb_jstr(b, lib && strlen(lib) == 32 ? lib : NULL);
    sb_puts(b, ",\"roots\":[");
    for (int i = 0; i < ST_ROLES; i++) {
        st_root r;
        if (i == 3) {
            memset(&r, 0, sizeof r);
            r.fd = -1;
            snprintf(r.role, sizeof r.role, "previews");
            r.state = ST_UNSET;
        } else {
            st_root_load(st, st_roles[i], &r);
        }
        if (i) sb_puts(b, ",");
        root_json(st, b, &r, i < 2 && r.path[0] ? cnt[i] : 0, i < 2 && r.path[0] ? bytes[i] : 0, transfers);
        st_root_close(&r);
    }
    sb_puts(b, "]");
    free(lib);
    return 0;
}

int st_h_roots_get(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sb b;
    sb_init(&b);
    if (roots_body(st, &b)) { sb_free(&b); return st_internal(res, "roots"); }
    sb_puts(&b, "}");
    return st_send(res, 200, &b);
}

/* ---- probe (STORAGE.md 5.3) ---------------------------------------------------------------- */

#define PROBE_SMALL 4096
#define PROBE_LARGE (64LL << 20)

static int64_t ms_since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (int64_t)(t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

typedef struct pstep { const char *name; int ok, ran; int64_t ms; char err[96]; long long bytes; } pstep;

static void fill_random(unsigned char *p, size_t n, uint64_t seed) {
    uint64_t x = seed | 1;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] = (unsigned char)x;
    }
}

/* Writes the large probe file from a pipe-free memory source in 1 MiB chunks via a temp file in
 * the probe directory itself (st_put_fd needs an fd: the source is an unlinked scratch file). */
static int probe_put_large(int fd, const char *rel, const char *tag, uint8_t sha[32], ok_job *job) {
    unsigned char *buf = malloc(1 << 20);
    if (!buf) return -ENOMEM;
    int dfd = st_open_dir(fd, ".okphotos");
    if (dfd < 0) { free(buf); return dfd; }
    int tfd = app_open_tmpfile_at(dfd);
    close(dfd);
    if (tfd < 0) { free(buf); return tfd; }
    int err = 0;
    for (long long off = 0; off < PROBE_LARGE && !err; off += 1 << 20) {
        fill_random(buf, 1 << 20, (uint64_t)off * 2654435761ULL + 7);
        size_t done = 0;
        while (done < (1u << 20)) {
            ssize_t k = write(tfd, buf + done, (1u << 20) - done);
            if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
            done += (size_t)k;
        }
    }
    free(buf);
    if (!err && lseek(tfd, 0, SEEK_SET) < 0) err = -errno;
    if (!err) err = st_put_fd(fd, rel, tfd, PROBE_LARGE, tag, sha, NULL, st_cancelled_cb, job);
    close(tfd);
    return err;
}

static int probe_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    st_state *st = ja->st;
    wire_job_unit(job, "steps"); /* storageapi startProbe */
    ok_job_progress(job, 0, 9, "probe");
    st_root r;
    st_root_load(st, ja->role, &r);
    if (r.state != ST_ONLINE) {
        wire_job_fail(job, "root_offline", "the %s root is %s", ja->role, st_root_state_name(r.state));
        st_root_close(&r);
        return -1;
    }
    /* bytes as fsx ProbeStep (omitempty): the size moved by the put and fetch steps */
    pstep steps[9] = {{"mkdir", 0, 0, 0, "", -1}, {"put_small", 0, 0, 0, "", PROBE_SMALL}, {"put_large", 0, 0, 0, "", PROBE_LARGE},
                      {"fetch_small", 0, 0, 0, "", PROBE_SMALL}, {"fetch_large", 0, 0, 0, "", PROBE_LARGE}, {"mtime", 0, 0, 0, "", -1},
                      {"rename", 0, 0, 0, "", -1}, {"remove", 0, 0, 0, "", -1}, {"free_space", 0, 0, 0, "", -1}};
    char rnd[17], dir[64], small[96], large[96], moved[96], tag[20];
    st_random_hex(rnd, 8);
    snprintf(dir, sizeof dir, ".okphotos/probe-%s", rnd);
    snprintf(small, sizeof small, "%s/small", dir);
    snprintf(large, sizeof large, "%s/large", dir);
    snprintf(moved, sizeof moved, "%s/small-renamed", dir);
    snprintf(tag, sizeof tag, "x%.8s", rnd);
    int okall = r.state == ST_ONLINE;
    uint8_t ssha[32], lsha[32], got[32];
    unsigned char sbuf[PROBE_SMALL];
    fill_random(sbuf, sizeof sbuf, 42);
    struct timespec mt = {.tv_sec = 1700000000, .tv_nsec = 0};
    double wmbps = -1, rmbps = -1;
    int64_t freeb = -1;
    int required_failed = !okall, cancelled = 0;
    for (int i = 0; i < 9 && !required_failed; i++) {
        if (ok_job_cancelled(job)) { required_failed = cancelled = 1; break; }
        pstep *p = &steps[i];
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int e = 0;
        int64_t n = 0;
        switch (i) {
        case 0: e = st_mkdirall(r.fd, dir); break;
        case 1: {
            st_sha256 h;
            st_sha256_init(&h);
            st_sha256_update(&h, sbuf, sizeof sbuf);
            st_sha256_final(&h, ssha);
            e = st_put_mem(r.fd, small, sbuf, sizeof sbuf, tag);
            if (!e) {
                char sp[160];
                int pfd = st_open_dir(r.fd, dir);
                if (pfd >= 0) {
                    struct timespec ts[2] = {mt, mt};
                    snprintf(sp, sizeof sp, "small");
                    utimensat(pfd, sp, ts, AT_SYMLINK_NOFOLLOW);
                    close(pfd);
                }
            }
            break;
        }
        case 2: e = probe_put_large(r.fd, large, tag, lsha, job); break;
        case 3:
            e = st_fetch(r.fd, small, got, &n, NULL, NULL);
            if (!e && (n != PROBE_SMALL || memcmp(got, ssha, 32))) e = ST_E_HASH;
            break;
        case 4:
            e = st_fetch(r.fd, large, got, &n, st_cancelled_cb, job);
            if (!e && (n != PROBE_LARGE || memcmp(got, lsha, 32))) e = ST_E_HASH;
            break;
        case 5: {
            struct timespec m;
            e = st_stat(r.fd, small, NULL, &m);
            if (!e && m.tv_sec != mt.tv_sec) { e = 1; snprintf(p->err, sizeof p->err, "mtime not preserved"); }
            break;
        }
        case 6: {
            e = st_rename(r.fd, small, moved);
            int64_t sz;
            if (!e && (st_stat(r.fd, small, &sz, NULL) == 0 || st_stat(r.fd, moved, &sz, NULL) != 0)) e = -EIO;
            break;
        }
        case 7:
            e = st_remove(r.fd, moved);
            if (!e) e = st_remove(r.fd, large);
            if (!e) {
                int pfd = st_open_dir(r.fd, ".okphotos");
                if (pfd >= 0) {
                    char d2[40];
                    snprintf(d2, sizeof d2, "probe-%s", rnd);
                    if (unlinkat(pfd, d2, AT_REMOVEDIR) < 0) e = -errno;
                    else fsync(pfd);
                    close(pfd);
                } else e = pfd;
            }
            break;
        case 8: e = st_free_space(r.fd, &freeb, NULL); break;
        }
        p->ran = 1;
        p->ms = ms_since(&t0);
        p->ok = e == 0;
        if (e && !p->err[0]) snprintf(p->err, sizeof p->err, "%s", st_strerror(e));
        if ((i == 2 || i == 4) && !e) { /* fsx Probe mbps: at least 1 ms, rounded to 0.1 */
            double secs = (double)p->ms / 1000.0, v = (double)PROBE_LARGE / 1e6 / (secs < 0.001 ? 0.001 : secs);
            v = (double)(long long)(v * 10 + 0.5) / 10;
            if (i == 2) wmbps = v;
            else rmbps = v;
        }
        if (e && i != 5 && i != 8) required_failed = 1;
    }
    if (required_failed && r.state == ST_ONLINE) {
        /* clean up what the probe made, best effort */
        st_remove(r.fd, small);
        st_remove(r.fd, moved);
        st_remove(r.fd, large);
        st_rmdir_empty(r.fd, dir);
    }
    if (cancelled) { /* storageapi startProbe: ctx.Err(), no result */
        st_root_close(&r);
        return -1;
    }
    char now[32];
    st_fmt_time(time(NULL), now);
    sb b;
    sb_init(&b);
    /* fsx ProbeResult */
    sb_puts(&b, "{\"path\":");
    sb_jstr(&b, r.path);
    sb_puts(&b, ",\"role\":");
    sb_jstr(&b, ja->role);
    sb_printf(&b, ",\"at\":\"%s\",\"ok\":%s,\"steps\":[", now, required_failed ? "false" : "true");
    int nsteps = 0;
    for (int i = 0; i < 9; i++) {
        if (!steps[i].ran) continue;
        sb_printf(&b, "%s{\"name\":\"%s\",\"ok\":%s,\"ms\":%lld,\"error\":", nsteps++ ? "," : "", steps[i].name,
                  steps[i].ok ? "true" : "false", (long long)steps[i].ms);
        sb_jstr(&b, steps[i].ok ? NULL : steps[i].err);
        if (steps[i].bytes > 0) sb_printf(&b, ",\"bytes\":%lld", steps[i].bytes);
        sb_puts(&b, "}");
    }
    sb_puts(&b, "]");
    /* Go marshals a float64 in its shortest form: 12.5, 100 */
    const double mb[2] = {wmbps, rmbps};
    for (int k = 0; k < 2; k++) {
        sb_puts(&b, k ? ",\"read_mbps\":" : ",\"write_mbps\":");
        if (mb[k] < 0) sb_puts(&b, "null");
        else if (mb[k] == (double)(long long)mb[k]) sb_printf(&b, "%lld", (long long)mb[k]);
        else sb_printf(&b, "%.1f", mb[k]);
    }
    sb_puts(&b, ",\"free_bytes_hint\":");
    if (freeb >= 0) sb_printf(&b, "%lld}", (long long)freeb);
    else sb_puts(&b, "null}");
    char *js = sb_take(&b);
    if (js) {
        char key[48];
        snprintf(key, sizeof key, "native.probe.%s", ja->role);
        pthread_mutex_lock(&st->a->mu);
        st_setting_put_locked(st->a->db, key, js);
        pthread_mutex_unlock(&st->a->mu);
        wire_job_result(job, js);
    }
    wire_job_log(job, "info", "probe of the %s root: ok=%s", ja->role, required_failed ? "false" : "true");
    ok_job_progress(job, (unsigned)nsteps, (unsigned)nsteps, "");
    free(js);
    st_root_close(&r);
    if (!js) {
        wire_job_fail(job, "internal_error", "cannot encode the job result");
        return -1;
    }
    return 0; /* a probe that found the root unusable is done with "ok": false (storageapi startProbe) */
}

/* Starts a probe of a role; returns the job id, 0 when one runs already (busy set), -1. */
static long long start_probe(st_state *st, const char *role, long long *busy) {
    int ri = st_role_index(role);
    if (ri < 0 || ri > 2) return -1;
    unsigned tok = st_slot_take(st, 2 + ri, "storage_probe", busy);
    if (!tok) return 0;
    st_jobarg *ja = calloc(1, sizeof *ja);
    long long id = -1;
    if (ja) {
        ja->st = st;
        ja->token = tok;
        ja->slot = 2 + ri;
        snprintf(ja->role, sizeof ja->role, "%s", role);
        char refs[48]; /* storageapi startProbe: Refs{"role"} */
        snprintf(refs, sizeof refs, "{\"role\":\"%s\"}", role);
        id = app_jobs_submit_refs(st->a->jobs, "storage_probe", refs, probe_fn, ja, st_jobarg_destroy);
    }
    if (id <= 0) {
        free(ja);
        st_slot_release(st, 2 + ri, tok);
        return -1;
    }
    st_slot_set_job(st, 2 + ri, tok, id);
    return id;
}

int st_h_roots_probe(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"role", NULL};
    const char *bad = NULL;
    const sj *role = sj_get(b, "role");
    int rc;
    if (!sj_has_only(b, keys, &bad)) rc = st_bad(res, bad, "unknown field");
    else if (!role || role->t != SJ_STR || st_role_index(role->s) < 0) rc = st_bad(res, "role", "role must be working, picked or backup");
    else if (!strcmp(role->s, "previews")) rc = st_err(res, 503, "root_offline", "the previews root is not supported", "\"root\":\"previews\"");
    else {
        st_root r;
        st_root_load(st, role->s, &r);
        int online = r.state == ST_ONLINE;
        st_root_close(&r);
        char extra[48];
        snprintf(extra, sizeof extra, "\"root\":\"%s\"", role->s);
        if (!online) rc = st_err(res, 503, "root_offline", "the root is not online", extra);
        else {
            long long busy = 0;
            long long id = start_probe(st, role->s, &busy);
            char o[64], jid[32];
            if (id == 0) {
                st_job_id(busy, jid);
                snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
                rc = st_err(res, 409, "job_running", "a probe of this root is already running", extra);
            } else if (id < 0) {
                rc = st_internal(res, "probe: the job could not be started");
            } else {
                st_job_id(id, jid);
                snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
                rc = app_json(res, 202, o) < 0 ? -1 : 0;
            }
        }
    }
    sj_free(b);
    return rc;
}

/* ---- PUT /api/storage/roots ---------------------------------------------------------------- */

static int clean_abs(const char *p) {
    if (!p || p[0] != '/' || !p[1]) return 0;
    return st_rel_ok(p + 1, 1);
}

static int contains(const char *a, const char *b) { /* a contains b or equal */
    size_t n = strlen(a);
    return !strncmp(a, b, n) && (b[n] == 0 || b[n] == '/');
}

static int root_invalid(ok_response *res, const char *role, const char *reason, const char *msg) {
    char extra[128];
    snprintf(extra, sizeof extra, "\"param\":\"%s\",\"reason\":\"%s\"", role, reason);
    return st_err(res, 400, "root_invalid", msg, extra);
}

static int roles_err(ok_response *res, int status, const char *code, const char *msg, const int *flag) {
    sb x;
    sb_init(&x);
    sb_puts(&x, "\"roles\":[");
    for (int i = 0, n = 0; i < 3; i++)
        if (flag[i]) sb_printf(&x, "%s\"%s\"", n++ ? "," : "", st_roles[i]);
    sb_puts(&x, "]");
    char *e = sb_take(&x);
    int r = st_err(res, status, code, msg, e ? e : "");
    free(e);
    return r;
}

int st_h_roots_put(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"working", "picked", "backup", "previews", "create_markers", "config_only", NULL};
    const char *bad = NULL;
    int rc = 0;
    const sj *v[3];
    const sj *cm = sj_get(b, "create_markers"), *co = sj_get(b, "config_only"), *pv = sj_get(b, "previews");
    st_root roots[3];
    int opened = 0;
    char *cur[3] = {NULL, NULL, NULL}, *lib = NULL;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    for (int i = 0; i < 3; i++) {
        v[i] = sj_get(b, st_roles[i]);
        if (!v[i] || v[i]->t != SJ_STR) {
            char m[64];
            snprintf(m, sizeof m, "%s is required (a path)", st_roles[i]);
            rc = st_bad(res, st_roles[i], m);
            goto out;
        }
    }
    if (cm && cm->t != SJ_BOOL) { rc = st_bad(res, "create_markers", "create_markers must be a boolean"); goto out; }
    if (co && co->t != SJ_BOOL) { rc = st_bad(res, "config_only", "config_only must be a boolean"); goto out; }
    int create = cm && cm->b, cfg_only = co && co->b;
    if (pv && pv->t != SJ_NULL && pv->t != SJ_STR) { rc = st_bad(res, "previews", "previews must be a path, a URI or null"); goto out; }
    if (pv && pv->t == SJ_STR) {
        rc = root_invalid(res, "previews", "unsupported", "the previews root is not supported by the native storage engine");
        goto out;
    }
    sqlite3 *db = st->a->db;
    pthread_mutex_lock(&st->a->mu);
    lib = st_setting_locked(db, "library_id");
    for (int i = 0; i < 3; i++) {
        char key[32];
        snprintf(key, sizeof key, "root.%s", st_roles[i]);
        cur[i] = st_setting_locked(db, key);
    }
    pthread_mutex_unlock(&st->a->mu);
    int has_lib = lib && strlen(lib) == 32;
    if (cfg_only && (has_lib || create)) {
        rc = st_bad(res, "config_only", has_lib ? "config_only is only valid before a library exists"
                                                : "config_only cannot be combined with create_markers");
        goto out;
    }
    /* 400: shape, confinement, existence, overlap */
    int changed[3];
    for (int i = 0; i < 3; i++) {
        const char *p = v[i]->s;
        changed[i] = !cur[i] || strcmp(cur[i], p);
        if (!clean_abs(p)) { rc = root_invalid(res, st_roles[i], "not_absolute", "the path must be a clean absolute path"); goto out; }
        size_t rl = strlen(st->root);
        int inside = !strncmp(p, st->root, rl) && p[rl] == '/';
        const char *rel = inside ? p + rl + 1 : "";
        int ok = inside && (i < 2 ? (!strncmp(rel, "originals/", 10) && rel[10] && st_rel_ok(rel, 0))
                                  : ((!strcmp(rel, "backup") || !strncmp(rel, "backup/", 7)) && st_rel_ok(rel, 0)));
        if (!ok) {
            rc = root_invalid(res, st_roles[i], "outside_root",
                              i < 2 ? "the native storage engine keeps tier roots in a folder below ROOT/originals"
                                    : "the native storage engine keeps the backup root at or below ROOT/backup");
            goto out;
        }
    }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            if (i != j && contains(v[i]->s, v[j]->s)) {
                rc = root_invalid(res, st_roles[j], "overlap", "root paths must differ and none may contain another");
                goto out;
            }
    for (int i = 0; i < 3; i++) {
        roots[i].fd = -1;
        st_root_resolve(st, st_roles[i], v[i]->s, has_lib ? lib : "", &roots[i]);
        opened = i + 1;
        if (!changed[i]) continue; /* the configured path is not checked again */
        const char *rel = v[i]->s + strlen(st->root) + 1;
        int fd = st_sub_dir(st, rel, 0);
        if (fd < 0) {
            int64_t sz;
            int rfd = st_sub_dir(st, "", 0);
            int isfile = rfd >= 0 && st_stat(rfd, rel, &sz, NULL) != -ENOENT;
            if (rfd >= 0) close(rfd);
            rc = root_invalid(res, st_roles[i], fd == -ENOENT ? "not_found" : isfile ? "not_dir" : "not_found",
                              fd == -ENOENT ? "the folder does not exist" : "the path is not a directory (symbolic links are refused)");
            goto out;
        }
        int w = faccessat(fd, ".", W_OK, AT_EACCESS);
        int64_t msz;
        int mexists = st_stat(fd, ST_MARKER_REL, &msz, NULL) == 0;
        int mstate = st_marker_check(fd, NULL, NULL, NULL);
        close(fd);
        if (w < 0) { rc = root_invalid(res, st_roles[i], "not_writable", "the folder is not writable"); goto out; }
        if (mexists && mstate == ST_E_OFFLINE) { rc = root_invalid(res, st_roles[i], "marker_unreadable", "the marker cannot be read"); goto out; }
    }
    /* 409s, in order: foreign, in use, marker missing */
    int foreign[3] = {0}, inuse[3] = {0}, missing[3] = {0}, nf = 0, nu = 0, nm = 0;
    const char *found_lib = NULL;
    int all_marked = 1;
    for (int i = 0; i < 3; i++) {
        if (!roots[i].has_marker) all_marked = 0;
        if (!changed[i]) continue;
        if (roots[i].has_marker) {
            int other_role = strcmp(roots[i].marker.role, st_roles[i]) != 0;
            int other_lib = has_lib ? strcmp(roots[i].marker.library_id, lib) != 0
                                    : (found_lib && strcmp(found_lib, roots[i].marker.library_id) != 0);
            if (!has_lib && !found_lib) found_lib = roots[i].marker.library_id;
            if (other_role || other_lib) { foreign[i] = 1; nf++; }
        } else {
            missing[i] = 1;
            nm++;
            if (has_lib && cur[i] && i < 2) {
                pthread_mutex_lock(&st->a->mu);
                int ok;
                long long n = st_scalar_locked(db, i ? "SELECT count(*) FROM assets WHERE tier = 'picked' AND ?1 = ?1"
                                                     : "SELECT count(*) FROM assets WHERE tier = 'working' AND ?1 = ?1", 0, &ok);
                pthread_mutex_unlock(&st->a->mu);
                if (!ok || n > 0) { inuse[i] = 1; nu++; }
            }
        }
    }
    if (nf) { rc = roles_err(res, 409, "root_foreign", "a folder carries another library's or role's marker", foreign); goto out; }
    if (nu) { rc = roles_err(res, 409, "root_in_use", "assets are stored on this tier; the new folder must carry its marker", inuse); goto out; }
    if (nm && !create && !cfg_only) { rc = roles_err(res, 409, "marker_missing", "a folder has no marker; confirm with create_markers", missing); goto out; }
    /* writes: library id, markers, then the paths, each durable before the next */
    int adopt_existing = !has_lib && all_marked && found_lib; /* never an empty library over an existing one */
    if (!has_lib && !cfg_only && !adopt_existing) {
        char id[33];
        st_random_hex(id, 16);
        pthread_mutex_lock(&st->a->mu);
        int e = st_setting_put_locked(db, "library_id", id);
        pthread_mutex_unlock(&st->a->mu);
        if (e) { rc = st_internal(res, "roots: library id"); goto out; }
        free(lib);
        lib = strdup(id);
        has_lib = lib != NULL;
    }
    if (has_lib && !cfg_only) {
        for (int i = 0; i < 3; i++) {
            if (!changed[i] || !missing[i]) continue;
            const char *rel = v[i]->s + strlen(st->root) + 1;
            int fd = st_sub_dir(st, rel, 0);
            int e = fd < 0 ? fd : st_marker_write(fd, lib, st_roles[i]);
            if (fd >= 0) close(fd);
            if (e) {
                fprintf(stderr, "storage: PUT roots: writing the %s marker at %s: %s\n", st_roles[i], v[i]->s, st_strerror(e));
                char extra[64], msg[160];
                snprintf(extra, sizeof extra, "\"param\":\"%s\"", st_roles[i]);
                snprintf(msg, sizeof msg, "Cannot write .okphotos/root.json in the %s folder: %s. See the daemon log.", st_roles[i], st_strerror(e));
                rc = st_err(res, 500, "internal_error", msg, extra);
                goto out;
            }
        }
    }
    pthread_mutex_lock(&st->a->mu);
    int e = st_begin_locked(db);
    for (int i = 0; i < 3 && !e; i++) {
        char key[32];
        snprintf(key, sizeof key, "root.%s", st_roles[i]);
        e = st_setting_put_locked(db, key, v[i]->s);
    }
    if (e) st_rollback_locked(db);
    else e = st_commit_locked(db);
    pthread_mutex_unlock(&st->a->mu);
    if (e) { rc = st_internal(res, "roots: saving the paths"); goto out; }
    st_roots_publish(st); /* storageapi publishRoots after the session changed */
    sb o;
    sb_init(&o);
    if (roots_body(st, &o)) { sb_free(&o); rc = st_internal(res, "roots"); goto out; }
    sb_puts(&o, ",\"probe_jobs\":[");
    int np = 0;
    for (int i = 0; i < 3 && has_lib && !cfg_only; i++) {
        if (!changed[i]) continue;
        st_root r;
        st_root_load(st, st_roles[i], &r);
        int online = r.state == ST_ONLINE;
        st_root_close(&r);
        if (!online) continue;
        long long busy = 0, id = start_probe(st, st_roles[i], &busy);
        if (id == 0) id = busy;
        if (id <= 0) continue;
        char jid[32];
        st_job_id(id, jid);
        sb_printf(&o, "%s{\"role\":\"%s\",\"job_id\":\"%s\"}", np++ ? "," : "", st_roles[i], jid);
    }
    sb_puts(&o, "]}");
    rc = st_send(res, 200, &o);
out:
    for (int i = 0; i < opened; i++) st_root_close(&roots[i]);
    for (int i = 0; i < 3; i++) free(cur[i]);
    free(lib);
    sj_free(b);
    return rc;
}
