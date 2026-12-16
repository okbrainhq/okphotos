/* st_status.c - the live root states of GET /api/status library.roots (and the events hello),
 * as storageapi's statusHook completes them in Go: every role of fsx.Roles (working, picked,
 * backup, previews), the configured path, and the state the storage engine resolves now
 * (online, offline, foreign; unset without a path). main.c calls it through a weak reference,
 * outside a->mu (st_root_load takes it). */
#include "st_internal.h"
#include "st_util.h"

#include <stdlib.h>
#include <string.h>

char *storage_status_roots(app *a);
char *storage_status_roots(app *a)
{
    st_state *st = a ? st_get(a) : NULL;
    if (!st) return NULL;
    pthread_mutex_lock(&st->mu);
    int usable = st->unusable[0] == '\0' && st->rootfd >= 0;
    pthread_mutex_unlock(&st->mu);
    if (!usable) return NULL; /* main.c reports the catalog's view (unset / offline), as Go without a session */
    sb b;
    sb_init(&b);
    sb_puts(&b, "[");
    for (int i = 0; i < ST_ROLES; i++) {
        st_root r;
        memset(&r, 0, sizeof r);
        r.fd = -1;
        st_root_load(st, st_roles[i], &r);
        sb_puts(&b, i ? ",{\"role\":" : "{\"role\":");
        sb_jstr(&b, st_roles[i]);
        sb_puts(&b, ",\"path\":");
        sb_jstr(&b, r.path[0] ? r.path : NULL);
        sb_puts(&b, ",\"state\":");
        sb_jstr(&b, r.path[0] ? st_root_state_name(r.state) : "unset");
        sb_puts(&b, "}");
        st_root_close(&r);
    }
    sb_puts(&b, "]");
    return sb_take(&b);
}
