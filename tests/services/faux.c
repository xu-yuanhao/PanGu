/* Pi d5b3de22 ai/test/faux-provider.test.ts through a real Core run. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <yyjson.h>
#include <pangu/services/faux.h>
#define S(x) ((pangu_slice){x,sizeof(x)-1})
static pangu_loop_config loop;
static pangu_core *core;
static int factories, responses, cancel_at=-1;
static pangu_assistant_kind order[64];
static size_t events;
static pangu_status response(void *ctx,pangu_core *owner,const pangu_model_config *model,
                             const pangu_provider_response *r) {
  (void)ctx;
  assert(owner==core && model->id.len && r->status==200 && !r->header_count);
  responses++;
  return PANGU_OK;
}
static void event(void *ctx,pangu_core *owner,const pangu_event *e) {
  (void)ctx;
  if (!e->assistant_event || e->kind!=PANGU_MESSAGE_UPDATE) return;
  assert(events<64);
  order[events++]=e->assistant_event->kind;
  if ((int)e->assistant_event->kind==cancel_at) pangu_core_cancel(owner);
  if (e->assistant_event->kind==PANGU_ASSISTANT_TOOL_DELTA) {
    pangu_slice data=e->message->content[e->assistant_event->content_index].data;
    yyjson_doc *d=yyjson_read(data.data,data.len,0);
    assert(d && yyjson_is_obj(yyjson_doc_get_root(d)));
    yyjson_doc_free(d);
  }
}
static const pangu_message *run(const char *prompt,const char *options,pangu_status expected) {
  if (core) pangu_core_destroy(core);
  assert(!pangu_core_create(NULL,&core));
  events=0;
  pangu_content text={.kind=PANGU_TEXT,.data={prompt,strlen(prompt)}};
  pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
  loop.request_options_json=(pangu_slice){options,strlen(options)};
  pangu_status st=pangu_core_run(core,&user,1,&loop);
  if (st!=expected) fprintf(stderr,"prompt %s status %d expected %d\n",prompt,st,expected);
  assert(st==expected);
  const pangu_message *m=pangu_core_message_at(core,1);
  assert(m && m->role==PANGU_ASSISTANT && m->model.len==loop.model_config.id.len);
  return m;
}
static pangu_status make(void *ctx,pangu_core *owner,const pangu_core *input,
                         const pg_model_entry *e,pangu_slice opts,pg_faux_state state,pangu_message *m) {
  factories++;
  assert(owner==core && state.calls && e->reasoning && opts.len);
  if (!ctx) return PANGU_MODEL_ERROR;
  assert(pangu_core_message_at(input,0)->content[0].data.len==8);
  *m=*(pangu_message *)ctx;
  return PANGU_OK;
}
int main(void) {
  pg_host *host;
  pg_scope *scope;
  assert(!pg_host_create(&host));
  pg_scope *root=pg_host_root(host);
  pg_model_entry models[]={
    {.model={S("small"),S("test"),S("faux"),S("{}")}},
    {.model={S("large"),S("test"),S("faux"),S("{}")},.reasoning=1}};
  pg_faux_config cfg={.models=models,.count=2,.min_tokens=1,.max_tokens=1,.pending_fetches=1,.poll_after_ms=7};
  assert(!pg_plugin_install(root,&pg_faux_plugin,&cfg,sizeof(cfg),&scope));
  pg_lease *a,*b,*c;
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&a));
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&b));
  assert(!pg_service_acquire(root,PG_NAME(PG_FAUX_SERVICE),1,&c));
  const pg_faux_service *api=pg_lease_table(c);
  void *ctx=pg_lease_context(c);
  const pg_model_catalog_service *cat=pg_lease_table(b);
  assert(cat->count(ctx)==2 && !cat->at(ctx,2) && !cat->at(ctx,0)->reasoning);
  loop=(pangu_loop_config){.model_config=cat->find(ctx,S("test"),S("large"))->model,
      .request_events=((const pg_model_service *)pg_lease_table(a))->request_events,
      .has_request_ctx=1,.request_ctx=pg_lease_context(a),.event=event,.on_response=response};
  char value[]="abcdefgh";
  pangu_content parts[]={{.kind=PANGU_THINKING,.data=S("wait")},
      {.kind=PANGU_TEXT,.data={value,8}},
      {.kind=PANGU_TOOL_CALL,.data=S("{\"k\":123}"),.id=S("abc"),.name=S("tool")}};
  pangu_message m={.role=PANGU_ASSISTANT,.content=parts,.content_count=2,.model=S("wrong-id"),
      .stop_reason=PANGU_STOP};
  pg_faux_step item={.message=&m};
  assert(!api->queue(ctx,&item,1,1));
  assert(api->queue(ctx,&(pg_faux_step){0},1,1)==PANGU_INVALID);
  value[0]='z';
  const char *session="{\"sessionId\":\"one\"}";
  const pangu_message *answer=run("abcdefgh",session,PANGU_OK);
  assert(answer->content[1].data.data[0]=='a' && answer->usage.cache_write==4 &&
      !answer->usage.input && answer->usage.output==4 && answer->usage.total==8);
  pangu_assistant_kind want[]={PANGU_ASSISTANT_THINKING_START,PANGU_ASSISTANT_THINKING_DELTA,
      PANGU_ASSISTANT_THINKING_END,PANGU_ASSISTANT_TEXT_START,PANGU_ASSISTANT_TEXT_DELTA,
      PANGU_ASSISTANT_TEXT_DELTA,PANGU_ASSISTANT_TEXT_END};
  assert(events==sizeof(want)/sizeof(*want) && !memcmp(want,order,sizeof(want)));
  assert(!api->queue(ctx,&item,1,0));
  assert(!api->queue(ctx,&item,1,0));
  assert(api->state(ctx).queued==2);
  answer=run("abcXYZ",session,PANGU_OK);
  assert(answer->usage.cache_read==2 && answer->usage.cache_write==1);
  assert(!run("abcXYZ","{\"sessionId\":\"two\"}",PANGU_OK)->usage.cache_read);
  assert(run("abcXYZ","{\"sessionId\":\"one\",\"cacheRetention\":\"none\"}",PANGU_MODEL_ERROR)->usage.input==3);
  assert(!api->state(ctx).queued);
  m.content_count=3;
  m.stop_reason=PANGU_ERROR;
  m.error=S("intentional");
  assert(!api->queue(ctx,&item,1,1));
  assert(run("error","{}",PANGU_MODEL_ERROR)->content_count==3);
  assert(order[events-1]==PANGU_ASSISTANT_TOOL_END);
  m.stop_reason=PANGU_PENDING;
  assert(!api->queue(ctx,&item,1,1));
  assert(run("pending","{}",PANGU_MODEL_ERROR)->error.len);
  m.stop_reason=PANGU_ABORTED;
  assert(!api->queue(ctx,&item,1,1));
  run("aborted","{}",PANGU_CANCELLED);
  m.stop_reason=PANGU_STOP;
  m.error=(pangu_slice){0};
  for (int k=PANGU_ASSISTANT_TEXT_DELTA;k<=PANGU_ASSISTANT_TOOL_DELTA;k+=3) {
    cancel_at=k;
    assert(!api->queue(ctx,&item,1,1));
    run("cancel","{}",PANGU_CANCELLED);
  }
  cancel_at=-1;
  m.content_count=2;
  pg_faux_step steps[]={{.factory=make},{.factory=make,.ctx=&m}};
  assert(!api->queue(ctx,steps,2,1));
  run("failure","{}",PANGU_MODEL_ERROR);
  answer=run("original","{\"deferred\":true}",PANGU_OK);
  assert(answer->stop_reason==PANGU_DEFERRED && factories==1);
  yyjson_doc *d=yyjson_read(answer->deferred_json.data,answer->deferred_json.len,0);
  yyjson_val *handle=yyjson_doc_get_root(d);
  assert(yyjson_get_uint(yyjson_obj_get(handle,"pollAfterMs"))==7);
  const char *id=yyjson_get_str(yyjson_obj_get(handle,"id"));
  char fetch[128];
  snprintf(fetch,sizeof(fetch),"{\"fetchDeferred\":\"%s\"}",id);
  assert(run("poll",fetch,PANGU_OK)->stop_reason==PANGU_DEFERRED);
  assert(run("fetch",fetch,PANGU_OK)->usage.input==4);
  value[0]='x';
  assert(run("replay",fetch,PANGU_OK)->content[1].data.data[0]=='z' && factories==2);
  assert(!api->cancel(ctx,(pangu_slice){id,strlen(id)}));
  run("cancelled",fetch,PANGU_MODEL_ERROR);
  yyjson_doc_free(d);
  pg_faux_state state=api->state(ctx);
  assert(state.fetches==4 && state.cancellations==1 && state.calls+state.fetches==(unsigned)responses);
  pangu_core_destroy(core);
  core=NULL;
  pg_lease_release(c);
  pg_lease_release(b);
  pg_lease_release(a);
  assert(!pg_scope_dispose(scope));
  assert(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&a)==PG_NOT_FOUND);
  pg_faux_config paced={.tokens_per_second=500,.max_tokens=1};
  assert(!pg_plugin_install(root,&pg_faux_plugin,&paced,sizeof(paced),&scope));
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&a));
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&b));
  assert(!pg_service_acquire(root,PG_NAME(PG_FAUX_SERVICE),1,&c));
  ctx=pg_lease_context(c);
  api=pg_lease_table(c);
  cat=pg_lease_table(b);
  assert(cat->count(ctx)==1 && cat->at(ctx,0)->images && cat->at(ctx,0)->context_window==128000);
  loop.model_config=cat->find(ctx,S("faux"),S("faux-1"))->model;
  loop.request_ctx=pg_lease_context(a);
  loop.request_events=((const pg_model_service *)pg_lease_table(a))->request_events;
  assert(!api->queue(ctx,&item,1,0));
  cancel_at=PANGU_ASSISTANT_TEXT_DELTA;
  assert(run("paced","{}",PANGU_CANCELLED)->stop_reason==PANGU_ABORTED);
  pangu_core_destroy(core);
  pg_lease_release(c);
  pg_lease_release(b);
  pg_lease_release(a);
  pg_host_destroy(host);
  return 0;
}
