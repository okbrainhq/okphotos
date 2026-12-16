/* cases.c - the C side of the Go differential (native/compat/events/run.sh, oracle.go).
 *
 *   cases gen SEED N   write N random cases (the format is in oracle.go)
 *   cases run          answer the cases on stdin with the native wire layer, one hex line each
 *
 * The answers must equal oracle.go's byte for byte. Stream cases (T) run in a child process so
 * the event ids start where a new Go hub's do. No backslash-u spelled in this file (see
 * wire_json.c). */
#include "wire_events.h"
#include "wire_jobs.h"
#include "wire_json.h"

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- random cases ---------------------------------------------------------------------------- */

static uint64_t rs;
static unsigned rnd(unsigned n)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return n ? (unsigned)(rs % n) : 0;
}

static void hexs(FILE *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) fprintf(o, "%02x", (unsigned char)s[i]);
}

/* Random bytes biased to the interesting ones. */
static size_t rand_bytes_nul(char *out, size_t cap, int nul)
{
    static const char *const pieces[] = {
        "<", ">", "&", "\"", "\\", "/", "\b", "\f", "\n", "\r", "\t", "\x01", "\x1f", "\x7f", " ", "a", "Z", "0",
        "\xc3\xa9", "\xe2\x80\xa8", "\xe2\x80\xa9", "\xe2\x82\xac", "\xf0\x9f\x98\x80", "\xef\xbf\xbd", /* valid */
        "\x80", "\xc0\xaf", "\xc3", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe0\x80\xaf", "\xff", "\xfe", "\xf0\x9f\x98",
        "\xe2\x80", "\xc2\x80", "\xdf\xbf", "\xee\x80\x80", "\xf8\x88\x80\x80\x80", "\xed\x9f\xbf", "\x00"};
    size_t n = 0, k = rnd(12);
    for (size_t i = 0; i < k; i++) {
        const char *p = pieces[rnd(sizeof pieces / sizeof *pieces - (nul ? 0 : 1))];
        size_t l = p[0] ? strlen(p) : 1;
        if (n + l >= cap) break;
        memcpy(out + n, p, l);
        n += l;
    }
    return n;
}

/* C strings: no NUL (the S cases test it with lengths) */
static size_t rand_bytes(char *out, size_t cap) { return rand_bytes_nul(out, cap, 0); }

static void rand_json(wire_buf *b, int depth);

static void rand_ws(wire_buf *b)
{
    static const char *const w[] = {"", "", "", " ", "\n", "\t", "\r\n ", "  "};
    wire_buf_puts(b, w[rnd(8)]);
}

static void rand_jstring(wire_buf *b)
{
    wire_buf_puts(b, "\"");
    int k = (int)rnd(6);
    for (int i = 0; i < k; i++) {
        switch (rnd(10)) {
        case 0: wire_buf_puts(b, "<a&b>"); break;
        case 1: { char e[7] = {'\\', 'u', "0123456789abcdefABCDEF"[rnd(22)], "0d"[rnd(2)], "0a8"[rnd(3)], "0f1"[rnd(3)], 0}; wire_buf_puts(b, e); break; }
        case 2: { char e[3] = {'\\', "\"\\/bfnrt"[rnd(8)], 0}; wire_buf_puts(b, e); break; }
        case 3: wire_buf_puts(b, "\xe2\x80\xa8\xe2\x80\xa9"); break;
        case 4: wire_buf_puts(b, "\xff\xc3"); break;
        case 5: wire_buf_puts(b, "\xc3\xa9t\xc3\xa9"); break;
        default: wire_buf_puts(b, "x y"); break;
        }
    }
    wire_buf_puts(b, "\"");
}

static void rand_json(wire_buf *b, int depth)
{
    static const char *const nums[] = {"0", "-0", "1", "-12", "3.25", "1e5", "1E+2", "2.5e-3", "123456789012345678", "0.0"};
    switch (depth > 3 ? rnd(4) : rnd(7)) {
    case 0: wire_buf_puts(b, nums[rnd(10)]); break;
    case 1: rand_jstring(b); break;
    case 2: wire_buf_puts(b, rnd(2) ? "true" : "false"); break;
    case 3: wire_buf_puts(b, "null"); break;
    case 4:
    case 5: {
        wire_buf_puts(b, "{");
        int k = (int)rnd(4);
        for (int i = 0; i < k; i++) {
            if (i) wire_buf_puts(b, ",");
            rand_ws(b);
            rand_jstring(b);
            rand_ws(b);
            wire_buf_puts(b, ":");
            rand_ws(b);
            rand_json(b, depth + 1);
            rand_ws(b);
        }
        wire_buf_puts(b, "}");
        break;
    }
    default: {
        wire_buf_puts(b, "[");
        int k = (int)rnd(4);
        for (int i = 0; i < k; i++) {
            if (i) wire_buf_puts(b, ",");
            rand_ws(b);
            rand_json(b, depth + 1);
            rand_ws(b);
        }
        wire_buf_puts(b, "]");
    }
    }
}

static char *rand_doc(int object, int mutate)
{
    wire_buf b;
    wire_buf_init(&b);
    rand_ws(&b);
    if (object) {
        wire_buf_puts(&b, "{\"k\":");
        rand_json(&b, 1);
        wire_buf_puts(&b, ",\"n\":");
        rand_json(&b, 1);
        wire_buf_puts(&b, "}");
    } else {
        rand_json(&b, 0);
    }
    rand_ws(&b);
    char *s = wire_buf_take(&b);
    if (mutate && s && *s) {
        size_t n = strlen(s), i = rnd((unsigned)n);
        static const char junk[] = ",:{}[]\"x0-.e \\";
        if (rnd(2)) memmove(s + i, s + i + 1, n - i); /* delete one byte */
        else s[i] = junk[rnd(sizeof junk - 1)];
    }
    return s;
}

static void hex_str(FILE *o, const char *s) { hexs(o, s, strlen(s)); }

static const char *const KINDS[] = {"import_scan", "import", "export", "backup", "storage_verify"};
static const char *const STATES[] = {"queued", "running", "done", "failed", "cancelled"};
static const char *const UNITS[] = {"files", "bytes", "assets", "steps"};

static void gen_job(FILE *o, const char *sep, int final_only, unsigned idn)
{
    char m[256];
    size_t ml = rand_bytes(m, sizeof m);
    long long created = 1765000000 + rnd(100000000);
    const char *st = final_only ? STATES[2 + rnd(3)] : STATES[rnd(5)];
    fprintf(o, "j_%05u%s%s%s%s%s%u%s%u%s%s%s", idn ? idn : rnd(200000), sep, KINDS[rnd(5)], sep, st, sep, rnd(1000), sep, rnd(100000), sep,
            UNITS[rnd(4)], sep);
    hexs(o, m, ml);
    fprintf(o, "%s%lld%s", sep, created, sep);
    if (rnd(3)) fprintf(o, "%lld", created + rnd(100)); else fputs("-", o);
    fputs(sep, o);
    if (rnd(2)) fprintf(o, "%lld", created + 100 + rnd(100)); else fputs("-", o);
    fputs(sep, o);
    if (rnd(2)) {
        char em[256];
        size_t el = rand_bytes(em, sizeof em);
        fprintf(o, "%s%s", rnd(2) ? "interrupted" : "io_error", sep);
        hexs(o, em, el);
    } else {
        fprintf(o, "-%s-", sep);
    }
    fputs(sep, o);
    if (rnd(2)) {
        char *r = rand_doc(1, 0);
        hex_str(o, r);
        free(r);
    } else {
        fputs("-", o);
    }
    fputs(sep, o);
    if (rnd(2)) {
        static const char *const refs[] = {"{\"scan_id\":\"sc_0009\",\"import_id\":\"i_00007\"}", "{\"batch_id\":42}", "{}",
                                           "{\"role\":\"picked\"}", "{\"z\":1,\"a\":\"<&>\",\"m\":-3}"};
        hex_str(o, refs[rnd(5)]);
    } else {
        fputs("-", o);
    }
}

static void gen_ids(FILE *o, unsigned max)
{
    unsigned k = rnd(max + 1);
    if (k == 0) {
        fputs(rnd(2) ? "=" : "-", o);
        return;
    }
    for (unsigned i = 0; i < k; i++) fprintf(o, "%s%u", i ? "." : "", rnd(100000));
}

/* One event as E arguments joined by sep; key_n makes the throttling key unique in a stream. */
static void gen_event(FILE *o, const char *sep, int name, unsigned key_n)
{
    char s[256];
    size_t sl;
    switch (name) {
    case 0: {
        fprintf(o, "op%s", sep);
        char *d = rand_doc(1, 0);
        hex_str(o, d);
        free(d);
        break;
    }
    case 1: {
        static const char *const ph[] = {"copy", "release", "done"};
        fprintf(o, "batch%s%u%s", sep, key_n, sep);
        if (rnd(2)) hex_str(o, "j_00012"); else fputs("-", o);
        for (int i = 0; i < 8; i++) fprintf(o, "%s%u", sep, rnd(1000000));
        fprintf(o, "%s%s", sep, ph[rnd(3)]);
        break;
    }
    case 2:
        fprintf(o, "plan%s", sep);
        hex_str(o, "p_0042");
        for (int i = 0; i < 7; i++) fprintf(o, "%s%u", sep, rnd(100000));
        break;
    case 3: {
        static const char *const roles[] = {"working", "picked", "backup"};
        static const char *const rst[] = {"unset", "online", "offline", "foreign", "stalled"};
        fprintf(o, "root%s%s%s", sep, roles[key_n % 3], sep);
        if (rnd(2)) { sl = rand_bytes(s, sizeof s); hexs(o, s, sl); } else fputs("-", o);
        fprintf(o, "%s%s%s%u%s", sep, rst[rnd(5)], sep, 1765000000 + rnd(1000000), sep);
        if (rnd(2)) { sl = rand_bytes(s, sizeof s); hexs(o, s, sl); } else fputs("-", o);
        break;
    }
    case 4: {
        fprintf(o, "cache%s", sep);
        char *d = rand_doc(1, 0);
        hex_str(o, d);
        free(d);
        break;
    }
    case 5: {
        static const char *const bst[] = {"idle", "running", "failed"};
        fprintf(o, "backup%s%s%s", sep, bst[rnd(3)], sep);
        if (rnd(2)) { char *d = rand_doc(1, 0); hex_str(o, d); free(d); } else fputs("-", o);
        fputs(sep, o);
        if (rnd(2)) fprintf(o, "%u", 1765000000 + rnd(1000000)); else fputs("-", o);
        fputs(sep, o);
        if (rnd(2)) { fprintf(o, "io_error%s", sep); sl = rand_bytes(s, sizeof s); hexs(o, s, sl); } else fprintf(o, "-%s-", sep);
        break;
    }
    case 6: {
        static const char *const ph[] = {"copy", "store", "done"};
        char iid[32];
        snprintf(iid, sizeof iid, "i_%05u", key_n);
        fprintf(o, "import%s", sep);
        hex_str(o, iid);
        fputs(sep, o);
        hex_str(o, "j_00007");
        fprintf(o, "%s%s", sep, ph[rnd(3)]);
        for (int i = 0; i < 5; i++) fprintf(o, "%s%u", sep, rnd(1000000));
        fprintf(o, "%s%u", sep, rnd(2));
        break;
    }
    case 7: {
        static const char *const rs_[] = {"marks", "edit", "import", "trash", "thumbs", "restore", "copy", "duplicate"};
        fprintf(o, "assets%s%s%s", sep, rs_[rnd(8)], sep);
        gen_ids(o, rnd(10) == 0 ? 520 : 6);
        fputs(sep, o);
        gen_ids(o, 4);
        break;
    }
    case 8: {
        static const char *const fr[] = {"create", "rename", "move", "delete", "import", "counts", "restore"};
        fprintf(o, "folders%s%s", sep, fr[rnd(7)]);
        break;
    }
    case 9: {
        static const char *const ds[] = {"fetching", "decoding", "ready", "failed"};
        char sid[32];
        snprintf(sid, sizeof sid, "s_%u", key_n);
        fprintf(o, "develop%s", sep);
        hex_str(o, sid);
        fprintf(o, "%s%s%s", sep, ds[rnd(4)], sep);
        if (rnd(2)) { sl = rand_bytes(s, sizeof s); hexs(o, s, sl); } else fputs("-", o);
        fprintf(o, "%s%u", sep, rnd(2));
        break;
    }
    case 10: fprintf(o, "settings"); break;
    default:
        fprintf(o, "job%s", sep);
        gen_job(o, sep, 0, key_n + 1);
        break;
    }
}

static int gen(unsigned long long seed, int n)
{
    rs = seed * 2654435761u + 88172645463325252ull;
    for (int i = 0; i < n; i++) {
        char s[512];
        size_t sl;
        switch (i % 8) {
        case 0: fputs("S\t", stdout); sl = rand_bytes_nul(s, sizeof s, 1); hexs(stdout, s, sl); break;
        case 1: { fputs("R\t", stdout); char *d = rand_doc(rnd(2), rnd(3) == 0); hex_str(stdout, d); free(d); break; }
        case 2: fputs("J\t", stdout); gen_job(stdout, "\t", 0, 0); break;
        case 3:
            fprintf(stdout, "L\t%llu\t%s\t", 1765000000000ull + rnd(1000000000), rnd(2) ? "info" : "warn");
            sl = rand_bytes(s, sizeof s);
            hexs(stdout, s, sl);
            break;
        case 4: case 5: fputs("E\t", stdout); gen_event(stdout, "\t", (int)rnd(11), rnd(1000)); break;
        case 6: {
            char *st = rand_doc(1, 0), *jb = rand_doc(0, 0);
            fprintf(stdout, "H\t%u\t%u\t", 1 + rnd(2), 1765000000 + rnd(1000000));
            hex_str(stdout, st);
            fputs("\t", stdout);
            hex_str(stdout, jb);
            free(st);
            free(jb);
            break;
        }
        default: {
            char *st = rand_doc(1, 0);
            fputs("T\t", stdout);
            hex_str(stdout, st);
            free(st);
            fprintf(stdout, "\t%u", 1765000000 + rnd(1000000));
            int k = 1 + (int)rnd(14), ops = 0, once[12] = {0};
            for (int j = 0; j < k; j++) {
                int nm = (int)rnd(12);
                if ((nm == 2 || nm == 4 || nm == 8) && once[nm]++) continue; /* keyless throttled: once */
                if (nm == 0 && ops++ >= 12) continue; /* past 10 they are dropped: both sides */
                fputs("\t", stdout);
                gen_event(stdout, ",", nm, (unsigned)j + 1000u * rnd(3));
            }
        }
        }
        fputs("\n", stdout);
    }
    return 0;
}

/* ---- answering ----------------------------------------------------------------------------- */

static char *unhex(const char *h, size_t *n)
{
    size_t l = strlen(h) / 2;
    char *o = malloc(l + 1);
    for (size_t i = 0; i < l; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        o[i] = (char)v;
    }
    o[l] = '\0';
    if (n) *n = l;
    return o;
}

static char *opt(const char *f) { return strcmp(f, "-") == 0 ? NULL : unhex(f, NULL); }

static size_t split(char *s, char sep, char **f, size_t max)
{
    size_t n = 0;
    for (char *p = s; p && n < max;) {
        f[n++] = p;
        p = strchr(p, sep);
        if (p) *p++ = '\0';
    }
    return n;
}

static long long *parse_ids(const char *s, size_t *n)
{
    *n = 0;
    if (strcmp(s, "-") == 0) return NULL;
    long long *v = malloc(600 * sizeof *v);
    if (strcmp(s, "=") == 0) return v;
    char *c = strdup(s), *f[600];
    size_t k = split(c, '.', f, 600);
    for (size_t i = 0; i < k; i++) v[i] = atoll(f[i]);
    *n = k;
    free(c);
    return v;
}

/* The Job object of J fields f[0..13]. */
static char *job_of(char **f)
{
    char *msg = unhex(f[6], NULL), *em = strcmp(f[10], "-") ? unhex(f[11], NULL) : NULL;
    char *res = opt(f[12]), *refs_raw = opt(f[13]);
    char *refs = refs_raw ? wire_jobs_refs(refs_raw) : NULL;
    wire_buf rb;
    wire_buf_init(&rb);
    char *resc = NULL;
    if (res && wire_json_compact(&rb, res, strlen(res)) == 0) resc = wire_buf_take(&rb);
    else wire_buf_free(&rb);
    wire_job_view v = {f[0], f[1], f[2], atoll(f[3]), atoll(f[4]), f[5], msg, atoll(f[7]),
                       strcmp(f[8], "-") ? atoll(f[8]) : 0, strcmp(f[9], "-") ? atoll(f[9]) : 0,
                       strcmp(f[10], "-") ? f[10] : NULL, em, resc, refs};
    char *o = wire_jobs_format(&v);
    free(msg);
    free(em);
    free(res);
    free(refs_raw);
    free(refs);
    free(resc);
    return o;
}

/* Data of event f (E arguments); *name, *key, *final for publishing it. */
static char *event_of(char **f, const char **name)
{
    *name = f[0];
    char *a = NULL, *b = NULL, *r = NULL;
    if (strcmp(f[0], "op") == 0) {
        a = opt(f[1]);
        r = wire_evd_op(a);
    } else if (strcmp(f[0], "batch") == 0) {
        a = opt(f[2]);
        wire_batch x = {atoll(f[1]), a, atoll(f[3]), atoll(f[4]), atoll(f[5]), atoll(f[6]), atoll(f[7]), atoll(f[8]),
                        atoll(f[9]), atoll(f[10]), f[11]};
        r = wire_evd_batch(&x);
    } else if (strcmp(f[0], "plan") == 0) {
        a = opt(f[1]);
        wire_plan x = {a, atoll(f[2]), atoll(f[3]), atoll(f[4]), atoll(f[5]), atoll(f[6]), atoll(f[7]), atoll(f[8])};
        r = wire_evd_plan(&x);
    } else if (strcmp(f[0], "root") == 0) {
        a = opt(f[2]);
        b = opt(f[5]);
        r = wire_evd_root(f[1], a, f[3], (time_t)atoll(f[4]), b);
    } else if (strcmp(f[0], "cache") == 0) {
        a = opt(f[1]);
        r = wire_evd_cache(a);
    } else if (strcmp(f[0], "backup") == 0) {
        a = opt(f[2]);
        b = strcmp(f[4], "-") ? unhex(f[5], NULL) : NULL;
        r = wire_evd_backup(f[1], a, strcmp(f[3], "-") ? (time_t)atoll(f[3]) : 0, strcmp(f[4], "-") ? f[4] : NULL, b);
    } else if (strcmp(f[0], "import") == 0) {
        a = opt(f[1]);
        b = opt(f[2]);
        wire_import x = {a, b, f[3], atoll(f[4]), atoll(f[5]), atoll(f[6]), atoll(f[7]), atoll(f[8]), atoi(f[9])};
        r = wire_evd_import(&x);
    } else if (strcmp(f[0], "assets") == 0) {
        size_t ni, nf;
        long long *ids = parse_ids(f[2], &ni), *fids = parse_ids(f[3], &nf);
        r = wire_evd_assets(f[1], ids, ni, fids, nf);
        free(ids);
        free(fids);
    } else if (strcmp(f[0], "folders") == 0) {
        r = wire_evd_folders(f[1]);
    } else if (strcmp(f[0], "develop") == 0) {
        a = opt(f[1]);
        b = opt(f[3]);
        r = wire_evd_develop(a, f[2], b, atoi(f[4]));
    } else if (strcmp(f[0], "settings") == 0) {
        r = strdup("{}");
    } else if (strcmp(f[0], "job") == 0) {
        char *j = job_of(f + 1);
        wire_buf w;
        wire_buf_init(&w);
        wire_buf_puts(&w, "{\"job\":");
        wire_buf_puts(&w, j ? j : "null");
        wire_buf_puts(&w, "}");
        free(j);
        r = wire_buf_take(&w);
    }
    free(a);
    free(b);
    return r;
}

static int publish(char **f)
{
    if (strcmp(f[0], "job") == 0) {
        const char *name;
        char *d = event_of(f, &name);
        const char *st = f[3];
        int fin = !strcmp(st, "done") || !strcmp(st, "failed") || !strcmp(st, "cancelled");
        int rc = wire_events_emit("job", f[1], d, fin);
        free(d);
        return rc;
    }
    /* the typed constructors (validation and key derivation included) */
    if (strcmp(f[0], "settings") == 0) return wire_ev_settings();
    const char *name;
    char *d = event_of(f, &name);
    int rc = d ? wire_events_publish_json(name, d) : -1;
    free(d);
    return rc;
}

static char *stream_case(char **f, size_t nf)
{
    int p[2];
    if (pipe(p) != 0) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        wire_buf out;
        wire_buf_init(&out);
        if (wire_events_start(NULL) != 0) _exit(2);
        unsigned long long hid;
        wire_sub *s = wire_events_subscribe(&hid);
        if (!s) _exit(3);
        for (size_t i = 3; i < nf; i++) {
            char *ev = strdup(f[i]), *a[40];
            size_t na = split(ev, ',', a, 40);
            (void)na;
            if (publish(a) != 0) fprintf(stderr, "cases: publish %s failed: %s\n", a[0], strerror(errno));
            free(ev);
        }
        char *st = unhex(f[1], NULL);
        char *hello = wire_events_hello_data(1, (time_t)atoll(f[2]), st, "[]");
        free(st);
        int fd = wire_events_stream(s, hello);
        free(hello);
        if (fd < 0) _exit(4);
        char buf[65536];
        for (;;) {
            struct pollfd pf = {fd, POLLIN, 0};
            if (poll(&pf, 1, 300) <= 0) break;
            ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) break;
            wire_buf_put(&out, buf, (size_t)n);
        }
        wire_events_stop();
        close(fd);
        if (out.n && write(p[1], out.p, out.n) != (ssize_t)out.n) _exit(5);
        wire_buf_free(&out);
        _exit(0);
    }
    close(p[1]);
    wire_buf r;
    wire_buf_init(&r);
    char buf[65536];
    ssize_t n;
    while ((n = read(p[0], buf, sizeof buf)) > 0) wire_buf_put(&r, buf, (size_t)n);
    close(p[0]);
    int status;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        wire_buf_free(&r);
        return strdup("CHILD FAILED");
    }
    return wire_buf_take(&r);
}

static int run(void)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    while ((len = getline(&line, &cap, stdin)) > 0) {
        if (line[len - 1] == '\n') line[--len] = '\0';
        char *f[64];
        size_t nf = split(line, '\t', f, 64);
        char *r = NULL;
        wire_buf b;
        wire_buf_init(&b);
        if (strcmp(f[0], "S") == 0) {
            size_t n;
            char *s = unhex(f[1], &n);
            wire_json_strn(&b, s, n);
            free(s);
            r = wire_buf_take(&b);
        } else if (strcmp(f[0], "R") == 0) {
            size_t n;
            char *s = unhex(f[1], &n);
            r = wire_json_compact(&b, s, n) == 0 ? wire_buf_take(&b) : (wire_buf_free(&b), strdup("ERR"));
            free(s);
        } else if (strcmp(f[0], "J") == 0) {
            r = job_of(f + 1);
        } else if (strcmp(f[0], "L") == 0) {
            char *m = unhex(f[3], NULL);
            wire_buf_puts(&b, "{\"t\":");
            wire_json_time_ms(&b, atoll(f[1]));
            wire_buf_puts(&b, ",\"level\":");
            wire_json_str(&b, f[2]);
            wire_buf_puts(&b, ",\"msg\":");
            wire_json_str(&b, m);
            wire_buf_puts(&b, "}");
            free(m);
            r = wire_buf_take(&b);
        } else if (strcmp(f[0], "E") == 0) {
            const char *name;
            r = event_of(f + 1, &name);
        } else if (strcmp(f[0], "H") == 0) {
            char *st = unhex(f[3], NULL), *jb = unhex(f[4], NULL);
            r = wire_events_hello_data(atoi(f[1]), (time_t)atoll(f[2]), st, jb);
            if (!r) r = strdup("ERR");
            free(st);
            free(jb);
        } else if (strcmp(f[0], "T") == 0) {
            r = stream_case(f, nf);
        }
        if (!r) r = strdup("NULL");
        for (const char *p = r; *p; p++) printf("%02x", (unsigned char)*p);
        printf("\n");
        free(r);
    }
    free(line);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "gen") == 0) return gen(strtoull(argv[2], NULL, 10), atoi(argv[3]));
    if (argc == 2 && strcmp(argv[1], "run") == 0) return run();
    fprintf(stderr, "usage: cases gen SEED N | cases run\n");
    return 2;
}
