#include <pangu/services/composition.h>
#include <pangu/services/model.h>
#include <pangu/services/dynamic.h>
#include <pangu/services/tools.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d: %s\n",__LINE__,#x); abort(); } } while(0)
#define S(x) (pangu_slice){x,sizeof(x)-1}
typedef struct {
  int requests, effects, closed;
  pg_tools_service tools;
} fixture;
static void close_fixture(void *ctx) { ++((fixture *)ctx)->closed; }
static pangu_status request(void *ctx,pangu_core *owner,const pangu_core *input,
                            pangu_model_event_sink sink,void *target) {
  (void)owner;
  int first = !((fixture *)ctx)->requests++;
  pangu_content block = {.kind=PANGU_TEXT,.data=S("done")};
  if (first)
    block=(pangu_content){.kind=PANGU_TOOL_CALL,.id=S("1"),.name=S("test"),.data=S("{}")};
  else
    CHECK(pangu_core_message_at(input,pangu_core_message_count(input)-1)->role==PANGU_TOOL_RESULT);
  pangu_message m={.role=PANGU_ASSISTANT,.content=&block,.content_count=1};
  pangu_assistant_event e={.kind=PANGU_ASSISTANT_DONE,.reason=first?PANGU_TOOL_USE:PANGU_STOP};
  return sink(target,&m,&e);
}
static pangu_status validate(void *ctx,pangu_slice schema,pangu_slice args) {
  (void)ctx; (void)schema;
  return args.len==2 && !memcmp(args.data,"{}",2)?PANGU_OK:PANGU_INVALID;
}
static pangu_status execute(void *ctx,pangu_core *owner,const pangu_content *call,
                            pangu_tool_sink sink,void *target) {
  (void)owner; (void)call;
  ++((fixture *)ctx)->effects;
  pangu_content text={.kind=PANGU_TEXT,.data=S("ok")};
  pangu_message m={.role=PANGU_TOOL_RESULT,.content=&text,.content_count=1};
  return sink(target,&m,1);
}
static pg_status model(pg_scope *scope,const void *cfg,size_t size) {
  static const pg_model_service table={request};
  CHECK(size==sizeof(fixture));
  CHECK(pg_scope_defer(scope,close_fixture,(void *)cfg)==PG_OK);
  return pg_service_register(scope,PG_NAME(PG_MODEL_SERVICE),1,&table,(void *)cfg);
}
static pg_status tools(pg_scope *scope,const void *cfg,size_t size) {
  if(size!=sizeof(fixture)) return PG_FAILED;
  return pg_service_register(scope,PG_NAME(PG_TOOLS_SERVICE),1,&((fixture *)cfg)->tools,NULL);
}
static void run(pg_scope *root,fixture *f) {
  pg_lease *m,*t;
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&m)==PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_TOOLS_SERVICE),1,&t)==PG_OK);
  const pg_model_service *provider=pg_lease_table(m);
  const pg_tools_service *set=pg_lease_table(t);
  pangu_loop_config cfg={.ctx=pg_lease_context(m),.request_events=provider->request_events,
                          .tools=set->tools,.tool_count=set->count};
  pangu_core *core;
  CHECK(pangu_core_create(NULL,&core)==PANGU_OK);
  pangu_content text={.kind=PANGU_TEXT,.data=S("run")};
  pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
  CHECK(pangu_core_run(core,&user,1,&cfg)==PANGU_OK);
  CHECK(f->requests==2 && f->effects==1);
  pangu_core_destroy(core);
  pg_lease_release(t);
  pg_lease_release(m);
}
int main(void) {
  pg_host *h;
  CHECK(pg_host_create(&h)==PG_OK);
  pg_scope *root=pg_host_root(h);
#ifdef PANGU_STATIC_HOST
  pg_scope *scope=root;
  pg_dynamic_diagnostic diagnostic;
  CHECK(pg_dynamic_plugin_load(root,PG_NAME("/"),PG_NAME("missing"),NULL,0,
                               &scope,&diagnostic)==PG_NOT_FOUND);
  CHECK(!scope && diagnostic.stage==PG_DYNAMIC_OPEN);
#endif
  pg_dependency dep={PG_NAME(PG_MODEL_SERVICE),1};
  pg_plugin a={PANGU_SERVICES_ABI,sizeof(pg_plugin),PG_NAME("model"),NULL,0,model};
  pg_plugin b={PANGU_SERVICES_ABI,sizeof(pg_plugin),PG_NAME("tools"),&dep,1,tools};
  pg_name first=a.name,second=b.name;
  pg_component items[]={{.plugin=&b,.requires_ids=&first,.requires_count=1},
                        {.plugin=&a},{.id=PG_NAME("optional"),.optional=1}};
  fixture f[2]={0};
  pangu_tool tool[2];
  pg_composition *live[2],*bad;
  size_t error;
  for(int i=0;i<2;++i) {
    tool[i]=(pangu_tool){.name=S("test"),.schema_json=S("{\"type\":\"object\"}"),
                         .ctx=&f[i],.validate=validate,.execute=execute};
    f[i].tools=(pg_tools_service){&tool[i],1};
    for(int j=0;j<2;++j) {
      items[j].config=&f[i];
      items[j].config_size=sizeof(fixture);
    }
    CHECK(pg_composition_install(root,items,3,&error,&live[i])==PG_OK);
  }
  items[0].config_size=0;
  CHECK(pg_composition_install(root,items,3,&error,&bad)==PG_FAILED && !bad && !error);
  CHECK(f[1].closed==1);
  items[1].requires_ids=&second;
  items[1].requires_count=1;
  CHECK(pg_composition_install(root,items,3,&error,&bad)==PG_INVALID && !error);
  items[1].requires_count=0;
  items[2].id=first;
  CHECK(pg_composition_install(root,items,3,&error,&bad)==PG_INVALID && error==2);
  CHECK(pg_composition_install(root,items,1,&error,&bad)==PG_NOT_FOUND && !error);
  a.abi++;
  CHECK(pg_composition_install(root,items,2,&error,&bad)==PG_ABI && error==1);
  for(int i=1;i>=0;--i) {
    run(root,&f[i]);
    pg_composition_dispose(live[i]);
    CHECK(f[i].closed==i+1);
  }
  pg_host_destroy(h);
  return 0;
}
