/* The caller keeps the lease and runs the provider. Hand administration
 * to a second thread only after the first transport/process poll. */
typedef struct {
  pg_scope *scope;
  uv_thread_t closer;
  uv_sem_t active;
  int entered;
  uv_sem_t withdrawn;
  int wait_signal;
} close_barrier;
static void close_active(void *ctx) {
  close_barrier *b = ctx;
  uv_sem_wait(&b->active);
  CHECK(pg_scope_dispose(b->scope) == PG_OK);
}
static void arm_close(close_barrier *b, pg_scope *scope) {
  b->scope = scope;
  b->entered = b->wait_signal = 0;
  CHECK(uv_sem_init(&b->active, 0) == 0);
  CHECK(uv_thread_create(&b->closer, close_active, b) == 0);
}
static void enter_close(close_barrier *b) {
  if (b && !b->entered) {
    b->entered = 1;
    uv_sem_post(&b->active);
    if (b->wait_signal) uv_sem_wait(&b->withdrawn);
  }
}
static void finish_close(close_barrier *b, pg_lease *lease) {
  CHECK(b->entered);
  pg_lease_release(lease);
  CHECK(uv_thread_join(&b->closer) == 0);
  uv_sem_destroy(&b->active);
  if (b->wait_signal) uv_sem_destroy(&b->withdrawn);
}

#ifdef PG_LIVE_MODULE
#include "live-module.h"
static void signal_withdrawal(void *ctx) {
  close_barrier *b = ctx;
  uv_sem_post(&b->withdrawn);
}
static void arm_live(close_barrier *b, pg_scope *scope, live_probe *p) {
  arm_close(b,scope);
  CHECK(uv_sem_init(&b->withdrawn,0) == 0);
  b->wait_signal = 1;
  p->barrier = b;
  p->signal = signal_withdrawal;
}
static void load_live(live_probe *p, live_config cfg, pg_scope **scope, pg_lease **lease) {
  cfg.probe = p;
  p->fail = 1;
  CHECK(pg_dynamic_plugin_load(p->root, (pg_name){0}, PG_NAME(PG_LIVE_MODULE),
                               &cfg, sizeof(cfg), scope, NULL) == PG_FAILED);
  CHECK(!*scope && p->shutdowns == 1 && p->withdrawals == 1 && p->cleanups == 1);
  p->fail = 0;
  CHECK(pg_dynamic_plugin_load(p->root, (pg_name){0}, PG_NAME(PG_LIVE_MODULE),
                               &cfg, sizeof(cfg), scope, NULL) == PG_OK);
  CHECK(pg_service_acquire(p->root, p->name, 1, lease) == PG_OK);
  CHECK(pg_event_emit(*scope, PG_NAME("live.probe"), NULL, 0) == PG_OK);
  CHECK(p->events == 1);
  p->polls = 0;
}
static void finish_live(close_barrier *b, pg_lease *lease, live_probe *p, pg_scope *scope) {
  /* The close signal has happened, but the shared library is still leased. */
  CHECK(p->shutdowns == 2 && p->withdrawals == 2 && p->cleanups == 1);
  finish_close(b, lease);
  CHECK(pg_scope_dispose(scope) == PG_OK);
  CHECK(pg_event_emit(scope, PG_NAME("live.probe"), NULL, 0) == PG_CLOSED);
  CHECK(p->polls && p->shutdowns == 2 && p->withdrawals == 2 && p->cleanups == 2);
  CHECK(pg_event_emit(p->root, PG_NAME("live.probe"), NULL, 0) == PG_OK);
  CHECK(p->events == 1);
  pg_lease *missing = NULL;
  CHECK(pg_service_acquire(p->root, p->name, 1, &missing) == PG_NOT_FOUND);
}
#endif
