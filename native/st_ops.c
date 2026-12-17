/* st_ops.c - plan (STORAGE.md 7.3), apply (7.4), the operation state machines (section 8 and
 * 8.7) with the replay rule, ops listing and retry, empty trash, and the startup recovery.
 * The ops table is the journal: every step's effect is checked before it is redone, and every
 * commit point is one catalog transaction. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_internal.h"
#include "st_adopt.h"
#include "od_client.h"
#include "policy.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <time.h>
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

/* ---- the Op object (docs/API.md 8.4, storage Op) ---------------------------------------------- */

#define OP_COLS "o.id, o.batch_id, o.kind, o.asset_id, ifnull(a.name, ''), o.src_root, o.src, o.dst_root, o.dst, o.step, " \
                "o.state, o.attempts, o.next_try_at, o.last_error, o.bytes, o.updated_at"

/* One row of SELECT OP_COLS as the Op object (name "" without an asset, as Go's opCols). */
static void op_row_json(sb *b, sqlite3_stmt *s) {
    sb_printf(b, "{\"id\":%lld,\"batch_id\":", (long long)sqlite3_column_int64(s, 0));
    if (sqlite3_column_type(s, 1) == SQLITE_NULL) sb_puts(b, "null");
    else sb_printf(b, "%lld", (long long)sqlite3_column_int64(s, 1));
    sb_printf(b, ",\"kind\":\"%s\",\"asset_id\":", sqlite3_column_text(s, 2));
    if (sqlite3_column_type(s, 3) == SQLITE_NULL) sb_puts(b, "null");
    else sb_printf(b, "%lld", (long long)sqlite3_column_int64(s, 3));
    sb_puts(b, ",\"name\":");
    sb_jstr(b, (const char *)sqlite3_column_text(s, 4));
    sb_puts(b, ",\"src\":");
    put_loc(b, (const char *)sqlite3_column_text(s, 5), (const char *)sqlite3_column_text(s, 6));
    sb_puts(b, ",\"dst\":");
    put_loc(b, (const char *)sqlite3_column_text(s, 7), (const char *)sqlite3_column_text(s, 8));
    sb_printf(b, ",\"step\":\"%s\",\"state\":\"%s\",\"attempts\":%lld,\"next_try_at\":", sqlite3_column_text(s, 9),
              sqlite3_column_text(s, 10), (long long)sqlite3_column_int64(s, 11));
    sb_jstr(b, (const char *)sqlite3_column_text(s, 12));
    const char *le = (const char *)sqlite3_column_text(s, 13);
    sj *lej = le ? sj_parse(le, strlen(le)) : NULL;
    sb_puts(b, ",\"last_error\":");
    sb_puts(b, lej ? le : "null");
    sj_free(lej);
    sb_printf(b, ",\"bytes\":%lld,\"updated_at\":", (long long)sqlite3_column_int64(s, 14));
    sb_jstr(b, (const char *)sqlite3_column_text(s, 15));
    sb_puts(b, "}");
}

/* `op` events (storage: every saved change of an operation) for the operations `where` selects
 * (an SQL condition on o, ?1 = targ, or arg when targ is NULL), at most `max` (the hub sends 10
 * per second in total and drops the rest). Call without a->mu; the events go out after it. */
#define OP_EVENTS_MAX 32
static void publish_ops(st_state *st, const char *where, long long arg, const char *targ, int max) {
    char *ev[OP_EVENTS_MAX];
    int n = 0;
    if (max > OP_EVENTS_MAX) max = OP_EVENTS_MAX;
    char sql[512];
    snprintf(sql, sizeof sql, "SELECT " OP_COLS " FROM ops o LEFT JOIN assets a ON a.id = o.asset_id WHERE %s ORDER BY o.id LIMIT %d",
             where, max);
    pthread_mutex_lock(&st->a->mu);
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(st->a->db, sql, -1, &s, NULL) == SQLITE_OK) {
        if (targ) sqlite3_bind_text(s, 1, targ, -1, SQLITE_TRANSIENT);
        else sqlite3_bind_int64(s, 1, arg);
        while (n < max && sqlite3_step(s) == SQLITE_ROW) {
            sb b;
            sb_init(&b);
            op_row_json(&b, s);
            if ((ev[n] = sb_take(&b))) n++;
        }
    }
    sqlite3_finalize(s);
    pthread_mutex_unlock(&st->a->mu);
    for (int i = 0; i < n; i++) {
        wire_ev_op(ev[i]);
        free(ev[i]);
    }
}

static void publish_op(st_state *st, long long id) { publish_ops(st, "o.id = ?1", id, NULL, 1); }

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
/* storage planLoop: a `plan` event whenever a computed sync plan has another id than the last
 * one announced (PlanEvent: the group counts, held demotions, total bytes). */
static pthread_mutex_t g_plan_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_plan_last[48];

static void plan_note(const st_plan *p) {
    if (p->repair) return;
    pthread_mutex_lock(&g_plan_mu);
    int same = !strcmp(g_plan_last, p->id);
    if (!same) snprintf(g_plan_last, sizeof g_plan_last, "%s", p->id);
    pthread_mutex_unlock(&g_plan_mu);
    if (same) return;
    wire_plan ev = {.plan_id = p->id, .bytes = p->tbytes};
    for (int i = 0; i < 5; i++) {
        const char *k = p->g[i].kind;
        if (!k) continue;
        if (!strcmp(k, "promote")) ev.promote = p->g[i].count;
        else if (!strcmp(k, "demote")) {
            ev.demote = p->g[i].count;
            if (p->g[i].held) ev.held_demotions = p->g[i].count;
        } else if (!strcmp(k, "move")) ev.move = p->g[i].count;
        else if (!strcmp(k, "sidecar_put")) ev.sidecar_put = p->g[i].count;
        else if (!strcmp(k, "trash")) ev.trash = p->g[i].count;
    }
    wire_ev_plan(&ev);
}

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
    st_settings_locked(st, &p->set);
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
    plan_note(p);
    return 0;
}

/* Computes the sync plan for its `plan` event only (after operations ran, the trash emptied). */
static void plan_refresh(st_state *st) {
    st_plan p;
    const char *unset = NULL;
    if (compute_sync(st, &p, &unset) == 0) plan_free(&p);
}

void storage_publish_plan(app *a) {
    st_state *st = a && a->db ? st_get(a) : NULL;
    if (!st) return;
    pthread_mutex_lock(&st->mu);
    int usable = !st->unusable[0];
    pthread_mutex_unlock(&st->mu);
    if (usable) plan_refresh(st);
}

/* ---- repair plans (stored by verify) ------------------------------------------------------- */

static int load_repair(st_state *st, const char *plan_id, st_plan *p) {
    memset(p, 0, sizeof *p);
    p->repair = 1;
    snprintf(p->id, sizeof p->id, "%s", plan_id);
    pthread_mutex_lock(&st->a->mu);
    st_settings_locked(st, &p->set);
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

enum { ST_APPLY_STARTED = 0, ST_APPLY_BUSY = 1, ST_APPLY_HELD = 2, ST_APPLY_ERR = -1 };

/* Records the batch of the selected groups of p and starts its storage_apply job (storage
 * ApplyJob): ST_APPLY_STARTED (*batch_out, *job_out), ST_APPLY_BUSY (a storage job runs: *busy),
 * ST_APPLY_HELD (the restore reconcile holds it), ST_APPLY_ERR (*what). Shared by POST
 * /api/storage/apply and the automatic apply of policy.c (st_auto_apply). */
static int apply_start(st_state *st, const st_plan *p, const int sel[5], long long *batch_out, long long *job_out,
                       long long *busy, const char **what) {
    unsigned tok = st_slot_take(st, 0, "storage_apply", busy);
    if (!tok) return ST_APPLY_BUSY;
    char now[32];
    st_fmt_time(time(NULL), now);
    sb kj;
    sb_init(&kj);
    sb_puts(&kj, "[");
    for (int i = 0, n = 0; i < 5; i++)
        if (sel[i]) sb_printf(&kj, "%s\"%s\"", n++ ? "," : "", p->g[i].kind);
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
            if (p->repair && rr.baseline &&
                sqlite3_prepare_v2(db, "SELECT id FROM verify_runs WHERE plan_id = ?", -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, p->id, -1, SQLITE_STATIC);
                if (sqlite3_step(q) == SQLITE_ROW) run = sqlite3_column_int64(q, 0);
            }
            sqlite3_finalize(q);
            if (!(p->repair && rr.baseline && run > rr.verify_runs)) held = 1;
        }
    }
    if (!err && held) {
        st_rollback_locked(db);
        pthread_mutex_unlock(&st->a->mu);
        free(kjs);
        st_slot_release(st, 0, tok);
        return ST_APPLY_HELD;
    }
    if (!err) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "INSERT INTO batches (plan_id, kind, kinds, created_at, applied_at) VALUES (?,?,?,?,?)", -1, &s, NULL) != SQLITE_OK) err = 1;
        else {
            sqlite3_bind_text(s, 1, p->id, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 2, p->repair ? "repair" : "sync", -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 3, kjs, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 4, now, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 5, now, -1, SQLITE_STATIC);
            if (sqlite3_step(s) != SQLITE_DONE) err = 1;
            batch = sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(s);
        for (size_t i = 0; i < p->n && !err; i++) {
            st_item *it = &p->items[i];
            if (!sel[kind_index(p->repair, it->kind)]) continue;
            /* an asset with a live operation gets no new one (7.3); a repair item may race it */
            if (it->asset_id) {
                int ok;
                long long live = st_scalar_locked(db, "SELECT live_ops FROM assets WHERE id = ?", it->asset_id, &ok);
                if (!ok) { err = 1; break; }
                if (live > 0) continue;
            }
            if (insert_op_locked(db, batch, it, now, NULL)) err = 1;
        }
        if (!err && p->repair && st_repair_mark_applied_locked(db, p->id, kjs)) err = 1;
        if (err) st_rollback_locked(db);
        else if (st_commit_locked(db)) err = 1;
    }
    pthread_mutex_unlock(&st->a->mu);
    free(kjs);
    if (err) {
        st_slot_release(st, 0, tok);
        *what = "apply: recording the batch";
        return ST_APPLY_ERR;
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
        *what = "apply: the job could not be started";
        return ST_APPLY_ERR;
    }
    st_slot_set_job(st, 0, tok, jid);
    publish_ops(st, "o.batch_id = ?1", batch, NULL, OP_EVENTS_MAX); /* storage Apply: the new operations */
    *batch_out = batch;
    *job_out = jid;
    return ST_APPLY_STARTED;
}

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
    if (st->go && p.repair && sel[1] && p.g[1].count > 0) {
        /* Go layout: misplaced photos (an asset whose file was found elsewhere) are re-pointed
         * here when the file hashes to them (catalog rows only, as okphotosd's repoint); unknown
         * files would become new photos, which only okphotosd's cataloguer adds: a plan that
         * adopts any is refused whole (fail closed, nothing applied). */
        long long unknown = 0;
        for (size_t i = 0; i < p.n; i++)
            if (kind_index(p.repair, p.items[i].kind) == 1 && !p.items[i].asset_id) unknown++;
        if (unknown) {
            char m[300];
            snprintf(m, sizeof m,
                     "this plan adopts %lld unknown file%s as new photos; adding photos to an existing Go library is "
                     "okphotosd's (native/EXISTING.md); nothing was applied",
                     unknown, unknown == 1 ? "" : "s");
            rc = st_err(res, 503, "unavailable", m, "\"owner\":\"okphotosd\",\"param\":\"kinds\"");
            goto out;
        }
    }
    long long nsel = 0;
    for (int i = 0; i < 5; i++)
        if (sel[i]) nsel += p.g[i].count;
    if (!nsel) { rc = st_err(res, 409, "plan_empty", "apply selected no operations", NULL); goto out; }
    long long busy = 0, batch = 0, jid = 0;
    const char *what = "apply";
    switch (apply_start(st, &p, sel, &batch, &jid, &busy, &what)) {
    case ST_APPLY_STARTED: break;
    case ST_APPLY_BUSY: {
        char extra[64], bj[32];
        st_job_id(busy, bj);
        snprintf(extra, sizeof extra, "\"job_id\":\"%s\"", bj);
        rc = st_err(res, 409, "job_running", "a storage job is already running", extra);
        goto out;
    }
    case ST_APPLY_HELD:
        rc = st_reconcile_held(res, p.repair ? "a repair plan of a verify from before the restore" : "applying a plan");
        goto out;
    default:
        rc = st_internal(res, what);
        goto out;
    }
    char js[32];
    st_job_id(jid, js);
    sb o;
    sb_init(&o);
    sb_printf(&o, "{\"batch_id\":%lld,\"job_id\":\"%s\"}", batch, js); /* Go: a map, keys sorted */
    rc = st_send(res, 202, &o);
out:
    if (have_plan) plan_free(&p);
    sj_free(b);
    return rc;
}

/* policy.c's automatic apply (storage AutoApply, policy.h): the current sync plan with its
 * default groups, through the same batch and job path as POST /api/storage/apply. */
int st_auto_apply(app *a, long long *batch, long long *job, char *msg, size_t cap) {
    st_state *st = a && a->db ? st_get(a) : NULL;
    if (!st) { snprintf(msg, cap, "no storage engine"); return -1; }
    pthread_mutex_lock(&st->mu);
    int usable = !st->unusable[0];
    if (!usable) snprintf(msg, cap, "storage is not usable: %s", st->unusable);
    pthread_mutex_unlock(&st->mu);
    if (!usable) return -1;
    st_plan p;
    const char *unset = NULL;
    int r = compute_sync(st, &p, &unset);
    if (r == 1) { snprintf(msg, cap, "the tier roots are not configured (%s)", unset ? unset : "working, picked"); return -1; }
    if (r < 0) { snprintf(msg, cap, "computing the plan failed"); return -1; }
    int sel[5];
    long long n = 0;
    for (int i = 0; i < 5; i++) {
        sel[i] = !p.g[i].held && p.g[i].count > 0;
        if (sel[i]) n += p.g[i].count;
    }
    if (!n) { plan_free(&p); return 0; } /* ErrPlanEmpty */
    long long busy = 0;
    const char *what = "apply";
    int rc = apply_start(st, &p, sel, batch, job, &busy, &what);
    plan_free(&p);
    switch (rc) {
    case ST_APPLY_STARTED: return 1;
    case ST_APPLY_BUSY: snprintf(msg, cap, "a storage job is running (j_%05lld)", busy); return 2;
    case ST_APPLY_HELD: snprintf(msg, cap, "the restore reconcile holds applies"); return 2;
    default: snprintf(msg, cap, "%s", what); return -1;
    }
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

/* Runs the statements of asset_sql (one or more, ';'-separated; each may use ?1 = asset id,
 * ?2 = now, ?3 = text or num, ?4 = text4) and moves the op to `next` (or ends it as done when
 * next is NULL), optionally setting ops.detail, in one transaction: a commit point. */
static int commit_stepx(st_state *st, const st_op *o, const char *asset_sql, const char *text, long long num,
                        const char *text4, const char *next, int set_detail, const char *detail) {
    sqlite3 *db = st->a->db;
    char now[32];
    st_fmt_time(time(NULL), now);
    pthread_mutex_lock(&st->a->mu);
    int err = st_begin_locked(db);
    const char *sql = asset_sql;
    while (!err && sql && *sql) {
        sqlite3_stmt *s = NULL;
        const char *tail = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &s, &tail) != SQLITE_OK) { fprintf(stderr, "storage: commit: %s\n", sqlite3_errmsg(db)); err = -1; break; }
        if (!s) break; /* only whitespace left */
        int np = sqlite3_bind_parameter_count(s);
        sqlite3_bind_int64(s, 1, o->asset_id);
        if (np >= 2) sqlite3_bind_text(s, 2, now, -1, SQLITE_STATIC);
        if (np >= 3) {
            if (text) sqlite3_bind_text(s, 3, text, -1, SQLITE_STATIC);
            else sqlite3_bind_int64(s, 3, num);
        }
        if (np >= 4 && text4) sqlite3_bind_text(s, 4, text4, -1, SQLITE_STATIC);
        if (sqlite3_step(s) != SQLITE_DONE) { fprintf(stderr, "storage: commit: %s\n", sqlite3_errmsg(db)); err = -1; }
        sqlite3_finalize(s);
        sql = tail;
    }
    if (!err) {
        if (set_detail) err = next ? op_update_locked(db, o->id, "step = ?3, detail = ?4", next, detail)
                                   : op_update_locked(db, o->id, "state = 'done', next_try_at = NULL, detail = ?3", detail, NULL);
        else err = next ? op_update_locked(db, o->id, "step = ?3", next, NULL)
                        : op_update_locked(db, o->id, "state = 'done', next_try_at = NULL", NULL, NULL);
    }
    if (err) st_rollback_locked(db);
    else err = st_commit_locked(db);
    pthread_mutex_unlock(&st->a->mu);
    return err;
}

static int commit_step(st_state *st, const st_op *o, const char *asset_sql, const char *text, long long num, const char *next) {
    return commit_stepx(st, o, asset_sql, text, num, NULL, next, 0, NULL);
}

/* ---- ops.detail (internal/storage opDetail: kind-specific bookkeeping, shared with okphotosd) ---- */

typedef struct opdet {
    int wrote;     /* the put of this operation wrote the destination (verify may quarantine it) */
    int renamed;   /* move/trash: the original was renamed and stored_path follows it */
    long long prev; /* promote/demote: sidecar_rev_stored before the commit point */
    int committed; /* promote/demote: the commit point is behind (release may remove the source) */
} opdet;

static int is_repair_kind(const char *k) {
    return !strcmp(k, "restore") || !strcmp(k, "adopt") || !strcmp(k, "forget") || !strcmp(k, "remove_part") ||
           !strcmp(k, "release_duplicate");
}

static void det_parse(const st_op *o, opdet *d) {
    memset(d, 0, sizeof *d);
    if (!o->detail || is_repair_kind(o->kind)) return;
    sj *v = sj_parse(o->detail, strlen(o->detail));
    if (!v) return;
    const sj *x;
    if ((x = sj_get(v, "wrote")) && x->t == SJ_BOOL) d->wrote = x->b;
    if ((x = sj_get(v, "renamed")) && x->t == SJ_BOOL) d->renamed = x->b;
    if ((x = sj_get(v, "prev_sidecar_rev")) && x->t == SJ_NUM && x->is_int) d->prev = x->i;
    if ((x = sj_get(v, "committed")) && x->t == SJ_BOOL) d->committed = x->b;
    sj_free(v);
}

/* json.Marshal(opDetail) with omitempty, or NULL for the zero value (Go stores NULL then). */
static char *det_json(const opdet *d) {
    if (!d->wrote && !d->renamed && !d->prev && !d->committed) return NULL;
    sb b;
    sb_init(&b);
    int n = 0;
    sb_puts(&b, "{");
    if (d->wrote) sb_printf(&b, "%s\"wrote\":true", n++ ? "," : "");
    if (d->renamed) sb_printf(&b, "%s\"renamed\":true", n++ ? "," : "");
    if (d->prev) sb_printf(&b, "%s\"prev_sidecar_rev\":%lld", n++ ? "," : "", d->prev);
    if (d->committed) sb_printf(&b, "%s\"committed\":true", n++ ? "," : "");
    sb_puts(&b, "}");
    return sb_take(&b);
}

/* Records d in ops.detail (and in o). */
static int det_save(st_state *st, st_op *o, const opdet *d) {
    char *js = det_json(d);
    pthread_mutex_lock(&st->a->mu);
    int e = op_update_locked(st->a->db, o->id, "detail = ?3", js, NULL);
    pthread_mutex_unlock(&st->a->mu);
    if (!e) {
        free(o->detail);
        o->detail = js;
    } else {
        free(js);
    }
    return e;
}

static int retryable(int e);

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
    if (err == ST_E_OFFLINE) r.code = "root_offline"; /* waits for the root (blocked), whatever the step */
    snprintf(r.msg, sizeof r.msg, "%s", msg ? msg : err == ST_E_OFFLINE ? "the root is not online" : st_strerror(err));
    return r;
}
/* A file could not be judged (an I/O or permission error, a symbolic link or another type in
 * the way: anything but "absent"): nothing is removed, replaced, quarantined or forgotten, and
 * the operation is retried later (retrying, io_error), or waits for its root (blocked). */
static step_res uncertain(int err, const char *what) {
    if (err == ST_E_OFFLINE) return fail(err, "root_offline", NULL);
    step_res r = fail(-EIO, "io_error", NULL);
    snprintf(r.msg, sizeof r.msg, "%s: %s; nothing was changed", what, st_strerror(err ? err : -EIO));
    return r;
}

#define ST_MAX_ROOT_CLIENTS 8
#define ST_MAX_WORKERS 8
#define ST_ROOT_TTL_NS (5LL * 1000000000LL)
#define ST_LOCAL_TTL_NS (2LL * 1000000000LL)
#define ST_DIR_CACHE_MAX 1024

static long long mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int stop_cancel_cb(void *u) {
    (void)u;
    return app_stopping();
}

typedef struct root_pool {
    st_root base;
    int loaded;
    long long checked_ns;
    unsigned epoch;
    int active;
    int draining;
    int offline_tripped;
    pthread_mutex_t mkdir_mu;            /* coalesces concurrent first-time remote mkdir misses */
    od_client *ods[ST_MAX_ROOT_CLIENTS]; /* slot 0 == base.od */
    int od_busy[ST_MAX_ROOT_CLIENTS];
    char **dirs;                         /* created directories verified in current epoch */
    size_t ndirs, capdirs;
} root_pool;

struct exctx;

/* Per-worker view of the executor: owns its leased od_client handles and private tier_held flag. */
typedef struct wctx {
    struct exctx *x;
    st_state *st;
    ok_job *job;
    int inboxfd, cachefd;
    st_root roots[2];
    unsigned epoch[2];
    st_settings set;
    int tier_held;
    int remote_ok[2];
    int hit_offline[2];
} wctx;

enum { OP_SLOT_FREE = 0, OP_SLOT_QUEUED, OP_SLOT_RUNNING, OP_SLOT_DONE };

typedef struct op_slot {
    int in_use;            /* dispatcher-only occupancy flag (never touched by workers) */
    int state;             /* OP_SLOT_*: guarded strictly by x->mu */
    long long id;
    long long asset_id;
    char kind[24];
    char src_root[16], dst_root[16];
    char *src, *dst;
    int root_used[2];
    int od_slot[2];
    wctx w;
} op_slot;

typedef struct exctx {
    st_state *st;
    ok_job *job;
    int inboxfd, cachefd;
    st_settings set;
    pthread_mutex_t mu;      /* leaf lock: pool dirs, worker queue, slot states */
    pthread_mutex_t trim_mu; /* serializes cache adopt + st_cache_trim_originals */
    pthread_cond_t cv_work;
    pthread_cond_t cv_done;
    root_pool pool[2];
    op_slot slots[ST_MAX_WORKERS];
    int nactive;
    int q[ST_MAX_WORKERS];
    int q_head, q_tail, q_count;
    int stop;
    long long *stuck; /* operations that ended blocked with their roots online: not picked again */
    size_t nstuck, capstuck;
} exctx;

/* a->tier_mu (app.h "Tier files"): the executor holds st_state.exec, then tier_mu, then a->mu.
 * Never across network I/O: steps on an okdisk:// root run without it (no import writes there). */
static void tier_lock(wctx *x) { pthread_mutex_lock(&x->st->a->tier_mu); }
static void tier_unlock(wctx *x) { pthread_mutex_unlock(&x->st->a->tier_mu); }

static st_root *root_of(wctx *x, const char *role) {
    int i = tier_index(role);
    if (i < 0 || !st_tier_online(&x->roots[i])) return NULL;
    return &x->roots[i];
}

/* The local directory of an online root (adopt: a ROOT library's local tiers only); -1 otherwise. */
static int rootfd_of(wctx *x, const char *role) {
    st_root *r = root_of(x, role);
    return r && !r->okdisk ? r->fd : -1;
}

static int op_remote(wctx *x, const st_op *o) {
    int i = tier_index(o->src_root), j = tier_index(o->dst_root);
    return (i >= 0 && x->roots[i].okdisk) || (j >= 0 && x->roots[j].okdisk);
}

static int dir_part(const char *rel, char *dir, size_t cap) {
    const char *sl = strrchr(rel, '/');
    if (!sl) { dir[0] = 0; return 0; }
    size_t k = (size_t)(sl - rel);
    if (k >= cap) return -ENAMETOOLONG;
    memcpy(dir, rel, k);
    dir[k] = 0;
    return 0;
}

static int parent_mkdir(int fd, const char *rel) {
    char dir[4096];
    int r = dir_part(rel, dir, sizeof dir);
    if (r || !dir[0]) return r;
    return st_mkdirall(fd, dir);
}

static int t_parent_mkdir(const st_root *t, const char *rel) {
    char dir[4096];
    int r = dir_part(rel, dir, sizeof dir);
    if (r || !dir[0]) return r;
    return st_t_mkdirall(t, dir);
}

static void dir_cache_clear_locked(root_pool *p) {
    for (size_t i = 0; i < p->ndirs; i++) free(p->dirs[i]);
    free(p->dirs);
    p->dirs = NULL;
    p->ndirs = p->capdirs = 0;
}

static int dir_cache_has(exctx *x, int ridx, unsigned epoch, const char *dir) {
    if (ridx < 0 || ridx > 1) return 0;
    int hit = 0;
    pthread_mutex_lock(&x->mu);
    root_pool *p = &x->pool[ridx];
    if (p->epoch == epoch) {
        for (size_t i = 0; i < p->ndirs; i++)
            if (!strcmp(p->dirs[i], dir)) { hit = 1; break; }
    }
    pthread_mutex_unlock(&x->mu);
    return hit;
}

static void dir_cache_add(exctx *x, int ridx, unsigned epoch, const char *dir) {
    if (ridx < 0 || ridx > 1) return;
    pthread_mutex_lock(&x->mu);
    root_pool *p = &x->pool[ridx];
    if (p->epoch == epoch && p->ndirs < ST_DIR_CACHE_MAX) {
        int exists = 0;
        for (size_t i = 0; i < p->ndirs; i++)
            if (!strcmp(p->dirs[i], dir)) { exists = 1; break; }
        if (!exists) {
            if (p->ndirs == p->capdirs) {
                size_t nc = p->capdirs ? p->capdirs * 2 : 32;
                if (nc > ST_DIR_CACHE_MAX) nc = ST_DIR_CACHE_MAX;
                char **nd = realloc(p->dirs, nc * sizeof *nd);
                if (nd) { p->dirs = nd; p->capdirs = nc; }
            }
            if (p->ndirs < p->capdirs) {
                char *d = st_dup(dir);
                if (d) p->dirs[p->ndirs++] = d;
            }
        }
    }
    pthread_mutex_unlock(&x->mu);
}

static void dir_cache_evict(exctx *x, int ridx, const char *dir) {
    if (ridx < 0 || ridx > 1) return;
    pthread_mutex_lock(&x->mu);
    root_pool *p = &x->pool[ridx];
    for (size_t i = 0; i < p->ndirs; i++) {
        if (!strcmp(p->dirs[i], dir)) {
            free(p->dirs[i]);
            p->dirs[i] = p->dirs[--p->ndirs];
            break;
        }
    }
    pthread_mutex_unlock(&x->mu);
}

/* Parent mkdir with per-root online-epoch directory cache (skips redundant OKDisk mkdir RTTs
 * and coalesces simultaneous first-time misses on the same directory). */
static int t_parent_mkdir_cached(wctx *w, int ridx, const st_root *t, const char *rel) {
    char dir[4096];
    int r = dir_part(rel, dir, sizeof dir);
    if (r || !dir[0]) return r;
    if (!st_tier_remote(t) || ridx < 0 || ridx > 1) return st_t_mkdirall(t, dir);
    if (dir_cache_has(w->x, ridx, w->epoch[ridx], dir)) return 0;
    pthread_mutex_lock(&w->x->pool[ridx].mkdir_mu);
    if (dir_cache_has(w->x, ridx, w->epoch[ridx], dir)) {
        pthread_mutex_unlock(&w->x->pool[ridx].mkdir_mu);
        return 0;
    }
    r = st_t_mkdirall(t, dir);
    if (!r) dir_cache_add(w->x, ridx, w->epoch[ridx], dir);
    pthread_mutex_unlock(&w->x->pool[ridx].mkdir_mu);
    return r;
}

/* Moves a bad copy into the root's trash, never deleting it (STORAGE.md 8 and 8.7). A copy that
 * is already gone needs nothing. Takes a->tier_mu itself for a local root. */
static int quarantine(wctx *x, const st_root *t, const char *rel, long long opid) {
    char date[16];
    st_fmt_date(time(NULL), date);
    int lock = !st_tier_remote(t) && !x->tier_held;
    for (int n = 1; n < 100; n++) {
        char *dst = NULL;
        if (asprintf(&dst, "%s/%s/%s.bad-%lld-%d", ST_TRASH_DIR, date, rel, opid, n) < 0) return -ENOMEM;
        int r = t_parent_mkdir(t, dst);
        if (!r) {
            if (lock) tier_lock(x);
            r = st_t_rename(t, rel, dst);
            if (lock) tier_unlock(x);
        }
        free(dst);
        if (r == -ENOENT) return 0;
        if (r != -EEXIST) return r;
    }
    return -EEXIST;
}

/* Copies srcfd (exactly size bytes) to rel and checks the bytes against the asset's hash. A copy
 * that does not match is moved into the trash. Records detail.wrote. */
static step_res put_checked(wctx *x, int ridx, const st_root *dst, const char *rel, int srcfd, const st_asset *a, st_op *o) {
    char tag[24];
    snprintf(tag, sizeof tag, "%lld", o->id);
    uint8_t sha[32];
    int r = st_t_put_fd(dst, rel, srcfd, a->size, tag, sha, stop_cancel_cb, NULL);
    if (r == -ENOENT && st_tier_remote(dst) && ridx >= 0 && ridx <= 1) {
        /* If a cached directory vanished externally, recreate it and retry once. */
        char dir[4096];
        if (dir_part(rel, dir, sizeof dir) == 0 && dir[0]) {
            dir_cache_evict(x->x, ridx, dir);
            if (st_t_mkdirall(dst, dir) == 0 && lseek(srcfd, 0, SEEK_SET) == 0) {
                dir_cache_add(x->x, ridx, x->epoch[ridx], dir);
                r = st_t_put_fd(dst, rel, srcfd, a->size, tag, sha, stop_cancel_cb, NULL);
            }
        }
    }
    if (r == ST_E_CANCEL) return fail(ST_E_CANCEL, "io_error", "cancelled; resumed later");
    if (r == -EEXIST) return fail(r, "dest_exists", "the destination exists");
    if (r == ST_E_SHORT) return fail(r, "io_error", "the source is shorter or longer than recorded");
    if (r) return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL);
    if (memcmp(sha, a->sha, 32)) {
        quarantine(x, dst, rel, o->id);
        return fail(ST_E_HASH, "hash_mismatch", "the source bytes do not match the asset's SHA-256");
    }
    opdet d;
    det_parse(o, &d);
    d.wrote = 1;
    if (det_save(x->st, o, &d)) return fail(-EIO, "io_error", "catalog update failed");
    return ok_next();
}

/* The `put` step found the destination present with the asset's size: verify decides. */
static step_res put_found(wctx *x, st_op *o) {
    opdet d;
    det_parse(o, &d);
    if (d.wrote) {
        d.wrote = 0;
        if (det_save(x->st, o, &d)) return fail(-EIO, "io_error", "catalog update failed");
    }
    return ok_next();
}

static step_res verify_copy(wctx *x, const st_root *t, const char *rel, const st_asset *a) {
    if (!x->set.verify_size && st_tier_remote(t)) {
        /* OKDisk hash returns both size and sha256 (and ENOENT if absent): skip redundant pre-stat. */
        uint8_t sha[32];
        int64_t n = 0;
        int r = st_t_hash(t, rel, sha, &n, stop_cancel_cb, NULL);
        if (r == ST_E_CANCEL) return fail(ST_E_CANCEL, "io_error", "cancelled; resumed later");
        if (r == -ENOENT) return fail(r, "source_missing", NULL);
        if (r) return uncertain(r, "the copy cannot be read");
        if (n != a->size || memcmp(sha, a->sha, 32)) return fail(ST_E_HASH, "dest_exists", "a different file is at the destination");
        return ok_next();
    }
    int64_t size;
    int r = st_t_stat(t, rel, &size);
    if (r == -ENOENT) return fail(r, "source_missing", NULL);
    if (r) return uncertain(r, "the copy cannot be checked");
    if (size != a->size) return fail(ST_E_HASH, "dest_exists", "a different file is at the destination");
    if (x->set.verify_size) return ok_next();
    uint8_t sha[32];
    int64_t n;
    r = st_t_hash(t, rel, sha, &n, stop_cancel_cb, NULL);
    if (r == ST_E_CANCEL) return fail(ST_E_CANCEL, "io_error", "cancelled; resumed later");
    if (r == -ENOENT) return fail(r, "source_missing", NULL);
    if (r) return uncertain(r, "the copy cannot be read");
    if (n != a->size || memcmp(sha, a->sha, 32)) return fail(ST_E_HASH, "dest_exists", "a different file is at the destination");
    return ok_next();
}

/* What rel holds compared with the asset's file. Only a definite answer may lead to a repair:
 * ST_UNKNOWN (any error but "absent") never removes, replaces, quarantines or forgets. */
enum { ST_DIFFERENT = 0, ST_INTACT = 1, ST_UNKNOWN = -1 };

/* ST_INTACT: size, and the hash unless verify is "size" (force_hash: always the hash).
 * ST_DIFFERENT: absent (-ENOENT only; *why = -ENOENT) or present with another size or hash
 * (*why = 0). ST_UNKNOWN: could not be examined (*why = the error). Local directory. */
static int intact(wctx *x, int fd, const char *rel, const st_asset *a, int force_hash, int *why) {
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

/* The same on a tier root (local or okdisk: the server's hash). */
static int intact_tier(wctx *x, const st_root *t, const char *rel, const st_asset *a, int force_hash, int *why) {
    if (st_tier_remote(t) && (!x->set.verify_size || force_hash)) {
        uint8_t sha[32];
        int64_t n = 0;
        int r = st_t_hash(t, rel, sha, &n, stop_cancel_cb, NULL);
        *why = r;
        if (r == -ENOENT) return ST_DIFFERENT;
        if (r) return ST_UNKNOWN;
        return n == a->size && !memcmp(sha, a->sha, 32) ? ST_INTACT : ST_DIFFERENT;
    }
    int64_t size, n;
    int r = st_t_stat(t, rel, &size);
    *why = r;
    if (r == -ENOENT) return ST_DIFFERENT;
    if (r) return ST_UNKNOWN;
    if (size != a->size) return ST_DIFFERENT;
    if (x->set.verify_size && !force_hash) return ST_INTACT;
    uint8_t sha[32];
    r = st_t_hash(t, rel, sha, &n, stop_cancel_cb, NULL);
    *why = r;
    if (r == -ENOENT) return ST_DIFFERENT;
    if (r) return ST_UNKNOWN;
    return n == a->size && !memcmp(sha, a->sha, 32) ? ST_INTACT : ST_DIFFERENT;
}

/* Finds an intact local copy (cache, then inbox) and opens it. Returns the fd, -ENOENT when
 * there is definitely none, or another negative error when a copy could not be judged (such a
 * copy is neither used nor dropped). Only a copy that is present and definitely another file
 * is dropped from the cache. */
static int open_local(wctx *x, const st_asset *a, int check_hash) {
    char ext[17], rel[256];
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

/* Copies the file of fd (size bytes, read from its start) into CACHE as rel through a temp name
 * (st_put_fd: fsync, no-replace rename), checking the bytes against the asset's hash: the
 * cross-filesystem path of cache.Adopt / cache.Writer. 0, ST_E_HASH (nothing kept), -errno. */
static int copy_into_cache(wctx *x, int fd, const char *rel, const st_asset *a, long long opid) {
    if (lseek(fd, 0, SEEK_SET) < 0) return -errno;
    char tag[32];
    snprintf(tag, sizeof tag, "c%lld", opid);
    uint8_t sha[32];
    int r = parent_mkdir(x->cachefd, rel);
    if (!r) r = st_put_fd(x->cachefd, rel, fd, a->size, tag, sha, NULL, NULL, NULL);
    if (!r && memcmp(sha, a->sha, 32)) {
        st_remove(x->cachefd, rel);
        r = ST_E_HASH;
    }
    return r;
}

/* An existing cache entry where a new copy should go: kept when intact (0), else dropped so the
 * new copy can take its place (1), or an error when it cannot be judged. */
static int cache_existing(wctx *x, const char *rel, const st_asset *a) {
    int why, v = intact(x, x->cachefd, rel, a, 1, &why);
    if (v == ST_INTACT) return 0;
    if (v == ST_UNKNOWN) return why ? why : -EIO;
    int r = st_remove(x->cachefd, rel);
    return r ? r : 1;
}

/* cache.GetOrFetch: the original fetched once from a tier root (local or okdisk) into the temp
 * directory, its SHA-256 checked against the asset, then renamed into CACHE/originals (copied
 * when the temp directory is on another filesystem). 0, ST_E_HASH (the source does not match:
 * nothing is cached), or another error. */
static int fetch_to_cache(wctx *x, const st_root *src, const char *srel, const st_asset *a, long long opid) {
    if (x->cachefd < 0) return -ENOENT;
    char ext[17], rel[256], name[96], rnd[17];
    st_ext_of(a->name, ext);
    st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
    int tfd = st_dir_fd(x->st, ST_DIR_TEMP, 1);
    if (tfd < 0) return tfd;
    st_random_hex(rnd, 8);
    snprintf(name, sizeof name, "%s%lld-%s", ST_STAGING_PREFIX, opid, rnd);
    int fd = openat(tfd, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        int e = -errno;
        close(tfd);
        return e;
    }
    uint8_t sha[32];
    int64_t n = 0;
    int r = st_t_fetch_fd(src, srel, fd, sha, &n, st_cancelled_cb, x->job);
    if (!r && (n != a->size || memcmp(sha, a->sha, 32))) r = ST_E_HASH;
    if (!r && fsync(fd) != 0) r = -errno;
    if (!r) r = parent_mkdir(x->cachefd, rel);
    for (int tries = 0; !r && tries < 2; tries++) {
        r = st_rename2(tfd, name, x->cachefd, rel);
        if (r == -EXDEV) r = copy_into_cache(x, fd, rel, a, opid);
        if (r != -EEXIST) break;
        r = cache_existing(x, rel, a);
        if (r == 1) r = 0; /* dropped: rename again */
        else break;        /* an intact entry is there (0), or it cannot be judged */
    }
    close(fd);
    unlinkat(tfd, name, 0); /* still there after a copy or a failure */
    close(tfd);
    return r;
}

static step_res do_sidecar(wctx *x, const st_root *t, const char *orig_rel, const st_op *o, long long *rev) {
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
    r = st_t_remove(t, rel); /* never trusts a sidecar it cannot tie to a recorded revision */
    if (!r && js) {
        char tag[24];
        snprintf(tag, sizeof tag, "%lld", o->id);
        r = st_t_put_mem(t, rel, js, strlen(js), tag);
        if (!r) { /* a write the mount acknowledged and lost is caught here (putSidecar) */
            int64_t sz = -1;
            int sr = st_t_stat(t, rel, &sz);
            if (sr == -ENOENT || (!sr && sz != (int64_t)strlen(js))) {
                free(rel);
                free(js);
                return fail(-EIO, "hash_mismatch", "the sidecar vanished or changed after a clean write");
            }
            if (sr) r = sr;
        }
    }
    free(rel);
    free(js);
    if (r) return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL);
    return ok_next();
}

/* A copy that the verify step found wrong or gone (internal/storage verifyOriginal): gone -> put
 * again; a copy this operation wrote that reads back wrong -> moved into the trash and written
 * again from `back`; a different file it did not write is a foreign file: a permanent error. */
static step_res verify_written(wctx *x, st_op *o, const st_root *t, const st_asset *a, const char *back) {
    step_res r = verify_copy(x, t, o->dst, a);
    if (r.kind != R_ERR || (r.err != -ENOENT && r.err != ST_E_HASH)) return r;
    opdet d;
    det_parse(o, &d);
    if (r.err == ST_E_HASH && !d.wrote) return r; /* dest_exists: never overwritten */
    if (r.err == ST_E_HASH) {
        int q = quarantine(x, t, o->dst, o->id);
        if (q) return fail(q, "io_error", "the bad copy cannot be moved into the trash");
        if (!strcmp(back, "put") && x->inboxfd >= 0 && o->src) {
            /* store: if the inbox copy itself no longer hashes to the asset, writing it again cannot help */
            int why, v = intact(x, x->inboxfd, o->src, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the inbox copy cannot be read");
            if (v == ST_DIFFERENT && why == 0) return fail(ST_E_HASH, "hash_mismatch", "the inbox copy no longer matches its SHA-256");
        }
    }
    if (!strcmp(back, "local")) { /* do not trust the local copy that fed it either */
        char ext[17], rel[256];
        st_ext_of(a->name, ext);
        st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
        if (x->cachefd >= 0) st_remove(x->cachefd, rel);
    }
    d.wrote = 0;
    char *js = det_json(&d);
    pthread_mutex_lock(&x->st->a->mu);
    int e = op_update_locked(x->st->a->db, o->id, "step = ?3, detail = ?4", r.err == -ENOENT ? "put" : back, js);
    pthread_mutex_unlock(&x->st->a->mu);
    free(js);
    if (e) return fail(-EIO, "io_error", "catalog update failed");
    step_res out = fail(-EIO, "hash_mismatch", NULL);
    snprintf(out.msg, sizeof out.msg, "the copy at %s:%.120s %s; writing it again", o->dst_root, o->dst,
             r.err == -ENOENT ? "vanished after a clean write" : "does not read back correctly");
    return out;
}

/* Go layout: the cap of the cache's originals after an entry was added or released (cache
 * evictLocked); an evicted entry of this asset leaves it without a local copy. */
static void cache_settle(wctx *x, const st_asset *a, const char *keep) {
    if (!x->st->go) return;
    pthread_mutex_lock(&x->x->trim_mu);
    st_cache_trim_originals(x->st, x->set.cap[3], keep);
    char ext[17], rel[256];
    int64_t sz;
    st_ext_of(a->name, ext);
    st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
    if (x->cachefd >= 0 && st_stat(x->cachefd, rel, &sz, NULL) == -ENOENT) {
        pthread_mutex_lock(&x->st->a->mu);
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(x->st->a->db, "UPDATE assets SET local_state = 'none' WHERE id = ? AND local_state = 'cached'", -1, &s,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_int64(s, 1, a->id);
            sqlite3_step(s);
        }
        sqlite3_finalize(s);
        pthread_mutex_unlock(&x->st->a->mu);
    }
    pthread_mutex_unlock(&x->x->trim_mu);
}

/* store's unpin in a Go layout (internal/storage storeUnpin): the stored copy is looked at once
 * more; then the inbox copy becomes the cache copy (cache.Adopt: rename, or copy + fsync +
 * rename + remove across filesystems) when the originals cap has room, else it is removed. */
static step_res store_unpin_go(wctx *x, st_op *o, const st_asset *a, const st_root *dst) {
    st_state *st = x->st;
    char ext[17], rel[256];
    st_ext_of(a->name, ext);
    st_cache_rel("originals", a->shahex, ext, rel, sizeof rel);
    int64_t isz;
    int ir = x->inboxfd >= 0 && o->src ? st_stat(x->inboxfd, o->src, &isz, NULL) : -ENOENT;
    if (ir && ir != -ENOENT) return uncertain(ir, "the inbox copy cannot be checked");
    const char *local = "cached";
    if (ir == -ENOENT) {
        int64_t csz;
        int cr = x->cachefd >= 0 ? st_stat(x->cachefd, rel, &csz, NULL) : -ENOENT;
        if (cr && cr != -ENOENT) return uncertain(cr, "the cache copy cannot be checked");
        if (cr) local = "none"; /* moved by an earlier run of this step, or never cached */
    } else {
        int64_t size;
        int sr = st_t_stat(dst, o->dst, &size);
        if (sr && sr != -ENOENT) return uncertain(sr, "the stored copy cannot be checked");
        if (sr || size != a->size) {
            /* lost after it was verified: the commit is taken back, the inbox copy stays */
            opdet d;
            det_parse(o, &d);
            if (!sr && d.wrote) quarantine(x, dst, o->dst, o->id);
            pthread_mutex_lock(&st->a->mu);
            sqlite3 *db = st->a->db;
            int e = st_begin_locked(db);
            sqlite3_stmt *s = NULL;
            if (!e && sqlite3_prepare_v2(db, "UPDATE assets SET tier = '', stored_path = '', stored_verified_at = NULL, local_state = 'inbox' "
                                             "WHERE id = ?1 AND tier = 'working' AND stored_path = ?2", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(s, 1, a->id);
                sqlite3_bind_text(s, 2, o->dst, -1, SQLITE_STATIC);
                if (sqlite3_step(s) != SQLITE_DONE) e = -1;
            } else e = -1;
            sqlite3_finalize(s);
            s = NULL;
            if (!e && sqlite3_prepare_v2(db, "UPDATE assets SET tier = '', local_state = 'inbox' WHERE copy_of = ?", -1, &s, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(s, 1, a->id);
                if (sqlite3_step(s) != SQLITE_DONE) e = -1;
            } else if (!e) e = -1;
            sqlite3_finalize(s);
            if (!e) e = op_update_locked(db, o->id, "step = 'put', detail = NULL", NULL, NULL);
            if (e) st_rollback_locked(db);
            else e = st_commit_locked(db);
            pthread_mutex_unlock(&st->a->mu);
            if (e) return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = fail(-EIO, "hash_mismatch", NULL);
            snprintf(r.msg, sizeof r.msg, "the stored copy %s:%.60s was lost after it was verified; storing it again from the inbox",
                     o->dst_root, o->dst);
            return r;
        }
        long long cap = x->set.cap[3];
        int adopted = 0;
        if (cap > 0 && a->size <= cap && x->cachefd >= 0) {
            pthread_mutex_lock(&x->x->trim_mu);
            int r = parent_mkdir(x->cachefd, rel);
            if (r == 0) {
                r = st_rename2(x->inboxfd, o->src, x->cachefd, rel);
                if (r == -EEXIST) {
                    int c = cache_existing(x, rel, a);
                    if (c < 0) { pthread_mutex_unlock(&x->x->trim_mu); return uncertain(c, "the cache copy cannot be read"); }
                    if (c == 0) r = st_remove(x->inboxfd, o->src); /* the same bytes are cached already */
                    else r = st_rename2(x->inboxfd, o->src, x->cachefd, rel);
                }
                if (r == -EXDEV) { /* another filesystem: copy, verify, then remove the inbox copy */
                    int fd = st_open_file(x->inboxfd, o->src);
                    if (fd < 0) { pthread_mutex_unlock(&x->x->trim_mu); return uncertain(fd, "the inbox copy cannot be read"); }
                    r = copy_into_cache(x, fd, rel, a, o->id);
                    close(fd);
                    if (r == 0) r = st_remove(x->inboxfd, o->src);
                    else if (r == ST_E_HASH) r = 1; /* went bad after the root copy was verified: removed */
                }
                if (r < 0) { pthread_mutex_unlock(&x->x->trim_mu); return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL); }
                adopted = r == 0;
                if (adopted) st_cache_trim_originals(st, cap, strrchr(rel, '/') + 1);
            }
            pthread_mutex_unlock(&x->x->trim_mu);
        }
        if (!adopted) {
            int r = st_remove(x->inboxfd, o->src);
            if (r) return fail(r, "io_error", NULL);
            local = "none";
        }
        if (a->import_id && st_rel_ok(a->import_id, 0)) st_rmdir_empty(x->inboxfd, a->import_id);
    }
    if (commit_stepx(st, o, "UPDATE assets SET local_state = ?3 WHERE id = ?1 AND tier <> ''; "
                            "UPDATE assets SET local_state = ?3 WHERE copy_of = ?1",
                     local, 0, NULL, NULL, 0, NULL))
        return fail(-EIO, "io_error", "catalog commit failed");
    step_res r = {R_DONE, 0, NULL, ""};
    return r;
}

/* internal/storage takeBack: the recheck of STORAGE.md 8.2 found the verified copy gone or
 * wrong. The source was never touched, so the catalog goes back to it and the operation stops as
 * failed at its first step (a retry copies again); the asset loses its verification time. */
static step_res take_back(wctx *x, st_op *o, const st_asset *a, const st_root *dst, int present) {
    st_state *st = x->st;
    opdet d;
    det_parse(o, &d);
    if (present && d.wrote) {
        int q = quarantine(x, dst, o->dst, o->id);
        if (q) return fail(q, "io_error", "the bad copy cannot be moved into the trash");
    }
    char *sc = NULL;
    if (asprintf(&sc, "%s.okp", o->dst) >= 0) {
        st_t_remove(dst, sc); /* the sidecar written beside the lost copy is of no use (best effort) */
        free(sc);
    }
    char msg[300], sql[400];
    snprintf(msg, sizeof msg, "the copy at %s:%.80s %s; the source at %s:%.80s stays", o->dst_root, o->dst,
             present ? "has another size" : "is missing", o->src_root, o->src);
    sb e;
    sb_init(&e);
    sb_puts(&e, "{\"error\":\"hash_mismatch\",\"message\":");
    sb_jstr(&e, msg);
    sb_puts(&e, "}");
    char *ej = sb_take(&e);
    snprintf(sql, sizeof sql,
             "UPDATE assets SET tier = '%s', stored_path = ?3, stored_verified_at = NULL, sidecar_rev_stored = %lld "
             "WHERE id = ?1 AND tier = '%s' AND stored_path = ?4; UPDATE assets SET tier = '%s' WHERE copy_of = ?1",
             !strcmp(o->src_root, "picked") ? "picked" : "working", d.prev, !strcmp(o->dst_root, "picked") ? "picked" : "working",
             !strcmp(o->src_root, "picked") ? "picked" : "working");
    sqlite3 *db = st->a->db;
    char now[32];
    st_fmt_time(time(NULL), now);
    pthread_mutex_lock(&st->a->mu);
    int err = st_begin_locked(db);
    const char *q = sql;
    while (!err && q && *q) {
        sqlite3_stmt *s = NULL;
        const char *tail = NULL;
        if (sqlite3_prepare_v2(db, q, -1, &s, &tail) != SQLITE_OK) { err = -1; break; }
        if (!s) break;
        sqlite3_bind_int64(s, 1, o->asset_id);
        if (sqlite3_bind_parameter_count(s) >= 3) sqlite3_bind_text(s, 3, o->src, -1, SQLITE_STATIC);
        if (sqlite3_bind_parameter_count(s) >= 4) sqlite3_bind_text(s, 4, o->dst, -1, SQLITE_STATIC);
        if (sqlite3_step(s) != SQLITE_DONE) err = -1;
        sqlite3_finalize(s);
        q = tail;
    }
    if (!err) err = op_update_locked(db, o->id, "step = 'local', state = 'failed', detail = NULL, next_try_at = NULL, last_error = ?3",
                                     ej ? ej : "{\"error\":\"hash_mismatch\"}", NULL);
    if (err) st_rollback_locked(db);
    else err = st_commit_locked(db);
    pthread_mutex_unlock(&st->a->mu);
    free(ej);
    (void)a;
    if (err) return fail(-EIO, "io_error", "catalog commit failed");
    fprintf(stderr, "storage: operation %lld (%s): %s\n", o->id, o->kind, msg);
    step_res r = {R_PARK, 0, NULL, ""}; /* ended as failed above */
    return r;
}

/* ---- adopt (STORAGE.md 11; internal/storage/repair.go stepAdopt) ----------------------------------
 *   check  a misplaced asset (asset and dst set): still recorded at dst, not in the trash, and its
 *          recorded copy still missing (a copy of its size there again: skipped, nothing moves);
 *          an unknown file (no asset): nothing to check
 *   adopt  st_cat_adopt (st_adopt.c): known, re-pointed (hash equal), duplicate (left alone) or
 *          added in place; the catalog change and the end of the operation are one transaction. */

static int adopt_extra(sqlite3 *db, const st_cat_out *out, void *user) {
    long long opid = *(long long *)user;
    if (out->status != ST_CAT_ADDED && out->status != ST_CAT_KNOWN && out->status != ST_CAT_REPOINTED &&
        out->status != ST_CAT_DUPLICATE)
        return SQLITE_OK; /* nothing recorded: the executor records why */
    sqlite3_stmt *s = NULL;
    char now[32];
    st_fmt_time(time(NULL), now);
    int rc = sqlite3_prepare_v2(db, "UPDATE ops SET state = 'done', next_try_at = NULL, last_error = NULL, updated_at = ?3, "
                                    "asset_id = CASE WHEN ?2 > 0 THEN ifnull(asset_id, ?2) ELSE asset_id END WHERE id = ?1",
                                -1, &s, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_int64(s, 1, opid);
    sqlite3_bind_int64(s, 2, out->status == ST_CAT_DUPLICATE ? 0 : out->asset_id);
    sqlite3_bind_text(s, 3, now, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(s) == SQLITE_DONE ? SQLITE_OK : sqlite3_extended_errcode(db);
    sqlite3_finalize(s);
    return rc;
}

static step_res run_adopt(wctx *x, st_op *o, const st_asset *a) {
    st_state *st = x->st;
    step_res skip = {R_SKIP, 0, NULL, ""};
    if (!strcmp(o->step, "check")) {
        if (!o->asset_id || !o->dst) return ok_next();
        if (a->trashed_at) return skip;
        if (strcmp(a->tier, o->dst_root) || strcmp(a->stored_path, o->dst)) return skip; /* moved since the verify */
        int dstfd = rootfd_of(x, o->dst_root);
        if (dstfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root of the recorded copy is not online");
        int64_t size;
        int r = st_stat(dstfd, o->dst, &size, NULL);
        if (r == 0 && size == a->size) return skip; /* the recorded copy is there again: nothing is re-pointed */
        if (r == 0 || r == -ENOENT) return ok_next();
        return uncertain(r, "the recorded copy cannot be checked");
    }
    if (strcmp(o->step, "adopt")) return fail(-EINVAL, "io_error", "adopt has no such step");
    if (!o->src || !o->src_root[0]) return fail(-EINVAL, "bad_request", "the operation names no file to adopt");
    int srcfd = rootfd_of(x, o->src_root);
    if (srcfd < 0) return fail(ST_E_OFFLINE, "root_offline", "the root of the file is not online");
    st_cat c = {st->a->db, &st->a->mu, &st->a->tier_mu, st->root, NULL, st->go};
    st_cat_out out;
    long long opid = o->id;
    int r = st_cat_adopt(&c, srcfd, o->src_root, o->src, o->asset_id, &out, adopt_extra, &opid);
    if (r == -ENOENT) return fail(r, "source_missing", "the file to adopt is no longer there");
    if (r == ST_E_TYPE || r == -ELOOP) return fail(ST_E_TYPE, "bad_request", "not a regular file (a symbolic link or another type); not adopted");
    if (r == -EAGAIN) return fail(-EAGAIN, "io_error", "the file changed while it was read; retried later");
    if (r) return uncertain(r, "the file cannot be read or recorded");
    char m[200];
    switch (out.status) {
    case ST_CAT_ADDED:
    case ST_CAT_KNOWN:
    case ST_CAT_REPOINTED:
    case ST_CAT_DUPLICATE: {
        if (out.status == ST_CAT_DUPLICATE)
            fprintf(stderr, "storage: adopt %lld: %s:%s holds the same bytes as asset %lld; it is not catalogued again\n", o->id,
                    o->src_root, o->src, out.asset_id);
        step_res d = {R_DONE, 0, NULL, ""};
        return d;
    }
    case ST_CAT_EMPTY:
        snprintf(m, sizeof m, "%s:%s is empty (damaged: empty); it is not catalogued", o->src_root, o->src);
        return fail(-EINVAL, "bad_request", m);
    case ST_CAT_CONFLICT:
        return fail(-EEXIST, "dest_exists", out.message);
    case ST_CAT_CHANGED:
        return fail(-EAGAIN, "io_error", out.message);
    }
    /* refused: another file than the asset's (never re-pointed), the asset went, a bad name */
    if (strstr(out.message, "okphotosd's")) return fail(-EOPNOTSUPP, "not_implemented", out.message);
    return fail(-EINVAL, strstr(out.message, "not a copy of") ? "hash_mismatch"
                         : strstr(out.message, "no longer exists") ? "source_missing" : "bad_request", out.message);
}

/* One step of one operation. Steps with a catalog effect commit it themselves. */
static step_res run_step(wctx *x, st_op *o, const st_asset *a) {
    st_state *st = x->st;
    const char *k = o->kind, *s = o->step;
    int dst_idx = tier_index(o->dst_root);
    st_root *src = root_of(x, o->src_root), *dst = root_of(x, o->dst_root);
    int tierop = !strcmp(k, "promote") || !strcmp(k, "demote");
    if (!strcmp(k, "store")) {
        if (!dst) return fail(ST_E_OFFLINE, "root_offline", "the working root is not online");
        if (!strcmp(s, "mkdir")) {
            /* nobody reviewed this destination: it follows the folder if it was renamed meanwhile */
            if (!a->tier[0] && a->want_path && a->want_path[0] && (!o->dst || strcmp(o->dst, a->want_path))) {
                pthread_mutex_lock(&st->a->mu);
                int e = op_update_locked(st->a->db, o->id, "dst = ?3", a->want_path, NULL);
                pthread_mutex_unlock(&st->a->mu);
                if (e) return fail(-EIO, "io_error", "catalog update failed");
                free(o->dst);
                o->dst = st_dup(a->want_path);
                if (!o->dst) return fail(-ENOMEM, "io_error", NULL);
            }
            int r = t_parent_mkdir_cached(x, dst_idx, dst, o->dst);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int pre_checked = !(o->attempts == 1 && st_tier_remote(dst));
            if (pre_checked) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0) {
                    if (size == a->size) return put_found(x, o); /* verify decides */
                    return fail(-EEXIST, "dest_exists", "another file is at the destination");
                }
                if (dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            }
            if (x->inboxfd < 0 || !o->src) return fail(-ENOENT, "source_missing", "the inbox is unavailable");
            int fd = st_open_file(x->inboxfd, o->src);
            if (fd == -ENOENT && !pre_checked) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0 && size == a->size) return put_found(x, o);
            }
            if (fd == -ENOENT) return fail(fd, "source_missing", "the inbox copy is missing");
            if (fd < 0) return uncertain(fd, "the inbox copy cannot be read");
            step_res r = put_checked(x, dst_idx, dst, o->dst, fd, a, o);
            close(fd);
            if (!pre_checked && r.kind == R_ERR && r.err == -EEXIST) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0 && size == a->size) return put_found(x, o);
                if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            }
            return r;
        }
        if (!strcmp(s, "verify")) return verify_written(x, o, dst, a, "put");
        if (!strcmp(s, "commit")) {
            if (commit_step(st, o, "UPDATE assets SET tier = 'working', stored_path = ?3, stored_verified_at = ?2, "
                                   "local_state = 'cached' WHERE id = ?1 AND tier = ''; "
                                   "UPDATE assets SET tier = 'working', local_state = 'cached' WHERE copy_of = ?1", o->dst, 0, "unpin"))
                return fail(-EIO, "io_error", "catalog commit failed");
            snprintf(o->step, sizeof o->step, "unpin");
            return ok_next();
        }
        if (!strcmp(s, "unpin")) {
            if (st->go) return store_unpin_go(x, o, a, dst);
            /* the inbox copy becomes the cache copy when the originals cap has room, else it goes */
            int adopted = 0;
            char ext[17], rel[256];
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
        if (!src || !dst) return fail(ST_E_OFFLINE, "root_offline", "a tier root is not online");
        if (!strcmp(s, "local")) {
            int fd = open_local(x, a, 0);
            if (fd >= 0) { close(fd); return ok_next(); }
            /* already committed by an earlier attempt? */
            if (!strcmp(a->tier, o->dst_root) && !strcmp(a->stored_path, o->dst)) return ok_next();
            if (fd != -ENOENT) return uncertain(fd, "the local copy cannot be read");
            if (st->go || st_tier_remote(src)) {
                /* internal/storage localCopy: fetch the source into the cache, hash checked */
                int r = fetch_to_cache(x, src, o->src, a, o->id);
                if (r == ST_E_HASH)
                    return fail(r, "hash_mismatch", "the copy at the source does not match the asset's SHA-256; it needs verify");
                if (r == -ENOENT) return fail(r, "source_missing", "no copy of the original to read");
                if (r == ST_E_CANCEL) return fail(-EINTR, "io_error", "cancelled; resumed later");
                if (r) return fail(r, r == -ENOSPC ? "no_space" : "io_error", NULL);
                if (commit_step(st, o, "UPDATE assets SET local_state = 'cached' WHERE id = ?1 AND local_state = 'none'", NULL, 0, "mkdir"))
                    return fail(-EIO, "io_error", "catalog commit failed");
                snprintf(o->step, sizeof o->step, "mkdir");
                return ok_next();
            }
            int64_t size;
            int r = st_t_stat(src, o->src, &size);
            if (r == 0 && size == a->size) return ok_next(); /* streamed from the source root at put */
            if (r && r != -ENOENT) return uncertain(r, "the source copy cannot be checked");
            return fail(-ENOENT, "source_missing", "no copy of the original to read");
        }
        if (!strcmp(s, "mkdir")) {
            int r = t_parent_mkdir_cached(x, dst_idx, dst, o->dst);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int pre_checked = !(o->attempts == 1 && st_tier_remote(dst));
            if (pre_checked) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0) {
                    if (size == a->size) return put_found(x, o);
                    return fail(-EEXIST, "dest_exists", "another file is at the destination");
                }
                if (dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            }
            int fd = open_local(x, a, 0);
            if (fd == -ENOENT && st_tier_remote(src)) {
                int r = fetch_to_cache(x, src, o->src, a, o->id);
                if (r == ST_E_HASH) return fail(r, "hash_mismatch", "the copy at the source does not match the asset's SHA-256");
                if (r) return fail(r == ST_E_CANCEL ? -EINTR : r, r == -ENOENT ? "source_missing" : "io_error", NULL);
                fd = open_local(x, a, 0);
            } else if (fd == -ENOENT) {
                fd = st_t_open_file(src, o->src);
            }
            if (fd == -ENOENT && !pre_checked) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0 && size == a->size) return put_found(x, o);
            }
            if (fd == -ENOENT) return fail(fd, "source_missing", NULL);
            if (fd < 0) return uncertain(fd, "the source cannot be read");
            step_res r = put_checked(x, dst_idx, dst, o->dst, fd, a, o);
            close(fd);
            if (!pre_checked && r.kind == R_ERR && r.err == -EEXIST) {
                int dr = st_t_stat(dst, o->dst, &size);
                if (dr == 0 && size == a->size) return put_found(x, o);
                if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            }
            return r;
        }
        if (!strcmp(s, "verify")) return verify_written(x, o, dst, a, "local");
        if (!strcmp(s, "commit")) {
            /* THE COMMIT POINT (I2): tier = dst, stored_path; the old place stays in ops.src */
            opdet d;
            det_parse(o, &d);
            if (!strcmp(a->tier, o->dst_root) && !strcmp(a->stored_path, o->dst)) {
                d.committed = 1; /* committed already */
                char *js = det_json(&d);
                int e = commit_stepx(st, o, NULL, NULL, 0, NULL, "sidecar", 1, js);
                free(js);
                if (e) return fail(-EIO, "io_error", "catalog commit failed");
                snprintf(o->step, sizeof o->step, "sidecar");
                return ok_next();
            }
            if (strcmp(a->tier, o->src_root) || strcmp(a->stored_path, o->src)) {
                step_res r = fail(-EINVAL, "internal_error", NULL);
                snprintf(r.msg, sizeof r.msg, "the asset is at %s:%.40s, not at %s:%.40s where this %s started", a->tier, a->stored_path,
                         o->src_root, o->src, k);
                return r;
            }
            d.committed = 1;
            d.prev = a->sidecar_rev_stored;
            char sql[400];
            const char *tier = !strcmp(o->dst_root, "picked") ? "picked" : "working";
            snprintf(sql, sizeof sql,
                     "UPDATE assets SET tier = '%s', stored_path = ?3, stored_verified_at = ?2, sidecar_rev_stored = %lld WHERE id = ?1; "
                     "UPDATE assets SET tier = '%s' WHERE copy_of = ?1",
                     tier, st_asset_meta_default(a) ? a->meta_rev : 0LL, tier);
            char *js = det_json(&d);
            int e = commit_stepx(st, o, sql, o->dst, 0, NULL, "sidecar", 1, js);
            free(js);
            if (e) return fail(-EIO, "io_error", "catalog commit failed");
            snprintf(o->step, sizeof o->step, "sidecar");
            return ok_next();
        }
        if (!strcmp(s, "sidecar")) {
            long long rev = 0;
            step_res r = do_sidecar(x, dst, o->dst, o, &rev);
            if (r.kind != R_NEXT) return r;
            if (commit_step(st, o, "UPDATE assets SET sidecar_rev_stored = ?3 WHERE id = ?1", NULL, rev, "recheck"))
                return fail(-EIO, "io_error", "catalog commit failed");
            cache_settle(x, a, NULL); /* the copy phase is over: the local copy is no longer pinned */
            pthread_mutex_lock(&st->a->mu);
            op_update_locked(st->a->db, o->id, "state = 'queued'", NULL, NULL);
            pthread_mutex_unlock(&st->a->mu);
            step_res p = {R_PARK, 0, NULL, ""};
            return p; /* phase 2 opens when every copy of the batch has ended */
        }
        if (!strcmp(s, "recheck")) {
            int64_t size;
            int r = st_t_stat(dst, o->dst, &size);
            if (r && r != -ENOENT) return uncertain(r, "the new copy cannot be checked; the source stays");
            if (!r && size == a->size) return ok_next();
            return take_back(x, o, a, dst, r == 0);
        }
        if (!strcmp(s, "release")) {
            if (!strcmp(o->src_root, o->dst_root) && !strcmp(o->src, o->dst)) return ok_next();
            /* I2: the source goes only when the catalog records the verified copy at dst */
            if (strcmp(a->tier, o->dst_root) || strcmp(a->stored_path, o->dst)) {
                step_res r = fail(-EINVAL, "internal_error", NULL);
                snprintf(r.msg, sizeof r.msg, "refusing to release %s:%.50s: the catalog does not record the copy at %s:%.50s",
                         o->src_root, o->src, o->dst_root, o->dst);
                return r;
            }
            int r = st_t_remove(src, o->src);
            char *sc = NULL;
            if (!r && asprintf(&sc, "%s.okp", o->src) >= 0) { r = st_t_remove(src, sc); free(sc); }
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "done")) { step_res r = {R_DONE, 0, NULL, ""}; return r; }
    }
    if (!strcmp(k, "move") || !strcmp(k, "trash")) {
        st_root *t = src; /* inside one root: src_root = dst_root */
        if (!t) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "mkdir")) {
            if (!strcmp(k, "trash")) {
                int64_t a1, a2;
                int dr = st_t_stat(t, o->dst, &a2);
                if (dr && dr != -ENOENT) return uncertain(dr, "the trash place cannot be checked");
                if (dr == 0 && st_t_stat(t, o->src, &a1) == 0) {
                    /* the trash name is taken: `.<op>` is appended, fixed before the rename */
                    char *nd = NULL;
                    if (asprintf(&nd, "%s.%lld", o->dst, o->id) < 0) return fail(-ENOMEM, "io_error", NULL);
                    int r = t_parent_mkdir_cached(x, dst_idx, t, nd);
                    if (r) { free(nd); return fail(r, "io_error", NULL); }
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
            int r = t_parent_mkdir_cached(x, dst_idx, t, o->dst);
            if (r) return fail(r, "io_error", NULL);
            return ok_next();
        }
        if (!strcmp(s, "rename")) {
            /* internal/storage renameOriginal: already done when the source is absent and the
             * destination present with the asset's size; a rename that reports a failure may
             * still have happened behind a network root, so the source is looked at again */
            int64_t sz;
            int sr = st_t_stat(t, o->src, &sz), renamed = 0;
            if (sr == 0) {
                int r = st_t_rename(t, o->src, o->dst);
                if (r == 0) renamed = 1;
                else if (r == -EEXIST) return fail(r, "dest_exists", "the destination exists while the source also exists; nothing is overwritten");
                else if (r == ST_E_OFFLINE || retryable(r)) return fail(r, "io_error", NULL);
                else {
                    int s2 = st_t_stat(t, o->src, &sz);
                    if (s2 == 0) return fail(r, "rename_refused", NULL);
                    if (s2 != -ENOENT) return uncertain(s2, "the source cannot be checked");
                }
            } else if (sr != -ENOENT) {
                return uncertain(sr, "the source cannot be checked");
            }
            if (!renamed) {
                int dr = st_t_stat(t, o->dst, &sz);
                if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
                if (dr == -ENOENT) return fail(-ENOENT, "source_missing", "the source is missing, and so is the destination");
                if (sz != a->size) return fail(-ENOENT, "source_missing", "the source is missing and the destination is another file");
            }
            /* the original is at ops.dst from now on: the catalog says so in the same transaction */
            opdet d;
            det_parse(o, &d);
            d.renamed = 1;
            char *js = det_json(&d);
            int e = commit_stepx(st, o, "UPDATE assets SET stored_path = ?3 WHERE id = ?1 AND stored_path = ?4", o->dst, 0, o->src,
                                 "rename_sidecar", 1, js);
            free(js);
            if (e) return fail(-EIO, "io_error", "catalog commit failed");
            snprintf(o->step, sizeof o->step, "rename_sidecar");
            return ok_next();
        }
        if (!strcmp(s, "rename_sidecar")) {
            /* the root is asked (the catalog does not record whether there is a sidecar); a stale
             * sidecar at the destination cannot be tied to a recorded revision and gives way */
            char *a1 = NULL, *a2 = NULL;
            if (asprintf(&a1, "%s.okp", o->src) < 0 || asprintf(&a2, "%s.okp", o->dst) < 0) { free(a1); return fail(-ENOMEM, "io_error", NULL); }
            int r = st_t_rename(t, a1, a2);
            if (r == -EEXIST) {
                r = st_t_remove(t, a2);
                if (!r) r = st_t_rename(t, a1, a2);
            }
            if (r == -ENOENT) r = 0; /* no sidecar, or renamed by an earlier attempt */
            free(a1);
            free(a2);
            if (r == ST_E_TYPE) return uncertain(r, "the sidecar cannot be checked");
            return r ? fail(r, r == ST_E_OFFLINE || retryable(r) ? "io_error" : "rename_refused", NULL) : ok_next();
        }
        if (!strcmp(s, "commit")) {
            if (commit_stepx(st, o, "UPDATE assets SET stored_path = ?3 WHERE id = ?1 AND stored_path = ?4", o->dst, 0, o->src, NULL, 0, NULL))
                return fail(-EIO, "io_error", "catalog commit failed");
            step_res r = {R_DONE, 0, NULL, ""};
            return r;
        }
    }
    if (!strcmp(k, "sidecar_put")) {
        if (!dst) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "build") || !strcmp(s, "remove")) return ok_next(); /* built again at put */
        if (!strcmp(s, "put")) {
            size_t n = strlen(o->dst);
            if (n < 5) return fail(ST_E_BADPATH, "io_error", "bad sidecar path");
            char *orig = strndup(o->dst, n - 4);
            long long rev = 0;
            step_res r = do_sidecar(x, dst, orig, o, &rev);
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
        if (!dst) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "local")) {
            int fd = open_local(x, a, 1);
            if (fd == -ENOENT) return fail(-ENOENT, "source_missing", "no intact local copy; forget is the remaining repair");
            if (fd < 0) return uncertain(fd, "a local copy cannot be read");
            close(fd);
            return ok_next();
        }
        if (!strcmp(s, "check")) {
            int why, v = intact_tier(x, dst, o->dst, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the recorded copy cannot be read");
            if (v == ST_DIFFERENT && why == -ENOENT) return ok_next(); /* nothing there to move aside */
            if (v == ST_INTACT) {
                if (commit_step(st, o, "UPDATE assets SET stored_verified_at = ?2 WHERE id = ?1", NULL, 0, NULL))
                    return fail(-EIO, "io_error", "catalog commit failed");
                step_res r = {R_SKIP, 0, NULL, ""};
                return r;
            }
            int r = quarantine(x, dst, o->dst, o->id);
            return r ? fail(r, "io_error", NULL) : ok_next();
        }
        if (!strcmp(s, "put")) {
            int64_t size;
            int dr = st_t_stat(dst, o->dst, &size);
            if (dr == 0 && size == a->size) return ok_next();
            if (dr && dr != -ENOENT) return uncertain(dr, "the destination cannot be checked");
            if (t_parent_mkdir_cached(x, dst_idx, dst, o->dst)) return fail(-EIO, "io_error", NULL);
            int fd = open_local(x, a, 0);
            if (fd == -ENOENT) return fail(-ENOENT, "source_missing", NULL);
            if (fd < 0) return uncertain(fd, "the local copy cannot be read");
            step_res r = put_checked(x, dst_idx, dst, o->dst, fd, a, o);
            close(fd);
            return r;
        }
        if (!strcmp(s, "verify")) {
            step_res r = verify_copy(x, dst, o->dst, a);
            if (r.kind == R_ERR && r.err == ST_E_HASH) {
                quarantine(x, dst, o->dst, o->id); /* written again at the next attempt */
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
        if (!src) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
        if (!strcmp(s, "check")) {
            int why, v = intact_tier(x, src, o->src, a, 1, &why);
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
        if (!src) return fail(ST_E_OFFLINE, "root_offline", "the root is not online");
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
        int r = st_t_remove(src, o->src);
        if (r) return fail(r, "io_error", NULL);
        step_res d = {R_DONE, 0, NULL, ""};
        return d;
    }
    if (!strcmp(k, "release_duplicate")) {
        if (!src || !dst) return fail(ST_E_OFFLINE, "root_offline", "a tier root is not online");
        if (!strcmp(s, "verify")) {
            int why, v = intact_tier(x, dst, o->dst, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the kept copy cannot be read; nothing removed");
            return v == ST_INTACT ? ok_next() : fail(ST_E_HASH, "hash_mismatch", "the kept copy does not match; nothing removed");
        }
        if (!strcmp(s, "check")) {
            int why, v = intact_tier(x, src, o->src, a, 1, &why);
            if (v == ST_UNKNOWN) return uncertain(why, "the extra copy cannot be read; it stays");
            return v == ST_INTACT ? ok_next() : fail(-EEXIST, "dest_exists", "the extra copy is a different file; it stays");
        }
        if (!strcmp(s, "release")) {
            int r = st_t_remove(src, o->src);
            char *sc = NULL;
            if (!r && asprintf(&sc, "%s.okp", o->src) >= 0) {
                /* the sidecar goes only when the kept copy is not beside it (same root and path) */
                if (strcmp(o->src_root, o->dst_root) || strcmp(o->src, o->dst)) r = st_t_remove(src, sc);
                free(sc);
            }
            if (r) return fail(r, "io_error", NULL);
            step_res d = {R_DONE, 0, NULL, ""};
            return d;
        }
    }
    if (!strcmp(k, "adopt")) {
        /* an existing Go library: only a misplaced photo is re-pointed (st_cat no_insert); an
         * unknown file is okphotosd's cataloguer's */
        if (x->st->go && !o->asset_id)
            return fail(-EOPNOTSUPP, "not_implemented", "adopting an unknown file into an existing Go library is okphotosd's; not run by the native engine");
        return run_adopt(x, o, a);
    }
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
        {"adopt", "check", "adopt", NULL},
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

/* internal/storage beforeAnyWrite: the operation has at most made directories and fetched a
 * local copy, so one that is no longer wanted can simply end as skipped. */
static int before_any_write(const char *kind, const char *step) {
    if (!strcmp(kind, "store")) return !strcmp(step, "mkdir") || !strcmp(step, "put");
    if (!strcmp(kind, "promote") || !strcmp(kind, "demote"))
        return !strcmp(step, "local") || !strcmp(step, "mkdir") || !strcmp(step, "put");
    if (is_repair_kind(kind)) return 0; /* repair kinds check their own preconditions */
    return !strcmp(step, first_step(kind));
}

/* Is the operation still wanted (STORAGE.md 7.4; internal/storage Engine.wanted)? Asked while
 * nothing has been written; why gets the reason when not. */
static int still_wanted(const st_op *o, const st_asset *a, const char **why) {
    const char *pk = st_asset_plan_kind(a);
    const char *k = o->kind;
    *why = "the desired state no longer asks for this operation";
    if (!strcmp(k, "store")) {
        *why = "the asset is already stored";
        return a->tier[0] == 0;
    }
    if (!strcmp(k, "promote") || !strcmp(k, "demote"))
        return !strcmp(pk, k) && !strcmp(a->tier, o->src_root) && o->src && !strcmp(a->stored_path, o->src) && o->dst &&
               !strcmp(a->want_path, o->dst);
    if (!strcmp(k, "move"))
        return !strcmp(pk, "move") && !strcmp(a->tier, o->dst_root) && o->src && !strcmp(a->stored_path, o->src) && o->dst &&
               !strcmp(a->want_path, o->dst);
    if (!strcmp(k, "trash")) {
        *why = "the photo is no longer in the trash";
        return !strcmp(pk, "trash") && o->src && !strcmp(a->stored_path, o->src);
    }
    if (!strcmp(k, "sidecar_put")) {
        *why = "the sidecar is no longer out of date";
        return a->tier[0] && !a->trashed_at && !strcmp(a->tier, a->want_tier) && a->meta_rev != a->sidecar_rev_stored;
    }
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
    if (!strcmp(kind, "adopt")) return 0; /* the cataloguer takes it for its commit only */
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

#ifdef APP_TEST_HOOKS
/* Tests only (the hooks build): OKPHOTOS_STORAGE_KILL_AT=KIND:STEP:before|after kills the daemon
 * (SIGKILL, no clean-up) right before or after that step of an operation of that kind. */
static void kill_point(const st_op *o, const char *step, const char *when) {
    const char *spec = getenv("OKPHOTOS_STORAGE_KILL_AT");
    if (!spec || !*spec) return;
    char want[96];
    snprintf(want, sizeof want, "%s:%s:%s", o->kind, step, when);
    if (strcmp(spec, want)) return;
    fprintf(stderr, "storage: test kill point %s (operation %lld)\n", want, o->id);
    fflush(stderr);
    kill(getpid(), SIGKILL);
}
#endif

/* Runs one operation as far as it can go now. */
static void run_op(wctx *x, long long id) {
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
    const char *end = NULL, *why = NULL;
    if (!have_asset && strcmp(o.kind, "remove_part") && !(o.asset_id == 0 && !strcmp(o.kind, "adopt"))) {
        end = "skipped"; /* the asset is gone (an adopt of an unknown file has none) */
        why = "the asset no longer exists";
    } else if (have_asset && before_any_write(o.kind, o.step) && !still_wanted(&o, &a, &why)) {
        end = "skipped";
    }
    char skip_err[300] = "";
    if (end) {
        sb e;
        sb_init(&e);
        sb_puts(&e, "{\"error\":\"cancelled\",\"message\":");
        sb_jstr(&e, why);
        sb_puts(&e, "}");
        char *ej = sb_take(&e);
        snprintf(skip_err, sizeof skip_err, "%s", ej ? ej : "{\"error\":\"cancelled\"}");
        free(ej);
        op_update_locked(db, id, "state = 'skipped', next_try_at = NULL, last_error = ?3", skip_err, NULL);
    } else {
        op_update_locked(db, id, "state = 'running', attempts = attempts + 1, next_try_at = NULL", NULL, NULL);
    }
    pthread_mutex_unlock(&st->a->mu);
    if (end) goto out;
    publish_op(st, id); /* running */
    o.attempts++;
    st_asset empty;
    memset(&empty, 0, sizeof empty);
    for (int guard = 0; guard < 32; guard++) {
        char ran[24];
        snprintf(ran, sizeof ran, "%s", o.step);
        if (guard > 0 && have_asset && before_any_write(o.kind, o.step) && !still_wanted(&o, &a, &why)) {
            /* the desired state changed while the operation waited between its first steps */
            sb e;
            sb_init(&e);
            sb_puts(&e, "{\"error\":\"cancelled\",\"message\":");
            sb_jstr(&e, why);
            sb_puts(&e, "}");
            char *ej = sb_take(&e);
            pthread_mutex_lock(&st->a->mu);
            op_update_locked(db, id, "state = 'skipped', next_try_at = NULL, last_error = ?3", ej ? ej : "{\"error\":\"cancelled\"}", NULL);
            pthread_mutex_unlock(&st->a->mu);
            free(ej);
            break;
        }
        int locked = step_locks_tier(o.kind, o.step) && !op_remote(x, &o);
#ifdef APP_TEST_HOOKS
        kill_point(&o, ran, "before");
#endif
        if (locked) tier_lock(x);
        x->tier_held = locked;
        step_res sr = run_step(x, &o, have_asset ? &a : &empty);
        x->tier_held = 0;
        if (locked) tier_unlock(x);
#ifdef APP_TEST_HOOKS
        if (sr.kind != R_ERR) kill_point(&o, ran, "after");
#endif
        int si = tier_index(o.src_root), di = tier_index(o.dst_root);
        if (sr.kind == R_ERR) {
            if (sr.err == ST_E_CANCEL) {
                pthread_mutex_lock(&st->a->mu);
                op_update_locked(db, id, "state = 'queued', next_try_at = NULL", NULL, NULL);
                pthread_mutex_unlock(&st->a->mu);
                break;
            }
            if (sr.err == ST_E_OFFLINE) {
                if (si >= 0) x->hit_offline[si] = 1;
                if (di >= 0) x->hit_offline[di] = 1;
            }
            record_error(st, &o, &sr);
            break;
        }
        if (si >= 0 && x->roots[si].okdisk) x->remote_ok[si] = 1;
        if (di >= 0 && x->roots[di].okdisk) x->remote_ok[di] = 1;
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
            free(o.detail);
            o.detail = cur.detail;
            cur.detail = NULL;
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
    publish_op(st, id); /* as the run left it: done, failed, retrying, blocked, skipped... */
}

static const char *const phase1 = "('local','mkdir','put','verify','commit','sidecar')";

typedef struct pick_cand {
    long long id;
    long long asset_id;
    char kind[24];
    char src_root[16], dst_root[16];
    char *src, *dst;
    int root_used[2];
} pick_cand;

static int loc_conflicts(const char *r1, const char *p1, const char *r2, const char *p2) {
    if (!r1 || !r1[0] || !r2 || !r2[0] || !p1 || !p1[0] || !p2 || !p2[0]) return 0;
    return !strcmp(r1, r2) && !strcasecmp(p1, p2);
}

static int op_conflicts_slot(const op_slot *s, const char *sr, const char *sp, const char *dr, const char *dp) {
    return loc_conflicts(sr, sp, s->src_root, s->src) ||
           loc_conflicts(sr, sp, s->dst_root, s->dst) ||
           loc_conflicts(dr, dp, s->src_root, s->src) ||
           loc_conflicts(dr, dp, s->dst_root, s->dst);
}

/* Picks the next non-conflicting operation that can make progress now within the per-root
 * transfers_per_root budget; 0 when none. Enforces oldest-live-op-per-asset, path exclusion,
 * exclusive adopt, and phase-2 promote/demote batch barriers. */
static long long pick_runnable(exctx *x, pick_cand *cand, int *soon) {
    sqlite3 *db = x->st->a->db;
    memset(cand, 0, sizeof *cand);
    *soon = 0;
    time_t now = time(NULL);
    int per_root = x->set.transfers_per_root;
    if (per_root < 1) per_root = 1;
    if (per_root > ST_MAX_ROOT_CLIENTS) per_root = ST_MAX_ROOT_CLIENTS;

    int root_online[2], can_dispatch[2], can_block[2];
    int any_adopt = 0;
    for (int t = 0; t < 2; t++) {
        root_pool *p = &x->pool[t];
        root_online[t] = p->loaded && p->base.state == ST_ONLINE;
        can_dispatch[t] = root_online[t] && !p->draining && !p->offline_tripped && p->active < per_root;
        can_block[t] = p->loaded && p->base.state != ST_ONLINE && p->active == 0 && !p->draining && !p->offline_tripped;
    }
    for (int i = 0; i < ST_MAX_WORKERS; i++)
        if (x->slots[i].in_use && !strcmp(x->slots[i].kind, "adopt")) any_adopt = 1;

    long long *seen_assets = NULL;
    size_t nseen = 0, capseen = 0;
    long long pick = 0;
    pthread_mutex_lock(&x->st->a->mu);
    sqlite3_stmt *s = NULL;
    /* While a restore's reconcile is needed only the operations of repair batches run (app.h);
     * the others stay queued until a clean verify clears it. */
    app_reconcile rr;
    int hold = st_reconcile_locked(db, &rr);
    if (sqlite3_prepare_v2(db, "SELECT id, kind, step, state, ifnull(batch_id,0), ifnull(asset_id,0), "
                               "ifnull(src_root,''), ifnull(src,''), ifnull(dst_root,''), ifnull(dst,''), "
                               "ifnull(next_try_at,'') FROM ops WHERE state IN ('queued','running','retrying','blocked') "
                               "AND (?1 = 0 OR batch_id IN (SELECT id FROM batches WHERE kind = 'repair')) ORDER BY id",
                           -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int(s, 1, hold);
        while (sqlite3_step(s) == SQLITE_ROW) {
            long long id = sqlite3_column_int64(s, 0);
            const char *kind = (const char *)sqlite3_column_text(s, 1), *step = (const char *)sqlite3_column_text(s, 2);
            const char *state = (const char *)sqlite3_column_text(s, 3);
            long long batch = sqlite3_column_int64(s, 4);
            long long asset_id = sqlite3_column_int64(s, 5);
            const char *sr = (const char *)sqlite3_column_text(s, 6), *sp = (const char *)sqlite3_column_text(s, 7);
            const char *dr = (const char *)sqlite3_column_text(s, 8), *dp = (const char *)sqlite3_column_text(s, 9);
            const char *nt = (const char *)sqlite3_column_text(s, 10);

            /* Only the oldest live op per asset may run (preserves per-asset ordering). */
            int asset_busy = 0;
            if (asset_id != 0) {
                for (size_t i = 0; i < nseen && !asset_busy; i++)
                    if (seen_assets[i] == asset_id) asset_busy = 1;
                if (!asset_busy) {
                    for (int i = 0; i < ST_MAX_WORKERS && !asset_busy; i++)
                        if (x->slots[i].in_use && x->slots[i].asset_id == asset_id) asset_busy = 1;
                }
                if (nseen == capseen) {
                    size_t nc = capseen ? capseen * 2 : 64;
                    long long *na = realloc(seen_assets, nc * sizeof *na);
                    if (na) { seen_assets = na; capseen = nc; }
                }
                if (nseen < capseen) seen_assets[nseen++] = asset_id;
            }
            if (!strcmp(state, "running")) continue;
            if (asset_busy) continue;

            int active_id = 0;
            for (int i = 0; i < ST_MAX_WORKERS && !active_id; i++)
                if (x->slots[i].in_use && x->slots[i].id == id) active_id = 1;
            if (active_id) continue;

            int stuck = 0;
            for (size_t i = 0; i < x->nstuck && !stuck; i++) stuck = x->stuck[i] == id;
            if (stuck) continue;

            if (any_adopt || (!strcmp(kind, "adopt") && x->nactive > 0)) continue;

            int t0 = tier_index(sr), t1 = tier_index(dr);
            if ((t0 >= 0 && !can_dispatch[t0]) || (t1 >= 0 && !can_dispatch[t1])) continue;

            int pconf = 0;
            for (int i = 0; i < ST_MAX_WORKERS && !pconf; i++)
                if (x->slots[i].in_use && op_conflicts_slot(&x->slots[i], sr, sp, dr, dp)) pconf = 1;
            if (pconf) continue;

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
            cand->id = id;
            cand->asset_id = asset_id;
            snprintf(cand->kind, sizeof cand->kind, "%s", kind);
            snprintf(cand->src_root, sizeof cand->src_root, "%s", sr);
            snprintf(cand->dst_root, sizeof cand->dst_root, "%s", dr);
            cand->src = sp && *sp ? st_dup(sp) : NULL;
            cand->dst = dp && *dp ? st_dup(dp) : NULL;
            if (t0 >= 0) cand->root_used[t0] = 1;
            if (t1 >= 0) cand->root_used[t1] = 1;
            break;
        }
    }
    sqlite3_finalize(s);
    free(seen_assets);
    /* operations whose root is offline are recorded as blocked (nothing written, I8) */
    for (int i = 0; i < 2; i++) {
        if (!can_block[i]) continue;
        sqlite3_stmt *u = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE ops SET state = 'blocked', next_try_at = NULL, updated_at = ?2, last_error = '{\"error\":\"root_offline\",\"message\":\"the root this operation needs is not online\"}' WHERE state IN ('queued','retrying') "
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

/* The counts of a batch (storage batchSummary), its phase (batchPhase) and its summary as Go's
 * BatchSummary marshals it (same members, same order; by_kind keys sorted). */
typedef struct bsum {
    long long c[8]; /* by op_states */
    long long ops, bytes, bytes_total;
    char phase[8];
} bsum;

static void batch_summary_locked(sqlite3 *db, long long batch, sb *b, bsum *u) {
    sqlite3_stmt *s = NULL;
    memset(u, 0, sizeof *u);
    sb_printf(b, "{\"batch_id\":%lld", batch);
    sb by;
    sb_init(&by);
    sb_puts(&by, "{");
    int nk = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind, state, count(*), ifnull(sum(CASE WHEN state = 'done' THEN bytes ELSE 0 END),0), "
                               "ifnull(sum(bytes),0) FROM ops WHERE batch_id = ? GROUP BY kind, state ORDER BY kind", -1, &s, NULL) == SQLITE_OK) {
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
                if (!strcmp(op_states[i], state)) u->c[i] += n;
            if (!strcmp(state, "done")) kd += n;
            if (!strcmp(state, "failed")) kf += n;
            u->bytes += sqlite3_column_int64(s, 3);
            u->bytes_total += sqlite3_column_int64(s, 4);
            u->ops += n;
        }
        if (last[0]) sb_printf(&by, "%s\"%s\":{\"done\":%lld,\"failed\":%lld}", nk ? "," : "", last, kd, kf);
    }
    sqlite3_finalize(s);
    sb_puts(&by, "}");
    char *bys = sb_take(&by);
    sb_printf(b, ",\"ops\":%lld,\"done\":%lld,\"failed\":%lld,\"blocked\":%lld,\"skipped\":%lld,\"retrying\":%lld,"
                 "\"cancelled\":%lld,\"queued\":%lld,\"running\":%lld,\"bytes\":%lld,\"by_kind\":%s}",
              u->ops, u->c[4], u->c[5], u->c[3], u->c[6], u->c[2], u->c[7], u->c[0], u->c[1], u->bytes, bys ? bys : "{}");
    free(bys);
    /* batchPhase: done without a live operation, release when every live one is a promote or
     * demote past its copy, else copy */
    snprintf(u->phase, sizeof u->phase, "done");
    s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT count(*), ifnull(sum(CASE WHEN kind IN ('promote','demote') AND step IN ('recheck','release','done') "
                               "THEN 0 ELSE 1 END),0) FROM ops WHERE batch_id = ? AND state IN " LIVE, -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(s, 1, batch);
        if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_int64(s, 0) > 0)
            snprintf(u->phase, sizeof u->phase, "%s", sqlite3_column_int64(s, 1) > 0 ? "copy" : "release");
    }
    sqlite3_finalize(s);
}

/* Records a batch's summary; closes it when none of its operations is live; publishes its
 * `batch` event (storage RunBatch report, settleBatch). With the job (the storage_apply job
 * following it) and final, the summary is the job's result (RunBatch's return value). */
static void settle_batch(st_state *st, long long batch, ok_job *job, int final) {
    sqlite3 *db = st->a->db;
    pthread_mutex_lock(&st->a->mu);
    sb b;
    sb_init(&b);
    bsum u;
    batch_summary_locked(db, batch, &b, &u);
    char *sum = sb_take(&b);
    int ok, ok2 = 0;
    long long live = st_scalar_locked(db, "SELECT count(*) FROM ops WHERE batch_id = ? AND state IN " LIVE, batch, &ok);
    /* storage saveSummary: this call closes the batch (Config.AfterBatch, once per closing) */
    int closing = ok && live == 0 &&
                  st_scalar_locked(db, "SELECT count(*) FROM batches WHERE id = ? AND finished_at IS NULL", batch, &ok2) > 0 && ok2;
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
    if (closing && sum && policy_after_batch) policy_after_batch(st->a); /* backup after_apply */
    long long ended = u.c[4] + u.c[5] + u.c[6] + u.c[7];
    char jid[32] = "";
    long long seq = job ? wire_job_seq(job) : -1;
    if (seq > 0) st_job_id(seq, jid);
    wire_batch ev = {.batch_id = batch, .job_id = jid[0] ? jid : NULL, .total = u.ops, .done = u.c[4], .failed = u.c[5],
                     .running = u.c[1], .retrying = u.c[2], .blocked = u.c[3], .bytes_done = u.bytes,
                     .bytes_total = u.bytes_total, .phase = u.phase};
    wire_ev_batch(&ev);
    if (job) ok_job_progress(job, (unsigned)ended, (unsigned)u.ops, "");
    if (job && final && sum) {
        wire_job_result(job, sum);
        wire_job_log(job, "info", "batch %lld: %lld of %lld operations done, %lld failed, %lld blocked, %lld retrying, "
                                  "%lld skipped, %lld cancelled", batch, u.c[4], u.ops, u.c[5], u.c[3], u.c[2], u.c[6], u.c[7]);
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
    for (int i = 0; i < n; i++) settle_batch(st, ids[i], NULL, 0);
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
    publish_ops(st, "o.batch_id = ?1 AND o.state = 'cancelled'", batch, NULL, OP_EVENTS_MAX); /* storage markOps */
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
                if (t >= 0 && (x->pool[t].base.state != ST_ONLINE || x->pool[t].offline_tripped || x->pool[t].draining))
                    stuck = 0;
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

static void pool_close_root(exctx *x, root_pool *p) {
    /* Slot 0 is p->base.od (closed by st_root_close); close extra pooled clients 1..N-1 first. */
    for (int i = 1; i < ST_MAX_ROOT_CLIENTS; i++) {
        if (p->ods[i]) od_close(p->ods[i]);
        p->ods[i] = NULL;
        p->od_busy[i] = 0;
    }
    p->ods[0] = NULL;
    p->od_busy[0] = 0;
    st_root_close(&p->base);
    pthread_mutex_lock(&x->mu);
    dir_cache_clear_locked(p);
    pthread_mutex_unlock(&x->mu);
    p->loaded = 0;
}

/* Refreshes tier root handles with a 5 s OKDisk marker cache TTL (STORAGE.md 5.2 / 16.2) and
 * immediate invalidation on configured path change or ST_E_OFFLINE. Never closes a root while
 * workers are active on it (sets draining until active reaches 0). */
static void refresh_tiers(exctx *x, int force_all, int force_offline) {
    static const char *const roles[2] = {"working", "picked"};
    long long now = mono_ns();
    for (int t = 0; t < 2; t++) {
        root_pool *p = &x->pool[t];
        char cfg[PATH_MAX];
        st_root_cfg_path(x->st, roles[t], cfg, sizeof cfg);
        int path_changed = !p->loaded || strcmp(cfg, p->base.path) != 0;
        int need = force_all || path_changed || p->offline_tripped || p->draining;
        if (!need && p->base.state == ST_ONLINE) {
            if (p->base.okdisk) {
                if (now - p->checked_ns >= ST_ROOT_TTL_NS) need = 1;
            } else {
                if (now - p->checked_ns >= ST_LOCAL_TTL_NS ||
                    faccessat(p->base.fd, ST_MARKER_REL, R_OK, 0) != 0)
                    need = 1;
            }
        } else if (!need && p->base.state != ST_ONLINE) {
            if (cfg[0] && (force_offline || now - p->checked_ns >= ST_ROOT_TTL_NS)) need = 1;
        }
        if (!need) continue;
        if (p->active > 0) {
            p->draining = 1;
            continue;
        }
        pool_close_root(x, p);
        st_root_load(x->st, roles[t], &p->base);
        p->ods[0] = p->base.od;
        p->loaded = 1;
        p->checked_ns = mono_ns();
        pthread_mutex_lock(&x->mu);
        p->epoch++;
        pthread_mutex_unlock(&x->mu);
        p->draining = 0;
        p->offline_tripped = 0;
    }
}

static void *exec_worker(void *arg) {
    exctx *x = arg;
    for (;;) {
        int sidx = -1;
        pthread_mutex_lock(&x->mu);
        while (!x->stop && x->q_count == 0) pthread_cond_wait(&x->cv_work, &x->mu);
        if (x->q_count > 0) {
            sidx = x->q[x->q_head];
            x->q_head = (x->q_head + 1) % ST_MAX_WORKERS;
            x->q_count--;
            x->slots[sidx].state = OP_SLOT_RUNNING;
        }
        pthread_mutex_unlock(&x->mu);
        if (sidx < 0) break;

        op_slot *sl = &x->slots[sidx];
        run_op(&sl->w, sl->id);

        pthread_mutex_lock(&x->mu);
        sl->state = OP_SLOT_DONE;
        pthread_cond_signal(&x->cv_done);
        pthread_mutex_unlock(&x->mu);
    }
    return NULL;
}

static int reap_done(exctx *x, long long batch, ok_job *job, int *completed) {
    int reaped = 0;
    long long done_ids[ST_MAX_WORKERS];
    int done_off[ST_MAX_WORKERS];
    int ndone = 0;
    long long now = mono_ns();

    pthread_mutex_lock(&x->mu);
    for (int i = 0; i < ST_MAX_WORKERS; i++) {
        op_slot *sl = &x->slots[i];
        if (sl->state != OP_SLOT_DONE) continue;
        done_ids[ndone] = sl->id;
        done_off[ndone] = sl->w.hit_offline[0] || sl->w.hit_offline[1];
        ndone++;
        for (int t = 0; t < 2; t++) {
            if (sl->od_slot[t] >= 0) x->pool[t].od_busy[sl->od_slot[t]] = 0;
            if (sl->root_used[t]) x->pool[t].active--;
            if (sl->w.remote_ok[t]) x->pool[t].checked_ns = now;
            if (sl->w.hit_offline[t]) x->pool[t].offline_tripped = 1;
        }
        free(sl->src);
        free(sl->dst);
        memset(sl, 0, sizeof *sl);
        sl->od_slot[0] = sl->od_slot[1] = -1;
        x->nactive--;
        reaped++;
    }
    pthread_mutex_unlock(&x->mu);

    for (int i = 0; i < ndone; i++) {
        if (!done_off[i]) note_stuck(x, done_ids[i]);
        (*completed)++;
        if (job && batch && (*completed % 8 == 0)) settle_batch(x->st, batch, job, 0);
    }
    return reaped;
}

static int dispatch_cand(exctx *x, const pick_cand *c, pthread_t th[], int *nworkers) {
    int sidx = -1;
    for (int i = 0; i < ST_MAX_WORKERS; i++)
        if (!x->slots[i].in_use) { sidx = i; break; }
    if (sidx < 0) return -1;

    int per_root = x->set.transfers_per_root;
    if (per_root < 1) per_root = 1;
    if (per_root > ST_MAX_ROOT_CLIENTS) per_root = ST_MAX_ROOT_CLIENTS;

    int leased[2] = {-1, -1};
    for (int t = 0; t < 2; t++) {
        if (!c->root_used[t] || !x->pool[t].base.okdisk) continue;
        root_pool *p = &x->pool[t];
        int slot = -1;
        for (int s = 0; s < per_root; s++)
            if (!p->od_busy[s]) { slot = s; break; }
        if (slot < 0) goto fail;
        if (!p->ods[slot]) {
            char err[200];
            p->ods[slot] = app_root_okdisk(x->st->a, t ? "picked" : "working", err, sizeof err);
            if (!p->ods[slot]) {
                p->offline_tripped = 1;
                goto fail;
            }
        }
        p->od_busy[slot] = 1;
        leased[t] = slot;
    }

    op_slot *sl = &x->slots[sidx];
    memset(sl, 0, sizeof *sl);
    sl->in_use = 1;
    sl->id = c->id;
    sl->asset_id = c->asset_id;
    snprintf(sl->kind, sizeof sl->kind, "%s", c->kind);
    snprintf(sl->src_root, sizeof sl->src_root, "%s", c->src_root);
    snprintf(sl->dst_root, sizeof sl->dst_root, "%s", c->dst_root);
    sl->src = c->src;
    sl->dst = c->dst;
    sl->od_slot[0] = leased[0];
    sl->od_slot[1] = leased[1];

    sl->w.x = x;
    sl->w.st = x->st;
    sl->w.job = x->job;
    sl->w.inboxfd = x->inboxfd;
    sl->w.cachefd = x->cachefd;
    sl->w.set = x->set;
    sl->w.tier_held = 0;
    for (int t = 0; t < 2; t++) {
        sl->root_used[t] = c->root_used[t];
        if (c->root_used[t]) x->pool[t].active++;
        sl->w.roots[t] = x->pool[t].base;
        sl->w.epoch[t] = x->pool[t].epoch;
        if (x->pool[t].base.okdisk) {
            if (leased[t] >= 0) {
                sl->w.roots[t].od = x->pool[t].ods[leased[t]];
            } else {
                sl->w.roots[t].od = NULL;
                sl->w.roots[t].state = ST_OFFLINE;
            }
        }
    }
    x->nactive++;

    if (*nworkers < x->nactive && *nworkers < ST_MAX_WORKERS) {
        if (pthread_create(&th[*nworkers], NULL, exec_worker, x) == 0) (*nworkers)++;
    }
    if (*nworkers == 0) {
        /* Fallback when thread creation fails: run synchronously on this thread. */
        sl->state = OP_SLOT_RUNNING;
        run_op(&sl->w, sl->id);
        sl->state = OP_SLOT_DONE;
        return 0;
    }

    pthread_mutex_lock(&x->mu);
    sl->state = OP_SLOT_QUEUED;
    x->q[x->q_tail] = sidx;
    x->q_tail = (x->q_tail + 1) % ST_MAX_WORKERS;
    x->q_count++;
    pthread_cond_signal(&x->cv_work);
    pthread_mutex_unlock(&x->mu);
    return 0;

fail:
    for (int t = 0; t < 2; t++)
        if (leased[t] >= 0) x->pool[t].od_busy[leased[t]] = 0;
    free(c->src);
    free(c->dst);
    return -1;
}

static void wait_done_brief(exctx *x) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&x->mu);
    int any_done = 0;
    for (int i = 0; i < ST_MAX_WORKERS; i++)
        if (x->slots[i].state == OP_SLOT_DONE) any_done = 1;
    if (!any_done) pthread_cond_timedwait(&x->cv_done, &x->mu, &ts);
    pthread_mutex_unlock(&x->mu);
}

/* Runs the runnable operations with bounded per-root concurrency (transfers_per_root, 1..8)
 * and persistent OKDisk keep-alive connections: of batch (a storage_apply job), or of the
 * runner (batch 0, runner_tok its token of slot 1). The runner ends in one of two ways: a stop of
 * the daemon (the slot stays its own until its job is destroyed), or a look that found nothing
 * to run (with zero active ops) followed by st_runner_idle giving the slot up (*runner_tok is 0
 * then). A kick that found the slot taken makes it look again instead, so an operation queued
 * while the runner is ending is never left without one. The operations it could not move
 * (x.stuck) stay excluded for the whole job, however often it looks again. */
static int execute(st_state *st, ok_job *job, long long batch, unsigned *runner_tok) {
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
    for (int i = 0; i < 2; i++) {
        x.pool[i].base.fd = -1;
        pthread_mutex_init(&x.pool[i].mkdir_mu, NULL);
    }
    for (int i = 0; i < ST_MAX_WORKERS; i++) x.slots[i].od_slot[0] = x.slots[i].od_slot[1] = -1;
    x.st = st;
    x.job = job;
    x.inboxfd = st_dir_fd(st, ST_DIR_INBOX, 0);
    x.cachefd = st_dir_fd(st, ST_DIR_CACHE, 0);
    pthread_mutex_init(&x.mu, NULL);
    pthread_mutex_init(&x.trim_mu, NULL);
    pthread_cond_init(&x.cv_work, NULL);
    pthread_cond_init(&x.cv_done, NULL);

    pthread_t workers[ST_MAX_WORKERS];
    int nworkers = 0;
    int cancelled = 0, completed = 0;
    int force_all = 1, force_offline = 0;

    for (;;) {
        reap_done(&x, batch, job, &completed);
        if (job && !cancelled && ok_job_cancelled(job)) {
            cancelled = 1;
            /* a stop of the daemon is not a cancel: the batch stays as it is and resumes at the
             * next start (storage RunBatch) */
            if (batch && !app_stopping()) cancel_batch(st, batch);
        }
        /* a cancelled runner, or a stop of the daemon, ends between operations: wait for active ops */
        if (cancelled && (!batch || app_stopping())) {
            if (x.nactive > 0) {
                wait_done_brief(&x);
                continue;
            }
            break;
        }
        refresh_tiers(&x, force_all, force_offline);
        force_all = 0;
        force_offline = 0;
        pthread_mutex_lock(&st->a->mu);
        st_settings_locked(st, &x.set);
        pthread_mutex_unlock(&st->a->mu);

        int dispatched = 0, soon = 0;
        while (x.nactive < ST_MAX_WORKERS) {
            pick_cand cand;
            if (!pick_runnable(&x, &cand, &soon)) break;
            if (dispatch_cand(&x, &cand, workers, &nworkers) != 0) break;
            dispatched++;
            /* Reap immediately if synchronous fallback ran an op. */
            if (nworkers == 0) reap_done(&x, batch, job, &completed);
        }
        if (dispatched > 0) continue;

        if (x.nactive > 0) {
            wait_done_brief(&x);
            continue;
        }
        /* All active ops finished; if a root was draining or tripped offline, reload before idling. */
        if (x.pool[0].draining || x.pool[0].offline_tripped ||
            x.pool[1].draining || x.pool[1].offline_tripped)
            continue;

        if (soon && !cancelled) {
            for (int i = 0; i < 10 && !(job && ok_job_cancelled(job)); i++) usleep(100000);
            continue;
        }
        if (runner_tok && *runner_tok && !cancelled) {
#ifdef APP_TEST_HOOKS
            st_test_runner_point("idle");
#endif
            /* a stop of the daemon is not answered with more work: the rest stay queued */
            if (app_stopping()) break;
            if (st_runner_idle(st, *runner_tok)) {
                /* kicked since the look: re-check any offline roots immediately, keep online cache */
                force_offline = 1;
                continue;
            }
            *runner_tok = 0; /* the slot is free: the next kick starts a new runner */
        }
        break;
    }

    pthread_mutex_lock(&x.mu);
    x.stop = 1;
    pthread_cond_broadcast(&x.cv_work);
    pthread_mutex_unlock(&x.mu);
    for (int i = 0; i < nworkers; i++) pthread_join(workers[i], NULL);
    reap_done(&x, batch, job, &completed);

    free(x.stuck);
    for (int i = 0; i < 2; i++) {
        pool_close_root(&x, &x.pool[i]);
        pthread_mutex_destroy(&x.pool[i].mkdir_mu);
    }
    pthread_cond_destroy(&x.cv_done);
    pthread_cond_destroy(&x.cv_work);
    pthread_mutex_destroy(&x.trim_mu);
    pthread_mutex_destroy(&x.mu);
    if (x.inboxfd >= 0) close(x.inboxfd);
    if (x.cachefd >= 0) close(x.cachefd);
    if (batch) settle_batch(st, batch, job, 1);
    settle_open_batches(st);
    plan_refresh(st);
    if (batch) {
        pthread_mutex_lock(&st->mu);
        if (st->current_batch == batch) st->current_batch = 0;
        pthread_mutex_unlock(&st->mu);
    }
    pthread_mutex_unlock(&st->exec);
    return 0;
}

static void follow_next(st_jobarg *ja);

static int apply_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    wire_job_unit(job, "files"); /* storage followBatch, storageapi followBatches */
    if (ja->follow)
        wire_job_log(job, "info", "following batch %lld, left unfinished when the daemon or the engine stopped", ja->batch_id);
    execute(ja->st, job, ja->batch_id, NULL);
    /* RunBatch: a cancel ends the job cancelled (the summary stays its result); a stop of the
     * daemon is reported by the registry (interrupted) */
    int rc = ok_job_cancelled(job) ? -1 : 0;
    if (ja->follow && !rc) follow_next(ja);
    /* blocked and retrying operations continue outside the job (API.md 8.3) */
    if (st_live_runnable(ja->st) > 0) storage_kick(ja->st->a);
    return rc;
}

/* ---- batches left unfinished (storageapi followBatches) ----------------------------------- */

/* The oldest batch after `after` that is not closed and still has a live operation; 0: none. */
static long long next_open_batch(st_state *st, long long after) {
    pthread_mutex_lock(&st->a->mu);
    int ok;
    long long id = st_scalar_locked(st->a->db, "SELECT ifnull(min(b.id), 0) FROM batches b WHERE b.finished_at IS NULL AND b.id > ?1 "
                                               "AND EXISTS (SELECT 1 FROM ops o WHERE o.batch_id = b.id AND o.state IN " LIVE ")",
                                    after, &ok);
    pthread_mutex_unlock(&st->a->mu);
    return ok ? id : 0;
}

/* Submits the storage_apply job that follows batch with refs {"batch_id"}; tok (slot 0) passes
 * to it. 0, or -1 (the slot is not released: the caller's). */
static int follow_submit(st_state *st, long long batch, unsigned tok) {
    st_jobarg *ja = calloc(1, sizeof *ja);
    if (!ja) return -1;
    ja->st = st;
    ja->token = tok;
    ja->slot = 0;
    ja->batch_id = batch;
    ja->follow = 1;
    char refs[48];
    snprintf(refs, sizeof refs, "{\"batch_id\":%lld}", batch);
    long long id = app_jobs_submit_refs(st->a->jobs, "storage_apply", refs, apply_fn, ja, st_jobarg_destroy);
    if (id <= 0) {
        free(ja);
        return -1;
    }
    st_slot_set_job(st, 0, tok, id);
    return 0;
}

/* At the end of a following job: the next unfinished batch gets its job, one after the other;
 * the slot passes on without a gap. */
static void follow_next(st_jobarg *ja) {
    if (app_stopping()) return;
    long long next = next_open_batch(ja->st, ja->batch_id);
    if (next > 0 && follow_submit(ja->st, next, ja->token) == 0) ja->token = 0; /* now the next job's */
}

void st_follow_batches(st_state *st) {
    if (!st->a->jobs) return;
    long long first = next_open_batch(st, 0);
    if (first <= 0) return;
    long long busy = 0;
    unsigned tok = st_slot_take(st, 0, "storage_apply", &busy);
    if (!tok) return;
    if (follow_submit(st, first, tok)) {
        st_slot_release(st, 0, tok);
        fprintf(stderr, "storage: cannot start the job that follows batch %lld\n", first);
    }
}

#ifdef APP_TEST_HOOKS
/* Tests only (the hooks build): OKPHOTOS_TEST_RUNNER_TRACE=PATH appends a line with the name of
 * every point a storage_ops job passes to PATH and keeps the job at that point while the file
 * PATH.<point> exists (at most 60 s; a stop of the daemon ends it). Points: "idle" (the runner
 * found nothing to run and has not given its slot up), "exit" (its function is about to return),
 * "destroy" (its argument is about to be destroyed: the end of the slot). */
void st_test_runner_point(const char *point) {
    const char *trace = getenv("OKPHOTOS_TEST_RUNNER_TRACE");
    if (!trace || !*trace) return;
    char hold[PATH_MAX];
    if ((size_t)snprintf(hold, sizeof hold, "%s.%s", trace, point) >= sizeof hold) return;
    int fd = open(trace, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        char line[32];
        int n = snprintf(line, sizeof line, "%s\n", point);
        if (write(fd, line, (size_t)n) != n) fprintf(stderr, "storage: test trace %s: %s\n", trace, strerror(errno));
        close(fd);
    }
    for (int i = 0; i < 3000 && access(hold, F_OK) == 0 && !app_stopping(); i++) usleep(20000);
}
#endif

static int runner_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
#ifdef APP_TEST_HOOKS
    /* Tests only (the hooks build): OKPHOTOS_TEST_RUNNER_HOLD=PATH keeps a storage_ops job
     * running, before it touches anything, while PATH exists (at most 60 s; a cancel ends it). */
    const char *hold = getenv("OKPHOTOS_TEST_RUNNER_HOLD");
    for (int i = 0; hold && *hold && i < 3000 && access(hold, F_OK) == 0 && !ok_job_cancelled(job); i++) usleep(20000);
#endif
    int rc = execute(ja->st, job, 0, &ja->token);
#ifdef APP_TEST_HOOKS
    st_test_runner_point("exit");
#endif
    return rc;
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
    /* a stop of the daemon starts no runner: what is queued runs at the next start */
    if (app_stopping()) return -1;
    long long busy = 0;
    /* A runner is there: it is told to look once more before it gives its slot up (st_slot_take
     * records the kick under st->mu, st_runner_idle reads it under the same lock), so what the
     * caller committed before this call is run even when that runner had already found nothing. */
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
        char ext[17], now[32];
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
    sb_puts(&sql, "SELECT " OP_COLS " FROM ops o LEFT JOIN assets a ON a.id = o.asset_id WHERE 1");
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
        op_row_json(&b, s);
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
        /* storage Retry: an `op` event per retried operation (queued again at `now`) */
        if (retried) publish_ops(st, "o.state = 'queued' AND o.updated_at = ?1", 0, now, OP_EVENTS_MAX);
        if (retried) storage_kick(st->a);
    }
    sb_free(&conflict);
out:
    sj_free(b);
    return rc;
}

/* ---- empty trash (STORAGE.md 8.4) ---------------------------------------------------------- */

typedef struct trash_walk {
    char **rel;
    int64_t *size;
    size_t n, cap;
    ok_job *job;
} trash_walk;

/* collects the files below the trash first: an okdisk walk may not call into its own client */
static int trash_collect(const char *rel, int64_t size, time_t mtime, void *user) {
    (void)mtime;
    trash_walk *t = user;
    if (t->job && ok_job_cancelled(t->job)) return ST_E_CANCEL;
    if (t->n == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 64;
        char **nr = realloc(t->rel, nc * sizeof *nr);
        if (!nr) return -ENOMEM;
        t->rel = nr;
        int64_t *ns = realloc(t->size, nc * sizeof *ns);
        if (!ns) return -ENOMEM;
        t->size = ns;
        t->cap = nc;
    }
    if (!(t->rel[t->n] = strdup(rel))) return -ENOMEM;
    t->size[t->n++] = size;
    return 0;
}

/* Files in the trash that must stay (internal/storage EmptyTrash): the place of every asset row
 * that is not removed now (a live operation, a photo restored from the trash whose move back has
 * not run, a virtual copy) and of every live operation, each with its sidecar. */
static int trash_protected_locked(sqlite3 *db, const char *role, const char *rel) {
    static const char *const sql[] = {
        "SELECT count(*) FROM assets WHERE tier = ?1 AND (stored_path = ?2 OR stored_path || '.okp' = ?2) AND NOT "
        "(trashed_at IS NOT NULL AND live_ops = 0 AND copy_of IS NULL)",
        "SELECT count(*) FROM ops WHERE state IN " LIVE " AND ((src_root = ?1 AND (src = ?2 OR src || '.okp' = ?2)) OR "
        "(dst_root = ?1 AND (dst = ?2 OR dst || '.okp' = ?2)))",
        NULL};
    for (int i = 0; sql[i]; i++) {
        sqlite3_stmt *s = NULL;
        long long n = 1;
        if (sqlite3_prepare_v2(db, sql[i], -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, role, -1, SQLITE_STATIC);
            sqlite3_bind_text(s, 2, rel, -1, SQLITE_STATIC);
            if (sqlite3_step(s) == SQLITE_ROW) n = sqlite3_column_int64(s, 0);
        }
        sqlite3_finalize(s);
        if (n) return 1; /* also when it cannot be told: kept */
    }
    return 0;
}

static int trash_fn(ok_job *job, void *arg) {
    st_jobarg *ja = arg;
    st_state *st = ja->st;
    wire_job_unit(job, "files"); /* storage EmptyTrashJob */
    pthread_mutex_lock(&st->exec);
    long long files = 0, bytes = 0, assets = 0;
    int failed = 0, nskipped = 0;
    const char *skipped[2];
    /* the assets whose rows went, and their folders: the `assets` (trash) event */
    long long *gone = NULL, *gfolders = NULL;
    size_t ngone = 0, nfolders = 0;
    for (int i = 0; i < 2; i++) {
        st_root r;
        st_root_load(st, i ? "picked" : "working", &r);
        if (r.state != ST_ONLINE) { /* skipped: its assets stay */
            skipped[nskipped++] = i ? "picked" : "working";
            wire_job_log(job, "warn", "the %s root is not online; its trash is left as it is", i ? "picked" : "working");
            st_root_close(&r);
            continue;
        }
        int lock = !st_tier_remote(&r); /* never a->tier_mu across the network */
        trash_walk t;
        memset(&t, 0, sizeof t);
        t.job = job;
        int64_t sz;
        int w = st_t_is_dir(&r, ST_TRASH_DIR);
        if (w == 1) w = st_t_walk(&r, ST_TRASH_DIR, 0, trash_collect, NULL, &t);
        else if (w == 0 || w == -ENOENT) w = 0;
        sqlite3 *db = st->a->db;
        for (size_t k = 0; k < t.n && w != ST_E_CANCEL; k++) {
            if (job && ok_job_cancelled(job)) { w = ST_E_CANCEL; break; }
            if (lock) pthread_mutex_lock(&st->a->tier_mu);
            pthread_mutex_lock(&st->a->mu);
            int keep = trash_protected_locked(db, r.role, t.rel[k]);
            pthread_mutex_unlock(&st->a->mu);
            int e = keep ? 0 : st_t_remove(&r, t.rel[k]);
            if (lock) pthread_mutex_unlock(&st->a->tier_mu);
            if (keep) continue;
            if (e) { failed = 1; continue; }
            files++;
            bytes += t.size[k];
        }
        for (size_t k = 0; k < t.n; k++) free(t.rel[k]);
        free(t.rel);
        free(t.size);
        if (w == ST_E_CANCEL) { st_root_close(&r); failed = 2; break; }
        if (w) failed = 1;
        /* catalog rows of trashed assets whose trash operation committed and whose file is gone */
        long long *ids = NULL, *fids = NULL;
        char **paths = NULL;
        size_t n = 0;
        pthread_mutex_lock(&st->a->mu);
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id, stored_path, ifnull(folder_id, 0) FROM assets WHERE trashed_at IS NOT NULL AND tier = ? "
                                   "AND live_ops = 0 AND substr(stored_path, 1, 16) = '.okphotos/trash/' AND copy_of IS NULL",
                               -1, &s, NULL) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, r.role, -1, SQLITE_STATIC);
            while (sqlite3_step(s) == SQLITE_ROW) {
                long long *ni = realloc(ids, (n + 1) * sizeof *ni);
                if (ni) ids = ni;
                long long *nf = ni ? realloc(fids, (n + 1) * sizeof *nf) : NULL;
                if (nf) fids = nf;
                char **np = nf ? realloc(paths, (n + 1) * sizeof *np) : NULL;
                if (np) paths = np;
                if (!ni || !nf || !np) break;
                ids[n] = sqlite3_column_int64(s, 0);
                paths[n] = st_col_dup(s, 1);
                fids[n] = sqlite3_column_int64(s, 2);
                n++;
            }
        }
        sqlite3_finalize(s);
        pthread_mutex_unlock(&st->a->mu);
        for (size_t k = 0; k < n; k++) {
            if (!paths[k]) continue;
            if (lock) pthread_mutex_lock(&st->a->tier_mu);
            int sr = st_t_stat(&r, paths[k], &sz);
            if (sr == -ENOENT) { /* only a file that is really gone lets its row go */
                pthread_mutex_lock(&st->a->mu);
                int e = st_begin_locked(db);
                if (!e) e = st_asset_delete_locked(db, ids[k]);
                if (e) st_rollback_locked(db);
                else if (!st_commit_locked(db)) {
                    assets++;
                    long long *ng = realloc(gone, (ngone + 1) * sizeof *ng);
                    if (ng) gone = ng, gone[ngone++] = ids[k];
                    size_t f = 0;
                    while (f < nfolders && gfolders[f] != fids[k]) f++;
                    if (f == nfolders && fids[k] > 0) {
                        long long *nf = realloc(gfolders, (nfolders + 1) * sizeof *nf);
                        if (nf) gfolders = nf, gfolders[nfolders++] = fids[k];
                    }
                }
                pthread_mutex_unlock(&st->a->mu);
            } else if (sr) {
                failed = failed ? failed : 1; /* cannot tell: the row stays */
            }
            if (lock) pthread_mutex_unlock(&st->a->tier_mu);
        }
        for (size_t k = 0; k < n; k++) free(paths[k]);
        free(paths);
        free(ids);
        free(fids);
        st_root_close(&r);
    }
    pthread_mutex_unlock(&st->exec);
    /* storage EmptyTrash: the rows that went are announced (assets "trash", folder counts) */
    if (ngone) plan_refresh(st);
    if (ngone) {
        wire_ev_assets("trash", gone, ngone, gfolders, nfolders);
        wire_ev_folders("counts");
    }
    free(gone);
    free(gfolders);
    /* the result: storage TrashResult (skipped_roots omitted when empty), also when cancelled
     * or failed (Go's partial result) */
    char res[200];
    int rn = snprintf(res, sizeof res, "{\"files\":%lld,\"assets\":%lld,\"bytes\":%lld", files, assets, bytes);
    if (nskipped)
        rn += snprintf(res + rn, sizeof res - (size_t)rn, ",\"skipped_roots\":[\"%s\"%s%s%s]", skipped[0],
                       nskipped > 1 ? ",\"" : "", nskipped > 1 ? skipped[1] : "", nskipped > 1 ? "\"" : "");
    snprintf(res + rn, sizeof res - (size_t)rn, "}");
    wire_job_result(job, res);
    if (failed == 1) wire_job_fail(job, "internal_error", "some files in the trash could not be removed; see the daemon log");
    /* No closing progress: Go leaves the last one (the result says the rest). */
    fprintf(stderr, "storage: trash_empty: %s%s\n", res,
            failed == 2 ? " (cancelled)" : failed ? " (some files could not be removed)" : "");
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
