#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <pangu/services/codemode.h>
#include <pangu/services/schema.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
static int before,after,executed,loaded,cancel;
static pangu_before_result pre(void *ctx,pangu_core *c,const pangu_message *a,const pangu_content *call) {
  (void)ctx;(void)c;(void)a;(void)call;
  ++before;
  return (pangu_before_result){0};
}
static pangu_status post(void *ctx,pangu_core *c,const pangu_content *call,const pangu_message *m,pangu_tool_sink sink,void *out) {
  (void)ctx;(void)c;(void)call;(void)m;(void)sink;(void)out;
  ++after;
  return PANGU_OK;
}
static pangu_status echo(void *ctx,pangu_core *c,const pangu_content *call,pangu_tool_sink sink,void *out) {
  (void)ctx;(void)c;(void)call;
  ++executed;
  pangu_content block={.kind=PANGU_TEXT,.data=SL("found")};
  pangu_message msg={.role=PANGU_TOOL_RESULT,.content=&block,.content_count=1};
  return sink(out,&msg,1);
}
static int deferred(void *ctx,pangu_slice name) { (void)ctx;(void)name;return !loaded; }
static pangu_status activate(void *ctx,pangu_core *c,const pangu_slice *names,size_t n) {
  (void)ctx;(void)c;
  assert(n==1 && names[0].len==strlen("mcp__docs__find-issue"));
  ++loaded;
  return PANGU_OK;
}
static pangu_status poll(void *ctx,pangu_core *owner) {
  (void)ctx;(void)owner;
  return cancel ? PANGU_CANCELLED : PANGU_OK;
}
static void run(const pangu_loop_config *cfg,pangu_core *owner,int search,const char *json,const char *want,int error) {
  pangu_content call={.kind=PANGU_TOOL_CALL,.id=SL("outer"),.name=cfg->tools[search].name,.data={json,strlen(json)}};
  pangu_message a={.role=PANGU_ASSISTANT,.content=&call,.content_count=1,.stop_reason=PANGU_TOOL_USE};
  pangu_tool_outcome out={0};
  pangu_status st=pangu_core_call_tool(owner,&a,&call,cfg,NULL,NULL,&out);
  if (cancel) {
    assert(!st && out.result && pangu_core_is_cancelled(owner));
    assert(pangu_core_message_at(out.result,0)->is_error);
    pangu_core_destroy(out.result);
    return;
  }
  assert(!st && out.result);
  const pangu_message *m=pangu_core_message_at(out.result,0);
  assert(m);
  int match=0;
  for (size_t i=0;i<m->content_count;++i) {
    pangu_slice v=m->content[i].data;
    for (size_t j=0;j+strlen(want)<=v.len;++j) if (!memcmp(v.data+j,want,strlen(want))) match=1;
    if (m->is_error!=error || !match) fprintf(stderr,"%.*s\n",(int)v.len,v.data);
  }
  assert(match && m->is_error==error);
  if (!strcmp(want,"found")) {
    assert(m->nested_calls_json.len>12 && m->details_json.len);
    assert(m->content_count>=2 && m->content[m->content_count-1].kind==PANGU_IMAGE);
  }
  pangu_core_destroy(out.result);
}
static size_t model_count(void *ctx) { (void)ctx; return 2; }
static const pg_inference_entry *model_at(void *ctx,size_t index) {
  (void)ctx;
  static const pg_inference_entry entries[]={
    {.kind=PG_CLASSIFIER,.model={.provider={"demo",4},.id={"small",5},
       .metadata_json={"{\"headers\":{},\"name\":\"test\"}",sizeof("{\"headers\":{},\"name\":\"test\"}")-1}}},
    {.kind=PG_IMAGE_GENERATION,.model={.provider={"demo",4},.id={"paint",5}}}};
  return index<2 ? &entries[index] : NULL;
}
static int available(void *ctx,const pangu_model_config *m) {
  (void)ctx; return !memcmp(m->id.data,"small",5);
}
static int released;
static void release(pangu_slice json) { assert(json.len); ++released; }
static pangu_status predict(void *ctx,const pg_inference_request *q,pangu_slice *result) {
  (void)ctx;
  assert(!q->poll(q->ctx) && q->provider.len==4 && q->context_json.len>2);
  *result=q->kind==PG_CLASSIFIER ? SL("{\"answers\":{\"ok\":true},\"stopReason\":\"stop\"}") :
      SL("{\"output\":[{\"type\":\"image\",\"data\":\"test\"}],\"stopReason\":\"stop\"}");
  return PANGU_OK;
}
int main(void) {
  pg_host *host=NULL;
  assert(!pg_host_create(&host));
  pg_scope *root=pg_host_root(host),*scope=NULL;
  pangu_tool tool={.name=SL("mcp__docs__find-issue"),.description=SL("Find issues"),
      .schema_json=SL("{\"type\":\"object\",\"properties\":{\"repositoryOwner\":{\"type\":\"string\"}}}"),
      .validate=pg_schema_validate,.execute=echo};
  pg_inference_service service={model_count,model_at,predict,release};
  pg_codemode_models models={.inference=&service,.available=available};
  pangu_tool all[3]={tool};
  assert(!pg_codemode_model_tools(&models,all+1));
  pangu_loop_config nested={.tools=all,.tool_count=3,.before_tool=pre,.after_tool=post};
  pg_codemode_config cfg={.loop=&nested,.models=&models,.deferred=deferred,.activate=activate,.poll=poll,.timeout_ms=1500};
  assert(!pg_plugin_install(root,&pg_codemode_plugin,&cfg,sizeof(cfg),&scope));
  pg_lease *lease=NULL;
  assert(!pg_service_acquire(root,PG_NAME(PG_CODEMODE_TOOLS),1,&lease));
  const pg_tools_service *api=pg_lease_table(lease);
  assert(api->count==2);
  pangu_loop_config loop={.tools=api->tools,.tool_count=api->count};
  pangu_core *owner=NULL;
  assert(!pangu_core_create(NULL,&owner));
  run(&loop,owner,1,"{\"query\":\"repository owners\"}","Loaded 1 tool",0);
  run(&loop,owner,1,"{\"query\":\"issue\"}","No matching",0);
  run(&loop,owner,0,"{\"code\":\"const [t]=await searchTools('issues'); const x=await tools[t.name]({}); store('k',x); text(x); image('data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=')\"}","found",0);
  assert(executed==1 && before==1 && after==1 && loaded==1);
  run(&loop,owner,0,"{\"code\":\"store('k',42); throw new Error('rollback')\"}","rollback",1);
  run(&loop,owner,0,"{\"code\":\"return load('k')+'-saved'\"}","found-saved",0);
  run(&loop,owner,0,"{\"code\":\"await new Promise(()=>{})\"}","never settle",1);
  run(&loop,owner,0,"{\"code\":\"// @options: {\\\"timeout_ms\\\":25}\\nwhile(true){}\"}","timed out",1);
  run(&loop,owner,0,"{\"code\":\"const [m]=await models.getAvailableOfType('classifier'); if('headers' in m || m.name!=='test' || (await models.getAvailableOfType('image')).length) throw Error('catalog'); const r=await models.classify(m,{state:{},questions:{}}); text('answer:'+r.answers.ok)\"}","answer:true",0);
  run(&loop,owner,0,"{\"code\":\"const m=await models.getModelOfType('image','demo','paint'); await models.generateImages(m,{input:[]})\"}","returned 1 image",0);
  assert(before==3 && after==3 && released==2);
  cancel=1;
  run(&loop,owner,0,"{\"code\":\"while(true){}\"}","",1);
  pangu_core_destroy(owner);
  pg_lease_release(lease);
  pg_host_destroy(host);
  return 0;
}
