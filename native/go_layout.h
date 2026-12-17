/* go_layout.h - serving an existing Go okphotosd library in place (native/EXISTING.md).
 *
 * `okphotos-native --state DIR [--cache DIR] [--temp DIR]` opens the directories the Go daemon
 * (cmd/okphotosd) uses, with the Go daemon's rules for choosing them. Every layout check below
 * only reads; anything it does not recognise is refused before the first write. Under STATE/lock,
 * after pending journal recovery, go_catalog_upgrade() brings a validated older catalog up to the
 * shipped internal/catalog migrations using the embedded SHA-checked SQL (no-op when current).
 */
#ifndef OKPHOTOS_NATIVE_GO_LAYOUT_H
#define OKPHOTOS_NATIVE_GO_LAYOUT_H

#include <limits.h>
#include <stddef.h>

#include <sqlite3.h>

/* internal/server/config: the environment okphotosd reads when a flag is absent. */
#define GO_ENV_STATE "OKPHOTOS_STATE"
#define GO_ENV_CACHE "OKPHOTOS_CACHE"
#define GO_ENV_TEMP "OKPHOTOS_TEMP"

/* The storage root roles of config.json, in contract order (config.Roles). */
enum { GO_WORKING = 0, GO_PICKED = 1, GO_BACKUP = 2, GO_PREVIEWS = 3, GO_ROLES = 4 };
extern const char *const go_role_names[GO_ROLES];

/* State of a role after go_check_roots (never a write to the root). */
enum {
    GO_ROOT_UNSET = 0,       /* config.json has null (or no key) */
    GO_ROOT_ONLINE = 1,      /* local directory with this library's marker for this role */
    GO_ROOT_OFFLINE = 2,     /* local path, but missing, unreadable, no marker or foreign marker */
    GO_ROOT_UNSUPPORTED = 3, /* okdisk:// URI, or a role the native daemon never opens (backup,
                                previews): left alone, never probed */
};

typedef struct go_root {
    int state;
    char path[PATH_MAX]; /* as configured in config.json */
    char real[PATH_MAX]; /* resolved directory (GO_ROOT_ONLINE only) */
    char why[256];       /* why not online */
} go_root;

typedef struct go_layout {
    char state[PATH_MAX], cache[PATH_MAX], temp[PATH_MAX]; /* absolute, symlinks resolved */
    char config[PATH_MAX];    /* STATE/config.json */
    char lock[PATH_MAX];      /* STATE/lock */
    char catalog[PATH_MAX];   /* STATE/catalog/okphotos.db */
    char inbox[PATH_MAX];     /* STATE/inbox */
    char snapshots[PATH_MAX]; /* STATE/snapshots */
    const char *temp_source;  /* "cli", "env", "config" or "default" (as GET /api/storage/temp) */
    int temp_exists;          /* the temp directory exists (okphotosd creates CACHE/tmp) */
    char temp_fallback[PATH_MAX + 128]; /* why config.json temp_dir is not used ("" when it is) */
    char library_id[33];      /* settings.library_id of the catalog (go_catalog_open) */
    int no_library;           /* STATE has no catalog/okphotos.db yet ("library": null, go_setup.h) */
    go_root roots[GO_ROLES];
} go_layout;

/* okdisk:// endpoints the operator may authorize on the command line (--okdisk URI). */
#define GO_MAX_OKDISK 8

/* Command line values; NULL = flag absent (then the environment, then the default). okdisk:
 * the operator-authorized okdisk:// endpoints (go_config.h), nokdisk of them. */
typedef struct go_opts {
    const char *state, *cache, *temp;
    const char *okdisk[GO_MAX_OKDISK];
    int nokdisk;
    int okdisk_from_config;  /* --okdisk-from-config: also authorize the okdisk:// roots
                                config.json holds at start (numeric IPv4/IPv6 only) */
#ifdef __APPLE__
    int okdisk_mac_app;      /* --okdisk-mac-app: macOS app launch mode: authorize saved okdisk://
                                roots in config.json at start, allowing numeric IPv4/IPv6 literals
                                and well-validated DNS/mDNS hostnames (CLI --okdisk stays numeric) */
    int okdisk_roots_cap_fd; /* --okdisk-roots-cap-fd N: private pipe FD with a 64-hex-char
                                per-launch capability for owner PUT /api/storage/roots saves (-1
                                when absent) */
#endif
} go_opts;

/* config.DefaultStateDir / DefaultCacheDir on Linux: $XDG_DATA_HOME/okphotos (when absolute)
 * else $HOME/.local/share/okphotos; $XDG_CACHE_HOME/okphotos else $HOME/.cache/okphotos.
 * 0, or -1 when HOME is unusable. */
int go_default_state(char *out, size_t cap);
int go_default_cache(char *out, size_t cap);

/* Choose STATE, CACHE and the temp override as okphotosd does (flag, else environment, else
 * default), then check them WITHOUT creating anything: STATE and CACHE must exist as
 * directories owned by this user and not writable by others, be different, not nested and on a
 * local disk; STATE must hold config.json and lock. catalog/okphotos.db either exists (a regular
 * file of ours) or is absent with nothing else in STATE/catalog: then L->no_library is set
 * (okphotosd's "library": null until PUT /api/storage/roots creates it). 0, or -1 with err. */
int go_select(const go_opts *o, go_layout *L, char *err, size_t errcap);

/* An existing directory owned by this user, not writable by group/others, on a local disk;
 * real gets its resolved path. what names it in err ("state", "cache"). 0 or -1. */
int go_own_dir(const char *what, const char *arg, char real[PATH_MAX], char *err, size_t errcap);

/* --temp (cli) or else OKPHOTOS_TEMP: an existing, writable, local directory (okphotosd would
 * create it; this daemon does not). Call after go_select, before go_read_config. 0 or -1. */
int go_temp_override(go_layout *L, const char *cli, char *err, size_t errcap);

/* Read STATE/config.json strictly (as config.Open: version 1, no unknown key, every value of
 * docs/API.md 10 in range, root paths clean and not overlapping, temp_dir valid) and choose the
 * temp directory (--temp, OKPHOTOS_TEMP, temp_dir, CACHE/tmp). Roles are recorded as UNSET,
 * UNSUPPORTED or (for local working/picked paths, until go_check_roots) OFFLINE. 0 or -1. */
int go_read_config(go_layout *L, char *err, size_t errcap);

/* After go_read_config: an override checked against STATE, CACHE and the roots
 * (config.ValidateTempDirPath); a config.json temp_dir that fails go_temp_check falls back to
 * CACHE/tmp with L->temp_fallback (server.RefreshTempDir); L->temp_exists set. 0 or -1. */
int go_temp_finish(go_layout *L, char *err, size_t errcap);

/* config.CheckTempDir: p is an existing directory on a local filesystem in which a probe file
 * can be created (and is removed at once). Nothing is created otherwise. 0, or -1 with why. */
int go_temp_check(const char *p, char *why, size_t cap);

/* Refuse what only okphotosd may finish: a restore journal (STATE/snapshots/restore.json) of an
 * interrupted restore. 0 or -1. */
int go_check_pending(const go_layout *L, char *err, size_t errcap);

/* The flock of okphotosd on STATE/lock (config.Lock): the same file, the same lock, so a Go and
 * a native daemon never write one library at once. The file must exist (okphotosd made it).
 * Returns the fd (keep it open), or -1 with err; *locked = 1 when another daemon holds it. */
int go_lock(const go_layout *L, char *err, size_t errcap, int *locked);

/* Open the catalog read-write WITHOUT migrating it: it must already be a WAL database whose
 * schema_migrations rows are exactly the shipped migrations (count versions, each sha256 given
 * by sha_of(version)) with PRAGMA user_version = count, pass PRAGMA quick_check and record a
 * valid library_id (copied to L->library_id). Nothing is written. NULL with err on refusal. */
sqlite3 *go_catalog_open(go_layout *L, int count, const char *(*sha_of)(int version), int *schema, char *err,
                         size_t errcap);

/* Upgrade an existing live Go catalog at path to the shipped migrations
 * (internal/catalog/migrations, embedded with SHA-256). Call ONLY under STATE/lock (and
 * after pending journal handling). Performs zero-copy read-only validation before any write
 * (WAL header, known contiguous prefix, name/sha256, user_version, library_id; when a non-empty
 * -wal exists, verifies the WAL header and committed frames directly without copying the main
 * database so valid current-schema databases including first-open crashes pass untouched);
 * no-op returning 0 when already current without duplicating go_catalog_open's quick_check.
 * Older valid catalogs (without -wal/-shm, passing integrity/FK/structure/live-work checks)
 * are upgraded in a private 0700 scratch directory on a verified standalone copy via
 * go_catalog_migrate_db(), verified/checkpointed/fsynced, preserve an independent private
 * (0600) durable pre-upgrade rollback copy (<base>.replaced-v<cur>-<stamp>[-<k>]) via
 * RENAME_NOREPLACE without hard links to the live DB, and are atomically installed with
 * rechecked identity and metadata. Original files and sidecars are never modified until durable
 * install; abandoned private scratch directories from prior crashes are cleaned safely on retry,
 * while unknown/interrupted artifacts fail closed. Returns 0 on success, -1 with err on refusal. */
int go_catalog_upgrade(const char *path, char *err, size_t errcap);

/* Upgrade a closed, standalone disposable staged snapshot copy at path (e.g. a backup restore
 * staging file in STATE/snapshots/) to the shipped migrations. Runs the same strict validation,
 * isolated scratch migration, and atomic install as go_catalog_upgrade(), but refuses -wal/-shm
 * companions outright and does NOT retain a .replaced-* rollback copy so restore workspaces
 * never accumulate stray files. Returns 0 on success, -1 with err on refusal/error. */
int go_catalog_upgrade_staged(const char *path, char *err, size_t errcap);

/* Shared embedded migration metadata and transactional runner (native/go_migrate.c). */
int go_catalog_migration_count(void);
const char *go_catalog_migration_sha(int version);
const char *go_catalog_migration_name(int version);
int go_catalog_migrate_db(sqlite3 *db, int *schema, char *err, size_t errcap);

/* The text of STATE/config.json (malloc'd, at most 1 MiB). 0 or -1 with err. */
int go_config_text(const go_layout *L, char **raw, char *err, size_t errcap);

/* A candidate config.json text checked as go_read_config checks the file (config.Validate:
 * version, keys, types, ranges, roots clean and not overlapping each other, STATE, CACHE or the
 * temp directory in use, temp_dir) against L's directories. Nothing is read or written but the
 * text. param (may be NULL) gets the config.json path of the bad value ("settings.apply.at",
 * "roots.working", "working", "temp_dir"), else "". 0 or -1 with err. */
int go_config_validate(const go_layout *L, const char *raw, char *param, size_t pcap, char *err, size_t errcap);

/* A root marker as read (fsx.Marker). valid: it parsed as an okphotos-root v1 marker. */
typedef struct go_marker {
    int valid;
    char library_id[64], role[32], created_at[64];
} go_marker;

/* go_inspect_local results. */
enum {
    GO_INSPECT_OK = 0,      /* a directory with this library's marker for this role */
    GO_INSPECT_NODIR = 1,   /* missing, not a directory, unreadable */
    GO_INSPECT_MISSING = 2, /* a directory without .okphotos/root.json */
    GO_INSPECT_FOREIGN = 3, /* a valid marker of another library or role (m filled) */
    GO_INSPECT_BAD = 4,     /* a marker that cannot be read or does not parse: never replaced */
};

/* Read only: the marker of a local root directory (fsx.InspectRoot). real gets the resolved
 * directory (when it is one), why the reason when not GO_INSPECT_OK. */
int go_inspect_local(const char *path, const char *library_id, const char *role, char real[PATH_MAX], go_marker *m, char *why,
                     size_t whycap);

/* Read the marker .okphotos/root.json of the local working and picked roots (fsx.InspectRoot:
 * format okphotos-root, version 1, this library, this role). Read only; a root that fails is
 * OFFLINE with a reason, never repaired. */
void go_check_roots(go_layout *L);

#endif /* OKPHOTOS_NATIVE_GO_LAYOUT_H */
