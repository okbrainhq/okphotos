/* im.h - internals of the native import module (import.c, im_*.c).
 *
 * The module serves docs/API.md section 7 (C4 import) for the native daemon, restricted to one
 * library root ROOT laid out as
 *
 *   ROOT/state/catalog/okphotos.db   catalog (every migration of internal/catalog/migrations)
 *   ROOT/inbox/                      files waiting to be imported (POST /api/import/upload)
 *   ROOT/originals/                  the working root: library folder F, file N is originals/F/N
 *   ROOT/cache/thumbs|previews/      renditions, ab/cd/<sha>-<rev>.jpg (STORAGE.md 4)
 *   ROOT/temp/                       part files of imports and uploads
 *
 * Every filesystem path the API accepts must lie inside ROOT/inbox or ROOT/originals and is
 * opened component by component with O_NOFOLLOW: symlinks are refused, never followed.
 *
 * Locking: G.mu (module state: scans, running jobs) may be taken before a->mu (the shared
 * catalog connection), never the other way round. Neither is held during file I/O or decoding.
 */
#ifndef OKPHOTOS_NATIVE_IM_H
#define OKPHOTOS_NATIVE_IM_H

#include "app.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

/* Job ids as the API shows them (docs/API.md 2.3, internal/jobs: "j_00041"). */
#define IM_JOB_ID_FMT "j_%05lld"

#define IM_THUMB_EDGE    384u
#define IM_THUMB_Q       85
#define IM_PREVIEW_EDGE  2048u
#define IM_PREVIEW_Q     90
#define IM_SCAN_TTL_SEC  3600
#define IM_MAX_SCANS     64
#define IM_MIN_FREE      (64LL << 20) /* free bytes an import or upload keeps on ROOT */
#define IM_MAX_FILE      (4LL << 30)  /* largest file the module decodes for renditions */
#define IM_LIST_MAX      5000
#define IM_BODY_MAX      (1u << 20)

/* ---- im_json.c: JSON output and request bodies ----------------------------------------- */

typedef struct im_jb {
    char *p;
    size_t n, cap;
    int oom;
} im_jb;

void im_jb_free(im_jb *b);
void im_jb_raw(im_jb *b, const char *s);
void im_jb_rawn(im_jb *b, const char *s, size_t n);
void im_jb_fmt(im_jb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* A JSON string: escaped like Go's encoding/json (<, >, & and U+2028/9 as \u escapes);
 * invalid UTF-8 becomes U+FFFD. NULL writes null. */
void im_jb_str(im_jb *b, const char *s);
void im_jb_strn(im_jb *b, const char *s, size_t n);
/* A quoted RFC 3339 UTC timestamp; nanoseconds are written like Go's RFC3339Nano unless
 * whole_seconds. */
void im_jb_time(im_jb *b, int64_t unix_ns, int whole_seconds);
const char *im_jb_cstr(im_jb *b); /* NULL after an allocation failure */

/* A request body parsed with SQLite JSON1 on a private in-memory connection. */
typedef struct im_body {
    sqlite3 *db;
    char *text;
} im_body;

enum { IM_JT_MISSING = 0, IM_JT_NULL, IM_JT_STRING, IM_JT_NUMBER, IM_JT_BOOL, IM_JT_ARRAY,
       IM_JT_OBJECT };

int im_body_open(im_body *jb, char *text); /* takes text; 0, or -1 if not one JSON object */
void im_body_close(im_body *jb);
/* First top-level key not in allowed (NULL-terminated list): malloc'd, or NULL if none. */
char *im_body_unknown_key(im_body *jb, const char *const *allowed);
/* Type of $.key and, for strings, a malloc'd copy of the value in *str. */
int im_body_get(im_body *jb, const char *key, char **str);
/* The elements of the array $.key: n strings (malloc'd array of malloc'd strings).
 * Returns 0, or -1 if an element is not a string. */
int im_body_strings(im_body *jb, const char *key, char ***out, size_t *n);
void im_strings_free(char **v, size_t n);

/* ---- im_text.c: names, folding, formats, SHA-256 --------------------------------------- */

enum { IM_FMT_RAW, IM_FMT_JPEG, IM_FMT_TIFF, IM_FMT_HEIC, IM_FMT_VIDEO, IM_FMT_OTHER };

int im_format_of(const char *name);
const char *im_format_name(int fmt); /* "raw", "jpeg", ... (import_files.format) */
const char *im_format_kind(int fmt); /* catalog kind: raw | jpeg | video | other */
const char *im_format_develop_reason(int fmt); /* NULL for RAW */

char *im_fold(const char *s);             /* catalog.Fold (see im_text.c for its coverage) */
char *im_clean_name(const char *s);       /* ingest.cleanName */
char *im_with_suffix(const char *name, int n); /* L1000123.DNG -> L1000123-2.DNG */
size_t im_ext_pos(const char *name);      /* index of path.Ext(name), strlen if none */
int im_valid_name(const char *s);         /* catalog.checkName: 1 when valid */
int im_valid_folder(const char *p, int allow_empty); /* library folder path (API.md 1.6) */
int im_valid_utf8(const char *s, size_t n);
int im_valid_id(const char *s);           /* [A-Za-z0-9_-]{1,64} */
char *im_strdup(const char *s);
char *im_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void im_hex(const uint8_t *in, size_t n, char *out); /* out: 2n+1 bytes */
char *im_now_text(void); /* catalog.FormatTime(now) */

typedef struct im_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t fill;
} im_sha256;
void im_sha256_init(im_sha256 *s);
void im_sha256_update(im_sha256 *s, const void *p, size_t n);
void im_sha256_final(im_sha256 *s, uint8_t out[32]);

/* ---- im_fs.c: paths inside ROOT -------------------------------------------------------- */

enum { IM_AREA_OUTSIDE = 0, IM_AREA_INBOX, IM_AREA_ORIGINALS, IM_AREA_LOCAL };

/* Errors of the path helpers (negated). */
enum { IM_OK = 0, IM_E_NOTFOUND = 1, IM_E_DENIED = 2, IM_E_NOTDIR = 3, IM_E_IO = 4,
       IM_E_EXISTS = 5, IM_E_SPACE = 6 };

int im_clean_abs(const char *p); /* absolute and clean (filepath.Clean(p) == p) */
/* Which area of ROOT an absolute clean path is in; *rel points into p after the area's
 * directory ("" at the area itself). LOCAL: ROOT itself, state/, cache/, temp/, export/,
 * backup/ or any other part of ROOT. */
int im_area(const char *root, const char *p, const char **rel);
/* Opens ROOT/<area dir>/<rel> walking every component with O_NOFOLLOW. want: 'd' directory,
 * 'f' regular file. Returns the fd, or a negated IM_E_*. */
int im_open_in(const char *root, const char *areadir, const char *rel, int want);
/* areadir may have several components ("originals/working"): every one is opened with
 * O_NOFOLLOW, like rel's. */
/* mkdir -p of ROOT/<areadir>/<rel> without following symlinks; returns a directory fd. */
int im_mkdirs_in(const char *root, const char *areadir, const char *rel);
/* ... with the mode of new directories (CACHE: 0700, as internal/cache). */
int im_mkdirs_in_mode(const char *root, const char *areadir, const char *rel, mode_t mode);
int im_fsync_dir(int dfd);
int64_t im_free_bytes(const char *path);
int64_t im_mtime_ns(const struct stat *st);
/* Copies fd (from its start) to a new file at dfd/name (O_EXCL), hashing it; fsyncs it. */
int im_copy_hash(int src, int dfd, const char *name, int64_t want_size, uint8_t sha[32],
                 int64_t *copied, ok_job *job);
int im_hash_fd(int fd, uint8_t sha[32], int64_t *n, ok_job *job);

/* ---- im_fs.c: tier roots (app.h "Tier files") ------------------------------------------ */

/* Imports land in the working tier root: library folder F, file N is <working root>/F/N with
 * tier 'working' and stored_path F/N (relative to the tier root), as storage and develop
 * expect. The tier root's directory relative to ROOT is "originals/<sub>". */
enum { IM_TIER_ONLINE = 0, IM_TIER_UNSET = 1, IM_TIER_INVALID = 2, IM_TIER_OFFLINE = 3 };

/* The tier root of tier ("working" or "picked") into out ("originals/<sub>"), checked online:
 * a directory reached without following a symlink that holds this library's marker for the
 * role (.okphotos/root.json). Returns IM_TIER_*. a->mu must not be held. */
int im_tier_dir(app *a, const char *tier, char *out, size_t cap);

/* The configured tier roots (no online check), for "is this path inside a tier root". */
typedef struct im_tiers {
    char rel[2][PATH_MAX]; /* working, picked: "originals/<sub>" */
    int set[2];
} im_tiers;
void im_tiers_load(app *a, im_tiers *t); /* a->mu must not be held */
/* The tier ("working"/"picked") whose root holds orel (a path below ROOT/originals, "" for
 * originals itself), with *folder set to orel below that root ("" at the root); or NULL. */
const char *im_tiers_find(const im_tiers *t, const char *orel, const char **folder);

/* ---- im_media.c: metadata and renditions through the C core ---------------------------- */

typedef struct im_meta {
    int ok;               /* the file was described (no decode problem) */
    int truncated;        /* RAW/TIFF pixel data past the end of the file */
    int has_preview;      /* an embedded JPEG (RAW/TIFF) or the JPEG itself */
    int orientation;      /* 1..8 */
    int width, height;
    int emb_width, emb_height;
    char captured_at[20]; /* "" or YYYY-MM-DDTHH:MM:SS */
    char offset[8];       /* "" or +09:00 */
    char make[96], model[96], lens[128];
    double iso, shutter, aperture, focal;
    char reason[40];      /* meta JSON "reason" ("" = null) */
    char problem[32];     /* "" or decode_error / no_preview ... */
} im_meta;

/* Describes the file at fd (format fmt) and, when render is set, makes its preview (2048 px,
 * q90) and thumbnail (384 px, q85) JPEGs into *preview / *thumb (malloc'd; NULL if none). */
int im_describe(int fd, int fmt, int render, im_meta *m, uint8_t **preview, size_t *preview_n,
                uint8_t **thumb, size_t *thumb_n);
/* im_describe plus, when embedded is not NULL, a copy of the embedded JPEG of a RAW or TIFF
 * (malloc'd; NULL if none). */
int im_describe_ex(int fd, int fmt, int render, im_meta *m, uint8_t **preview, size_t *preview_n,
                   uint8_t **thumb, size_t *thumb_n, uint8_t **embedded, size_t *embedded_n);
/* Either layout: CACHE/<kind>/ab/cd/<name> written atomically through CACHE/tmp (as
 * internal/cache does), and whether it exists. name starts with the 64-hex sha. */
int im_put_cache(app *a, const char *kind, const char *name, const uint8_t *p, size_t n);
int im_cache_has(app *a, const char *kind, const char *name);
/* A scan thumbnail: long edge <= 384 px, upright. Returns 0 or -1 (no preview). */
int im_scan_thumb(int fd, int fmt, uint8_t **out, size_t *n);
/* Writes cache/<kind>/ab/cd/<sha>-0.jpg atomically. */
int im_put_rendition(const char *root, const char *kind, const char *sha_hex, const uint8_t *p,
                     size_t n);

/* ---- im_scan.c ------------------------------------------------------------------------- */

enum { IM_ST_NONE = 0, IM_ST_NEW, IM_ST_DUPLICATE, IM_ST_COLLISION, IM_ST_DAMAGED };
enum { IM_DMG_NONE = 0, IM_DMG_EMPTY, IM_DMG_TRUNCATED };
enum { IM_SCAN_RUNNING = 0, IM_SCAN_DONE, IM_SCAN_FAILED, IM_SCAN_CANCELLED };

typedef struct im_item {
    char *rel, *name;
    int64_t size, mtime_ns;
    int fmt, status, damaged, import, preview, has_sha;
    int64_t dup_of;
    int dup_index;
    char *dest_folder, *dest_name;
    uint8_t sha[32];
} im_item;

typedef struct im_scan {
    char id[24];
    char job_id[32];
    char *source, *dest;
    int in_root;          /* source inside a tier root (in_root_role) */
    const char *in_root_role; /* "working" or "picked" (static strings), NULL when not in_root */
    char *in_root_folder; /* its folder below that tier root */
    int state;
    im_item *items;       /* n_total entries once walked */
    size_t n_total, n_pub; /* n_pub: decided and visible (guarded by G.mu) */
    long ignored, skipped;
    int64_t ended;        /* unix seconds; 0 while running */
    int refs;             /* registry + running job */
    int dropped;          /* removed from the registry */
} im_scan;

const char *im_status_name(int st);
const char *im_damaged_name(int d);
/* Decides statuses and names of items[0..n) against the catalog (a->mu held by the caller).
 * excluded may be NULL. Returns SQLITE_OK or an SQLite error. */
int im_decide_all(sqlite3 *db, const char *source, const char *dest, im_item *items, size_t n,
                 const char *excluded, const char *tierdir);
/* tierdir: the working tier root relative to ROOT ("originals/<sub>"), whose folders hold the
 * names a destination already has on disk; NULL or "" when there is none. */
int im_scan_job(ok_job *job, void *arg);  /* returns 1 when cancelled (ok/jobs.h) */
void im_scan_unref(void *arg);
void im_scan_job_destroy(void *arg);       /* the job's destroy: a scan that never ran ends */
void im_items_free(im_item *items, size_t n);
/* The scan object as an import_scan job's result: the members of GET /api/import/scan/{id} in
 * the order Go's json.Marshal writes the map (sorted keys). malloc'd, or NULL (out of memory).
 * G.mu must not be held. */
char *im_scan_result(im_scan *s);

/* ---- im_run.c -------------------------------------------------------------------------- */

/* One row of import_files and the state of one run of an import (both layouts). */
typedef struct im_row {
    int64_t idx, size, mtime_ns, asset_id, dup_of;
    char *rel, *source_path, *folder, *dest_name, *state, *damaged, *error, *message;
    int fmt, has_scan_sha, has_sha;
    int scan_dup; /* status duplicate: a duplicate the scan found (not counted, as in Go) */
    uint8_t scan_sha[32], sha[32];
} im_row;

typedef struct im_run {
    app *a;
    ok_job *job;
    const char *id;
    char *source, *dest, *state;
    im_row *rows;
    size_t n;
    int tmp; /* native: ROOT/temp/import-<id>; Go: STATE/inbox/<id>/tmp */
    char tmpname[64];
    /* Progress as ingest's runner counts it (job progress and `import` events): files to do in
     * this run and done (pending, stored, failed and duplicates found while copying; not
     * excluded, empty or scan duplicates), bytes of the pending files and copied so far, and
     * `stored` (assets of the import on a tier root, read at most once a second). The Go
     * layout's runner keeps its own totals and sets total to the plan's rows for im_report. */
    unsigned done, total;
    int64_t bytes_done, bytes_total, stored;
    int64_t stored_at; /* CLOCK_MONOTONIC ms of the last read of stored; 0 never */
    char tier[PATH_MAX]; /* native: the working tier root, "originals/<sub>" (checked online at the start) */
} im_run;

/* Catalog helpers shared by both layouts (the caller holds a->mu). q_run/q_int bind a list of
 * values described by fmt: i (int64), t (text, NULL -> null), b (32-byte blob, NULL -> null),
 * d (double), n (null). */
int im_q_exec(sqlite3 *db, const char *sql);
void im_rollback(sqlite3 *db);
int im_q_run(sqlite3 *db, const char *sql, const char *fmt, ...);
int im_q_int(sqlite3 *db, int64_t *out, int *found, const char *sql, const char *fmt, ...);
int im_match_sha(sqlite3 *db, const uint8_t sha[32], int64_t *id, int *trash_only); /* ImportMatch */
int im_derived_sha(const uint8_t sha[32], uint8_t out[32]); /* copies.go newDerivedSHA */
int im_ensure_folder(sqlite3 *db, const char *path, int64_t *id, char **real); /* EnsureFolderPath */
void im_normalise(char *s); /* catalog normaliseMeta (in place) */
/* The next free name from want (then orig-2, orig-3, ...) in a catalog folder; dfd >= 0 also
 * counts the entries of that directory as taken (native), -1 the catalog only (Go). */
int im_free_name(sqlite3 *db, int64_t folder_id, int dfd, const char *want, const char *orig, char **out);
char *im_col_dup(sqlite3_stmt *st, int i);
int im_fmt_by_name(const char *s);
/* These take a->mu themselves. */
int im_load(im_run *r);
void im_rows_free(im_run *r);
void im_set_state(im_row *f, const char *state);
int im_fail_file(im_run *r, im_row *f, const char *code, const char *msg);
int im_stack(im_run *r);          /* run.go stack */
char *im_result_json(im_run *r);  /* plan.go Result */
void im_report(im_run *r, int logged, int cancelled); /* the job result; logged: Go's done/cancelled log line */
#ifdef APP_TEST_HOOKS
/* OKPHOTOS_IMPORT_KILL_AT=POINT:IDX: SIGKILL at POINT for the file IDX (hooks build only). */
void im_kill_point(const char *point, int64_t idx);
/* OKPHOTOS_TEST_IMPORT_STATS=PATH: records peak active worker concurrency (hooks build only). */
void im_test_stat_peak(const char *kind, int peak, int workers);
#else
#define im_kill_point(point, idx) ((void)0)
#define im_test_stat_peak(kind, peak, workers) ((void)0)
#endif
/* Bounded worker count for parallel scan/import stages, avoiding oversubscription. */
int im_worker_count(size_t items, int max_cap, int io_bound);

/* Records the plan of an import (a->mu NOT held). Returns 0 with *import_id set, or an HTTP
 * status with *param and *msg describing a 400. */
int im_prepare(app *a, im_scan *s, char **exclude, size_t n_exclude, char *import_id,
               const char **param, char **msg);
/* The argument of an import or add-in-place job: its generation (see im_state) and the import
 * id or the folder. Freed with free(). */
typedef struct im_jobarg {
    unsigned gen;
    int resumed; /* an import an earlier daemon left running (logged as Go's importJob does) */
    char text[];
} im_jobarg;

int im_import_job(ok_job *job, void *arg);  /* returns 1 when cancelled */
int im_inplace_job(ok_job *job, void *arg); /* returns 1 when cancelled */
void im_import_arg_free(void *arg);         /* the jobs' destroy: frees and releases the slot */
void im_inplace_arg_free(void *arg);
/* A job's result: the whole object is the job's result (wire_job_result, any size), and the
 * final progress message is kept as before for hosts without the registry (ok/jobs.h caps it at
 * 255 bytes): the whole result JSON when it fits, else its counts with "truncated":true. */
void im_job_result(ok_job *job, unsigned done, unsigned total, const char *full, const char *counts);

/* ---- import.c: module state ------------------------------------------------------------ */

typedef struct im_state {
    pthread_mutex_t mu;
    app *a;
    char *root;           /* native: realpath of a->root; Go: STATE (set once initialised) */
    int go;               /* the Go layout (a->layout == APP_LAYOUT_GO): im_go.c, im_gorun.c */
    im_scan *scans[IM_MAX_SCANS];
    unsigned scan_seq;
    /* The running import and add-in-place jobs: job id, -1 while being submitted, 0 if none.
     * gen numbers each start; a job that ends clears the slot only if it is still its own. */
    long long import_job, inplace_job;
    unsigned import_gen, inplace_gen;
    int recovered;
    char **resume;        /* imports left running by an earlier daemon, resumed one by one */
    size_t n_resume;
} im_state;

extern im_state G;

void im_job_done_import(unsigned gen, int resume_next);
void im_job_done_inplace(unsigned gen);
/* The import's own start-up work (see import_recover in app.h); idempotent. 0 or -1. */
int im_init(app *a);
/* Logs to stderr with the "okphotos import:" prefix. */
void im_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- im_go.c: the Go layout (native/EXISTING.md, internal/ingest) ----------------------
 *
 * In a Go layout (a->root NULL) the module follows okphotosd's import contract: sources are any
 * readable local directory (never written; a symlink in the source path or below it is never
 * followed), files are copied to STATE/inbox/<import-id>/ and handed to the store operation,
 * renditions go to CACHE, settings come from config.json (app_settings_json). */

/* Opens an absolute clean path from "/" walking every component with O_NOFOLLOW (O_NOATIME
 * where allowed): 'd' a directory, 'f' a regular file (blocking reads). fd, or -IM_E_* (a
 * symlink anywhere is IM_E_DENIED). */
int im_go_open(const char *abs, int want);
/* parent (resolved when it exists) is child or contains it; child must be clean. */
int im_go_within(const char *parent, const char *child);
/* POST /api/import/scan's source check: 0 ok (*role and *folder set for a source in a local tier
 * root, *folder malloc'd), else -IM_E_* of the open, or 409 (inside STATE, CACHE, temp, the
 * backup or previews root). */
int im_go_check_source(app *a, const char *source, const char **role, char **folder);
/* Directories a scan never enters (STATE, CACHE, temp and, unless the source is in a root,
 * every local storage root): their dev/ino. Returns the count (at most cap). */
typedef struct im_devino { dev_t dev; ino_t ino; } im_devino;
int im_go_skip_set(app *a, int in_root, im_devino *out, int cap);
/* An integer of config.json settings at a json path ("$.cache.inbox_min_free_bytes"). */
int64_t im_go_setting(app *a, const char *path, int64_t dflt);
#define IM_GO_INBOX_MIN_FREE_DEFAULT 20000000000LL /* ingest.DefaultInboxMinFree */
int64_t im_go_inbox_min_free(app *a);
/* GET /api/import/sources: the "sources" array (Go's Sources on Linux) into b. */
int im_go_sources_json(app *a, im_jb *b);
/* The role ("working", "picked", "backup", "previews") of the configured root that is p or
 * contains it, with *folder pointing into a malloc'd *rel_out (free it); NULL when none. */
const char *im_go_in_root(app *a, const char *p, char **folder);
/* POST /api/import/in-place in a Go layout: the job (argument text as im_inplace_job). */
int im_go_inplace_job(ok_job *job, void *arg);

/* ---- im_gorun.c: the import job of the Go layout ------------------------------------------ */
int im_go_import_job(ok_job *job, void *arg); /* returns 1 when cancelled, -1 on failure */

/* catalog.NewAsset as import (B5) and add in place (B7) fill it; im_go_insert_asset is
 * Tx.InsertAsset column for column (a->mu held, inside the caller's transaction). */
typedef struct im_go_asset {
    const uint8_t *sha;       /* content SHA-256 */
    uint8_t rend[32];         /* sha256 column: = sha, or a derived key (a re-import of Trash) */
    int64_t size;
    int fmt, damaged, has_embedded;
    im_meta *m;               /* first decode (make/model/lens are normalised in place) */
    int64_t folder_id;
    const char *name, *want_path;
    const char *source_path, *import_id;            /* import; "" and NULL in place */
    const char *tier, *stored_path;                 /* in place: the role and rel; NULL import */
    const char *local_state;                        /* NULL: "inbox" for an import, "none" in place */
    int rating;
    const char *flag, *label;                       /* NULL = "none" */
    int64_t meta_rev, sidecar_rev_stored, edit_rev;
    const char *edit_json;                          /* NULL = no edit */
    const char *imported_at;                        /* NULL = now */
    const char *captured_at, *captured_offset;      /* used when the decode found none */
} im_go_asset;
int im_go_insert_asset(sqlite3 *db, const im_go_asset *n, int64_t *id);
const char *im_go_develop_reason(int fmt, int damaged, const im_meta *m);
/* runner.describe: the first decode of fd, its rev-0 renditions (and the embedded JPEG, when
 * cached) in CACHE keyed by sha; *has_embedded as ingest's hasEmbedded. */
void im_go_describe(app *a, int fd, int fmt, const uint8_t sha[32], im_meta *m, int *has_embedded);
void im_go_describe_caps(app *a, int fd, int fmt, const uint8_t sha[32], int64_t prev_cap, int64_t emb_cap,
                         im_meta *m, int *has_embedded);
void im_go_seed(app *a, const uint8_t file_sha[32], const uint8_t rend[32]); /* cache.SeedRenditions */
/* storage (st_ops.c): the hand-off; with a->mu held, then storage_kick after commit. */
int storage_queue_store_locked(app *a, long long asset_id);

#endif
