#ifndef PG_SCOPE_STOP_H
#define PG_SCOPE_STOP_H
#include <pangu/services/host.h>
#include <stdatomic.h>

/* The owner thread polls this flag. The administration thread must never
 * call Core, curl or a private libuv loop on behalf of an active lease. */
static void signal_scope_stop(void *ctx) {
  atomic_store((atomic_int *)ctx, 1);
}
static pg_status watch_scope_stop(pg_scope *scope, atomic_int *stop) {
  atomic_init(stop, 0);
  return pg_scope_on_close(scope, signal_scope_stop, stop);
}
#endif
