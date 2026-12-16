/* st_ops.c - plan (STORAGE.md 7.3), apply (7.4), the operation state machines (section 8 and
 * 8.7) with the replay rule, ops listing and retry, empty trash, and the startup recovery.
 * The ops table is the journal: every step's effect is checked before it is redone, and every
 * commit point is one catalog transaction. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LIVE "('queued','running','retrying','blocked')"

static const char *const sync_kinds[5] = {"promote", "demote", "move", "sidecar_put", "trash"};
static const char *const repair_kinds[5] = {"restore", "adopt", "forget", "remove_part", "release_duplicate"};
static const char *const op_states[] = {"queued", "running", "retrying", "blocked", "done", "failed", "skipped", "cancelled", NULL};
static const char *const op_kinds[] = {"store", "promote", "demote", "move", "sidecar_put", "trash", "restore",
                                       "adopt", "forget", "remove_part", "release_duplicate", NULL};

typedef struct st_plan {
    char id[48];
    int repair;
    char computed_at[32];
    st_settings set;
    struct {
        const char *kind;
        long long count, bytes, blocked;
        int held;
    } g[5];
    long long tcount, tbytes;
    st_item *items;
    size_t n, cap;
    int online[2];
    char rstate[2][16];
    long long in_store, in_ops, batch;
    char roles[32];
    char applied[128];
} st_plan;

void st_items_free(st_item *it, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(it[i].name);
        free(it[i].src);
        free(it[i].dst);
        free(it[i].detail);
    }
    free(it);
}

static void plan_free(st_plan *p) {
    st_items_free(p->items, p->n);
    p->items = NULL;
    p->n = p->cap = 0;
}

static st_item *plan_add(st_plan *p) {
    if (p->n == p->cap) {
        size_t nc = p->cap ? p->cap * 2 : 64;
        st_item *ni = realloc(p->items, nc * sizeof *ni);
        if (!ni) return NULL;
        p->items = ni;
        p->cap = nc;
    }
    st_item *it = &p->items[p->n++];
    memset(it, 0, sizeof *it);
    return it;
}

static int kind_index(int repair, const char *kind) {
    const char *const *ks = repair ? repair_kinds : sync_kinds;
    for (int i = 0; i < 5; i++)
        if (!strcmp(ks[i], kind)) return i;
    return -1;
}

static int tier_index(const char *role) { return !strcmp(role, "working") ? 0 : !strcmp(role, "picked") ? 1 : -1; }

/* Loads the two tier roots; returns the first unset role or NULL. */
static const char *load_tiers(st_state *st, st_root r[2]) {
    st_root_load(st, "working", &r[0]);
    st_root_load(st, "picked", &r[1]);
    if (r[0].state == ST_UNSET) return "working";
    if (r[1].state == ST_UNSET) return "picked";
    return NULL;
}

static void put_loc(sb *b, const char *root, const char *path) {
    if (!path || !root || !*root) { sb_puts(b, "null"); return; }
    sb_puts(b, "{\"root\":");
    sb_jstr(b, root);
    sb_puts(b, ",\"path\":");
    sb_jstr(b, path);
    sb_puts(b, "}");
}

static void digest_loc(st_sha256 *h, const char *root, const char *path) {
    if (!path || !root || !*root) { st_sha256_update(h, "-", 1); return; }
    st_sha256_update(h, root, strlen(root));
    st_sha256_update(h, "\0", 1);
    st_sha256_update(h, path, strlen(path));
}

/* ---- the sync plan ------------------------------------------------------------------------- */

static int needs_sidecar_locked(sqlite3 *db, const st_asset *a, int *noop) {
    *noop = 0;
    if (a->meta_rev == a->sidecar_rev_stored) return 0;
    if (!st_asset_meta_default(a) || a->sidecar_rev_stored != 0) return 1;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM ops WHERE asset_id = ? AND state = 'failed' "
                               "AND kind IN ('promote','demote','sidecar_put')", -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(s, 1, a->id);
    long long n = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : -1;
    sqlite3_finalize(s);
    if (n < 0) return -1;
    if (n == 0) *noop = 1;
    return n > 0;
}

static int add_item(st_plan *p, const st_asset *a, const char *kind, long long size, const char *sroot,
                    const char *src, const char *droot, const char *dst) {
    st_item *it = plan_add(p);
    if (!it) return -1;
    it->asset_id = a->id;
    it->seq = a->id;
    snprintf(it->sha, sizeof it->sha, "%s", a->shahex);
    it->name = st_dup(a->name);
    snprintf(it->kind, sizeof it->kind, "%s", kind);
    it->size = size;
    if (src) { snprintf(it->src_root, sizeof it->src_root, "%s", sroot); it->src = st_dup(src); }
    if (dst) { snprintf(it->dst_root, sizeof it->dst_root, "%s", droot); it->dst = st_dup(dst); }
    int gi = kind_index(0, kind);
    it->held = p->g[gi].held;
    if ((src && !p->online[tier_index(sroot)]) || (dst && !p->online[tier_index(droot)])) it->blocked = 1;
    return (!it->name || (src && !it->src) || (dst && !it->dst)) ? -1 : 0;
}

static int cmp_items(const void *x, const void *y) {
    const st_item *a = x, *b = y;
    int ga = kind_index(0, a->kind), gb = kind_index(0, b->kind);
    if (ga != gb) return ga - gb;
    return a->asset_id < b->asset_id ? -1 : a->asset_id > b->asset_id;
}

static void plan_finish(st_plan *p) {
    st_sha256 h;
    st_sha256_init(&h);
    for (size_t i = 0; i < p->n; i++) {
        st_item *it = &p->items[i];
        int gi = kind_index(p->repair, it->kind);
        p->g[gi].count++;
        p->g[gi].bytes += it->size;
        if (it->blocked) p->g[gi].blocked++;
        char num[32];
        snprintf(num, sizeof num, "%lld", it->asset_id);
        st_sha256_update(&h, it->kind, strlen(it->kind));
        st_sha256_update(&h, "\0", 1);
        st_sha256_update(&h, num, strlen(num));
        st_sha256_update(&h, "\0", 1);
        digest_loc(&h, it->src_root, it->src);
        st_sha256_update(&h, "\0", 1);
        digest_loc(&h, it->dst_root, it->dst);
        st_sha256_update(&h, "\n", 1);
    }
    for (int i = 0; i < 5; i++) {
        p->tcount += p->g[i].count;
        p->tbytes += p->g[i].bytes;
    }
    if (!p->repair) {
        uint8_t d[32];
        char hx[65];
        st_sha256_final(&h, d);
        st_hex(d, 32, hx);
        snprintf(p->id, sizeof p->id, "p_%.16s", hx);
    }
}

/* Computes the sync plan. Returns 0, 1 when a tier root is unset (*unset names it), -1. */
static int compute_sync(st_state *st, st_plan *p, const char **unset) {
    memset(p, 0, sizeof *p);
    st_root r[2];
    *unset = load_tiers(st, r);
    for (int i = 0; i < 2; i++) {
        p->online[i] = r[i].state == ST_ONLINE;
        snprintf(p->rstate[i], sizeof p->rstate[i], "%s", st_root_state_name(r[i].state));
        st_root_close(&r[i]);
    }
    if (*unset) return 1;
    time_t now = time(NULL);
    st_fmt_time(now, p->computed_at);
    char date[16];
    st_fmt_date(now, date);
    sqlite3 *db = st->a->db;
    long long *noop = NULL;
    size_t nnoop = 0;
    int err = 0;
    pthread_mutex_lock(&st->a->mu);
    st_settings_locked(db, &p->set);
    for (int i = 0; i < 5; i++) {
        p->g[i].kind = sync_kinds[i];
        p->g[i].held = !strcmp(sync_kinds[i], "demote") && !p->set.auto_demote;
    }
    sqlite3_stmt *s = NULL;
    long long *ids = NULL;
    size_t nids = 0, cap = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM assets WHERE copy_of IS NULL AND sync_pending = 1 AND live_ops = 0 "
                               "AND tier <> '' ORDER BY id", -1, &s, NULL) != SQLITE_OK) err = -1;
    while (!err) {
        int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) { err = -1; break; }
        if (nids == cap) {
            cap = cap ? cap * 2 : 256;
            long long *n2 = realloc(ids, cap * sizeof *n2);
            if (!n2) { err = -1; break; }
            ids = n2;
        }
        ids[nids++] = sqlite3_column_int64(s, 0);
    }
    sqlite3_finalize(s);
    for (size_t i = 0; i < nids && !err; i++) {
        st_asset a;
        int r2 = st_asset_load_locked(db, ids[i], &a);
        if (r2 == 1) continue;
        if (r2 < 0) { err = -1; break; }
        const char *kind = st_asset_plan_kind(&a);
        int need = 0, isnoop = 0;
        if (!strcmp(kind, "trash")) {
            char *dst = NULL;
            if (asprintf(&dst, "%s/%s/%s", ST_TRASH_DIR, date, a.stored_path) < 0) err = -1;
            else err = add_item(p, &a, kind, a.size, a.tier, a.stored_path, a.tier, dst);
            free(dst);
        } else if (!strcmp(kind, "promote") || !strcmp(kind, "demote")) {
            err = add_item(p, &a, kind, a.size, a.tier, a.stored_path, a.want_tier, a.want_path);
        } else if (!strcmp(kind, "move") || !strcmp(kind, "sidecar_put")) {
            int mv = !strcmp(kind, "move");
            if (mv) err = add_item(p, &a, kind, a.size, a.tier, a.stored_path, a.tier, a.want_path);
            if (!err && (need = needs_sidecar_locked(db, &a, &isnoop)) < 0) err = -1;
            if (!err && isnoop) {
                long long *n2 = realloc(noop, (nnoop + 1) * sizeof *n2);
                if (!n2) err = -1;
                else { noop = n2; noop[nnoop++] = a.id; }
            }
            if (!err && need > 0) {
                char *js = st_sidecar_json_locked(db, &a, now);
                char *dst = NULL;
                if (asprintf(&dst, "%s.okp", mv ? a.want_path : a.stored_path) < 0) err = -1;
                else err = add_item(p, &a, "sidecar_put", js ? (long long)strlen(js) : 0, NULL, NULL, a.tier, dst);
                free(dst);
                free(js);
            }
        }
        st_asset_free(&a);
    }
    free(ids);
    if (!err && nnoop) {
        /* STORAGE.md 7.2: metadata back to default and never a sidecar: the root reflects the
         * revision; every condition is checked again in the statement. */
        sqlite3_stmt *u = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE assets SET sidecar_rev_stored = meta_rev WHERE id = ? AND tier <> '' AND live_ops = 0 "
                                   "AND sidecar_rev_stored = 0 AND rating = 0 AND flag = 'none' AND label = 'none' AND edit_json IS NULL "
                                   "AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = assets.id) "
                                   "AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.asset_id = assets.id AND o.state = 'failed' "
                                   "AND o.kind IN ('promote','demote','sidecar_put'))", -1, &u, NULL) == SQLITE_OK) {
            for (size_t i = 0; i < nnoop; i++) {
                sqlite3_reset(u);
                sqlite3_bind_int64(u, 1, noop[i]);
                sqlite3_step(u);
            }
        }
        sqlite3_finalize(u);
    }
    free(noop);
    int ok1, ok2;
    p->in_store = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE kind = 'store' AND state IN " LIVE, 0, &ok1);
    p->in_ops = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE kind <> 'store' AND state IN " LIVE, 0, &ok2);
    if (!ok1 || !ok2) err = -1;
    pthread_mutex_unlock(&st->a->mu);
    pthread_mutex_lock(&st->mu);
    p->batch = st->current_batch;
    pthread_mutex_unlock(&st->mu);
    if (err) { plan_free(p); return -1; }
    if (p->n) qsort(p->items, p->n, sizeof *p->items, cmp_items);
    plan_finish(p);
    return 0;
}

/* ---- repair plans (stored by verify) ------------------------------------------------------- */

static int load_repair(st_state *st, const char *plan_id, st_plan *p) {
    memset(p, 0, sizeof *p);
    p->repair = 1;
    snprintf(p->id, sizeof p->id, "%s", plan_id);
    pthread_mutex_lock(&st->a->mu);
    st_settings_locked(st->a->db, &p->set);
    int r = st_repair_load_locked(st->a->db, plan_id, p->applied, &p->items, &p->n, p->roles, p->computed_at);
    pthread_mutex_unlock(&st->a->mu);
    if (r) return r;
    p->cap = p->n;
    st_root tr[2];
    load_tiers(st, tr);
    for (int i = 0; i < 2; i++) {
        p->online[i] = tr[i].state == ST_ONLINE;
        snprintf(p->rstate[i], sizeof p->rstate[i], "%s", st_root_state_name(tr[i].state));
        st_root_close(&tr[i]);
    }
    for (int i = 0; i < 5; i++) {
        p->g[i].kind = repair_kinds[i];
        p->g[i].held = !strcmp(repair_kinds[i], "forget");
    }
    for (size_t i = 0; i < p->n; i++) {
        st_item *it = &p->items[i];
        it->held = !strcmp(it->kind, "forget");
        if ((it->src && tier_index(it->src_root) >= 0 && !p->online[tier_index(it->src_root)]) ||
            (it->dst && tier_index(it->dst_root) >= 0 && !p->online[tier_index(it->dst_root)]))
            it->blocked = 1;
    }
    pthread_mutex_lock(&st->a->mu);
    int ok1, ok2;
    p->in_store = st_scalar_locked(st->a->db, "SELECT count(*) FROM ops WHERE kind = 'store' AND state IN " LIVE, 0, &ok1);
    p->in_ops = st_scalar_locked(st->a->db, "SELECT count(*) FROM ops WHERE kind <> 'store' AND state IN " LIVE, 0, &ok2);
    pthread_mutex_unlock(&st->a->mu);
    pthread_mutex_lock(&st->mu);
    p->batch = st->current_batch;
    pthread_mutex_unlock(&st->mu);
    plan_finish(p);
    return 0;
}

static void plan_json(sb *b, const st_plan *p) {
    sb_puts(b, "{\"plan_id\":");
    sb_jstr(b, p->id);
    sb_printf(b, ",\"kind\":\"%s\",\"computed_at\":\"%s\",\"policy\":{\"apply\":", p->repair ? "repair" : "sync", p->computed_at);
    sb_jstr(b, p->set.policy);
    sb_printf(b, ",\"auto_demote\":%s},\"groups\":[", p->set.auto_demote ? "true" : "false");
    for (int i = 0; i < 5; i++)
        sb_printf(b, "%s{\"kind\":\"%s\",\"count\":%lld,\"bytes\":%lld,\"held\":%s,\"blocked\":%lld}", i ? "," : "",
                  p->g[i].kind, p->g[i].count, p->g[i].bytes, p->g[i].held ? "true" : "false", p->g[i].blocked);
    sb_printf(b, "],\"totals\":{\"count\":%lld,\"bytes\":%lld},\"roots\":[", p->tcount, p->tbytes);
    sb_printf(b, "{\"role\":\"working\",\"state\":\"%s\"},{\"role\":\"picked\",\"state\":\"%s\"}]", p->rstate[0], p->rstate[1]);
    sb_printf(b, ",\"in_flight\":{\"store\":%lld,\"ops\":%lld,\"batch_id\":", p->in_store, p->in_ops);
    if (p->batch) sb_printf(b, "%lld}}", p->batch);
    else sb_puts(b, "null}}");
}

static int stale(ok_response *res, const char *current) {
    sb x;
    sb_init(&x);
    sb_puts(&x, "\"current_plan_id\":");
    sb_jstr(&x, current);
    char *e = sb_take(&x);
    int r = st_err(res, 409, "plan_stale", "the plan changed since it was fetched", e ? e : "");
    free(e);
    return r;
}

static int root_offline(ok_response *res, const char *role, const char *msg) {
    char extra[64];
    snprintf(extra, sizeof extra, "\"root\":\"%s\"", role);
    return st_err(res, 503, "root_offline", msg, extra);
}

/* Resolves plan_id to a plan: the current sync plan or a stored repair plan. Answers errors. */
static int resolve_plan(st_state *st, ok_response *res, const char *plan_id, st_plan *p) {
    if (plan_id && !strncmp(plan_id, "r_", 2)) {
        int r = load_repair(st, plan_id, p);
        if (r == 1) { stale(res, NULL); return 1; }
        if (r < 0) { st_internal(res, "repair plan"); return 1; }
        return 0;
    }
    const char *unset = NULL;
    int r = compute_sync(st, p, &unset);
    if (r == 1) { root_offline(res, unset, "the tier roots are not configured"); return 1; }
    if (r < 0) { st_internal(res, "plan"); return 1; }
    if (plan_id && strcmp(plan_id, p->id)) {
        stale(res, p->id);
        plan_free(p);
        return 1;
    }
    return 0;
}

int st_h_plan(st_state *st, const ok_request *req, ok_response *res) {
    static const char *const q[] = {"plan_id", NULL};
    if (st_check_query(req, res, q)) return 0;
    char pid[64];
    int pr = ok_req_param(req, "plan_id", pid, sizeof pid, NULL);
    if (pr != OK_PARAM_OK && pr != OK_PARAM_MISSING) return st_bad(res, "plan_id", "bad plan_id");
    st_plan p;
    if (pr == OK_PARAM_OK && strncmp(pid, "r_", 2)) {
        /* the id of the current sync plan returns it; any other id is stale (current: null) */
        const char *unset = NULL;
        int r = compute_sync(st, &p, &unset);
        if (r == 1) return root_offline(res, unset, "the tier roots are not configured");
        if (r < 0) return st_internal(res, "plan");
        if (strcmp(pid, p.id)) { plan_free(&p); return stale(res, NULL); }
    } else if (resolve_plan(st, res, pr == OK_PARAM_OK ? pid : NULL, &p)) {
        return 0;
    }
    sb b;
    sb_init(&b);
    plan_json(&b, &p);
    plan_free(&p);
    if (st_live_runnable(st) > 0) storage_kick(st->a);
    return st_send(res, 200, &b);
}

int st_h_plan_items(st_state *st, const ok_request *req, ok_response *res) {
    static const char *const q[] = {"plan_id", "kind", "after", "limit", NULL};
    if (st_check_query(req, res, q)) return 0;
    char pid[64], kind[32], after[32], lim[16];
    if (ok_req_param(req, "plan_id", pid, sizeof pid, NULL) != OK_PARAM_OK || !pid[0])
        return st_bad(res, "plan_id", "plan_id is required");
    if (ok_req_param(req, "kind", kind, sizeof kind, NULL) != OK_PARAM_OK || !kind[0])
        return st_bad(res, "kind", "kind is required");
    int repair = !strncmp(pid, "r_", 2);
    if (kind_index(repair, kind) < 0) return st_bad(res, "kind", "unknown kind");
    long long afterv = 0, limit = 200;
    int ar = ok_req_param(req, "after", after, sizeof after, NULL);
    if (ar == OK_PARAM_OK) {
        char *e;
        errno = 0;
        afterv = strtoll(after, &e, 10);
        if (errno || *e || afterv < 0 || !after[0]) return st_bad(res, "after", "after must be a cursor from a previous page");
    } else if (ar != OK_PARAM_MISSING) return st_bad(res, "after", "after must be a cursor from a previous page");
    int lr = ok_req_param(req, "limit", lim, sizeof lim, NULL);
    if (lr == OK_PARAM_OK) {
        char *e;
        errno = 0;
        limit = strtoll(lim, &e, 10);
        if (errno || *e || limit < 1 || limit > 1000) return st_bad(res, "limit", "limit must be 1 to 1000");
    } else if (lr != OK_PARAM_MISSING) return st_bad(res, "limit", "limit must be 1 to 1000");
    st_plan p;
    if (resolve_plan(st, res, pid, &p)) return 0;
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"items\":[");
    long long n = 0, last = 0;
    int more = 0;
    for (size_t i = 0; i < p.n; i++) {
        st_item *it = &p.items[i];
        if (strcmp(it->kind, kind) || it->seq <= afterv) continue;
        if (n == limit) { more = 1; break; }
        if (n++) sb_puts(&b, ",");
        sb_puts(&b, "{\"asset_id\":");
        if (it->asset_id) sb_printf(&b, "%lld", it->asset_id);
        else sb_puts(&b, "null");
        sb_puts(&b, ",\"sha\":");
        sb_jstr(&b, it->sha[0] ? it->sha : NULL);
        sb_puts(&b, ",\"name\":");
        sb_jstr(&b, it->name ? it->name : "");
        sb_printf(&b, ",\"kind\":\"%s\",\"size\":%lld,\"src\":", it->kind, it->size);
        put_loc(&b, it->src_root, it->src);
        sb_puts(&b, ",\"dst\":");
        put_loc(&b, it->dst_root, it->dst);
        sb_printf(&b, ",\"held\":%s,\"blocked\":%s", it->held ? "true" : "false", it->blocked ? "\"root_offline\"" : "null");
        if (p.repair) {
            sb_puts(&b, ",\"finding\":");
            sb_jstr(&b, it->finding);
            sb_puts(&b, ",\"detail\":");
            sb_jstr(&b, it->detail);
        }
        sb_puts(&b, "}");
        last = it->seq;
    }
    sb_puts(&b, "],\"next\":");
    if (more) sb_printf(&b, "\"%lld\"}", last);
    else sb_puts(&b, "null}");
    plan_free(&p);
    return st_send(res, 200, &b);
}

/* ---- apply --------------------------------------------------------------------------------- */

static const char *first_step(const char *kind) {
    if (!strcmp(kind, "promote") || !strcmp(kind, "demote") || !strcmp(kind, "restore")) return "local";
    if (!strcmp(kind, "sidecar_put")) return "build";
    if (!strcmp(kind, "forget") || !strcmp(kind, "adopt")) return "check";
    if (!strcmp(kind, "remove_part")) return "remove";
    if (!strcmp(kind, "release_duplicate")) return "verify";
    return "mkdir"; /* store, move, trash */
}

static int insert_op_locked(sqlite3 *db, long long batch, const st_item *it, const char *now, long long *id) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO ops (batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, bytes, "
                               "detail, created_at, updated_at) VALUES (?,?,?,?,?,?,?,?,'queued',?,?,?,?)", -1, &s, NULL) != SQLITE_OK)
        return -1;
    if (batch) sqlite3_bind_int64(s, 1, batch);
    sqlite3_bind_text(s, 2, it->kind, -1, SQLITE_STATIC);
    if (it->asset_id) sqlite3_bind_int64(s, 3, it->asset_id);
    if (it->src) { sqlite3_bind_text(s, 4, it->src_root, -1, SQLITE_STATIC); sqlite3_bind_text(s, 5, it->src, -1, SQLITE_STATIC); }
    if (it->dst) { sqlite3_bind_text(s, 6, it->dst_root, -1, SQLITE_STATIC); sqlite3_bind_text(s, 7, it->dst, -1, SQLITE_STATIC); }
    sqlite3_bind_text(s, 8, first_step(it->kind), -1, SQLITE_STATIC);
    sqlite3_bind_int64(s, 9, it->size);
    if (it->finding[0]) sqlite3_bind_text(s, 10, it->finding, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 11, now, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 12, now, -1, SQLITE_STATIC);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) { fprintf(stderr, "storage: insert op: %s\n", sqlite3_errmsg(db)); return -1; }
    if (id) *id = sqlite3_last_insert_rowid(db);
    return 0;
}

static int apply_fn(ok_job *job, void *arg);

int st_h_apply(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"plan_id", "kinds", NULL};
    const char *bad = NULL;
    const sj *pid = sj_get(b, "plan_id"), *kinds = sj_get(b, "kinds");
    int rc = 0;
    st_plan p;
    int have_plan = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    if (!pid || pid->t != SJ_STR || !pid->s[0] || strlen(pid->s) > 60) { rc = st_bad(res, "plan_id", "plan_id is required"); goto out; }
    if (kinds && kinds->t != SJ_ARR && kinds->t != SJ_NULL) { rc = st_bad(res, "kinds", "kinds must be a list"); goto out; }
    if (resolve_plan(st, res, pid->s, &p)) goto out;
    have_plan = 1;
    int sel[5] = {0};
    if (kinds && kinds->t == SJ_ARR) {
        for (size_t i = 0; i < kinds->n; i++) {
            int gi = kinds->v[i].t == SJ_STR ? kind_index(p.repair, kinds->v[i].s) : -1;
            if (gi < 0) { rc = st_bad(res, "kinds", "unknown kind"); goto out; }
            sel[gi] = 1;
        }
    } else {
        for (int i = 0; i < 5; i++) sel[i] = !p.g[i].held && p.g[i].count > 0;
    }
    if (p.repair && sel[1] && p.g[1].count > 0) {
        rc = st_err(res, 501, "not_implemented",
                    "adopting unknown or misplaced files is not implemented by the native storage engine; nothing was applied",
                    "\"owner\":\"C4\",\"param\":\"kinds\"");
        goto out;
    }
    long long nsel = 0;
    for (int i = 0; i < 5; i++)
        if (sel[i]) nsel += p.g[i].count;
    if (!nsel) { rc = st_err(res, 409, "plan_empty", "apply selected no operations", NULL); goto out; }
    long long busy = 0;
    unsigned tok = st_slot_take(st, 0, "storage_apply", &busy);
    if (!tok) {
        char extra[64], jid[32];
        st_job_id(busy, jid);
        snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
        rc = st_err(res, 409, "job_running", "a storage job is already running", extra);
        goto out;
    }
    char now[32];
    st_fmt_time(time(NULL), now);
    sb kj;
    sb_init(&kj);
    sb_puts(&kj, "[");
    for (int i = 0, n = 0; i < 5; i++)
        if (sel[i]) sb_printf(&kj, "%s\"%s\"", n++ ? "," : "", p.g[i].kind);
    sb_puts(&kj, "]");
    char *kjs = sb_take(&kj);
    sqlite3 *db = st->a->db;
    long long batch = 0;
    int err = !kjs, held = 0;
    pthread_mutex_lock(&st->a->mu);
    if (!err && st_begin_locked(db)) err = 1;
    if (!err) {
        /* After a restore (app.h) only the repair plan of a verify run started since then is
         * applied: it was computed from the tier roots as they are now. Checked in the batch's
         * transaction. */
        app_reconcile rr;
        if (st_reconcile_locked(db, &rr)) {
            long long run = -1;
            sqlite3_stmt *q = NULL;
            if (p.repair && rr.baseline &&
                sqlite3_prepare_v2(db, "SELECT id FROM verify_runs WHERE plan_id = ?", -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, p.id, -1, SQLITE_STATIC);
                if (sqlite3_step(q) == SQLITE_ROW) run = sqlite3_column_int64(q, 0);
            }
            sqlite3_finalize(q);
            if (!(p.repair && rr.baseline && run > rr.verify_runs)) held = 1;
        }
    }
    if (!err && held) {
        st_rollback_locked(db);
        pthread_mutex_unlock(&st->a->mu);
        free(kjs);
        st_slot_release(st, 0, tok);
        rc = st_reconcile_held(res, p.repair ? "a repair plan of a verify from before the restore" : "applying a plan");
        goto out;
    }
    if (!err) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "INSERT INTO batches (plan_id, kind, kinds, created_at, applied_at) VALUES (?,?,?,?,?)", -1, &s, NULL) != SQLITE_OK) err = 1;
        else {
            sqlite3_bind_text(s, 1, p.id, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 2, p.repair ? "repair" : "sync", -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 3, kjs, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 4, now, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 5, now, -1, SQLITE_STATIC);
            if (sqlite3_step(s) != SQLITE_DONE) err = 1;
            batch = sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(s);
        for (size_t i = 0; i < p.n && !err; i++) {
            st_item *it = &p.items[i];
            if (!sel[kind_index(p.repair, it->kind)]) continue;
            /* an asset with a live operation gets no new one (7.3); a repair item may race it */
            if (it->asset_id) {
                int ok;
                long long live = st_scalar_locked(db, "SELECT live_ops FROM assets WHERE id = ?", it->asset_id, &ok);
                if (!ok) { err = 1; break; }
                if (live > 0) continue;
            }
            if (insert_op_locked(db, batch, it, now, NULL)) err = 1;
        }
        if (!err && p.repair && st_repair_mark_applied_locked(db, p.id, kjs)) err = 1;
        if (err) st_rollback_locked(db);
        else if (st_commit_locked(db)) err = 1;
    }
    pthread_mutex_unlock(&st->a->mu);
    free(kjs);
    if (err) {
        st_slot_release(st, 0, tok);
        rc = st_internal(res, "apply: recording the batch");
        goto out;
    }
    st_jobarg *ja = calloc(1, sizeof *ja);
    long long jid = 0;
    if (ja) {
        ja->st = st;
        ja->token = tok;
        ja->slot = 0;
        ja->batch_id = batch;
        jid = app_jobs_submit(st->a->jobs, "storage_apply", apply_fn, ja, st_jobarg_destroy);
    }
    if (jid <= 0) {
        free(ja);
        st_slot_release(st, 0, tok);
        /* nothing ran: the batch's operations never start (cancelled), the batch is closed */
        pthread_mutex_lock(&st->a->mu);
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE ops SET state = 'cancelled', updated_at = ?2 WHERE batch_id = ?1 AND state = 'queued'", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, batch);
            sqlite3_bind_text(s, 2, now, -1, SQLITE_STATIC);
            sqlite3_step(s);
        }
        sqlite3_finalize(s);
        s = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE batches SET finished_at = ?2 WHERE id = ?1", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, batch);
            sqlite3_bind_text(s, 2, now, -1, SQLITE_STATIC);
            sqlite3_step(s);
        }
        sqlite3_finalize(s);
        pthread_mutex_unlock(&st->a->mu);
        rc = st_internal(res, "apply: the job could not be started");
        goto out;
    }
    st_slot_set_job(st, 0, tok, jid);
    char js[32];
    st_job_id(jid, js);
    sb o;
    sb_init(&o);
    sb_printf(&o, "{\"job_id\":\"%s\",\"batch_id\":%lld}", js, batch);
    rc = st_send(res, 202, &o);
out:
    if (have_plan) plan_free(&p);
    sj_free(b);
    return rc;
}

/* ---- the executor -------------------------------------------------------------------------- */

typedef struct st_op {
    long long id, batch_id, asset_id, attempts, bytes, meta_rev;
    char kind[24], step[24], state[16], src_root[16], dst_root[16];
    char *src, *dst, *detail, *created_at;
} st_op;

static void op_free(st_op *o) {
    free(o->src);
    free(o->dst);
    free(o->detail);
    free(o->created_at);
    memset(o, 0, sizeof *o);
}

static int op_load_locked(sqlite3 *db, long long id, st_op *o) {
    memset(o, 0, sizeof *o);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, ifnull(batch_id,0), kind, ifnull(asset_id,0), ifnull(src_root,''), src, "
                               "ifnull(dst_root,''), dst, step, state, attempts, bytes, ifnull(meta_rev,-1), detail, created_at "
                               "FROM ops WHERE id = ?", -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(s, 1, id);
    int rc = sqlite3_step(s);
    if (rc != SQLITE_ROW) { sqlite3_finalize(s); return rc == SQLITE_DONE ? 1 : -1; }
    o->id = sqlite3_column_int64(s, 0);
    o->batch_id = sqlite3_column_int64(s, 1);
    snprintf(o->kind, sizeof o->kind, "%s", sqlite3_column_text(s, 2));
    o->asset_id = sqlite3_column_int64(s, 3);
    snprintf(o->src_root, sizeof o->src_root, "%s", sqlite3_column_text(s, 4));
    o->src = st_col_dup(s, 5);
    snprintf(o->dst_root, sizeof o->dst_root, "%s", sqlite3_column_text(s, 6));
    o->dst = st_col_dup(s, 7);
    snprintf(o->step, sizeof o->step, "%s", sqlite3_column_text(s, 8));
    snprintf(o->state, sizeof o->state, "%s", sqlite3_column_text(s, 9));
    o->attempts = sqlite3_column_int64(s, 10);
    o->bytes = sqlite3_column_int64(s, 11);
    o->meta_rev = sqlite3_column_int64(s, 12);
    o->detail = st_col_dup(s, 13);
    o->created_at = st_col_dup(s, 14);
    sqlite3_finalize(s);
    return 0;
}

/* UPDATE ops SET <set> WHERE id = ?; ?1 = id, ?2 = now, ?3/?4 optional text. */
static int op_update_locked(sqlite3 *db, long long id, const char *set, const char *t3, const char *t4) {
    char sql[512];
    snprintf(sql, sizeof sql, "UPDATE ops SET %s, updated_at = ?2 WHERE id = ?1", set);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) { fprintf(stderr, "storage: %s: %s\n", sql, sqlite3_errmsg(db)); return -1; }
    char now[32];
    st_fmt_time(time(NULL), now);
    sqlite3_bind_int64(s, 1, id);
    sqlite3_bind_text(s, 2, now, -1, SQLITE_TRANSIENT);
    if (t3 && sqlite3_bind_parameter_count(s) >= 3) sqlite3_bind_text(s, 3, t3, -1, SQLITE_TRANSIENT);
    if (t4 && sqlite3_bind_parameter_count(s) >= 4) sqlite3_bind_text(s, 4, t4, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? 0 : -1;
}

/* Runs `sql` on the asset (?1 = asset id, ?2 = now, ?3 = text) and moves the op to `next` (or
 * ends it as done when next is NULL), in one transaction: a commit point. */
static int commit_step(st_state *st, const st_op *o, const char *asset_sql, const char *text, long long num, const char *next) {
    sqlite3 *db = st->a->db;
    char now[32];
    st_fmt_time(time(NULL), now);
    pthread_mutex_lock(&st->a->mu);
    int err = st_begin_locked(db);
    if (!err && asset_sql) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, asset_sql, -1, &s, NULL) != SQLITE_OK) err = -1;
        else {
            sqlite3_bind_int64(s, 1, o->asset_id);
            if (sqlite3_bind_parameter_count(s) >= 2) sqlite3_bind_text(s, 2, now, -1, SQLITE_STATIC);
            if (sqlite3_bind_parameter_count(s) >= 3) {
                if (text) sqlite3_bind_text(s, 3, text, -1, SQLITE_STATIC);
                else sqlite3_bind_int64(s, 3, num);
            }
            if (sqlite3_step(s) != SQLITE_DONE) { fprintf(stderr, "storage: commit: %s\n", sqlite3_errmsg(db)); err = -1; }
        }
        sqlite3_finalize(s);
    }
    if (!err) err = next ? op_update_locked(db, o->id, "step = ?3", next, NULL)
                         : op_update_locked(db, o->id, "state = 'done', next_try_at = NULL", NULL, NULL);
    if (err) st_rollback_locked(db);
    else err = st_commit_locked(db);
    pthread_mutex_unlock(&st->a->mu);
    return err;
}


enum { R_NEXT, R_DONE, R_SKIP, R_PARK, R_ERR };
typedef struct step_res {
    int kind;
    int err;
    const char *code;
    char msg[200];
} step_res;

static step_res ok_next(void) { step_res r = {R_NEXT, 0, NULL, ""}; return r; }
static step_res fail(int err, const char *code, const char *msg) {
    step_res r = {R_ERR, err, code, ""};
    snprintf(r.msg, sizeof r.msg, "%s", msg ? msg : st_strerror(err));
    return r;
}
/* A file could not be judged (an I/O or permission error, a symbolic link or another type in
 * the way: anything but "absent"): nothing is removed, replaced, quarantined or forgotten, and
 * the operation is retried later (retrying, io_error). */
static step_res uncertain(int err, const char *what) {
    step_res r = fail(-EIO, "io_error", NULL);
    snprintf(r.msg, sizeof r.msg, "%s: %s; nothing was changed", what, st_strerror(err ? err : -EIO));
    return r;
}

typedef struct exctx {
    st_state *st;
    ok_job *job;
    st_root roots[2];
    int inboxfd, cachefd;
    st_settings set;
    long long *stuck; /* operations that ended blocked with their roots online: not picked again */
    size_t nstuck, capstuck;
} exctx;

/* a->tier_mu (app.h "Tier files"): the executor holds st_state.exec, then tier_mu, then a->mu. */
static void tier_lock(exctx *x) { pthread_mutex_lock(&x->st->a->tier_mu); }
static void tier_unlock(exctx *x) { pthread_mutex_unlock(&x->st->a->tier_mu); }

static int rootfd_of(exctx *x, const char *role) {
    int i = tier_index(role);
    if (i < 0 || x->roots[i].state != ST_ONLINE) return -1;
    return x->roots[i].fd;
}

static int parent_mkdir(int fd, const char *rel) {
    const char *sl = strrchr(rel, '/');
    if (!sl) return 0;
    char dir[4096];
    size_t k = (size_t)(sl - rel);
    if (k >= sizeof dir) return -ENAMETOOLONG;
    memcpy(dir, rel, k);
    dir[k] = 0;
    return st_mkdirall(fd, dir);
}

/* Moves a bad copy into the root's trash, never deleting it (STORAGE.md 8 and 8.7). */
static int quarantine(int fd, const char *rel, long long opid) {
    char date[16];
    st_fmt_date(time(NULL), date);
    for (int n = 1; n < 100; n++) {
        char *dst = NULL;
        if (asprintf(&dst, "%s/%s/%s.bad-%lld-%d", ST_TRASH_DIR, date, rel, opid, n) < 0) return -ENOMEM;
        int r = parent_mkdir(fd, dst);
        if (!r) r = st_rename(fd, rel, dst);
        free(dst);
        if (r != -EEXIST) return r;
    }
    return -EEXIST;
}

/* Copies srcfd (exactly size bytes) to rel and checks the bytes against the asset's hash. A copy
 * that does not match is moved into the trash. */
static step_res put_checked(exctx *x, int dstfd, const char *rel, int srcfd, const st_asset *a, long long opid) {
    char tag[24];
    snprintf(tag, sizeof tag, "%lld", opid);
    uint8_t sha[32];
    int r = st_put_fd(dstfd, rel, srcfd, a->size, tag, sha, NULL, NULL, NULL);
    if (r == -EEXIST) return fail(r, "dest_exists", "the destination exists");
    if (r == ST_E_SHORT) return fail(r, "io_error", "the source is shorter or longer than recorded");
    if (r) return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL);
    if (memcmp(sha, a->sha, 32)) {
        tier_lock(x);
        quarantine(dstfd, rel, opid);
        tier_unlock(x);
        return fail(ST_E_HASH, "hash_mismatch", "the source bytes do not match the asset's SHA-256");
    }
    return ok_next();
}

static step_res verify_copy(exctx *x, int fd, const char *rel, const st_asset *a) {
    int64_t size;
    int r = st_stat(fd, rel, &size, NULL);
    if (r == -ENOENT) return fail(r, "source_missing", NULL);
    if (r) return uncertain(r, "the copy cannot be checked");
    if (size != a->size) return fail(ST_E_HASH, "dest_exists", "a different file is at the destination");
    if (x->set.verify_size) return ok_next();
    uint8_t sha[32];
    int64_t n;
    r = st_fetch(fd, rel, sha, &n, NULL, NULL);
    if (r) return uncertain(r, "the copy cannot be read");
    if (n != a->size || memcmp(sha, a->sha, 32)) return fail(ST_E_HASH, "dest_exists", "a different file is at the destination");
    return ok_next();
}

/* What rel holds compared with the asset's file. Only a definite answer may lead to a repair:
 * ST_UNKNOWN (any error but "absent") never removes, replaces, quarantines or forgets. */
enum { ST_DIFFERENT = 0, ST_INTACT = 1, ST_UNKNOWN = -1 };

/* ST_INTACT: size, and the hash unless verify is "size" (force_hash: always the hash).
 * ST_DIFFERENT: absent (-ENOENT only; *why = -ENOENT) or present with another size or hash
 * (*why = 0). ST_UNKNOWN: could not be examined (*why = the error). */
static int intact(exctx *x, int fd, const char *rel, const st_asset *a, int force_hash, int *why) {
    int64_t size, n;
    int r = st_stat(fd, rel, &size, NULL);
    *why = r;
    if (r == -ENOENT) return ST_DIFFERENT;
    if (r) return ST_UNKNOWN;
    if (size != a->size) return ST_DIFFERENT;
    if (x->set.verify_size && !force_hash) return ST_INTACT;
    uint8_t sha[32];
    r = st_fetch(fd, rel, sha, &n, NULL, NULL);
    *why = r;
    if (r == -ENOENT) return ST_DIFFERENT; /* went away since the stat */
    if (r) return ST_UNKNOWN;
    return n == a->size && !memcmp(sha, a->sha, 32) ? ST_INTACT : ST_DIFFERENT;
}

/* Finds an intact local copy (cache, then inbox) and opens it. Returns the fd, -ENOENT when
 * there is definitely none, or another negative error when a copy could not be judged (such a
 * copy is neither used nor dropped). Only a copy that is present and definitely another file
 * is dropped from the cache. */
static int open_local(exctx *x, const st_asset *a, int check_hash) {
    char ext[16], rel[256];
    int unsure = 0, why = 0;
    st_ext_of(a->name, ext);
    if (x->cachefd >= 0) {
        st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
        int v = check_hash ? intact(x, x->cachefd, rel, a, 1, &why) : ST_INTACT;
        if (v == ST_DIFFERENT) {
            if (why == 0) st_remove(x->cachefd, rel); /* a bad cache copy is dropped */
        } else if (v == ST_UNKNOWN) {
            unsure = why ? why : -EIO;
        } else {
            int fd = st_open_file(x->cachefd, rel);
            if (fd >= 0) return fd;
            if (fd != -ENOENT) unsure = fd;
        }
    }
    if (x->inboxfd >= 0 && a->import_id && st_rel_ok(a->import_id, 0)) {
        snprintf(rel, sizeof rel, "%s/%s.%s", a->import_id, a->shahex, ext);
        int v = check_hash ? intact(x, x->inboxfd, rel, a, 1, &why) : ST_INTACT;
        if (v == ST_UNKNOWN) {
            if (!unsure) unsure = why ? why : -EIO;
        } else if (v == ST_INTACT) {
            int fd = st_open_file(x->inboxfd, rel);
            if (fd >= 0) return fd;
            if (fd != -ENOENT && !unsure) unsure = fd;
        }
    }
    return unsure ? unsure : -ENOENT;
}

static step_res do_sidecar(exctx *x, int fd, const char *orig_rel, const st_op *o, long long *rev) {
    st_asset a;
    pthread_mutex_lock(&x->st->a->mu);
    int r = st_asset_load_locked(x->st->a->db, o->asset_id, &a);
    char *js = r == 0 ? st_sidecar_json_locked(x->st->a->db, &a, time(NULL)) : NULL;
    pthread_mutex_unlock(&x->st->a->mu);
    if (r) return fail(-ENOENT, "source_missing", "the asset is gone");
    int deflt = st_asset_meta_default(&a);
    *rev = a.meta_rev;
    st_asset_free(&a);
    if (!deflt && !js) return fail(-EINVAL, "io_error", "cannot build the sidecar (stored edit is not JSON)");
    char *rel = NULL;
    if (asprintf(&rel, "%s.okp", orig_rel) < 0) { free(js); return fail(-ENOMEM, "io_error", NULL); }
    r = st_remove(fd, rel); /* never trusts a sidecar it cannot tie to a recorded revision */
    if (!r && js) {
        char tag[24];
        snprintf(tag, sizeof tag, "%lld", o->id);
        r = st_put_mem(fd, rel, js, strlen(js), tag);
    }
    free(rel);
    free(js);
    if (r) return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL);
    return ok_next();
}

/* One step of one operation. Steps with a catalog effect commit it themselves. */
static step_res run_step(exctx *x, st_op *o, const st_asset *a) {
    st_state *st = x->st;
    const char *k = o->kind, *s = o->step;
    int srcfd = rootfd_of(x, o->src_root), dstfd = rootfd_of(x, o->dst_root);
    int tierop = !strcmp(k, "promote") || !strcmp(k, "demote");
    if (!strcmp(k, "store")) {
        if (dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the working root is not online");
        if (!strcmp(s, "mkdir")) {
            int r = parent_mkdir(dstfd, o->dst);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int dr = st_stat(dstfd, o->dst, &size, NULL);
            if (dr == 0) {
                if (size == a->size) return ok_next(); /* verify decides */
                return fail(-EEXIST, "dest_exists", "another file is at the destination");
            }
            if (dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            if (x->inboxfd < 0 || !o->src) return fail(-ENOENT, "source_missing", "the inbox is unavailable");
            int fd = st_open_file(x->inboxfd, o->src);
            if (fd == -ENOENT) return fail(fd, "source_missing", "the inbox copy is missing");
            if (fd < 0) return uncertain(fd, "the inbox copy cannot be read");
            step_res r = put_checked(x, dstfd, o->dst, fd, a, o->id);
            close(fd);
            return r;
        }
        if (!strcmp(s, "verify")) return verify_copy(x, dstfd, o->dst, a);
        if (!strcmp(s, "commit")) {
            if (commit_step(st, o, "UPDATE assets SET tier = 'working', stored_path = ?3, stored_verified_at = ?2, "
                                   "local_state = 'cached' WHERE id = ?1 AND tier = ''", o->dst, 0, "unpin"))
                return fail(-EIO, "io_error", "catalog commit failed");
            snprintf(o->step, sizeof o->step, "unpin");
            return ok_next();
        }
        if (!strcmp(s, "unpin")) {
            /* the inbox copy becomes the cache copy when the originals cap has room, else it goes */
            int adopted = 0;
            char ext[16], rel[256];
            st_ext_of(a->name, ext);
            st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
            int64_t isz;
            int ir = x->inboxfd >= 0 && o->src ? st_stat(x->inboxfd, o->src, &isz, NULL) : -ENOENT;
            if (ir && ir != -ENOENT) return uncertain(ir, "the inbox copy cannot be checked");
            int have = ir == 0;
            if (have && x->set.cap[3] > 0 && x->cachefd >= 0) {
                pthread_mutex_lock(&st->a->mu);
                int ok;
                long long used = st_scalar_locked(st->a->db, "SELECT ifnull(sum(bytes),0) FROM cache_entries WHERE kind = 'originals'", 0, &ok);
                pthread_mutex_unlock(&st->a->mu);
                if (ok && used + a->size <= x->set.cap[3] && parent_mkdir(x->cachefd, rel) == 0) {
                    int r = st_rename2(x->inboxfd, o->src, x->cachefd, rel);
                    if (r == -EEXIST) {
                        int why, v = intact(x, x->cachefd, rel, a, 1, &why);
                        if (v == ST_UNKNOWN) return uncertain(why, "the cache copy cannot be read");
                        if (v == ST_INTACT) r = 0;
                    }
                    if (r == 0) adopted = 1;
                }
            } else if (!have && x->cachefd >= 0) {
                int64_t csz;
                int cr = st_stat(x->cachefd, rel, &csz, NULL);
                if (cr && cr != -ENOENT) return uncertain(cr, "the cache copy cannot be checked");
                adopted = cr == 0 && csz == a->size; /* replay after the rename */
            }
            if (adopted) {
                const char *base = strrchr(rel, '/') + 1;
                char sql[] = "INSERT INTO cache_entries (kind, key, bytes, last_used, pins) VALUES ('originals', ?3, "
                             "(SELECT size FROM assets WHERE id = ?1), CAST(strftime('%s','now') AS INTEGER), 0) "
                             "ON CONFLICT(kind, key) DO UPDATE SET bytes = excluded.bytes";
                if (commit_step(st, o, sql, base, 0, NULL)) return fail(-EIO, "io_error", "catalog commit failed");
            } else {
                if (have) {
                    int r = st_remove(x->inboxfd, o->src);
                    if (r) return fail(r, "io_error", NULL);
                }
                if (commit_step(st, o, "UPDATE assets SET local_state = 'none' WHERE id = ?1", NULL, 0, NULL))
                    return fail(-EIO, "io_error", "catalog commit failed");
            }
            if (x->inboxfd >= 0 && a->import_id && st_rel_ok(a->import_id, 0)) st_rmdir_empty(x->inboxfd, a->import_id);
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (tierop) {
        if (srcfd < 0 || dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "a tier root is not online");
        if (!strcmp(s, "local")) {
            int fd = open_local(x, a, 0);
            if (fd >= 0) { close(fd); return ok_next(); }
            int64_t size;
            int r = st_stat(srcfd, o->src, &size, NULL);
            if (r == 0 && size == a->size) return ok_next(); /* streamed from the source root at put */
            /* already committed by an earlier attempt? */
            if (!strcmp(a->tier, o->dst_root) && !strcmp(a->stored_path, o->dst)) return ok_next();
            if (r && r != -ENOENT) return uncertain(r, "the source copy cannot be checked");
            if (fd != -ENOENT) return uncertain(fd, "the local copy cannot be read");
            return fail(-ENOENT, "source_missing", "no copy of the original to read");
        }
        if (!strcmp(s, "mkdir")) {
            int r = parent_mkdir(dstfd, o->dst);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int dr = st_stat(dstfd, o->dst, &size, NULL);
            if (dr == 0) {
                if (size == a->size) return ok_next();
                return fail(-EEXIST, "dest_exists", "another file is at the destination");
            }
            if (dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            int fd = open_local(x, a, 0);
            if (fd < 0) fd = st_open_file(srcfd, o->src);
            if (fd == -ENOENT) return fail(fd, "source_missing", NULL);
            if (fd < 0) return uncertain(fd, "the source cannot be read");
            step_res r = put_checked(x, dstfd, o->dst, fd, a, o->id);
            close(fd);
            return r;
        }
        if (!strcmp(s, "verify")) return verify_copy(x, dstfd, o->dst, a);
        if (!strcmp(s, "commit")) {
            char sql[200];
            snprintf(sql, sizeof sql, "UPDATE assets SET tier = '%s', stored_path = ?3, stored_verified_at = ?2 WHERE id = ?1",
                     !strcmp(o->dst_root, "picked") ? "picked" : "working");
            if (commit_step(st, o, sql, o->dst, 0, "sidecar")) return fail(-EIO, "io_error", "catalog commit failed");
            snprintf(o->step, sizeof o->step, "sidecar");
            return ok_next();
        }
        if (!strcmp(s, "sidecar")) {
            long long rev = 0;
            step_res r = do_sidecar(x, dstfd, o->dst, o, &rev);
            if (r.kind != R_NEXT) return r;
            if (commit_step(st, o, "UPDATE assets SET sidecar_rev_stored = ?3 WHERE id = ?1", NULL, rev, "recheck"))
                return fail(-EIO, "io_error", "catalog commit failed");
            pthread_mutex_lock(&st->a->mu);
            op_update_locked(st->a->db, o->id, "state = 'queued'", NULL, NULL);
            pthread_mutex_unlock(&st->a->mu);
            step_res p = {R_PARK, 0, NULL, ""};
            return p; /* phase 2 opens when every copy of the batch has ended */
        }
        if (!strcmp(s, "recheck")) {
            int64_t size;
            int r = st_stat(dstfd, o->dst, &size, NULL);
            if (r && r != -ENOENT) return uncertain(r, "the new copy cannot be checked; the source stays");
            if (r || size != a->size) return fail(r ? r : ST_E_HASH, "source_missing", "the new copy is gone or changed; the source stays");
            return ok_next();
        }
        if (!strcmp(s, "release")) {
            if (!strcmp(o->src_root, o->dst_root) && !strcmp(o->src, o->dst)) return ok_next();
            int r = st_remove(srcfd, o->src);
            char *sc = NULL;
            if (!r && asprintf(&sc, "%s.okp", o->src) >= 0) { r = st_remove(srcfd, sc); free(sc); }
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "done")) { step_res r = {R_DONE, 0, NULL, ""}; return r; }
    }
    if (!strcmp(k, "move") || !strcmp(k, "trash")) {
        if (srcfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        int fd = srcfd;
        if (!strcmp(s, "mkdir")) {
            int r = parent_mkdir(fd, o->dst);
            if (r) return fail(r, "io_error", NULL);
            if (!strcmp(k, "trash")) {
                int64_t a1, a2;
                if (st_stat(fd, o->src, &a1, NULL) == 0 && st_stat(fd, o->dst, &a2, NULL) == 0) {
                    /* the trash name is taken: `.<op>` is appended, fixed before the rename */
                    char *nd = NULL;
                    if (asprintf(&nd, "%s.%lld", o->dst, o->id) < 0) return fail(-ENOMEM, "io_error", NULL);
                    pthread_mutex_lock(&st->a->mu);
                    int e = op_update_locked(st->a->db, o->id, "dst = ?3, step = 'rename'", nd, NULL);
                    pthread_mutex_unlock(&st->a->mu);
                    free(o->dst);
                    o->dst = nd;
                    if (e) return fail(-EIO, "io_error", "catalog update failed");
                    snprintf(o->step, sizeof o->step, "rename");
                    return ok_next();
                }
            }
            return ok_next();
        }
        if (!strcmp(s, "rename")) {
            int64_t sz;
            int sr = st_stat(fd, o->src, &sz, NULL), dr = st_stat(fd, o->dst, &sz, NULL);
            if (sr && sr != -ENOENT) return uncertain(sr, "the source cannot be checked");
            if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            if (sr == -ENOENT && dr == 0) return ok_next(); /* renamed by an earlier attempt */
            int r = st_rename(fd, o->src, o->dst);
            if (r == -EEXIST) return fail(r, "dest_exists", "the destination exists");
            if (r == -ENOENT) return fail(r, "source_missing", NULL);
            return r ? fail(r, "rename_refused", NULL) : ok_next();
        }
        if (!strcmp(s, "rename_sidecar")) {
            char *a1 = NULL, *a2 = NULL;
            if (asprintf(&a1, "%s.okp", o->src) < 0 || asprintf(&a2, "%s.okp", o->dst) < 0) { free(a1); return fail(-ENOMEM, "io_error", NULL); }
            int64_t sz;
            int r = st_stat(fd, a1, &sz, NULL), unsure = 0;
            if (r == 0) r = st_rename(fd, a1, a2);
            else if (r == -ENOENT) r = 0; /* no sidecar, or renamed by an earlier attempt */
            else unsure = 1;
            free(a1);
            free(a2);
            if (unsure) return uncertain(r, "the sidecar cannot be checked");
            return r ? fail(r, "rename_refused", NULL) : ok_next();
        }
        if (!strcmp(s, "commit")) {
            if (commit_step(st, o, "UPDATE assets SET stored_path = ?3 WHERE id = ?1", o->dst, 0, NULL))
                return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (!strcmp(k, "sidecar_put")) {
        if (dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "build") || !strcmp(s, "remove")) return ok_next(); /* built again at put */
        if (!strcmp(s, "put")) {
            size_t n = strlen(o->dst);
            if (n < 5) return fail(ST_E_BADPATH, "io_error", "bad sidecar path");
            char *orig = strndup(o->dst, n - 4);
            long long rev = 0;
            step_res r = do_sidecar(x, dstfd, orig, o, &rev);
            free(orig);
            if (r.kind != R_NEXT) return r;
            char rv[32];
            snprintf(rv, sizeof rv, "%lld", rev);
            pthread_mutex_lock(&st->a->mu);
            int e = op_update_locked(st->a->db, o->id, "meta_rev = CAST(?3 AS INTEGER), step = 'commit'", rv, NULL);
            pthread_mutex_unlock(&st->a->mu);
            if (e) return fail(-EIO, "io_error", "catalog update failed");
            o->meta_rev = rev;
            snprintf(o->step, sizeof o->step, "commit");
            return ok_next();
        }
        if (!strcmp(s, "commit")) {
            if (o->meta_rev < 0) { /* no revision recorded: build and write again */
                pthread_mutex_lock(&st->a->mu);
                int e = op_update_locked(st->a->db, o->id, "step = 'put'", NULL, NULL);
                pthread_mutex_unlock(&st->a->mu);
                return e ? fail(-EIO, "io_error", "catalog update failed") : ok_next();
            }
            if (commit_step(st, o, "UPDATE assets SET sidecar_rev_stored = ?3 WHERE id = ?1", NULL, o->meta_rev, NULL))
                return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (!strcmp(k, "restore")) {
        if (dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "local")) {
            int fd = open_local(x, a, 1);
            if (fd == -ENOENT) return fail(-ENOENT, "source_missing", "no intact local copy; forget is the remaining repair");
            if (fd < 0) return uncertain(fd, "a local copy cannot be read");
            close(fd);
            return ok_next();
        }
        if (!strcmp(s, "check")) {
            int why, v = intact(x, dstfd, o->dst, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the recorded copy cannot be read");
            if (v == ST_DIFFERENT && why == -ENOENT) return ok_next(); /* nothing there to move aside */
            if (v == ST_INTACT) {
                if (commit_step(st, o, "UPDATE assets SET stored_verified_at = ?2 WHERE id = ?1", NULL, 0, NULL))
                    return fail(-EIO, "io_error", "catalog commit failed");
                step_res r = {R_SKIP, 0, NULL, ""};
                return r;
            }
            tier_lock(x);
            int r = quarantine(dstfd, o->dst, o->id);
            tier_unlock(x);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int dr = st_stat(dstfd, o->dst, &size, NULL);
            if (dr == 0 && size == a->size) return ok_next();
            if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            if (parent_mkdir(dstfd, o->dst)) return fail(-EIO, "io_error", NULL);
            int fd = open_local(x, a, 0);
            if (fd == -ENOENT) return fail(-ENOENT, "source_missing", NULL);
            if (fd < 0) return uncertain(fd, "the local copy cannot be read");
            step_res r = put_checked(x, dstfd, o->dst, fd, a, o->id);
            close(fd);
            return r;
        }
        if (!strcmp(s, "verify")) {
            step_res r = verify_copy(x, dstfd, o->dst, a);
            if (r.kind == R_ERR && r.err == ST_E_HASH) {
                tier_lock(x);
                quarantine(dstfd, o->dst, o->id); /* written again at the next attempt */
                tier_unlock(x);
                pthread_mutex_lock(&st->a->mu);
                op_update_locked(st->a->db, o->id, "step = 'put'", NULL, NULL);
                pthread_mutex_unlock(&st->a->mu);
                r.err = -EIO; /* retryable */
                r.code = "hash_mismatch";
            }
            return r;
        }
        if (!strcmp(s, "commit")) {
            if (commit_step(st, o, "UPDATE assets SET stored_verified_at = ?2 WHERE id = ?1", NULL, 0, NULL))
                return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (!strcmp(k, "forget")) {
        if (srcfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "check")) {
            int why, v = intact(x, srcfd, o->src, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the recorded copy cannot be read; the asset stays");
            if (v == ST_INTACT) {
                commit_step(st, o, "UPDATE assets SET stored_verified_at = ?2 WHERE id = ?1", NULL, 0, NULL);
                step_res r = {R_SKIP, 0, NULL, ""};
                return r;
            }
            return ok_next();
        }
        if (!strcmp(s, "commit")) {
            sqlite3 *db = st->a->db;
            pthread_mutex_lock(&st->a->mu);
            int err = st_begin_locked(db);
            if (!err) err = op_update_locked(db, o->id, "state = 'done', next_try_at = NULL", NULL, NULL);
            if (!err) err = st_asset_delete_locked(db, o->asset_id);
            if (err) st_rollback_locked(db);
            else err = st_commit_locked(db);
            pthread_mutex_unlock(&st->a->mu);
            if (err) return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (!strcmp(k, "remove_part")) {
        if (srcfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        const char *p = strstr(o->src, ".part-");
        if (p) {
            char *e;
            long long owner = strtoll(p + 6, &e, 10);
            if (!*e && owner > 0) {
                pthread_mutex_lock(&st->a->mu);
                int ok;
                long long live = st_scalar_locked(st->a->db, "SELECT count(*) FROM ops WHERE id = ? AND state IN " LIVE, owner, &ok);
                pthread_mutex_unlock(&st->a->mu);
                if (ok && live) { step_res r = {R_SKIP, 0, NULL, ""}; return r; }
            }
        }
        int r = st_remove(srcfd, o->src);
        if (r) return fail(r, "io_error", NULL);
        step_res d = {R_DONE, 0, NULL, ""};
        return d;
    }
    if (!strcmp(k, "release_duplicate")) {
        if (srcfd < 0 || dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "a tier root is not online");
        if (!strcmp(s, "verify")) {
            int why, v = intact(x, dstfd, o->dst, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the kept copy cannot be read; nothing removed");
            return v == ST_INTACT ? ok_next() : fail(ST_E_HASH, "hash_mismatch", "the kept copy does not match; nothing removed");
        }
        if (!strcmp(s, "check")) {
            int why, v = intact(x, srcfd, o->src, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the extra copy cannot be read; it stays");
            return v == ST_INTACT ? ok_next() : fail(-EEXIST, "dest_exists", "the extra copy is a different file; it stays");
        }
        if (!strcmp(s, "release")) {
            int r = st_remove(srcfd, o->src);
            char *sc = NULL;
            if (!r && asprintf(&sc, "%s.okp", o->src) >= 0) {
                /* the sidecar goes only when the kept copy is not beside it (same root and path) */
                if (strcmp(o->src_root, o->dst_root) || strcmp(o->src, o->dst)) r = st_remove(srcfd, sc);
                free(sc);
            }
            if (r) return fail(r, "io_error", NULL);
            step_res d = {R_DONE, 0, NULL, ""};
            return d;
        }
    }
    if (!strcmp(k, "adopt")) return fail(-EOPNOTSUPP, "not_implemented", "adopt is not implemented by the native storage engine");
    char m[96];
    snprintf(m, sizeof m, "unknown step %s of %s", s, k);
    return fail(-EINVAL, "io_error", m);
}

static const char *next_step(const char *kind, const char *step) {
    static const char *const seqs[][8] = {
        {"store", "mkdir", "put", "verify", "commit", "unpin", NULL},
        {"promote", "local", "mkdir", "put", "verify", "commit", "sidecar", NULL},
        {"demote", "local", "mkdir", "put", "verify", "commit", "sidecar", NULL},
        {"move", "mkdir", "rename", "rename_sidecar", "commit", NULL},
        {"trash", "mkdir", "rename", "rename_sidecar", "commit", NULL},
        {"sidecar_put", "build", "remove", "put", "commit", NULL},
        {"restore", "local", "check", "put", "verify", "commit", NULL},
        {"forget", "check", "commit", NULL},
        {"release_duplicate", "verify", "check", "release", NULL},
    };
    if ((!strcmp(kind, "promote") || !strcmp(kind, "demote"))) {
        if (!strcmp(step, "recheck")) return "release";
        if (!strcmp(step, "release")) return "done";
    }
    for (size_t i = 0; i < OK_COUNTOF(seqs); i++) {
        if (strcmp(seqs[i][0], kind)) continue;
        for (int j = 1; seqs[i][j]; j++)
            if (!strcmp(seqs[i][j], step)) return seqs[i][j + 1];
    }
    return NULL;
}

/* Is the operation still wanted (STORAGE.md 7.4)? Only asked before its first step. */
static int still_wanted(const st_op *o, const st_asset *a) {
    const char *pk = st_asset_plan_kind(a);
    const char *k = o->kind;
    if (!strcmp(k, "promote") || !strcmp(k, "demote"))
        return !strcmp(pk, k) && !strcmp(a->want_tier, o->dst_root) && !strcmp(a->want_path, o->dst) &&
               !strcmp(a->tier, o->src_root) && !strcmp(a->stored_path, o->src);
    if (!strcmp(k, "move")) return !strcmp(pk, "move") && !strcmp(a->want_path, o->dst) && !strcmp(a->stored_path, o->src);
    if (!strcmp(k, "trash")) return !strcmp(pk, "trash") && !strcmp(a->stored_path, o->src);
    if (!strcmp(k, "sidecar_put")) {
        char *want = NULL;
        int ok = asprintf(&want, "%s.okp", a->stored_path) >= 0 && !strcmp(want, o->dst) && !a->trashed_at &&
                 a->meta_rev != a->sidecar_rev_stored && !strcmp(a->tier, o->dst_root);
        free(want);
        return ok;
    }
    if (!strcmp(k, "store")) return a->tier[0] == 0;
    return 1; /* repair kinds check their own preconditions */
}

static long long backoff_ms(long long attempts) {
    long long d = 5000;
    for (long long i = 1; i < attempts && d < 600000; i++) d *= 2;
    if (d > 600000) d = 600000;
    char r[5];
    st_random_hex(r, 2);
    long long j = (long long)(strtol(r, NULL, 16) % 4001) - 2000; /* ±20 % */
    return d + d * j / 10000;
}

static int retryable(int e) {
    return e == -EIO || e == -ENOTCONN || e == -ESTALE || e == -ETIMEDOUT || e == -ENOSPC || e == ST_E_SHORT ||
           e == -EAGAIN || e == -EBUSY || e == -EINTR;
}

static void record_error(st_state *st, const st_op *o, const step_res *r) {
    sb e;
    sb_init(&e);
    sb_puts(&e, "{\"error\":");
    sb_jstr(&e, r->code ? r->code : "io_error");
    sb_puts(&e, ",\"message\":");
    sb_jstr(&e, r->msg);
    sb_puts(&e, "}");
    char *ej = sb_take(&e);
    pthread_mutex_lock(&st->a->mu);
    if (r->err == ST_E_OFFLINE) {
        op_update_locked(st->a->db, o->id, "state = 'blocked', last_error = ?3", ej, NULL);
    } else if (retryable(r->err)) {
        char at[32];
        st_fmt_time(time(NULL) + (backoff_ms(o->attempts) + 999) / 1000, at);
        op_update_locked(st->a->db, o->id, "state = 'retrying', next_try_at = ?3, last_error = ?4", at, ej);
    } else {
        op_update_locked(st->a->db, o->id, "state = 'failed', next_try_at = NULL, last_error = ?3", ej, NULL);
    }
    pthread_mutex_unlock(&st->a->mu);
    free(ej);
}

/* Steps that change a file in a tier root (or its catalog row) run under a->tier_mu, so an
 * import never sees half of one (app.h "Tier files"). Copies and whole-file hashes (put, verify,
 * the repair checks) run without it and take it themselves for their final change. */
static int step_locks_tier(const char *kind, const char *step) {
    if (!strcmp(step, "local") || !strcmp(step, "verify") || !strcmp(step, "unpin") || !strcmp(step, "done") ||
        !strcmp(step, "check"))
        return 0;
    if (!strcmp(kind, "sidecar_put")) return !strcmp(step, "put") || !strcmp(step, "commit");
    return strcmp(step, "put") != 0;
}

/* The roots a row of each kind needs (every row this engine writes has a root exactly when it
 * has a path: insert_op_locked). Returns why a row cannot run, or NULL. A row that fails this is
 * never run: with an absent or unknown root no file step can be placed, and it would otherwise
 * come back "blocked" (root offline) with every root online and be picked again forever. */
static const char *op_shape_problem(const st_op *o) {
    /* need: 0 absent or present, 1 required; inbox: the side is the inbox (store's source) */
    int need_src = 0, need_dst = 0, src_inbox = 0;
    const char *k = o->kind;
    if (!strcmp(k, "store")) need_src = need_dst = src_inbox = 1;
    else if (!strcmp(k, "promote") || !strcmp(k, "demote") || !strcmp(k, "move") || !strcmp(k, "trash") ||
             !strcmp(k, "release_duplicate")) need_src = need_dst = 1;
    else if (!strcmp(k, "sidecar_put") || !strcmp(k, "restore")) need_dst = 1;
    else if (!strcmp(k, "forget") || !strcmp(k, "remove_part")) need_src = 1;
    else if (strcmp(k, "adopt")) return "unknown operation kind";
    for (int side = 0; side < 2; side++) {
        const char *root = side ? o->dst_root : o->src_root, *path = side ? o->dst : o->src;
        int need = side ? need_dst : need_src, inbox = !side && src_inbox;
        if (!root[0] && !path) {
            if (need) return side ? "the destination root or path is missing" : "the source root or path is missing";
            continue;
        }
        if (!root[0] || !path || !path[0]) return side ? "the destination has a path without a root or a root without a path"
                                                       : "the source has a path without a root or a root without a path";
        if (inbox ? strcmp(root, "inbox") != 0 : tier_index(root) < 0)
            return side ? "the destination root is not a tier root" : "the source root is not valid for this kind";
    }
    return NULL;
}

/* Runs one operation as far as it can go now. */
static void run_op(exctx *x, long long id) {
    st_state *st = x->st;
    sqlite3 *db = st->a->db;
    st_op o;
    st_asset a;
    int have_asset = 0;
    pthread_mutex_lock(&st->a->mu);
    int r = op_load_locked(db, id, &o);
    if (r) { pthread_mutex_unlock(&st->a->mu); return; }
    if (o.asset_id) {
        int ar = st_asset_load_locked(db, o.asset_id, &a);
        have_asset = ar == 0;
    }
    const char *bad = op_shape_problem(&o);
    if (bad) {
        /* fail closed: kept, visible in the ops list with its reason, never run (a retry fails again) */
        sb e;
        sb_init(&e);
        sb_puts(&e, "{\"error\":\"malformed_op\",\"message\":");
        sb_jstr(&e, bad);
        sb_puts(&e, "}");
        char *ej = sb_take(&e);
        op_update_locked(db, id, "state = 'failed', next_try_at = NULL, last_error = ?3", ej ? ej : "{\"error\":\"malformed_op\"}", NULL);
        pthread_mutex_unlock(&st->a->mu);
        fprintf(stderr, "storage: operation %lld (%s) is malformed: %s; failed, not run\n", id, o.kind, bad);
        free(ej);
        goto out;
    }
    const char *end = NULL;
    if (!have_asset && strcmp(o.kind, "remove_part")) end = "skipped"; /* the asset is gone */
    else if (have_asset && o.attempts == 0 && !strcmp(o.step, first_step(o.kind)) && !still_wanted(&o, &a)) end = "skipped";
    if (end) op_update_locked(db, id, "state = 'skipped', next_try_at = NULL", NULL, NULL);
    else op_update_locked(db, id, "state = 'running', attempts = attempts + 1, next_try_at = NULL", NULL, NULL);
    pthread_mutex_unlock(&st->a->mu);
    if (end) goto out;
    o.attempts++;
    st_asset empty;
    memset(&empty, 0, sizeof empty);
    for (int guard = 0; guard < 32; guard++) {
        char ran[24];
        snprintf(ran, sizeof ran, "%s", o.step);
        int locked = step_locks_tier(o.kind, o.step);
        if (locked) tier_lock(x);
        step_res sr = run_step(x, &o, have_asset ? &a : &empty);
        if (locked) tier_unlock(x);
        if (sr.kind == R_ERR) { record_error(st, &o, &sr); break; }
        if (sr.kind == R_PARK) break;
        if (sr.kind == R_DONE || sr.kind == R_SKIP) {
            pthread_mutex_lock(&st->a->mu);
            op_update_locked(db, id, sr.kind == R_DONE ? "state = 'done', next_try_at = NULL, last_error = NULL"
                                                       : "state = 'skipped', next_try_at = NULL", NULL, NULL);
            pthread_mutex_unlock(&st->a->mu);
            break;
        }
        /* R_NEXT: a step that committed itself already moved ops.step; otherwise advance */
        pthread_mutex_lock(&st->a->mu);
        st_op cur;
        int lr = op_load_locked(db, id, &cur);
        int ended = 0;
        if (!lr && !strcmp(cur.step, ran)) {
            const char *nx = next_step(o.kind, ran);
            if (!nx) {
                op_update_locked(db, id, "state = 'done', next_try_at = NULL, last_error = NULL", NULL, NULL);
                ended = 1;
            } else {
                op_update_locked(db, id, "step = ?3", nx, NULL);
                snprintf(o.step, sizeof o.step, "%s", nx);
            }
        } else if (!lr) {
            snprintf(o.step, sizeof o.step, "%s", cur.step);
        }
        if (!lr) {
            free(o.dst);
            o.dst = cur.dst;
            cur.dst = NULL;
            o.meta_rev = cur.meta_rev;
            if (strcmp(cur.state, "running")) ended = 1;
            op_free(&cur);
        }
        if (have_asset) {
            st_asset_free(&a);
            have_asset = st_asset_load_locked(db, o.asset_id, &a) == 0;
        }
        pthread_mutex_unlock(&st->a->mu);
        if (lr || ended) break;
    }
out:
    if (have_asset) st_asset_free(&a);
    op_free(&o);
}

static const char *const phase1 = "('local','mkdir','put','verify','commit','sidecar')";

/* Picks the next operation that can make progress now; 0 when none. *soon is set when a
 * retrying operation is due within 30 s. */
static long long next_runnable(exctx *x, int *soon) {
    sqlite3 *db = x->st->a->db;
    *soon = 0;
    time_t now = time(NULL);
    long long pick = 0;
    pthread_mutex_lock(&x->st->a->mu);
    sqlite3_stmt *s = NULL;
    /* While a restore's reconcile is needed only the operations of repair batches run (app.h);
     * the others stay queued until a clean verify clears it. */
    app_reconcile rr;
    int hold = st_reconcile_locked(db, &rr);
    if (sqlite3_prepare_v2(db, "SELECT id, kind, step, state, ifnull(batch_id,0), ifnull(src_root,''), ifnull(dst_root,''), "
                               "ifnull(next_try_at,'') FROM ops WHERE state IN ('queued','retrying','blocked') "
                               "AND (?1 = 0 OR batch_id IN (SELECT id FROM batches WHERE kind = 'repair')) ORDER BY id", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int(s, 1, hold);
        while (sqlite3_step(s) == SQLITE_ROW) {
            long long id = sqlite3_column_int64(s, 0);
            int stuck = 0;
            for (size_t i = 0; i < x->nstuck && !stuck; i++) stuck = x->stuck[i] == id;
            if (stuck) continue;
            const char *kind = (const char *)sqlite3_column_text(s, 1), *step = (const char *)sqlite3_column_text(s, 2);
            const char *state = (const char *)sqlite3_column_text(s, 3);
            long long batch = sqlite3_column_int64(s, 4);
            const char *sr = (const char *)sqlite3_column_text(s, 5), *dr = (const char *)sqlite3_column_text(s, 6);
            const char *nt = (const char *)sqlite3_column_text(s, 7);
            int need_online = 1;
            if (tier_index(sr) >= 0 && x->roots[tier_index(sr)].state != ST_ONLINE) need_online = 0;
            if (tier_index(dr) >= 0 && x->roots[tier_index(dr)].state != ST_ONLINE) need_online = 0;
            if (!need_online) continue; /* stays (or becomes, when it runs) blocked */
            if (!strcmp(state, "retrying")) {
                time_t t = st_parse_time(nt);
                if (t > now) {
                    if (t - now <= 30) *soon = 1;
                    continue;
                }
            }
            if ((!strcmp(kind, "promote") || !strcmp(kind, "demote")) &&
                (!strcmp(step, "recheck") || !strcmp(step, "release") || !strcmp(step, "done")) && batch) {
                sqlite3_stmt *c = NULL;
                char q[256];
                snprintf(q, sizeof q, "SELECT count(*) FROM ops WHERE batch_id = ? AND id <> ? AND kind IN ('promote','demote') "
                                      "AND state IN " LIVE " AND step IN %s", phase1);
                long long n = 1;
                if (sqlite3_prepare_v2(db, q, -1, &c, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(c, 1, batch);
                    sqlite3_bind_int64(c, 2, id);
                    if (sqlite3_step(c) == SQLITE_ROW) n = sqlite3_column_int64(c, 0);
                }
                sqlite3_finalize(c);
                if (n > 0) continue; /* the release phase waits for every copy of the batch */
            }
            pick = id;
            break;
        }
    }
    sqlite3_finalize(s);
    /* operations whose root is offline are recorded as blocked (nothing written, I8) */
    for (int i = 0; i < 2; i++) {
        if (x->roots[i].state == ST_ONLINE) continue;
        sqlite3_stmt *u = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE ops SET state = 'blocked', updated_at = ?2 WHERE state IN ('queued','retrying') "
                                   "AND (src_root = ?1 OR dst_root = ?1)", -1, &u, NULL) == SQLITE_OK) {
            char ts[32];
            st_fmt_time(now, ts);
            sqlite3_bind_text(u, 1, i ? "picked" : "working", -1, SQLITE_STATIC);
            sqlite3_bind_text(u, 2, ts, -1, SQLITE_TRANSIENT);
            sqlite3_step(u);
        }
        sqlite3_finalize(u);
    }
    pthread_mutex_unlock(&x->st->a->mu);
    return pick;
}

static void batch_summary_locked(sqlite3 *db, long long batch, sb *b, long long *total, long long *ended) {
    sqlite3_stmt *s = NULL;
    long long c[8] = {0}, bytes = 0, all = 0;
    sb_printf(b, "{\"batch_id\":%lld", batch);
    sb by;
    sb_init(&by);
    sb_puts(&by, "{");
    int nk = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind, state, count(*), ifnull(sum(CASE WHEN state = 'done' THEN bytes ELSE 0 END),0) "
                               "FROM ops WHERE batch_id = ? GROUP BY kind, state ORDER BY kind", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, batch);
        char last[24] = "";
        long long kd = 0, kf = 0;
        while (sqlite3_step(s) == SQLITE_ROW) {
            const char *k = (const char *)sqlite3_column_text(s, 0), *state = (const char *)sqlite3_column_text(s, 1);
            long long n = sqlite3_column_int64(s, 2);
            if (strcmp(k, last)) {
                if (last[0]) sb_printf(&by, "%s\"%s\":{\"done\":%lld,\"failed\":%lld}", nk++ ? "," : "", last, kd, kf);
                snprintf(last, sizeof last, "%s", k);
                kd = kf = 0;
            }
            for (int i = 0; op_states[i]; i++)
                if (!strcmp(op_states[i], state)) c[i] += n;
            if (!strcmp(state, "done")) kd += n;
            if (!strcmp(state, "failed")) kf += n;
            bytes += sqlite3_column_int64(s, 3);
            all += n;
        }
        if (last[0]) sb_printf(&by, "%s\"%s\":{\"done\":%lld,\"failed\":%lld}", nk ? "," : "", last, kd, kf);
    }
    sqlite3_finalize(s);
    sb_puts(&by, "}");
    char *bys = sb_take(&by);
    sb_printf(b, ",\"ops\":%lld,\"done\":%lld,\"failed\":%lld,\"blocked\":%lld,\"skipped\":%lld,\"retrying\":%lld,"
                 "\"cancelled\":%lld,\"bytes\":%lld,\"by_kind\":%s}",
              all, c[4], c[5], c[3], c[6], c[2], c[7], bytes, bys ? bys : "{}");
    free(bys);
    if (total) *total = all;
    if (ended) *ended = c[4] + c[5] + c[6] + c[7];
}

/* Records a batch's summary; closes it when none of its operations is live. */
static void settle_batch(st_state *st, long long batch, ok_job *job) {
    sqlite3 *db = st->a->db;
    pthread_mutex_lock(&st->a->mu);
    sb b;
    sb_init(&b);
    long long total = 0, ended = 0;
    batch_summary_locked(db, batch, &b, &total, &ended);
    char *sum = sb_take(&b);
    int ok;
    long long live = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE batch_id = ? AND state IN " LIVE, batch, &ok);
    sqlite3_stmt *s = NULL;
    const char *sql = ok && live == 0 ? "UPDATE batches SET summary = ?2, finished_at = ifnull(finished_at, ?3) WHERE id = ?1"
                                      : "UPDATE batches SET summary = ?2 WHERE id = ?1";
    if (sum && sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK) {
        char now[32];
        st_fmt_time(time(NULL), now);
        sqlite3_bind_int64(s, 1, batch);
        sqlite3_bind_text(s, 2, sum, -1, SQLITE_STATIC);
        if (sqlite3_bind_parameter_count(s) >= 3) sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
        sqlite3_step(s);
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    if (job && sum) {
        /* the final message carries the summary; OkCore keeps 255 bytes of it, so by_kind is
         * left out (with "truncated":true) when the whole summary does not fit */
        char msg[512];
        snprintf(msg, sizeof msg, "result %s", sum);
        char *bk = strlen(msg) > 255 ? strstr(msg, ",\"by_kind\":") : NULL;
        if (bk) snprintf(bk, sizeof msg - (size_t)(bk - msg), ",\"truncated\":true}");
        ok_job_progress(job, (unsigned)ended, (unsigned)total, strlen(msg) <= 255 ? msg : "batch ended");
    }
    free(sum);
}

static void settle_open_batches(st_state *st) {
    long long ids[64];
    int n = 0;
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(st->a->db, "SELECT b.id FROM batches b WHERE b.finished_at IS NULL AND NOT EXISTS "
                                      "(SELECT 1 FROM ops o WHERE o.batch_id = b.id AND o.state IN " LIVE ") LIMIT 64", -1, &s, NULL) == SQLITE_OK)
        while (n < 64 && sqlite3_step(s) == SQLITE_ROW) ids[n++] = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    for (int i = 0; i < n; i++) settle_batch(st, ids[i], NULL);
}

static void cancel_batch(st_state *st, long long batch) {
    /* only operations that have not started are cancelled; started ones finish (7.4, 8) */
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(st->a->db, "UPDATE ops SET state = 'cancelled', updated_at = ?2 WHERE batch_id = ?1 "
                                      "AND state IN ('queued','retrying','blocked') AND attempts = 0", -1, &s, NULL) == SQLITE_OK) {
        char now[32];
        st_fmt_time(time(NULL), now);
        sqlite3_bind_int64(s, 1, batch);
        sqlite3_bind_text(s, 2, now, -1, SQLITE_TRANSIENT);
        sqlite3_step(s);
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
}

/* The executor: runs every operation that can progress until none can (batch: the job's own
 * batch is reported and settled; 0 for the background runner). */
/* An operation that ended blocked (root offline) while both of its tier roots were online cannot
 * progress in this run: it is not picked again, so the loop always ends. */
static void note_stuck(exctx *x, long long id) {
    sqlite3 *db = x->st->a->db;
    pthread_mutex_lock(&x->st->a->mu);
    sqlite3_stmt *s = NULL;
    int stuck = 0;
    if (sqlite3_prepare_v2(db, "SELECT ifnull(src_root,''), ifnull(dst_root,'') FROM ops WHERE id = ? AND state = 'blocked'",
                           -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, id);
        if (sqlite3_step(s) == SQLITE_ROW) {
            stuck = 1;
            for (int c = 0; c < 2; c++) {
                int t = tier_index((const char *)sqlite3_column_text(s, c));
                if (t >= 0 && x->roots[t].state != ST_ONLINE) stuck = 0;
            }
        }
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&x->st->a->mu);
    if (!stuck) return;
    if (x->nstuck == x->capstuck) {
        size_t cap = x->capstuck ? x->capstuck * 2 : 8;
        long long *n = realloc(x->stuck, cap * sizeof *n);
        if (!n) return;
        x->stuck = n;
        x->capstuck = cap;
    }
    x->stuck[x->nstuck++] = id;
    fprintf(stderr, "storage: operation %lld is blocked with its roots online; not retried in this run\n", id);
}

static int execute(st_state *st, ok_job *job, long long batch) {
    pthread_mutex_lock(&st->exec);
    if (batch) {
        pthread_mutex_lock(&st->mu);
        st->current_batch = batch;
        pthread_mutex_unlock(&st->mu);
    }
    exctx x;
    memset(&x, 0, sizeof x);
    /* No root is open yet: fd 0 after the memset would make the first st_root_close close
     * whatever descriptor 0 is at that moment (stdin, or a client socket once stdin is gone). */
    for (int i = 0; i < 2; i++) x.roots[i].fd = -1;
    x.st = st;
    x.job = job;
    x.inboxfd = st_sub_dir(st, "inbox", 0);
    x.cachefd = st_sub_dir(st, "cache", 0);
    int cancelled = 0;
    for (int pass = 0;; pass++) {
        if (job && !cancelled && ok_job_cancelled(job)) {
            cancelled = 1;
            if (batch) cancel_batch(st, batch);
        }
        /* a cancelled runner (a stop of the daemon) ends between operations: the rest stay queued */
        if (cancelled && !batch) break;
        for (int i = 0; i < 2; i++) st_root_close(&x.roots[i]);
        load_tiers(st, x.roots);
        pthread_mutex_lock(&st->a->mu);
        st_settings_locked(st->a->db, &x.set);
        pthread_mutex_unlock(&st->a->mu);
        int soon = 0;
        long long id = next_runnable(&x, &soon);
        if (!id) {
            if (soon && !cancelled) {
                for (int i = 0; i < 10 && !(job && ok_job_cancelled(job)); i++) usleep(100000);
                continue;
            }
            break;
        }
        run_op(&x, id);
        note_stuck(&x, id);
        if (job && batch && pass % 8 == 0) settle_batch(st, batch, job);
    }
    free(x.stuck);
    for (int i = 0; i < 2; i++) st_root_close(&x.roots[i]);
    if (x.inboxfd >= 0) close(x.inboxfd);
    if (x.cachefd >= 0) close(x.cachefd);
    if (batch) settle_batch(st, batch, job);
    settle_open_batches(st);
    if (batch) {
        pthread_mutex_lock(&st->mu);
        if (st->current_batch == batch) st->current_batch = 0;
        pthread_mutex_unlock(&st->mu);
    }
    pthread_mutex_unlock(&st->exec);
    return 0;
}

static int apply_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    execute(ja->st, job, ja->batch_id);
    /* blocked and retrying operations continue outside the job (API.md 8.3) */
    if (st_live_runnable(ja->st) > 0) storage_kick(ja->st->a);
    return 0;
}

static int runner_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
#ifdef APP_TEST_HOOKS
    /* Tests only (the hooks build): OKPHOTOS_TEST_RUNNER_HOLD=PATH keeps a storage_ops job
     * running, before it touches anything, while PATH exists (at most 60 s; a cancel ends it). */
    const char *hold = getenv("OKPHOTOS_TEST_RUNNER_HOLD");
    for (int i = 0; hold && *hold && i < 3000 && access(hold, F_OK) == 0 && !ok_job_cancelled(job); i++) usleep(20000);
#endif
    return execute(ja->st, job, 0);
}

int st_live_runnable(st_state *st) {
    /* blocked operations resume when their roots are back: checked now, not in the background */
    st_root r[2];
    load_tiers(st, r);
    int on[2] = {r[0].state == ST_ONLINE, r[1].state == ST_ONLINE};
    st_root_close(&r[0]);
    st_root_close(&r[1]);
    pthread_mutex_lock(&st->a->mu);
    int ok;
    char now[32];
    st_fmt_time(time(NULL), now);
    long long n = 0;
    sqlite3_stmt *s = NULL;
    app_reconcile rr;
    int hold = st_reconcile_locked(st->a->db, &rr);
    ok = sqlite3_prepare_v2(st->a->db, "SELECT count(*) FROM ops WHERE (state = 'queued' OR (state = 'retrying' AND "
                                       "ifnull(next_try_at,'') <= ?1) OR state = 'blocked') "
                                       "AND (ifnull(src_root,'') NOT IN ('working','picked') OR src_root = ?2 OR src_root = ?3) "
                                       "AND (ifnull(dst_root,'') NOT IN ('working','picked') OR dst_root = ?2 OR dst_root = ?3) "
                                       "AND (?4 = 0 OR batch_id IN (SELECT id FROM batches WHERE kind = 'repair'))",
                            -1, &s, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int(s, 4, hold);
        sqlite3_bind_text(s, 1, now, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, on[0] ? "working" : "-", -1, SQLITE_STATIC);
        sqlite3_bind_text(s, 3, on[1] ? "picked" : "-", -1, SQLITE_STATIC);
        ok = sqlite3_step(s) == SQLITE_ROW;
        if (ok) n = sqlite3_column_int64(s, 0);
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    return ok ? n > 0 : -1;
}

long long storage_kick(app *a) {
    st_state *st = st_get(a);
    if (!st || !a->jobs) return -1;
    pthread_mutex_lock(&st->mu);
    int usable = !st->unusable[0];
    pthread_mutex_unlock(&st->mu);
    if (!usable) return -1;
    long long busy = 0;
    unsigned tok = st_slot_take(st, 1, "storage_ops", &busy);
    if (!tok) return busy;
    st_jobarg *ja = calloc(1, sizeof *ja);
    if (!ja) { st_slot_release(st, 1, tok); return -1; }
    ja->st = st;
    ja->token = tok;
    ja->slot = 1;
    long long id = app_jobs_submit(a->jobs, "storage_ops", runner_fn, ja, st_jobarg_destroy);
    if (id <= 0) {
        free(ja);
        st_slot_release(st, 1, tok);
        return -1;
    }
    st_slot_set_job(st, 1, tok, id);
    return id;
}

/* The hand-off of import (doc.go "The hand-off of import"): queues the store operation of an
 * asset whose verified copy is ROOT/inbox/<import_id>/<sha>.<ext>; idempotent per asset. Call
 * with a->mu held (inside the importer's transaction is fine), then storage_kick after commit. */
int storage_queue_store_locked(app *a, long long asset_id) {
    sqlite3 *db = a->db;
    int ok;
    long long have = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE asset_id = ? AND kind = 'store'", asset_id, &ok);
    if (!ok) return -1;
    if (have) return 0;
    st_asset as;
    if (st_asset_load_locked(db, asset_id, &as)) return -1;
    int rc = -1;
    if (!as.tier[0] && !as.copy_of && as.import_id && st_rel_ok(as.import_id, 0) && st_rel_ok(as.want_path, 0)) {
        char ext[16], now[32];
        st_ext_of(as.name, ext);
        st_fmt_time(time(NULL), now);
        st_item it;
        memset(&it, 0, sizeof it);
        it.asset_id = asset_id;
        snprintf(it.kind, sizeof it.kind, "store");
        snprintf(it.src_root, sizeof it.src_root, "inbox");
        snprintf(it.dst_root, sizeof it.dst_root, "working");
        it.size = as.size;
        if (asprintf(&it.src, "%s/%s.%s", as.import_id, as.shahex, ext) >= 0) {
            it.dst = as.want_path;
            rc = insert_op_locked(db, 0, &it, now, NULL);
            free(it.src);
        }
    }
    st_asset_free(&as);
    return rc;
}

/* ---- ops listing and retry ----------------------------------------------------------------- */

static int list_ok(const char *v, const char *const *allowed, char *sqlin, size_t cap) {
    size_t n = 0;
    sqlin[n++] = '(';
    const char *s = v;
    int count = 0;
    while (*s) {
        const char *e = strchr(s, ',');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        int ok = 0;
        for (int i = 0; allowed[i]; i++)
            if (strlen(allowed[i]) == k && !strncmp(allowed[i], s, k)) { ok = 1; break; }
        if (!ok || n + k + 4 >= cap) return 0;
        if (count++) sqlin[n++] = ',';
        sqlin[n++] = '\'';
        memcpy(sqlin + n, s, k);
        n += k;
        sqlin[n++] = '\'';
        s += k;
        if (*s == ',') s++;
    }
    sqlin[n++] = ')';
    sqlin[n] = 0;
    return count > 0;
}

int st_h_ops(st_state *st, const ok_request *req, ok_response *res) {
    static const char *const q[] = {"state", "kind", "batch", "asset", "after", "limit", NULL};
    if (st_check_query(req, res, q)) return 0;
    char states[256] = "", kinds[512] = "", v[256];
    int pr = ok_req_param(req, "state", v, sizeof v, NULL);
    if (pr == OK_PARAM_OK) { if (!list_ok(v, op_states, states, sizeof states)) return st_bad(res, "state", "unknown state"); }
    else if (pr != OK_PARAM_MISSING) return st_bad(res, "state", "unknown state");
    pr = ok_req_param(req, "kind", v, sizeof v, NULL);
    if (pr == OK_PARAM_OK) { if (!list_ok(v, op_kinds, kinds, sizeof kinds)) return st_bad(res, "kind", "unknown kind"); }
    else if (pr != OK_PARAM_MISSING) return st_bad(res, "kind", "unknown kind");
    long long nums[3] = {0, 0, 0};
    static const char *const nn[3] = {"batch", "asset", "after"};
    for (int i = 0; i < 3; i++) {
        pr = ok_req_param(req, nn[i], v, sizeof v, NULL);
        if (pr == OK_PARAM_MISSING) continue;
        char *e;
        errno = 0;
        long long x = pr == OK_PARAM_OK ? strtoll(v, &e, 10) : 0;
        if (pr != OK_PARAM_OK || errno || *e || x <= 0 || !v[0]) {
            char m[80];
            snprintf(m, sizeof m, i == 2 ? "after must be a cursor from a previous page" : "%s must be a positive integer", nn[i]);
            return st_bad(res, nn[i], m);
        }
        nums[i] = x;
    }
    long long limit = 200;
    pr = ok_req_param(req, "limit", v, sizeof v, NULL);
    if (pr == OK_PARAM_OK) {
        char *e;
        errno = 0;
        limit = strtoll(v, &e, 10);
        if (errno || *e || limit < 1 || limit > 1000 || !v[0]) return st_bad(res, "limit", "limit must be 1 to 1000");
    } else if (pr != OK_PARAM_MISSING) return st_bad(res, "limit", "limit must be 1 to 1000");
    sb sql;
    sb_init(&sql);
    sb_puts(&sql, "SELECT o.id, o.batch_id, o.kind, o.asset_id, a.name, o.src_root, o.src, o.dst_root, o.dst, o.step, o.state, "
                  "o.attempts, o.next_try_at, o.last_error, o.bytes, o.updated_at FROM ops o LEFT JOIN assets a ON a.id = o.asset_id WHERE 1");
    if (states[0]) sb_printf(&sql, " AND o.state IN %s", states);
    if (kinds[0]) sb_printf(&sql, " AND o.kind IN %s", kinds);
    if (nums[0]) sb_printf(&sql, " AND o.batch_id = %lld", nums[0]);
    if (nums[1]) sb_printf(&sql, " AND o.asset_id = %lld", nums[1]);
    if (nums[2]) sb_printf(&sql, " AND o.id < %lld", nums[2]);
    sb_printf(&sql, " ORDER BY o.id DESC LIMIT %lld", limit + 1);
    char *sqls = sb_take(&sql);
    if (!sqls) return st_internal(res, "oom");
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"items\":[");
    int err = 0;
    long long n = 0, last = 0;
    int more = 0;
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(st->a->db, sqls, -1, &s, NULL) != SQLITE_OK) err = 1;
    while (!err) {
        int rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) { err = 1; break; }
        if (n == limit) { more = 1; break; }
        if (n++) sb_puts(&b, ",");
        last = sqlite3_column_int64(s, 0);
        sb_printf(&b, "{\"id\":%lld,\"batch_id\":", last);
        if (sqlite3_column_type(s, 1) == SQLITE_NULL) sb_puts(&b, "null");
        else sb_printf(&b, "%lld", (long long)sqlite3_column_int64(s, 1));
        sb_printf(&b, ",\"kind\":\"%s\",\"asset_id\":", sqlite3_column_text(s, 2));
        if (sqlite3_column_type(s, 3) == SQLITE_NULL) sb_puts(&b, "null");
        else sb_printf(&b, "%lld", (long long)sqlite3_column_int64(s, 3));
        sb_puts(&b, ",\"name\":");
        sb_jstr(&b, (const char *)sqlite3_column_text(s, 4));
        sb_puts(&b, ",\"src\":");
        put_loc(&b, (const char *)sqlite3_column_text(s, 5), (const char *)sqlite3_column_text(s, 6));
        sb_puts(&b, ",\"dst\":");
        put_loc(&b, (const char *)sqlite3_column_text(s, 7), (const char *)sqlite3_column_text(s, 8));
        sb_printf(&b, ",\"step\":\"%s\",\"state\":\"%s\",\"attempts\":%lld,\"next_try_at\":", sqlite3_column_text(s, 9),
                  sqlite3_column_text(s, 10), (long long)sqlite3_column_int64(s, 11));
        sb_jstr(&b, (const char *)sqlite3_column_text(s, 12));
        const char *le = (const char *)sqlite3_column_text(s, 13);
        sj *lej = le ? sj_parse(le, strlen(le)) : NULL;
        sb_puts(&b, ",\"last_error\":");
        sb_puts(&b, lej ? le : "null");
        sj_free(lej);
        sb_printf(&b, ",\"bytes\":%lld,\"updated_at\":", (long long)sqlite3_column_int64(s, 14));
        sb_jstr(&b, (const char *)sqlite3_column_text(s, 15));
        sb_puts(&b, "}");
    }
    sqlite3_finalize(s);
    long long c[5];
    static const char *const cs[5] = {"queued", "running", "retrying", "blocked", "failed"};
    for (int i = 0; i < 5 && !err; i++) {
        sqlite3_stmt *t = NULL;
        c[i] = 0;
        if (sqlite3_prepare_v2(st->a->db, "SELECT count(*) FROM ops WHERE state = ?", -1, &t, NULL) == SQLITE_OK) {
            sqlite3_bind_text(t, 1, cs[i], -1, SQLITE_STATIC);
            if (sqlite3_step(t) == SQLITE_ROW) c[i] = sqlite3_column_int64(t, 0);
            else err = 1;
        } else err = 1;
        sqlite3_finalize(t);
    }
    pthread_mutex_unlock(&st->a->mu);
    free(sqls);
    if (err) { sb_free(&b); return st_internal(res, "ops query"); }
    sb_puts(&b, "],\"next\":");
    if (more) sb_printf(&b, "\"%lld\"", last);
    else sb_puts(&b, "null");
    sb_printf(&b, ",\"counts\":{\"queued\":%lld,\"running\":%lld,\"retrying\":%lld,\"blocked\":%lld,\"failed\":%lld}}", c[0], c[1], c[2], c[3], c[4]);
    if (st_live_runnable(st) > 0) storage_kick(st->a);
    return st_send(res, 200, &b);
}

int st_h_ops_retry(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"ids", "all_failed", NULL};
    const char *bad = NULL;
    const sj *ids = sj_get(b, "ids"), *all = sj_get(b, "all_failed");
    int rc = 0;
    if (!sj_has_only(b, keys, &bad)) { rc = st_bad(res, bad, "unknown field"); goto out; }
    int allf = all && all->t == SJ_BOOL && all->b;
    if (all && all->t != SJ_BOOL) { rc = st_bad(res, "all_failed", "all_failed must be a boolean"); goto out; }
    if (ids && (ids->t != SJ_ARR || ids->n > 10000)) { rc = st_bad(res, "ids", "ids must be a list of operation ids"); goto out; }
    if (ids)
        for (size_t i = 0; i < ids->n; i++)
            if (ids->v[i].t != SJ_NUM || !ids->v[i].is_int || ids->v[i].i <= 0) { rc = st_bad(res, "ids", "ids must be positive integers"); goto out; }
    if (!allf && (!ids || !ids->n)) { rc = st_bad(res, "ids", "ids or all_failed is required"); goto out; }
    {
        app_reconcile rr;
        pthread_mutex_lock(&st->a->mu);
        int hold = st_reconcile_locked(st->a->db, &rr);
        pthread_mutex_unlock(&st->a->mu);
        if (hold) { rc = st_reconcile_held(res, "retrying operations"); goto out; }
    }
    sqlite3 *db = st->a->db;
    char now[32];
    st_fmt_time(time(NULL), now);
    long long retried = 0;
    pthread_mutex_lock(&st->a->mu);
    int err = st_begin_locked(db);
    sb conflict;
    sb_init(&conflict);
    int nconf = 0, notfound = 0;
    for (size_t i = 0; !err && ids && i < ids->n; i++) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT state FROM ops WHERE id = ?", -1, &s, NULL) != SQLITE_OK) { err = 1; break; }
        sqlite3_bind_int64(s, 1, ids->v[i].i);
        int r2 = sqlite3_step(s);
        if (r2 == SQLITE_DONE) notfound = 1;
        else if (r2 == SQLITE_ROW && strcmp((const char *)sqlite3_column_text(s, 0), "failed"))
            sb_printf(&conflict, "%s%lld", nconf++ ? "," : "", ids->v[i].i);
        else if (r2 != SQLITE_ROW) err = 1;
        sqlite3_finalize(s);
    }
    if (!err && !notfound && !nconf) {
        sqlite3_stmt *s = NULL;
        const char *sql = "UPDATE ops SET state = 'queued', next_try_at = NULL, last_error = NULL, updated_at = ?2 "
                          "WHERE id = ?1 AND state = 'failed'";
        if (allf) sql = "UPDATE ops SET state = 'queued', next_try_at = NULL, last_error = NULL, updated_at = ?2 WHERE state = 'failed' AND ?1 = ?1";
        if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) err = 1;
        size_t loops = allf ? 1 : ids->n;
        for (size_t i = 0; !err && i < loops; i++) {
            sqlite3_reset(s);
            sqlite3_bind_int64(s, 1, allf ? 0 : ids->v[i].i);
            sqlite3_bind_text(s, 2, now, -1, SQLITE_STATIC);
            if (sqlite3_step(s) != SQLITE_DONE) err = 1;
            retried += sqlite3_changes(db);
        }
        sqlite3_finalize(s);
        /* a retried operation reopens its batch */
        if (!err && st_exec_locked(db, "UPDATE batches SET finished_at = NULL WHERE finished_at IS NOT NULL AND EXISTS "
                                       "(SELECT 1 FROM ops o WHERE o.batch_id = batches.id AND o.state = 'queued')")) err = 1;
    }
    if (err || notfound || nconf) st_rollback_locked(db);
    else if (st_commit_locked(db)) err = 1;
    pthread_mutex_unlock(&st->a->mu);
    if (err) rc = st_internal(res, "retry");
    else if (notfound) rc = st_err(res, 404, "op_not_found", "unknown operation", NULL);
    else if (nconf) {
        char *c = sb_take(&conflict);
        char *extra = NULL;
        if (asprintf(&extra, "\"ids\":[%s]", c ? c : "") < 0) extra = NULL;
        rc = st_err(res, 409, "conflict", "only failed operations can be retried", extra ? extra : "");
        free(extra);
        free(c);
    } else {
        char o[64];
        snprintf(o, sizeof o, "{\"retried\":%lld}", retried);
        rc = app_json(res, 200, o) < 0 ? -1 : 0;
        if (retried) storage_kick(st->a);
    }
    sb_free(&conflict);
out:
    sj_free(b);
    return rc;
}

/* ---- empty trash (STORAGE.md 8.4) ---------------------------------------------------------- */

typedef struct trash_walk { app *a; int fd; long long files, bytes; ok_job *job; int err; } trash_walk;

static int trash_rm(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    trash_walk *t = user;
    if (t->job && ok_job_cancelled(t->job)) return ST_E_CANCEL;
    pthread_mutex_lock(&t->a->tier_mu);
    int r = st_remove(t->fd, rel);
    pthread_mutex_unlock(&t->a->tier_mu);
    if (r) { t->err = r; return 0; }
    t->files++;
    t->bytes += size;
    return 0;
}

static int trash_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    st_state *st = ja->st;
    pthread_mutex_lock(&st->exec);
    long long files = 0, bytes = 0, assets = 0;
    int failed = 0;
    for (int i = 0; i < 2; i++) {
        st_root r;
        st_root_load(st, i ? "picked" : "working", &r);
        if (r.state != ST_ONLINE) { st_root_close(&r); continue; } /* skipped: its assets stay */
        trash_walk t = {st->a, r.fd, 0, 0, job, 0};
        int64_t sz;
        int w = 0;
        int dfd = st_open_dir(r.fd, ST_TRASH_DIR);
        if (dfd >= 0) {
            close(dfd);
            w = st_walk(r.fd, ST_TRASH_DIR, 0, trash_rm, NULL, &t);
        }
        files += t.files;
        bytes += t.bytes;
        if (w == ST_E_CANCEL) { st_root_close(&r); failed = 2; break; }
        if (w || t.err) failed = 1;
        /* catalog rows of trashed assets whose trash operation committed and whose file is gone */
        sqlite3 *db = st->a->db;
        long long *ids = NULL;
        char **paths = NULL;
        size_t n = 0;
        pthread_mutex_lock(&st->a->mu);
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id, stored_path FROM assets WHERE trashed_at IS NOT NULL AND tier = ? AND live_ops = 0 "
                                   "AND substr(stored_path, 1, 16) = '.okphotos/trash/' AND copy_of IS NULL", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, r.role, -1, SQLITE_STATIC);
            while (sqlite3_step(s) == SQLITE_ROW) {
                long long *ni = realloc(ids, (n + 1) * sizeof *ni);
                char **np = realloc(paths, (n + 1) * sizeof *np);
                if (ni) ids = ni;
                if (np) paths = np;
                if (!ni || !np) break;
                ids[n] = sqlite3_column_int64(s, 0);
                paths[n] = st_col_dup(s, 1);
                n++;
            }
        }
        sqlite3_finalize(s);
        pthread_mutex_unlock(&st->a->mu);
        for (size_t k = 0; k < n; k++) {
            if (!paths[k]) continue;
            pthread_mutex_lock(&st->a->tier_mu);
            int sr = st_stat(r.fd, paths[k], &sz, NULL);
            if (sr == -ENOENT) { /* only a file that is really gone lets its row go */
                pthread_mutex_lock(&st->a->mu);
                int e = st_begin_locked(db);
                if (!e) e = st_asset_delete_locked(db, ids[k]);
                if (e) st_rollback_locked(db);
                else if (!st_commit_locked(db)) assets++;
                pthread_mutex_unlock(&st->a->mu);
            } else if (sr) {
                failed = failed ? failed : 1; /* cannot tell: the row stays */
            }
            pthread_mutex_unlock(&st->a->tier_mu);
        }
        for (size_t k = 0; k < n; k++) free(paths[k]);
        free(paths);
        free(ids);
        st_root_close(&r);
    }
    pthread_mutex_unlock(&st->exec);
    char msg[160];
    snprintf(msg, sizeof msg, "result {\"files\":%lld,\"assets\":%lld,\"bytes\":%lld}%s", files, assets, bytes,
             failed == 2 ? " (cancelled)" : failed ? " (some files could not be removed)" : "");
    ok_job_progress(job, 1, 1, msg);
    fprintf(stderr, "storage: trash_empty: %s\n", msg);
    return failed ? -1 : 0;
}

static int trash_held(st_state *st) {
    app_reconcile rr;
    pthread_mutex_lock(&st->a->mu);
    int hold = st_reconcile_locked(st->a->db, &rr);
    pthread_mutex_unlock(&st->a->mu);
    return hold;
}

int st_h_trash_empty(st_state *st, const ok_request *req, ok_response *res) {
    if (st_check_query(req, res, NULL)) return 0;
    sj *b;
    if (st_body(req, res, &b)) return 0;
    static const char *const keys[] = {"confirm", NULL};
    const char *bad = NULL;
    const sj *c = sj_get(b, "confirm");
    int rc;
    if (!sj_has_only(b, keys, &bad)) rc = st_bad(res, bad, "unknown field");
    else if (!c || c->t != SJ_BOOL || !c->b) rc = st_bad(res, "confirm", "emptying the trash needs \"confirm\": true");
    else if (trash_held(st)) rc = st_reconcile_held(res, "emptying the trash");
    else {
        long long busy = 0;
        unsigned tok = st_slot_take(st, 0, "trash_empty", &busy);
        if (!tok) {
            char extra[64], jid[32];
            st_job_id(busy, jid);
            snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", jid);
            rc = st_err(res, 409, "job_running", "a storage job is already running", extra);
        } else {
            st_jobarg *ja = calloc(1, sizeof *ja);
            long long id = 0;
            if (ja) {
                ja->st = st;
                ja->token = tok;
                ja->slot = 0;
                id = app_jobs_submit(st->a->jobs, "trash_empty", trash_fn, ja, st_jobarg_destroy);
            }
            if (id <= 0) {
                free(ja);
                st_slot_release(st, 0, tok);
                rc = st_internal(res, "trash_empty: the job could not be started");
            } else {
                st_slot_set_job(st, 0, tok, id);
                char o[64], jid[32];
                st_job_id(id, jid);
                snprintf(o, sizeof o, "{\"job_id\":\"%s\"}", jid);
                rc = app_json(res, 202, o) < 0 ? -1 : 0;
            }
        }
    }
    sj_free(b);
    return rc;
}

/* ---- recovery (internal/storage/recover.go) ------------------------------------------------ */

int st_recover_ops(st_state *st, char *msg, size_t cap) {
    sqlite3 *db = st->a->db;
    msg[0] = 0;
    char now[32];
    st_fmt_time(time(NULL), now);
    pthread_mutex_lock(&st->a->mu);
    int err = st_begin_locked(db);
    long long interrupted = 0, stores = 0, live = 0;
    if (!err) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE ops SET state = 'queued', updated_at = ? WHERE state = 'running'", -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, now, -1, SQLITE_STATIC);
            if (sqlite3_step(s) != SQLITE_DONE) err = 1;
            interrupted = sqlite3_changes(db);
        } else err = 1;
        sqlite3_finalize(s);
    }
    /* After a restore (app.h) no store is queued from the restored catalog: the inbox it
     * describes is the snapshot's, not today's. */
    app_reconcile rr;
    int hold = !err && st_reconcile_locked(db, &rr);
    if (!err && !hold) {
        long long ids[512];
        int n = 0;
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT a.id FROM assets a WHERE a.copy_of IS NULL AND a.tier = '' AND a.live_ops = 0 "
                                   "AND a.import_id IS NOT NULL AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.asset_id = a.id "
                                   "AND o.kind = 'store' AND o.state = 'failed') ORDER BY a.id LIMIT 512", -1, &s, NULL) == SQLITE_OK) {
            while (n < 512 && sqlite3_step(s) == SQLITE_ROW) ids[n++] = sqlite3_column_int64(s, 0);
        } else err = 1;
        sqlite3_finalize(s);
        for (int i = 0; i < n && !err; i++) {
            int ok;
            long long before = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE asset_id = ? AND kind = 'store'", ids[i], &ok);
            if (storage_queue_store_locked(st->a, ids[i]) == 0 && ok && before == 0) stores++;
        }
    }
    /* a verify that died: a deep one resumes from its cursor next time, a quick one is failed */
    if (!err && st_exec_locked(db, "UPDATE verify_runs SET state = CASE depth WHEN 'deep' THEN 'paused' ELSE 'failed' END "
                                   "WHERE state = 'running'")) err = 1;
    if (!err) {
        int ok;
        live = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE state IN " LIVE, 0, &ok);
    }
    if (err) st_rollback_locked(db);
    else err = st_commit_locked(db);
    pthread_mutex_unlock(&st->a->mu);
    if (err) {
        snprintf(msg, cap, "catalog transaction failed");
        return -1;
    }
    settle_open_batches(st);
    if (interrupted + live + stores)
        snprintf(msg, cap, "%lld operations resume (%lld were in flight), %lld store operations created", live, interrupted, stores);
    return 0;
}
