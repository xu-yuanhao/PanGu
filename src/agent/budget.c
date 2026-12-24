/* Optional link adapter. A separate index avoids touching foreign allocation
 * headers or changing the alignment and addresses seen by C libraries. */
#include <pangu/agent/budget.h>
#include <stdint.h>
#include <errno.h>

extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);

typedef struct record {
  void *ptr;
  size_t charge;
  struct record *next;
} record;
enum { BUCKETS = 4096 };
typedef struct {
  record *table[BUCKETS];
  pg_agent_heap usage;
} scope;

#ifdef __ANDROID__
#include <pthread.h>
/* On older Android targets emulated TLS itself calls malloc. The runtime
 * owns these blocks until thread exit, outside an individual session. */
static pthread_key_t key;
static pthread_once_t once=PTHREAD_ONCE_INIT;
static int key_error;
static void make_key(void) { key_error=pthread_key_create(&key,__real_free); }
static scope *current(void) {
  if (pthread_once(&once,make_key) || key_error) return NULL;
  return pthread_getspecific(key);
}
extern void *__real___emutls_get_address(void *);
void *__wrap___emutls_get_address(void *object) {
  scope *s=current();
  if (!s) return __real___emutls_get_address(object);
  size_t limit=s->usage.limit;
  s->usage.limit=0;
  void *address=__real___emutls_get_address(object);
  s->usage.limit=limit;
  return address;
}
#else
static _Thread_local scope local;
static scope *current(void) { return &local; }
#endif
#define heap (current()->usage)
#define slots (current()->table)
static int active(void) {
  scope *s=current();
  return s && s->usage.limit;
}

pg_session_status pg_agent_budget_begin(size_t limit) {
  if (active()) return PG_SESSION_BUSY;
  if (!limit) return PG_SESSION_INVALID;
#ifdef __ANDROID__
  if (key_error) return PG_SESSION_NOMEM;
  scope *s=__real_calloc(1,sizeof(*s));
  if (!s || pthread_setspecific(key,s)) {
    __real_free(s);
    return PG_SESSION_NOMEM;
  }
#endif
  heap = (pg_agent_heap){.limit=limit};
  return PG_SESSION_OK;
}
pg_session_status pg_agent_budget_read(pg_agent_heap *out) {
  if (!active() || !out) return PG_SESSION_INVALID;
  *out = heap;
  return PG_SESSION_OK;
}
pg_session_status pg_agent_budget_limit(size_t limit) {
  if (!active() || !limit || limit < heap.live) return PG_SESSION_INVALID;
  heap.limit = limit;
  return PG_SESSION_OK;
}
pg_session_status pg_agent_budget_end(void) {
  if (!active()) return PG_SESSION_INVALID;
  if (heap.live) return PG_SESSION_BUSY;
#ifdef __ANDROID__
  scope *s=current();
  if (pthread_setspecific(key,NULL)) return PG_SESSION_BUSY;
  __real_free(s);
#else
  heap = (pg_agent_heap){0};
#endif
  return PG_SESSION_OK;
}
static record **bucket(void *p) {
  uintptr_t key = (uintptr_t)p >> 4;
  return &slots[(key ^ (key >> 12)) % BUCKETS];
}
static record **lookup(void *p) {
  record **at = bucket(p);
  while (*at && (*at)->ptr != p) at = &(*at)->next;
  return at;
}
static void *deny(void) {
  if (heap.denied != SIZE_MAX) heap.denied++;
  errno = ENOMEM;
  return NULL;
}
static void *adopt(record *r, void *p, size_t n) {
  record **at = bucket(p);
  *r = (record){p, n+sizeof(*r), *at};
  *at = r;
  heap.live += r->charge;
  if (heap.live > heap.peak) heap.peak = heap.live;
  return p;
}
static void *allocate(size_t n, int zero) {
  size_t available = heap.limit-heap.live;
  if (available < sizeof(record) || n > available-sizeof(record)) return deny();
  record *r = __real_malloc(sizeof(*r));
  if (!r) return NULL;
  void *p = zero ? __real_calloc(1,n) : __real_malloc(n);
  if (!p) { __real_free(r); return NULL; }
  return adopt(r,p,n);
}
void *__wrap_malloc(size_t n) {
  return active() ? allocate(n,0) : __real_malloc(n);
}
void *__wrap_calloc(size_t n, size_t bytes) {
  if (!active()) return __real_calloc(n,bytes);
  if (bytes && n > SIZE_MAX/bytes) return deny();
  return allocate(n*bytes,1);
}
void __wrap_free(void *p) {
  if (p && active()) {
    record **at = lookup(p);
    record *r = *at;
    if (r) {
      *at = r->next;
      heap.live -= r->charge;
      __real_free(r);
    }
  }
  __real_free(p);
}
void *__wrap_realloc(void *p, size_t n) {
  if (!active()) return __real_realloc(p,n);
  if (!p) return allocate(n,0);
  if (!n) { __wrap_free(p); return NULL; }
  record **at = lookup(p);
  record *r = *at;
  if (!r) return __real_realloc(p,n); /* unscoped allocation */
  if (n > heap.limit-heap.live + r->charge-sizeof(*r)) return deny();
  void *next = __real_realloc(p,n);
  if (!next) return NULL;
  *at = r->next;
  heap.live -= r->charge;
  return adopt(r,next,n);
}
