#include <pangu/agent/app.h>
#include <pangu/agent/durable.h>
#include <pangu/agent/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define S(x) ((pangu_slice){x,sizeof(x)-1})
#define CHECK(x) do {if (!(x)) {fprintf(stderr,"driver failure line %d\n",__LINE__);abort();}}while(0)
static int crash, queue_crash;
static pangu_session *inject;
static pangu_session *stop;
static pg_status observe(void *ctx, const pg_durable_task_info *task) {
  CHECK(task->id);
  ++*(size_t *)ctx;
  return PG_OK;
}
static pangu_status request(void *ctx,pangu_core *owner,const pangu_core *in,
                            pangu_model_sink sink,void *target) {
  (void)ctx; (void)owner;
  if (stop) {
    pangu_content text = {.kind=PANGU_TEXT,.data=S("during")};
    pangu_message user = {.role=PANGU_USER,.content=&text,.content_count=1};
    CHECK(pg_session_enqueue(stop,PANGU_STEERING,&user)==PG_SESSION_OK);
    pg_session_cancel(stop);
    CHECK(pg_session_enqueue(stop,PANGU_FOLLOW_UP,&user)==PG_SESSION_OK);
    return PANGU_CANCELLED;
  }
  size_t n=pangu_core_message_count(in);
  CHECK(n);
  while (n && pangu_core_message_at(in,n-1)->role==PANGU_SYSTEM) --n;
  CHECK(n && n<16);
  const pangu_message *tail=pangu_core_message_at(in,n-1);
  int steered=tail->role==PANGU_USER && tail->content_count &&
      tail->content[0].data.len==7 && !memcmp(tail->content[0].data.data,"steered",7);
  if (queue_crash && steered) {
    CHECK(n>=2 && pangu_core_message_at(in,n-2)->role==PANGU_TOOL_RESULT);
    _Exit(74);
  }
  int done=steered || pangu_core_message_at(in,n-1)->role==PANGU_TOOL_RESULT;
  pangu_content b=done ? (pangu_content){.kind=PANGU_TEXT,.data=S("answer")} :
    (pangu_content){.kind=PANGU_TOOL_CALL,.id=S("t1"),.name=S("effect"),.data=S("{}")};
  pangu_message m={.role=PANGU_ASSISTANT,.content=&b,.content_count=1,
                   .stop_reason=done?PANGU_STOP:PANGU_TOOL_USE};
  return sink(target,&m,1);
}
static pangu_status validate(void *ctx,pangu_slice schema,pangu_slice args) {
  (void)ctx; (void)schema;
  return args.len==2 ? PANGU_OK:PANGU_INVALID;
}
static pangu_status effect(void *ctx,pangu_core *core,const pangu_content *call,
                           pangu_tool_sink sink,void *target) {
  (void)ctx;(void)core;(void)call;
  FILE *file=fopen("dd.effect","ab");
  CHECK(file && fputc('!',file)=='!' && !fclose(file));
  if (crash) _Exit(73);
  if (inject) {
    pangu_content text={.kind=PANGU_TEXT,.data=S("steered")};
    pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
    CHECK(pg_session_enqueue(inject,PANGU_STEERING,&user)==PG_SESSION_OK);
    inject=NULL;
  }
  pangu_content b={.kind=PANGU_TEXT,.data=S("ok")};
  pangu_message m={.role=PANGU_TOOL_RESULT,.content=&b,.content_count=1};
  return sink(target,&m,1);
}
int main(int argc,char **argv) {
  CHECK(argc==2);
  crash=!strcmp(argv[1],"crash");
  queue_crash=!strcmp(argv[1],"queue-crash");
  int create=crash || queue_crash;
  if (create) {
    remove("dd.effect");remove("dd.db");remove("dd.session");
  }
  pg_session_options options={S("dd.session"),PG_STORE_JSONL,create,0};
  pg_durable_options db={.path=S("dd.db"),.backend=PG_DURABLE_STORE_SQLITE,.create=create};
  pg_component items[PG_APP_DEFAULT_COUNT+1]={0};
  CHECK(pg_agent_app_defaults(&options,items)==PG_OK);
  items[PG_APP_DEFAULT_COUNT]=(pg_component){.plugin=pg_agent_durable_plugin(),
    .config=&db,.config_size=sizeof(db)};
  pg_name dep=PG_NAME("pangu.agent.durable");
  items[PG_APP_DRIVER]=(pg_component){.plugin=pg_agent_durable_driver_plugin(),
    .requires_ids=&dep,.requires_count=1};
  pg_agent_app *app=NULL;
  if (!create) {
    pg_session_options bad = {{0},PG_STORE_MEMORY,1,0};
    CHECK(pg_agent_app_open_composed(&bad,items,PG_APP_DEFAULT_COUNT+1,NULL,&app)==PG_INVALID && !app);
    bad.backend = PG_STORE_JSONL;
    CHECK(pg_agent_app_open_composed(&bad,items,PG_APP_DEFAULT_COUNT+1,NULL,&app)==PG_INVALID && !app);
    pg_durable_options memory = {.backend=PG_DURABLE_STORE_MEMORY,.create=1};
    items[PG_APP_DEFAULT_COUNT].config=&memory;
    CHECK(pg_agent_app_open_composed(&options,items,PG_APP_DEFAULT_COUNT+1,NULL,&app)==PG_INVALID && !app);
    items[PG_APP_DEFAULT_COUNT].config=&db;
  }
  CHECK(pg_agent_app_open_composed(&options,items,PG_APP_DEFAULT_COUNT+1,NULL,&app)==PG_OK);
  pangu_content c={.kind=PANGU_TEXT,.data=S("prompt")};
  pangu_message input={.role=PANGU_USER,.content=&c,.content_count=1};
  pangu_tool tool={.name=S("effect"),.execute=effect,.validate=validate,.schema_json=S("{}")};
  pangu_loop_config cfg={.request=request,.tools=&tool,.tool_count=1};
  if (queue_crash || !strcmp(argv[1],"queue-resume")) {
    pangu_session *session=pg_agent_app_session(app);
    if (queue_crash) {
      inject=session;
      CHECK(pg_session_enqueue(session,PANGU_STEERING,&input)==PG_SESSION_OK);
      CHECK(pg_session_enqueue(session,PANGU_FOLLOW_UP,&input)==PG_SESSION_OK);
      pg_agent_app_run(app,&input,1,&cfg);
      abort();
    }
    CHECK(pg_session_queue_count(session,PANGU_STEERING)==2);
    CHECK(pg_session_queue_count(session,PANGU_FOLLOW_UP)==1);
    CHECK(pg_agent_app_run(app,NULL,0,&cfg)==PG_SESSION_OK);
    CHECK(!pg_session_queue_count(session,PANGU_STEERING));
    CHECK(!pg_session_queue_count(session,PANGU_FOLLOW_UP));
    const pangu_core *history=pg_session_messages(session);
    CHECK(pangu_core_message_count(history)==10);
    CHECK(pangu_core_message_at(history,3)->role==PANGU_TOOL_RESULT);
    CHECK(pangu_core_message_at(history,4)->role==PANGU_USER);
    CHECK(pangu_core_message_at(history,5)->role==PANGU_ASSISTANT);
    FILE *log=fopen("dd.effect","rb");
    CHECK(log && fgetc(log)=='!' && fgetc(log)=='!' && fgetc(log)==EOF && !fclose(log));
    pg_agent_app_close(app);
    remove("dd.effect"); remove("dd.db"); remove("dd.session");
    return 0;
  }
  if (!crash) {
    c.data=S("wrong prompt");
    CHECK(pg_agent_app_run(app,&input,1,&cfg)==PG_SESSION_INVALID);
    CHECK(!pangu_core_message_count(pg_session_messages(pg_agent_app_session(app))));
    c.data=S("prompt");
  }
  CHECK(pg_agent_app_run(app,crash?&input:NULL,crash?1:0,&cfg)==PG_SESSION_OK);
  CHECK(!crash);
  pangu_session *s=pg_agent_app_session(app);
  CHECK(pangu_core_message_count(pg_session_messages(s))==4);
  CHECK(pangu_core_message_at(pg_session_messages(s),2)->is_error);
  FILE *file=fopen("dd.effect","rb");
  CHECK(file && fgetc(file)=='!' && fgetc(file)==EOF && !fclose(file));
  CHECK(pg_session_switch(s,1)==PG_SESSION_OK);
  CHECK(pg_agent_app_run(app,&input,1,&cfg)==PG_SESSION_OK);
  size_t observed=0;
  CHECK(pg_agent_app_observe_tasks(app,observe,&observed)==PG_OK && observed>=4);
  stop=s;
  CHECK(pg_agent_app_run(app,&input,1,&cfg)==PG_SESSION_CANCELLED);
  stop=NULL;
  CHECK(pg_session_queue_count(s,PANGU_STEERING)==1);
  CHECK(pg_session_queue_count(s,PANGU_FOLLOW_UP)==1);
  CHECK(pg_session_clear_queue(s,PANGU_STEERING)==PG_SESSION_OK);
  CHECK(pg_session_clear_queue(s,PANGU_FOLLOW_UP)==PG_SESSION_OK);
  CHECK(pg_agent_app_run(app,&input,1,&cfg)==PG_SESSION_OK);
  pg_lease *l=NULL;
  CHECK(pg_service_acquire(pg_agent_app_scope(app),PG_NAME(PG_DURABLE_SERVICE),
                           PG_DURABLE_ABI,&l)==PG_OK);
  CHECK(pg_durable_task_count(pg_lease_context(l))>=4);
  pg_lease_release(l);
  CHECK(!pg_session_queue_count(s,PANGU_STEERING) && !pg_session_queue_count(s,PANGU_FOLLOW_UP));
  CHECK(pg_session_switch(s,1)==PG_SESSION_OK);
  CHECK(pg_session_enqueue(s,PANGU_STEERING,&input)==PG_SESSION_OK);
  CHECK(pg_session_enqueue(s,PANGU_FOLLOW_UP,&input)==PG_SESSION_OK);
  CHECK(pg_session_enqueue(s,PANGU_STEERING,&input)==PG_SESSION_OK);
  CHECK(pg_session_queue_mode(s,PANGU_STEERING,PANGU_QUEUE_ALL)==PG_SESSION_OK);
  CHECK(pg_session_enqueue(s,PANGU_FOLLOW_UP,&input)==PG_SESSION_OK);
  CHECK(pg_session_queue_mode(s,PANGU_FOLLOW_UP,PANGU_QUEUE_ALL)==PG_SESSION_OK);
  pg_agent_app_close(app);
  CHECK(pg_agent_app_open_composed(&options,items,PG_APP_DEFAULT_COUNT+1,NULL,&app)==PG_OK);
  s=pg_agent_app_session(app);
  CHECK(pg_session_queue_count(s,PANGU_STEERING)==2);
  CHECK(pg_session_queue_count(s,PANGU_FOLLOW_UP)==2);
  CHECK(pg_agent_app_run(app,&input,1,&cfg)==PG_SESSION_OK);
  CHECK(!pg_session_queue_count(s,PANGU_STEERING) && !pg_session_queue_count(s,PANGU_FOLLOW_UP));
  CHECK(pangu_core_message_count(pg_session_messages(s))==12);
  pg_agent_app_close(app);
  remove("dd.effect");remove("dd.db");remove("dd.session");
  return 0;
}
