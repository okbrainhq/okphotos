/* live.h - main.c's side of the live catalog maintenance (app.h "Live catalog maintenance";
 * native/live.c). Nothing but live.c calls these. */
#ifndef OKPHOTOS_NATIVE_LIVE_H
#define OKPHOTOS_NATIVE_LIVE_H

#include "app.h"

/* The reader gate: closes it and waits until no request that may read the catalog is in flight.
 * 0, or -1 with the gate open again (errno ETIMEDOUT; EBUSY when it was closed already). */
int live_reads_close(int timeout_ms);
void live_reads_open(void);

/* closed: every other thread's job submission fails with EBUSY and the calling thread becomes
 * the maintenance thread (its submissions pass every gate); msg (may be NULL) is the 503 text of
 * refused requests from now on. Not closed: both undone. */
void live_jobs_closed(int closed, const char *msg);
/* The calling thread stops being the maintenance thread; nothing opens. */
void live_thread_done(void);

/* Opens the catalog file in place with the checks of the daemon's start and makes it a->db
 * (a->schema; a Go layout without a library takes its library_id). The caller holds a->tier_mu
 * and a->mu and a->db is NULL. 0, or -1 with err (a->db stays NULL). */
int live_catalog_attach_locked(app *a, char *err, size_t errcap);

/* A Go layout whose library was just made by a restore serves it from now on: 1 when so. */
int live_library_ready(app *a);

#endif
