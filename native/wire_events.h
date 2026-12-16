/* wire_events.h - GET /api/events of the native daemon with the wire of the Go daemon
 * (docs/API.md 2, internal/server/events, internal/server/sse.go; native/EVENTS.md).
 *
 * One hub per process fans events out to at most 16 streams. Publishing never blocks on a
 * client: each stream has a bounded queue (256 events) in which a newer event of the same name
 * and key replaces the queued one where Go coalesces; a stream whose queue still overflows, or
 * whose reader stops reading for 30 s, is ended (the browser reconnects and gets a new hello).
 * Rates are Go's (events.policies): job 4/s per job, import 2/s per import, batch, plan and
 * folders 1/s, cache 1 per 2 s (latest wins, a final event is never lost), op 10/s in total
 * (the rest dropped), assets never throttled. Ids are one counter per process: the hello of a
 * stream gets its id when the stream subscribes, every later event a larger one.
 *
 * Wire of a stream: "retry: 2000\n\n", the hello frame, then "id: N\nevent: NAME\ndata: JSON\n\n"
 * frames and ": hb\n\n" after 15 s without one. No replay; Last-Event-ID is ignored.
 *
 * Threads: one hub thread writes every stream (non-blocking AF_UNIX socket pairs handed to
 * ok_res_sse). All functions are thread-safe; none takes a lock of the caller or calls back. */
#ifndef OKPHOTOS_NATIVE_WIRE_EVENTS_H
#define OKPHOTOS_NATIVE_WIRE_EVENTS_H

#include <stddef.h>
#include <time.h>

#define WIRE_EV_MAX_CLIENTS 16      /* docs/API.md 2: 503 unavailable beyond */
#define WIRE_EV_QUEUE 256           /* events queued per stream before it is dropped */
#define WIRE_EV_HEARTBEAT_MS 15000  /* ": hb" after this long without an event */
#define WIRE_EV_STALL_MS 30000      /* a stream that accepts no byte for this long is ended */
#define WIRE_EV_MAX_DATA (256 * 1024) /* data of one event (EMSGSIZE beyond) */
#define WIRE_EV_MAX_ASSET_IDS 500   /* events.MaxAssetIDs */

typedef struct wire_events_opts {
    int max_clients;  /* 0: WIRE_EV_MAX_CLIENTS */
    int queue;        /* 0: WIRE_EV_QUEUE */
    int heartbeat_ms; /* 0: WIRE_EV_HEARTBEAT_MS */
    int stall_ms;     /* 0: WIRE_EV_STALL_MS */
    void (*logf)(const char *fmt, ...); /* NULL: stderr */
} wire_events_opts;

/* Start the hub (o may be NULL). 0, or -1 with errno (EALREADY: running). */
int wire_events_start(const wire_events_opts *o);

/* End every stream (queued events are dropped, as Go's Hub.Close), refuse new ones and join the
 * hub thread. Publishing afterwards fails with ECANCELED. Idempotent. */
void wire_events_stop(void);

/* ---- streams (GET /api/events) ------------------------------------------------------------ */

typedef struct wire_sub wire_sub;

/* Register a stream; *hello_id is the id of its hello event, every event queued to it later has
 * a larger id. NULL with errno EAGAIN (max_clients streams open: answer 503 unavailable "too
 * many event streams are open (at most 16)") or ECANCELED (stopped: 503 "the daemon is shutting
 * down"). Events published from now on are queued for it. */
wire_sub *wire_events_subscribe(unsigned long long *hello_id);

/* The hello event's data: {"api":api,"server_time":TS,"status":STATUS,"jobs":JOBS} (Go
 * events.HelloData; status and jobs are JSON texts, compacted with Go's escapes). malloc'd, or
 * NULL (invalid JSON, out of memory). */
char *wire_events_hello_data(int api, time_t now, const char *status_json, const char *jobs_json);

/* Start writing the stream: returns the fd to pass to ok_res_sse (the caller closes it right
 * after that call), or -1 (errno). s is consumed either way. */
int wire_events_stream(wire_sub *s, const char *hello_data);

/* Drop a subscribed stream that will not be started (an error reply instead). */
void wire_events_unsubscribe(wire_sub *s);

/* Streams open (subscribed and not ended). */
int wire_events_clients(void);

/* ---- publishing ---------------------------------------------------------------------------- */

/* Publish data (one JSON object) as event `name`, after checking it has exactly the members of
 * Go's payload for that name, in Go's order and with the right JSON types and enum values (the
 * table in native/EVENTS.md). The throttling key and finality are derived from the data as Go's
 * constructors derive them. "job" (wire_jobs.c sends those) and "hello" are refused.
 * 0 (sent, held for its interval, or dropped by the op rate), or -1 with errno EINVAL (unknown
 * name, wrong shape: nothing is sent and the reason is logged), EMSGSIZE, ECANCELED, ENOMEM.
 * Nothing is ever invented: a module publishes an event only for a change it made. */
int wire_events_publish_json(const char *name, const char *data);

/* Internal: publish already-built data with its key and finality (wire_jobs.c, the
 * constructors). data must be compact single-line JSON. Same results. */
int wire_events_emit(const char *name, const char *key, const char *data, int final);

/* Typed constructors: the payloads of Go's internal/server/events constructors, byte for byte.
 * wire_evd_* return the malloc'd data (NULL on bad input / out of memory) and wire_ev_* publish
 * it (results as wire_events_emit). Times are Unix seconds (<= 0: null where nullable). */

/* op: {"op": Op}, op_json the Op object of docs/API.md 8.4 (compacted). */
char *wire_evd_op(const char *op_json);
int wire_ev_op(const char *op_json);

typedef struct wire_batch {
    long long batch_id;
    const char *job_id; /* NULL: null */
    long long total, done, failed, running, retrying, blocked, bytes_done, bytes_total;
    const char *phase; /* "copy", "release" or "done" (final) */
} wire_batch;
char *wire_evd_batch(const wire_batch *b);
int wire_ev_batch(const wire_batch *b);

typedef struct wire_plan {
    const char *plan_id;
    long long promote, demote, move, sidecar_put, trash, held_demotions, bytes;
} wire_plan;
char *wire_evd_plan(const wire_plan *p);
int wire_ev_plan(const wire_plan *p);

/* root: path / error NULL = null; state unset|online|offline|foreign|stalled. */
char *wire_evd_root(const char *role, const char *path, const char *state, time_t since, const char *error);
int wire_ev_root(const char *role, const char *path, const char *state, time_t since, const char *error);

/* cache: the body of GET /api/storage/cache. */
char *wire_evd_cache(const char *body_json);
int wire_ev_cache(const char *body_json);

/* backup: state idle|running|failed, last_json a Snapshot or NULL, next_at <= 0 null, err_code
 * NULL = "error": null. Final unless running. */
char *wire_evd_backup(const char *state, const char *last_json, time_t next_at, const char *err_code,
                      const char *err_msg);
int wire_ev_backup(const char *state, const char *last_json, time_t next_at, const char *err_code,
                   const char *err_msg);

typedef struct wire_import {
    const char *import_id, *job_id;
    const char *phase; /* "copy", "store" or "done" (the last two are final) */
    long long files_done, files_total, bytes_done, bytes_total, stored;
    int inbox_paused;
} wire_import;
char *wire_evd_import(const wire_import *d);
int wire_ev_import(const wire_import *d);

/* assets: ids NULL, empty (Go's append(nil) makes an empty list nil) or more than 500 = null
 * ("many"); folder_ids NULL = []. reason: marks,
 * edit, import, storage, trash, move, keywords, collections, thumbs, restore, copy, duplicate. */
char *wire_evd_assets(const char *reason, const long long *ids, size_t nids, const long long *folder_ids,
                      size_t nfolders);
int wire_ev_assets(const char *reason, const long long *ids, size_t nids, const long long *folder_ids,
                   size_t nfolders);

/* folders: reason create|rename|move|delete|import|counts|restore. */
char *wire_evd_folders(const char *reason);
int wire_ev_folders(const char *reason);

/* develop: state fetching|decoding|ready|failed (the last two are final), error NULL = null. */
char *wire_evd_develop(const char *session, const char *state, const char *error, int full_res);
int wire_ev_develop(const char *session, const char *state, const char *error, int full_res);

/* settings: {} */
int wire_ev_settings(void);

#endif /* OKPHOTOS_NATIVE_WIRE_EVENTS_H */
