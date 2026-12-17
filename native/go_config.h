/* go_config.h - config.json of a served Go library as the authority for roots and settings
 * (native/EXISTING.md "Roots and settings").
 *
 * okphotosd keeps the storage roots and the settings object in STATE/config.json
 * (internal/server/config) and copies them into the catalog after every change
 * (storageapi.syncCatalogConfig: settings root.working, root.picked, root.backup, config). The
 * native daemon serving that library in place does the same and nothing else: config.json is
 * read at start (go_read_config), changed only through go_store_update (whole file validated as
 * config.Validate, written as config.AtomicWrite: temp file 0600, fsync, rename, fsync of
 * STATE, the bytes json.MarshalIndent would write), then mirrored into the catalog. No other
 * file is written, no layout is migrated, no marker is written except by an explicit
 * PUT /api/storage/roots with create_markers.
 *
 * okdisk:// roots are opened only when the operator named their endpoint on the command line
 * (`--okdisk okdisk://IP:PORT/Share`, numeric IPv4/IPv6 host, repeatable), or explicitly
 * authorized the okdisk roots config.json already holds at start (`--okdisk-from-config`): a
 * configured URI at or below an authorized one is used with the OKDisk client (od_client.h);
 * any other okdisk:// root is reported offline and never contacted.
 */
#ifndef OKPHOTOS_NATIVE_GO_CONFIG_H
#define OKPHOTOS_NATIVE_GO_CONFIG_H

#include <limits.h>
#include <pthread.h>
#include <stddef.h>

#include <sqlite3.h>

#include "go_layout.h"
#include "od_client.h"

/* config.Settings, field by field (API.md 10). */
typedef struct go_settings {
    char apply_policy[16], apply_at[8];
    long long apply_idle_minutes;
    int auto_demote;
    char verify[8];
    long long transfers_per_root, watchdog_seconds;
    long long originals_cap, previews_cap, embedded_cap, proxies_cap, inbox_min_free;
    char backup_mode[16], backup_at[8];
    int backup_interval_set;
    long long backup_interval;
    int backup_after_apply;
    long long ret_daily, ret_weekly, ret_monthly;
    char dv_mode[16], dv_at[8];
    long long dv_slice;
} go_settings;

/* config.File. */
typedef struct go_file {
    int root_set[GO_ROLES];
    char root[GO_ROLES][PATH_MAX];
    go_settings s;
    int temp_set;
    char temp_dir[PATH_MAX];
} go_file;

/* config.Default() with config.Open's first-start inbox reserve (max(1 GiB, min(free/4, 20 GB))
 * of the free bytes of STATE, Bavail * Bsize as cache.FreeBytes; free < 0: the 20 GB default). */
void go_file_default(go_file *f, long long state_free);

/* config.Open on a STATE without config.json: f written with config.AtomicWrite (the bytes
 * go_file_marshal gives) to path, which must not exist yet. 0, or -1 with err. */
int go_config_write_new(const char *path, const go_file *f, char *err, size_t errcap);

/* Parse a config.json text that go_config_validate accepted. 0 or -1. */
int go_file_parse(const char *raw, go_file *f);
/* json.MarshalIndent(f, "", "  ") + "\n" of config.File (malloc'd). */
char *go_file_marshal(const go_file *f);
/* json.Marshal(f.Settings): the catalog copy and the GET /api/settings body (malloc'd). */
char *go_settings_json(const go_settings *s);

/* Root states of a live check (fsx.Status, plus unset). */
enum { GO_RV_UNSET = 0, GO_RV_ONLINE = 1, GO_RV_OFFLINE = 2, GO_RV_FOREIGN = 3 };

typedef struct go_root_view {
    int state;            /* GO_RV_* */
    int okdisk;           /* the path is an okdisk:// URI */
    int authorized;       /* okdisk: the operator authorized its endpoint */
    int marker_missing;   /* a directory/share without a marker (offline) */
    char path[PATH_MAX];  /* as configured */
    char real[PATH_MAX];  /* local and online: the resolved directory */
    char why[256];        /* not online: why */
    go_marker marker;     /* when one was read */
    long long free_bytes; /* local online: statvfs hint; else -1 */
} go_root_view;

typedef struct go_store go_store;

/* Options for go_store_open_ex: CLI --okdisk grants (always numeric IPv4/IPv6 only),
 * config-derived grants (--okdisk-from-config or Mac app mode), hostname flag (Mac app mode
 * only), and an optional 64-hex-char per-launch capability for owner PUT /api/storage/roots saves. */
typedef struct go_store_opts {
    const char *const *cli_allow;
    int ncli_allow;
    const char *const *cfg_allow;
    int ncfg_allow;
    int allow_hostnames;
    const char *roots_cap;
} go_store_opts;

/* Make the store from the layout go_prepare checked (L stays owned by the caller and must
 * outlive the store), reading config.json once more. allow: the operator's okdisk endpoints
 * (--okdisk, then with --okdisk-from-config the okdisk roots of config.json at start; at most
 * GO_MAX_OKDISK + GO_ROLES; numeric IPv4/IPv6 host). NULL + err. */
go_store *go_store_open(const go_layout *L, const char *const *allow, int nallow, char *err, size_t errcap);
go_store *go_store_open_ex(const go_layout *L, const go_store_opts *opts, char *err, size_t errcap);
/* 1 when u's host is allowed: numeric IPv4/IPv6 literal, or a well-validated DNS/mDNS hostname
 * when allow_hostnames is nonzero (Mac app launch mode only). */
int go_okdisk_host_allowed(const od_uri *u, int allow_hostnames);
/* 1 when this store allows well-validated DNS/mDNS hostnames for authorized okdisk endpoints. */
int go_store_okdisk_allow_hostnames(const go_store *s);
/* Constant-time verification of the per-launch roots-save capability (1 if valid, else 0). */
int go_store_check_roots_cap(const go_store *s, const char *token);
void go_store_free(go_store *s);
const go_layout *go_store_layout(const go_store *s);

/* A copy of the current file. */
void go_store_get(go_store *s, go_file *out);

/* Change the file: fn edits a copy; the result is validated as a whole (config.Validate),
 * written atomically and becomes current; then, when db is not NULL, the catalog copy is
 * written with dbmu held (a failure there is logged, as okphotosd does). Returns 0; 1 when the
 * new file is not valid (param, err set; nothing written); -1 when it could not be written
 * (err set; config.json unchanged). fn returns nonzero to abort (returned as is). */
int go_store_update(go_store *s, int (*fn)(go_file *f, void *arg), void *arg, sqlite3 *db, pthread_mutex_t *dbmu,
                    char *param, size_t pcap, char *err, size_t errcap);
/* Same as go_store_update; when refresh_okdisk_grants is nonzero, replaces the store's
 * config-derived okdisk allowlist atomically after config.json is durably written with only the
 * okdisk:// roots now saved in config.json (preserving CLI --okdisk grants). */
int go_store_update_ex(go_store *s, int (*fn)(go_file *f, void *arg), void *arg, sqlite3 *db, pthread_mutex_t *dbmu,
                       int refresh_okdisk_grants, char *param, size_t pcap, char *err, size_t errcap);

/* The catalog copy of the current file (syncCatalogConfig), with dbmu held by the caller. */
int go_store_sync_catalog_locked(go_store *s, sqlite3 *db);

/* 1 when uri is an okdisk:// root at or below an endpoint the operator authorized. */
int go_store_okdisk_allowed(go_store *s, const char *uri);

/* A live check of role (0..GO_ROLES-1) with the current path: local directories by their
 * marker, authorized okdisk roots by reading their marker over OKDisk, anything else offline.
 * Never writes. */
void go_store_root(go_store *s, int role, go_root_view *v);
/* The same for a path that is not (yet) configured. */
void go_root_check(go_store *s, int role, const char *path, go_root_view *v);
/* Same as go_root_check; when cap_ok is nonzero (a capability-verified owner PUT /api/storage/roots
 * save), validates and probes a requested okdisk:// root temporarily without modifying the
 * daemon's persistent allowlist. */
void go_root_check_ex(go_store *s, int role, const char *path, int cap_ok, go_root_view *v);

/* An OKDisk client for an authorized okdisk:// path and role (identity: this library). NULL
 * when the path is not authorized or od_open refuses it (err set). */
od_client *go_store_okdisk(go_store *s, const char *path, int role, char *err, size_t errcap);
/* Same as go_store_okdisk; when cap_ok is nonzero (capability-verified owner PUT /api/storage/roots),
 * opens a temporary client for a well-validated okdisk:// URI without mutating s->allow. */
od_client *go_store_okdisk_for_save(go_store *s, const char *path, int role, int cap_ok, char *err, size_t errcap);

/* Role index of a name, or -1. */
int go_role_index(const char *name);

#endif /* OKPHOTOS_NATIVE_GO_CONFIG_H */
