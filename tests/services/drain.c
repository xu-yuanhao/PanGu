/* A real shared module, also compiled separately as its SDK-only consumer. */
#include <pangu/services/dynamic.h>
#include <pangu/services/model.h>
#include <uv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d: %s\n",__LINE__,#x); abort(); } } while(0)
typedef struct {
  uv_sem_t running, cancel;
  pg_lease *lease;
  pg_scope *scope;
  int failed, returned, signals, cleaned, events, dependent;
} test_state;

#ifdef DRAIN_MODULE
static const pg_plugin_host_api *host;
static void signal_work(void *ctx) {
  test_state *s = ctx;
  pg_lease *lease = NULL;
  CHECK(host->acquire(s->scope, PG_NAME(PG_MODEL_SERVICE), 1, &lease)==PG_CLOSED);
  CHECK(!lease && !s->signals++);
  uv_sem_post(&s->cancel);
}
static void cleanup(void *ctx) {
  test_state *s = ctx;
  CHECK(s->signals && (s->failed || (s->returned && s->dependent)));
  CHECK(!s->cleaned++);
}
static void receive(void *ctx, pg_name n, const void *data, size_t len) {
  (void)n; (void)data; (void)len;
  ++((test_state *)ctx)->events;
}
static pangu_status request(void *ctx,pangu_core *owner,const pangu_core *input,
                            pangu_model_event_sink sink,void *target) {
  (void)owner; (void)input;
  test_state *s = ctx;
  pangu_message m = {.role=PANGU_ASSISTANT};
  pangu_assistant_event e = {.kind=PANGU_ASSISTANT_START};
  CHECK(sink(target,&m,&e)==PANGU_OK);
  uv_sem_post(&s->running);
  uv_sem_wait(&s->cancel);
  CHECK(!s->cleaned);
  return PANGU_CANCELLED;
}
static pg_status apply(pg_scope *scope,const void *cfg,size_t size) {
  static const pg_model_service provider = {request};
  CHECK(size==sizeof(test_state));
  test_state *s = (test_state *)cfg;
  s->scope = scope;
  CHECK(host->defer(scope,cleanup,s)==PG_OK);
  CHECK(host->on_close(scope,signal_work,s)==PG_OK);
  CHECK(host->register_service(scope,PG_NAME(PG_MODEL_SERVICE),1,&provider,s)==PG_OK);
  CHECK(host->event_on(scope,PG_NAME("tick"),receive,s)==PG_OK);
  return s->failed ? PG_FAILED : PG_OK;
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"drain",5},NULL,0,apply};
  if (!api || api->size<sizeof(*api) || api->abi!=PG_DYNAMIC_ABI) return NULL;
  host=api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
    PG_DYNAMIC_ABI, sizeof(pg_dynamic_descriptor), factory};
#else
static void run(void *ctx) {
  test_state *s = ctx;
  pangu_core *core;
  CHECK(pangu_core_create(NULL,&core)==PANGU_OK);
  const pg_model_service *provider=pg_lease_table(s->lease);
  pangu_loop_config cfg={.ctx=pg_lease_context(s->lease),.request_events=provider->request_events};
  pangu_content text={.kind=PANGU_TEXT,.data={"run",3}};
  pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
  CHECK(pangu_core_run(core,&user,1,&cfg)==PANGU_CANCELLED);
  pangu_core_destroy(core);
  s->returned=1;
  pg_lease_release(s->lease);
}
static void drop(void *ctx) {
  test_state *s = ctx;
  CHECK(!s->cleaned && !s->dependent++);
}
static pg_status apply(pg_scope *scope,const void *cfg,size_t len) {
  CHECK(len==sizeof(test_state) && pg_scope_dependency(scope,0));
  return pg_scope_defer(scope,drop,(void *)cfg);
}
int main(int argc,char **argv) {
  CHECK(argc==2);
  pg_name path={argv[1],strlen(argv[1])};
  pg_host *h;
  CHECK(pg_host_create(&h)==PG_OK);
  pg_scope *root=pg_host_root(h);
  const pg_dependency dep={PG_NAME(PG_MODEL_SERVICE),1};
  const pg_plugin consumer={1,sizeof(pg_plugin),PG_NAME("user"),&dep,1,apply};
  for (int i=0;i<12;++i) {
    test_state s={.failed=i%3==0};
    CHECK(!uv_sem_init(&s.running,0) && !uv_sem_init(&s.cancel,0));
    pg_scope *scope=NULL, *user=NULL;
    pg_status st=pg_dynamic_plugin_load(root,(pg_name){0},path,&s,sizeof(s),&scope,NULL);
    if (s.failed) CHECK(st==PG_FAILED && !scope);
    else {
      CHECK(st==PG_OK && scope==s.scope);
      CHECK(pg_event_emit(scope,PG_NAME("tick"),NULL,0)==PG_OK && s.events==1);
      CHECK(pg_plugin_install(root,&consumer,&s,sizeof(s),&user)==PG_OK);
      CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&s.lease)==PG_OK);
      uv_thread_t worker;
      CHECK(!uv_thread_create(&worker,run,&s));
      uv_sem_wait(&s.running);
      if (i==11) pg_host_destroy(h);
      else {
        CHECK(pg_scope_dispose(scope)==PG_OK && pg_scope_dispose(scope)==PG_OK);
        CHECK(pg_event_emit(scope,PG_NAME("tick"),NULL,0)==PG_CLOSED && s.events==1);
        CHECK(pg_scope_dispose(user)==PG_OK);
      }
      CHECK(!uv_thread_join(&worker));
    }
    CHECK(s.signals==1 && s.cleaned==1);
    if (i!=11) CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&s.lease)==PG_NOT_FOUND);
    uv_sem_destroy(&s.running);
    uv_sem_destroy(&s.cancel);
  }
  return 0;
}
#endif
