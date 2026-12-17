/* st_rebuild_install.c - the staged install of a rebuilt catalog (st_rebuild.h).
 *
 * Journal ROOT/state/catalog/rebuild/install.json, written by the install job and read here at the
 * next start, before anything opens the catalog:
 *   {"format":"okphotos-native-rebuild-install","version":1,"phase":"staged"|"installing",
 *    "rebuild_id":"rb_...","library_id":"<32 hex>","sha256":"<64 hex>","size":N,"assets":N,
 *    "replaced":"okphotos.db.replaced-<stamp>" (installing only),"staged_at":"<time>"}
 * staged      the candidate is checked again; a failure renames the journal to
 *             install.rejected-<stamp>.json and nothing else changes. Else the journal becomes
 *             "installing" with the name the current catalog will get.
 * installing  okphotos.db (its -wal and -shm first) -> replaced, candidate.db -> okphotos.db
 *             (never replacing anything), directories fsynced; each step is skipped when already
 *             done, so a crash anywhere is completed forward. Any other combination of files is
 *             not certain: the start stops and nothing is touched.
 * Only these files are ever renamed or removed; nothing outside ROOT/state/catalog is touched. */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "plat.h"
#include "st_rebuild.h"
#include "st_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CAND "candidate.db"
#define JOURNAL "install.json"

static int g_hook_ran;
int st_rebuild_hook_ran(void) { return __atomic_load_n(&g_hook_ran, __ATOMIC_ACQUIRE); }

static void lg(const char *fmt, const char *a, const char *b) {
    fprintf(stderr, "storage: rebuild install: ");
    fprintf(stderr, fmt, a ? a : "", b ? b : "");
    fputc('\n', stderr);
}

int st_rebuild_write_file(int dirfd, const char *name, const char *text) {
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", name);
    unlinkat(dirfd, tmp, 0);
    int fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -errno;
    size_t n = strlen(text), off = 0;
    int err = 0;
    while (off < n) {
        ssize_t k = write(fd, text + off, n - off);
        if (k < 0) { if (errno == EINTR) continue; err = -errno; break; }
        off += (size_t)k;
    }
    if (!err && fsync(fd) < 0) err = -errno;
    if (close(fd) < 0 && !err) err = -errno;
    if (!err && renameat(dirfd, tmp, dirfd, name) < 0) err = -errno;
    if (err) { unlinkat(dirfd, tmp, 0); return err; }
    return fsync(dirfd) < 0 ? -errno : 0;
}

static int exists_at(int dirfd, const char *name) {
    struct stat fst;
    if (fstatat(dirfd, name, &fst, AT_SYMLINK_NOFOLLOW) == 0) return 1;
    return errno == ENOENT ? 0 : -errno;
}

/* file:<path>?immutable=1: the candidate is closed, private and has no -wal or journal, and
 * nothing else opens it, so SQLite reads it without a lock or a -shm file of its own (a read-only
 * open of a WAL database would leave one beside it). malloc'd or NULL. */
char *st_rebuild_immutable_uri(const char *path) {
    sb b;
    sb_init(&b);
    sb_puts(&b, "file:");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '/' || *p == '.' || *p == '_' || *p == '-')
            sb_putn(&b, (const char *)p, 1);
        else sb_printf(&b, "%%%02X", *p);
    }
    sb_puts(&b, "?immutable=1");
    return sb_take(&b);
}

int st_rebuild_check_candidate(int rbfd, const char *path, const char *library_id, const char *want_sha, long long want_size,
                               char sha_out[65], long long *size_out, long long *assets, char *why, size_t cap) {
    struct stat fst;
    if (fstatat(rbfd, CAND, &fst, AT_SYMLINK_NOFOLLOW) < 0) { snprintf(why, cap, "no candidate: %s", strerror(errno)); return -1; }
    if (!S_ISREG(fst.st_mode) || fst.st_uid != geteuid() || (fst.st_mode & 077)) {
        snprintf(why, cap, "the candidate is not a private regular file of this user");
        return -1;
    }
    static const char *const side[] = {CAND "-wal", CAND "-journal", CAND "-shm", NULL};
    for (int i = 0; side[i]; i++)
        if (exists_at(rbfd, side[i]) != 0) { snprintf(why, cap, "%s is beside the candidate", side[i]); return -1; }
    if (want_size >= 0 && fst.st_size != want_size) { snprintf(why, cap, "the candidate's size changed"); return -1; }
    int fd = openat(rbfd, CAND, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { snprintf(why, cap, "cannot open the candidate: %s", strerror(errno)); return -1; }
    st_sha256 h;
    st_sha256_init(&h);
    unsigned char buf[65536];
    long long total = 0;
    for (;;) {
        ssize_t k = read(fd, buf, sizeof buf);
        if (k < 0) { if (errno == EINTR) continue; close(fd); snprintf(why, cap, "reading the candidate: %s", strerror(errno)); return -1; }
        if (k == 0) break;
        st_sha256_update(&h, buf, (size_t)k);
        total += k;
    }
    close(fd);
    uint8_t sum[32];
    char hex[65];
    st_sha256_final(&h, sum);
    st_hex(sum, 32, hex);
    if (total != fst.st_size || (want_sha && strcmp(want_sha, hex))) { snprintf(why, cap, "the candidate's SHA-256 changed"); return -1; }
    if (sha_out) memcpy(sha_out, hex, 65);
    if (size_out) *size_out = total;
    sqlite3 *db = NULL;
    int ok = 0;
    char *uri = st_rebuild_immutable_uri(path);
    if (uri && sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK) {
        sqlite3_stmt *s = NULL;
        int integ = sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW &&
                    !strcmp((const char *)sqlite3_column_text(s, 0), "ok") && sqlite3_step(s) == SQLITE_DONE;
        sqlite3_finalize(s);
        s = NULL;
        int lib = 0;
        if (integ && sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = 'library_id'", -1, &s, NULL) == SQLITE_OK &&
            sqlite3_step(s) == SQLITE_ROW)
            lib = sqlite3_column_text(s, 0) && !strcmp((const char *)sqlite3_column_text(s, 0), library_id);
        sqlite3_finalize(s);
        s = NULL;
        if (integ && lib && sqlite3_prepare_v2(db, "SELECT count(*) FROM assets", -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
            if (assets) *assets = sqlite3_column_int64(s, 0);
            ok = 1;
        }
        sqlite3_finalize(s);
        if (!integ) snprintf(why, cap, "the candidate fails SQLite's integrity check");
        else if (!lib) snprintf(why, cap, "the candidate is not of this library (settings.library_id)");
        else if (!ok) snprintf(why, cap, "the candidate has no assets table");
    } else {
        snprintf(why, cap, "SQLite cannot open the candidate");
    }
    free(uri);
    sqlite3_close(db);
    return ok ? 0 : -1;
}

/* the journal's fields */
typedef struct journal {
    char phase[16], rebuild_id[64], library_id[40], sha[72], replaced[96], staged_at[40];
    long long size, assets;
} journal;

static int jstr(const sj *o, const char *k, char *out, size_t cap) {
    const sj *v = sj_get(o, k);
    if (!v || v->t != SJ_STR || strlen(v->s) >= cap) return -1;
    snprintf(out, cap, "%s", v->s);
    return 0;
}

static int journal_read(int rbfd, journal *j) {
    memset(j, 0, sizeof *j);
    int fd = openat(rbfd, JOURNAL, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    sj *o = sj_parse(buf, (size_t)n);
    const sj *f = o ? sj_get(o, "format") : NULL, *v = o ? sj_get(o, "version") : NULL, *sz = o ? sj_get(o, "size") : NULL,
             *as = o ? sj_get(o, "assets") : NULL;
    int ok = o && o->t == SJ_OBJ && f && f->t == SJ_STR && !strcmp(f->s, "okphotos-native-rebuild-install") && v &&
             v->t == SJ_NUM && v->is_int && v->i == 1 && !jstr(o, "phase", j->phase, sizeof j->phase) &&
             !jstr(o, "rebuild_id", j->rebuild_id, sizeof j->rebuild_id) &&
             !jstr(o, "library_id", j->library_id, sizeof j->library_id) && !jstr(o, "sha256", j->sha, sizeof j->sha) &&
             strlen(j->sha) == 64 && sz && sz->t == SJ_NUM && sz->is_int && sz->i > 0 && as && as->t == SJ_NUM && as->is_int &&
             !jstr(o, "staged_at", j->staged_at, sizeof j->staged_at);
    if (ok) {
        j->size = sz->i;
        j->assets = as->i;
        jstr(o, "replaced", j->replaced, sizeof j->replaced);
        if (!strcmp(j->phase, "installing"))
            ok = !strncmp(j->replaced, "okphotos.db.replaced-", 21) && !strchr(j->replaced, '/');
        else ok = !strcmp(j->phase, "staged");
    }
    sj_free(o);
    return ok ? 0 : -1;
}

static int journal_write(int rbfd, const journal *j) {
    sb b;
    sb_init(&b);
    sb_puts(&b, "{\"format\":\"okphotos-native-rebuild-install\",\"version\":1,\"phase\":");
    sb_jstr(&b, j->phase);
    sb_puts(&b, ",\"rebuild_id\":");
    sb_jstr(&b, j->rebuild_id);
    sb_puts(&b, ",\"library_id\":");
    sb_jstr(&b, j->library_id);
    sb_puts(&b, ",\"sha256\":");
    sb_jstr(&b, j->sha);
    sb_printf(&b, ",\"size\":%lld,\"assets\":%lld,\"replaced\":", j->size, j->assets);
    sb_jstr(&b, j->replaced);
    sb_puts(&b, ",\"staged_at\":");
    sb_jstr(&b, j->staged_at);
    sb_puts(&b, "}\n");
    char *t = sb_take(&b);
    if (!t) return -ENOMEM;
    int r = st_rebuild_write_file(rbfd, JOURNAL, t);
    free(t);
    return r;
}

/* used by st_rebuild.c's install job */
int st_rebuild_stage(int rbfd, const char *rebuild_id, const char *library_id, const char *sha, long long size, long long assets);
int st_rebuild_stage(int rbfd, const char *rebuild_id, const char *library_id, const char *sha, long long size, long long assets) {
    journal j;
    memset(&j, 0, sizeof j);
    snprintf(j.phase, sizeof j.phase, "staged");
    snprintf(j.rebuild_id, sizeof j.rebuild_id, "%s", rebuild_id);
    snprintf(j.library_id, sizeof j.library_id, "%s", library_id);
    snprintf(j.sha, sizeof j.sha, "%s", sha);
    j.size = size;
    j.assets = assets;
    st_fmt_time(time(NULL), j.staged_at);
    return journal_write(rbfd, &j);
}

static int open_dir_at(int dirfd, const char *name) {
    return openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* renames a database file with its -wal and -shm (those first), never replacing anything */
static int move_db(int fromfd, const char *from, int tofd, const char *to) {
    static const char *const suf[] = {"-wal", "-shm", ""};
    for (int i = 0; i < 3; i++) {
        char f[160], t[160];
        snprintf(f, sizeof f, "%s%s", from, suf[i]);
        snprintf(t, sizeof t, "%s%s", to, suf[i]);
        if (app_rename_noreplace(fromfd, f, tofd, t) < 0 && !(errno == ENOENT && i < 2)) return -errno;
    }
    return 0;
}

int storage_rebuild_recover(app *a) {
    __atomic_store_n(&g_hook_ran, 1, __ATOMIC_RELEASE);
    if (!a || !a->root || a->db) return -1;
    int rootfd = open(a->root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int sfd = rootfd >= 0 ? open_dir_at(rootfd, "state") : -1;
    int cfd = sfd >= 0 ? open_dir_at(sfd, "catalog") : -1;
    int rbfd = cfd >= 0 ? open_dir_at(cfd, "rebuild") : -1;
    int e = errno, rc = -1;
    if (rootfd >= 0) close(rootfd);
    if (sfd >= 0) close(sfd);
    if (cfd < 0) { lg("cannot open state/catalog: %s%s", strerror(e), NULL); return -1; }
    if (rbfd < 0) {
        close(cfd);
        if (e == ENOENT) return 0; /* nothing was ever staged */
        lg("cannot open state/catalog/rebuild: %s%s", strerror(e), NULL);
        return -1;
    }
    journal j;
    int jr = journal_read(rbfd, &j);
    if (jr == 1) { rc = 0; goto out; } /* a candidate without a journal is never installed */
    if (jr < 0) {
        lg("state/catalog/rebuild/install.json cannot be read; not starting (remove it with the daemon stopped to "
           "start without installing the rebuilt catalog)%s%s", NULL, NULL);
        goto out;
    }
    char cand_path[4096];
    snprintf(cand_path, sizeof cand_path, "%s/state/catalog/rebuild/" CAND, a->root);
    if (!strcmp(j.phase, "staged")) {
        char why[200];
        int cat = exists_at(cfd, "okphotos.db");
        if (cat < 0) { lg("cannot examine the catalog: %s%s", strerror(-cat), NULL); goto out; }
        int bad = strcmp(j.library_id, a->library_id) != 0;
        if (bad) snprintf(why, sizeof why, "it was staged for another library");
        else if (!cat) bad = 1, snprintf(why, sizeof why, "there is no catalog to keep beside it");
        else bad = st_rebuild_check_candidate(rbfd, cand_path, a->library_id, j.sha, j.size, NULL, NULL, NULL, why, sizeof why) != 0;
        if (bad) {
            char stamp[32], rej[96];
            st_fmt_stamp(time(NULL), stamp);
            snprintf(rej, sizeof rej, "install.rejected-%s.json", stamp);
            if (app_rename_noreplace(rbfd, JOURNAL, rbfd, rej) < 0 || fsync(rbfd) < 0) {
                lg("rejecting the staged candidate failed: %s%s", strerror(errno), NULL);
                goto out;
            }
            fprintf(stderr, "storage: rebuild install: the staged candidate %s is NOT installed (%s); the current catalog "
                            "stays (journal kept as state/catalog/rebuild/%s)\n", j.rebuild_id, why, rej);
            rc = 0;
            goto out;
        }
        char stamp[32];
        st_fmt_stamp(time(NULL), stamp);
        snprintf(j.replaced, sizeof j.replaced, "okphotos.db.replaced-%s", stamp);
        while (exists_at(cfd, j.replaced) != 0 && strlen(j.replaced) + 1 < sizeof j.replaced - 8) strcat(j.replaced, "x");
        if (exists_at(cfd, j.replaced) != 0) { lg("no free name for the previous catalog%s%s", NULL, NULL); goto out; }
        snprintf(j.phase, sizeof j.phase, "installing");
        if (journal_write(rbfd, &j)) { lg("writing the journal failed%s%s", NULL, NULL); goto out; }
    }
    /* installing: complete it forward */
    int cat = exists_at(cfd, "okphotos.db"), cand = exists_at(rbfd, CAND), rep = exists_at(cfd, j.replaced);
    if (cat < 0 || cand < 0 || rep < 0) { lg("cannot examine the catalog files%s%s", NULL, NULL); goto out; }
    if (cand && cat && !rep) {
        int r = move_db(cfd, "okphotos.db", cfd, j.replaced);
        if (r || fsync(cfd) < 0) { lg("keeping the previous catalog failed: %s%s", strerror(r ? -r : errno), NULL); goto out; }
        cat = 0;
        rep = 1;
    }
    if (cand && !cat && rep) {
        if (app_rename_noreplace(rbfd, CAND, cfd, "okphotos.db") < 0 || fsync(cfd) < 0 || fsync(rbfd) < 0) {
            lg("installing the candidate failed: %s%s", strerror(errno), NULL);
            goto out;
        }
        cand = 0;
        cat = 1;
    }
    if (cand || !cat || !rep) {
        fprintf(stderr, "storage: rebuild install: uncertain state (catalog %s, candidate %s, %s %s); not starting, nothing "
                        "changed\n", cat ? "present" : "missing", cand ? "present" : "missing", j.replaced, rep ? "present" : "missing");
        goto out;
    }
    unlinkat(rbfd, "rebuild.json", 0);
    unlinkat(rbfd, "report.json", 0);
    if (unlinkat(rbfd, JOURNAL, 0) < 0 && errno != ENOENT) { lg("removing the journal failed: %s%s", strerror(errno), NULL); goto out; }
    fsync(rbfd);
    fprintf(stderr, "storage: rebuild install: the rebuilt catalog %s is installed (%lld photos); the previous one is kept as "
                    "state/catalog/%s\n", j.rebuild_id, j.assets, j.replaced);
    rc = 0;
out:
    close(rbfd);
    close(cfd);
    return rc;
}
