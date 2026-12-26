/* Fixed service lifecycle workload. The sampler releases each checkpoint
 * after reading the process metrics. All requests use a loopback peer. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <uv.h>
#ifndef _WIN32
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>

/* /dev/fd may list unused slots. Count live descriptors only, excluding
 * the directory used for sampling. Workers are stopped at the barrier. */
static unsigned long descriptors(void) {
  DIR *dir=opendir("/dev/fd");
  if (!dir) dir=opendir("/proc/self/fd");
  assert(dir);
  int own=dirfd(dir);
  assert(own>=0);
  unsigned long count=0;
  for (;;) {
    errno=0;
    struct dirent *entry=readdir(dir);
    if (!entry) { assert(!errno); break; }
    char *end=NULL;
    long fd=strtol(entry->d_name,&end,10);
    if (*end || fd<0 || fd>INT_MAX || fd==own) continue;
    int rc;
    do { rc=fcntl((int)fd,F_GETFD); } while (rc<0 && errno==EINTR);
    if (rc>=0) count++;
    else assert(errno==EBADF);
  }
  assert(!closedir(dir));
  return count;
}
#endif
#include "curl-lazy.h"
#include <pangu/services/model.h>
#include <pangu/services/schema.h>
#include <pangu/services/tools.h>

#define S(x) ((pangu_slice){x,sizeof(x)-1})
enum { HOSTS=4, WORKERS=8, READS=128, RELOADS=32 };
typedef struct {
  pg_host *host;
  pg_scope *catalog, *files;
  pg_lease *lease;
} instance;
typedef struct {
  const pangu_tool *read;
  uv_barrier_t *barrier;
  unsigned results;
} worker;

static void checkpoint(const char *phase) {
  size_t rss=0;
  uv_rusage_t usage;
  assert(!uv_resident_set_memory(&rss));
  assert(!uv_getrusage(&usage));
  unsigned long handles=0;
#ifdef _WIN32
  assert(GetProcessHandleCount(GetCurrentProcess(),&handles));
#else
  handles=descriptors();
#endif
  printf("{\"phase\":\"%s\",\"rss_kib\":%zu,\"handles\":%lu,\"cpu_us\":%llu}\n",
      phase,rss/1024,handles,(unsigned long long)(usage.ru_utime.tv_sec+usage.ru_stime.tv_sec)*1000000+
      usage.ru_utime.tv_usec+usage.ru_stime.tv_usec);
  fflush(stdout);
  assert(getchar()=='\n');
}
static pangu_status result(void *ctx,const pangu_message *m,int final) {
  worker *w=ctx;
  assert(final && !m->is_error && m->content_count==1);
  assert(m->content[0].data.len==4096 && m->content[0].data.data[4095]=='z');
  w->results++;
  return PANGU_OK;
}
static void reads(void *ctx) {
  worker *w=ctx;
  pangu_core *core=NULL;
  assert(!pangu_core_create(NULL,&core));
  pangu_content call={.kind=PANGU_TOOL_CALL,.name=S("read"),.id=S("fixture"),
                      .data=S("{\"path\":\"sample.txt\"}")};
  const pangu_tool *t=w->read;
  for (int i=0;i<READS;i++) {
    assert(!t->validate(t->ctx,t->schema_json,call.data));
    assert(!t->execute(t->ctx,core,&call,result,w));
    if (!i) {
      uv_barrier_wait(w->barrier);
      uv_barrier_wait(w->barrier);
    }
  }
  pangu_core_destroy(core);
}
static void install(instance *a,const pg_file_tools_config *files) {
  pg_scope *root=pg_host_root(a->host);
  assert(!pg_plugin_install(root,&pg_file_tools_plugin,files,sizeof(*files),&a->files));
  assert(!pg_service_acquire(root,PG_NAME(PG_TOOLS_SERVICE),1,&a->lease));
}
static void connect_model(instance *a,const pg_catalog_config *cfg) {
  pg_scope *root=pg_host_root(a->host);
  assert(!pg_plugin_install(root,&pg_model_catalog_plugin,cfg,sizeof(*cfg),&a->catalog));
  pg_lease *l=NULL;
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&l));
  pangu_loop_config loop={
    .model_config={.provider=S("openai-codex"),.id=S("test")},
    .request_events=((const pg_model_service *)pg_lease_table(l))->request_events,
    .has_request_ctx=1,.request_ctx=pg_lease_context(l),
    .request_options_json=S("{\"sessionId\":\"shared-name\",\"transport\":\"auto\"}")};
  pangu_core *core=NULL;
  pangu_content text={.kind=PANGU_TEXT,.data=S("sample")};
  pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
  assert(!pangu_core_create(NULL,&core));
  assert(!pangu_core_run(core,&user,1,&loop));
  const pangu_message *m=pangu_core_message_at(core,1);
  assert(m && m->response_id.len && m->content_count==1);
  pangu_core_destroy(core);
  pg_lease_release(l);
}
static void cycle(const pg_file_tools_config *files,const pg_catalog_config *catalog,int measure) {
  instance hosts[HOSTS]={0};
  for (int i=0;i<HOSTS;i++) {
    assert(!pg_host_create(&hosts[i].host));
    install(hosts+i,files);
    connect_model(hosts+i,catalog);
  }
  if (measure) {
    checkpoint("idle");
    checkpoint("idle_end");
  }
  worker work[WORKERS]={0};
  uv_thread_t threads[WORKERS];
  uv_barrier_t barrier;
  assert(!uv_barrier_init(&barrier,WORKERS+1));
  for (int i=0;i<WORKERS;i++) {
    const pg_tools_service *tools=pg_lease_table(hosts[i%HOSTS].lease);
    for (size_t j=0;j<tools->count;j++) {
      const pangu_tool *tool=&tools->tools[j];
      if (tool->name.len==4 && !memcmp(tool->name.data,"read",4)) work[i].read=tool;
    }
    assert(work[i].read);
    work[i].barrier=&barrier;
    assert(!uv_thread_create(&threads[i],reads,&work[i]));
  }
  uv_barrier_wait(&barrier);
  if (measure) checkpoint("workers");
  uv_barrier_wait(&barrier);
  for (int i=0;i<WORKERS;i++) {
    assert(!uv_thread_join(&threads[i]));
    assert(work[i].results==READS);
  }
  uv_barrier_destroy(&barrier);
  if (measure) checkpoint("joined");
  for (int i=0;i<HOSTS;i++) {
    instance *a=hosts+i;
    for (int j=0;j<RELOADS;j++) {
      pg_scope *old=a->files;
      pg_lease *previous=a->lease;
      install(a,files);
      assert(pg_lease_table(a->lease)!=pg_lease_table(previous));
      pg_lease_release(previous);
      assert(!pg_scope_dispose(old));
    }
  }
  if (measure) checkpoint("reloaded");
  for (int i=0;i<HOSTS;i++) {
    instance *a=hosts+i;
    pg_scope *root=pg_host_root(a->host);
    pg_lease_release(a->lease);
    assert(!pg_scope_dispose(a->files));
    pg_lease *l=NULL;
    assert(pg_service_acquire(root,PG_NAME(PG_TOOLS_SERVICE),1,&l)==PG_NOT_FOUND);
    if (i%2==0) {
      assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_SESSIONS_SERVICE),1,&l));
      const pg_model_sessions_service *sessions=pg_lease_table(l);
      assert(!sessions->close(pg_lease_context(l),(pangu_slice){0}));
      pg_lease_release(l);
    }
    assert(!pg_scope_dispose(a->catalog));
    assert(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&l)==PG_NOT_FOUND);
    assert(pg_service_acquire(root,PG_NAME(PG_MODEL_SESSIONS_SERVICE),1,&l)==PG_NOT_FOUND);
  }
  if (measure) checkpoint("unloaded");
  for (int i=0;i<HOSTS;i++) pg_host_destroy(hosts[i].host);
  if (measure) checkpoint("destroyed");
}
int main(int argc,char **argv) {
  assert(argc==3);
  pg_file_tools_config files={.environment=pg_local_file_environment(argv[1]),.validate=pg_schema_validate};
  pg_catalog_config cfg={.json={argv[2],strlen(argv[2])},.timeout_ms=3000};
  cycle(&files,&cfg,0);
#ifdef _WIN32
  /* The Windows GIO dependency of GdkPixbuf initializes application data
   * asynchronously even without a host. Require a stable process baseline
   * before comparing the lifetime of our handles. */
  DWORD last=0,current=0;
  enum { quiet_samples=40 }; /* GIO can pause for over 1.5 s between batches. */
  int stable=0;
  for (int i=0;i<300 && stable<quiet_samples;i++) {
    uv_sleep(100);
    assert(GetProcessHandleCount(GetCurrentProcess(),&current));
    stable=current==last ? stable+1 : 0;
    last=current;
  }
  assert(stable==quiet_samples);
#endif
  const char *const *proto=curl_version_info(CURLVERSION_NOW)->protocols;
  while (*proto && strcmp(*proto,"ws")) proto++;
  checkpoint(*proto ? "warm_ws" : "warm_sse");
  cycle(&files,&cfg,1);
  cycle(&files,&cfg,1);
  return 0;
}
