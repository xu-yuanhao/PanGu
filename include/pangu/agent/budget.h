#ifndef PG_AGENT_BUDGET_H
#define PG_AGENT_BUDGET_H
#include <pangu/agent/session.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Optional PanGu::agent_budget for static Linux and Android ELF hosts. One scope
 * per owner thread, including calls from the host and synchronous callbacks.
 * Enter before opening a session. Destroy all scoped objects on that thread
 * before leaving. Never transfer scoped allocations to another thread or a
 * shared library for deallocation. No callbacks or cancellation points here.
 *
 * Ceiling in bytes covers malloc/calloc/realloc requests from linked objects
 * plus one tracking record per live allocation. The fixed per-thread
 * bookkeeping table (4096 pointers), TLS, stack, libc overhead and
 * internal allocations in shared libraries (SQLite, libuv etc.) are outside
 * this ceiling. Android compiler TLS remains thread-owned until thread exit.
 * Use a process limit separately for total memory. Allocation
 * over budget returns NULL; normal operation-specific error rules apply. */
typedef struct {
  size_t limit, live, peak, denied;
} pg_agent_heap;
pg_session_status pg_agent_budget_begin(size_t limit);
/* Inspect or adjust a live scope, e.g. to retry after an allocation failure.
 * A limit below current live bytes is rejected without changing the scope. */
pg_session_status pg_agent_budget_read(pg_agent_heap *out);
pg_session_status pg_agent_budget_limit(size_t limit);
/* BUSY leaves scope intact if any tracked allocations remain. */
pg_session_status pg_agent_budget_end(void);
#ifdef __cplusplus
}
#endif
#endif
