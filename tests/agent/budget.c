/* One process, four isolated owners, synchronized inside each model request. */
#define _POSIX_C_SOURCE 200809L
#include <pangu/agent/app.h>
#include <pangu/agent/budget.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
enum { workers = 4, MiB = 1024*1024 };
static pthread_barrier_t phase;
typedef struct {
  pg_session_backend backend;
  int index;
  size_t calls, peak;
  char text[1024], path[160];
} worker;

static pangu_status respond(void *ctx,pangu_core *owner,const pangu_core *input,
                            pangu_model_sink sink,void *target) {
  (void)owner;
  worker *w=ctx;
  REQUIRE(pangu_core_message_count(input)==2*w->calls+1);
  w->calls++;
  int rc=pthread_barrier_wait(&phase);
  REQUIRE(!rc || rc==PTHREAD_BARRIER_SERIAL_THREAD);
  pangu_content block={.kind=PANGU_TEXT,.data={w->text,0}};
  pangu_message m={.role=PANGU_ASSISTANT,.content=&block,.content_count=1,.stop_reason=PANGU_PENDING};
  pangu_status z=sink(target,&m,0);
  for (size_t i=1;i<=16 && z==PANGU_OK;i++) {
    block.data.len=i*64;
    if (i==16) m.stop_reason=PANGU_STOP;
    z=sink(target,&m,i==16);
  }
  return z;
}
static void verify(pg_agent_app *app,worker *w) {
  const pangu_core *c=pg_session_messages(pg_agent_app_session(app));
  REQUIRE(pangu_core_message_count(c)==2*w->calls);
  for (size_t i=0;i<2*w->calls;i++) {
    const pangu_message *m=pangu_core_message_at(c,i);
    REQUIRE(m->role==(i%2 ? PANGU_ASSISTANT : PANGU_USER));
    REQUIRE(m->content_count==1 && m->content[0].data.len==(i%2 ? 1024u : 7u));
    REQUIRE(!memcmp(m->content[0].data.data,i%2 ? w->text : "profile",m->content[0].data.len));
  }
}
static void *run(void *ctx) {
  worker *w=ctx;
  const int memory=w->backend==PG_STORE_MEMORY;
  size_t limit=(memory ? 16 : 64)*MiB;
  REQUIRE(pg_agent_budget_begin(limit)==PG_SESSION_OK);
  pg_agent_app *app=NULL;
  pg_session_options opts={.backend=w->backend,.create=1,.path={w->path,strlen(w->path)}};
  REQUIRE(pg_agent_app_open(&opts,NULL,0,&app)==PG_OK);
  pg_agent_heap usage;
  REQUIRE(pg_agent_budget_read(&usage)==PG_SESSION_OK && usage.live);
  REQUIRE(pg_agent_budget_end()==PG_SESSION_BUSY);
  pangu_session *s=pg_agent_app_session(app);
  pangu_content text={.kind=PANGU_TEXT,.data={"profile",7}};
  pangu_message question={.role=PANGU_USER,.content=&text,.content_count=1};
  pangu_loop_config config={.ctx=w,.request=respond};
  /* Deny the commit in one worker only. Nothing becomes visible. */
  if (!w->index) {
    uint64_t seq=pg_session_sequence(s);
    REQUIRE(pg_session_begin(s)==PG_SESSION_OK);
    REQUIRE(pg_session_append(s,&question)==PG_SESSION_OK);
    REQUIRE(pg_agent_budget_read(&usage)==PG_SESSION_OK);
    REQUIRE(pg_agent_budget_limit(usage.live)==PG_SESSION_OK);
    REQUIRE(pg_session_commit(s)==PG_SESSION_NOMEM);
    REQUIRE(pg_session_sequence(s)==seq && !pangu_core_message_count(pg_session_messages(s)));
    REQUIRE(pg_agent_budget_limit(limit)==PG_SESSION_OK);
    REQUIRE(pg_session_rollback(s)==PG_SESSION_OK);
  }
  size_t turns=memory ? 1000 : 64;
  for (size_t i=0;i<turns;i++)
    REQUIRE(pg_agent_app_run(app,&question,1,&config)==PG_SESSION_OK);
  REQUIRE(w->calls==turns);
  verify(app,w);
  pg_agent_app_close(app);
  if (!memory) {
    opts.create=0;
    REQUIRE(pg_agent_app_open(&opts,NULL,0,&app)==PG_OK);
    verify(app,w);
    pg_agent_app_close(app);
    REQUIRE(!remove(w->path));
    if (w->backend==PG_STORE_JSONL) {
      char journal[180];
      snprintf(journal,sizeof(journal),"%s.journal",w->path);
      REQUIRE(!remove(journal));
    }
  }
  REQUIRE(pg_agent_budget_read(&usage)==PG_SESSION_OK);
  if (usage.live || usage.peak>limit || !!usage.denied!=!w->index)
    fprintf(stderr,"worker %d: live=%zu peak=%zu denied=%zu\n",
            w->index,usage.live,usage.peak,usage.denied);
  REQUIRE(!usage.live && usage.peak<=limit && !!usage.denied==!w->index);
  w->peak=usage.peak;
  REQUIRE(pg_agent_budget_end()==PG_SESSION_OK);
  return NULL;
}
int main(void) {
  char folder[]="pangu-concurrent-XXXXXX";
  REQUIRE(mkdtemp(folder));
  REQUIRE(!pthread_barrier_init(&phase,NULL,workers));
  const pg_session_backend modes[]={PG_STORE_MEMORY,PG_STORE_JSONL,PG_STORE_SQLITE};
  for (int mode=0;mode<3;++mode) {
    worker jobs[workers]={0};
    pthread_t threads[workers];
    for (int i=0;i<workers;++i) {
      jobs[i].backend=modes[mode];
      jobs[i].index=i;
      memset(jobs[i].text,'a'+i,sizeof(jobs[i].text));
      snprintf(jobs[i].path,sizeof(jobs[i].path),"%s/%d",folder,i);
      REQUIRE(!pthread_create(&threads[i],NULL,run,&jobs[i]));
    }
    for (int i=0;i<workers;++i) REQUIRE(!pthread_join(threads[i],NULL));
    struct rusage ru;
    REQUIRE(!getrusage(RUSAGE_SELF,&ru));
    printf("%s %ld %zu %zu %zu %zu\n",mode==0?"memory":mode==1?"jsonl":"sqlite",
           ru.ru_maxrss,jobs[0].peak,jobs[1].peak,jobs[2].peak,jobs[3].peak);
    fflush(stdout);
    REQUIRE(ru.ru_maxrss<=256*1024);
  }
  REQUIRE(!pthread_barrier_destroy(&phase));
  REQUIRE(!rmdir(folder));
  return 0;
}
