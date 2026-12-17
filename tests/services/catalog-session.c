/* Run the same input after a branch-local provider change. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <pangu/agent/app.h>
#include <pangu/agent/tree.h>
#include <pangu/services/model.h>
#include <pangu/services/virtual.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})

static int same(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static pangu_status route(void *ctx,const pg_virtual_request *q,pg_route_result *out) {
  int *mode=ctx;
  assert(q->selected->images && q->selected->reasoning && q->selected->context_window==4096);
  assert(same(q->request.selection.api,SL(PG_VIRTUAL_MODEL_API)));
  if (q->request.reason==PG_ROUTE_RETRY) {
    assert(q->failed && q->request.failed && same(q->failed->model.provider,SL("first")));
  } else if (q->request.reason==PG_ROUTE_DIRECT) {
    assert(!q->request.state_json.len);
  } else {
    assert(q->request.reason==PG_ROUTE_USER);
    if (*mode==1) assert(q->previous && same(q->previous->model.provider,SL("first")));
  }
  int second=same(q->request.state_json,SL("1"));
  out->model.provider=*mode==3 ? SL("logical") : *mode==4 ? SL("unconfigured") :
                       second ? SL("second") : SL("first");
  out->model.id=*mode==3 ? SL("auto") : SL("shared");
  out->thinking=PANGU_THINKING_MAX;
  out->state_json=*mode==5 ? SL("{") : second ? SL("2") : SL("1");
  return PANGU_OK;
}
static void virtual_session(pg_app_plugin catalog,const char *path,const pangu_message *user) {
  int mode=0;
  pg_virtual_model def={.provider=SL("logical"),.id=SL("auto"),.name=SL("Choose"),
      .thinking_levels=1u<<PANGU_THINKING_HIGH,.context_window=4096,.route=route,.ctx=&mode};
  pg_app_plugin plugins[]={catalog,{&pg_virtual_model_plugin,&def,sizeof(def)}};
  pg_session_options opts={.backend=PG_STORE_JSONL,.path={path,strlen(path)},.create=1};
  pg_session_model selection={def.provider,def.id,SL(PG_VIRTUAL_MODEL_API)};
  uint64_t branch=0,first=0;
  for (int pass=0; pass<2; ++pass) {
    pg_agent_app *app=NULL;
    assert(pg_agent_app_open(&opts,plugins,2,&app)==PG_OK);
    pg_scope *root=pg_agent_app_scope(app),*layer=NULL;
    pangu_session *session=pg_agent_app_session(app);
    if (!pass) {
      pg_virtual_model duplicate=def;
      duplicate.provider=SL("first"); duplicate.id=SL("shared");
      assert(pg_plugin_install(root,&pg_virtual_model_plugin,&duplicate,sizeof(duplicate),&layer)==PG_INVALID);
      duplicate=def; duplicate.name=SL("Override");
      assert(pg_plugin_install(root,&pg_virtual_model_plugin,&duplicate,sizeof(duplicate),&layer)==PG_OK);
      pg_lease *lease=NULL;
      assert(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease)==PG_OK);
      const pg_model_catalog_service *cat=pg_lease_table(lease);
      void *ctx=pg_lease_context(lease);
      const pg_model_entry *entry=cat->find(ctx,def.provider,def.id);
      assert(entry && same(entry->name,duplicate.name) && cat->at(ctx,cat->count(ctx)-1)==entry);
      pg_lease_release(lease);
      assert(pg_scope_dispose(layer)==PG_OK);
      assert(pg_session_set_model(session,&selection)==PG_SESSION_OK);
      branch=pg_session_leaf(session);
    } else {
      assert(pg_session_leaf(session)==first && same(pg_session_model_state(session).provider,def.provider));
      assert(same(pg_session_route_state(session,def.provider,def.id),SL("1")));
    }
    mode=pass;
    pangu_loop_config config={0};
    assert(pg_agent_app_run(app,user,1,&config)==PG_SESSION_OK);
    assert(same(pg_session_model_state(session).model_id,def.id));
    const pangu_core *history=pg_session_messages(session);
    const pangu_message *last=pangu_core_message_at(history,pangu_core_message_count(history)-1);
    assert(last && same(last->provider,pass ? SL("second") : SL("first")));
    assert(last->thinking_level==PANGU_THINKING_OFF);
    if (!pass) first=pg_session_leaf(session);
    else {
      uint64_t second=pg_session_leaf(session);
      assert(same(pg_session_route_state(session,def.provider,def.id),SL("2")));
      assert(pg_session_switch(session,branch)==PG_SESSION_OK);
      assert(!pg_session_route_state(session,def.provider,def.id).len);
      mode=2;
      assert(pg_agent_app_run(app,user,1,&config)==PG_SESSION_OK);
      assert(same(pg_session_route_state(session,def.provider,def.id),SL("1")));
      assert(pg_session_switch(session,second)==PG_SESSION_OK);
      assert(same(pg_session_route_state(session,def.provider,def.id),SL("2")));
      pg_lease *lease=NULL;
      assert(pg_service_acquire(root,PG_NAME(PG_MODEL_ROUTER_SERVICE),1,&lease)==PG_OK);
      const pg_model_router *router=pg_lease_table(lease);
      pangu_core *owner;
      assert(pangu_core_create(NULL,&owner)==PANGU_OK);
      pg_route_request q={.owner=owner,.messages=owner,.reason=PG_ROUTE_DIRECT,.state_json=SL("1"),
          .selection={.provider=def.provider,.id=def.id,.api=selection.api}};
      pg_route_result result={0};
      assert(router->resolve(pg_lease_context(lease),&q,&result)==PANGU_OK && !result.state_json.len);
      pangu_message failed={.role=PANGU_ASSISTANT,.provider=SL("first"),.model=SL("shared"),.stop_reason=PANGU_ERROR};
      q.reason=PG_ROUTE_RETRY; q.failed=&failed;
      assert(router->resolve(pg_lease_context(lease),&q,&result)==PANGU_OK &&
             same(result.model.provider,SL("second")) && result.thinking==PANGU_THINKING_OFF);
      for (mode=3; mode<=5; ++mode)
        assert(router->resolve(pg_lease_context(lease),&q,&result)==(mode==5 ? PANGU_INVALID : PANGU_MODEL_ERROR));
      pangu_core_destroy(owner);
      pg_lease_release(lease);
    }
    pg_agent_app_close(app);
    opts.create=0;
  }
}
int main(int argc, char **argv) {
  assert(argc == 3 || (argc==4 && !strcmp(argv[3],"--resume-without-router")));
  pg_catalog_config config = {.json={argv[1],strlen(argv[1])},.timeout_ms=4000};
  pg_app_plugin plugin = {&pg_model_catalog_plugin,&config,sizeof(config)};
  pg_session_options opts = {.backend=PG_STORE_MEMORY,.create=1};
  pg_agent_app *app;
  assert(pg_agent_app_open(&opts,&plugin,1,&app) == PG_OK);
  pangu_content text = {.kind=PANGU_TEXT,.data=SL("test")};
  pangu_message user = {.role=PANGU_USER,.content=&text,.content_count=1};
  for (int i = 0; i < 2; ++i) {
    pg_session_model model = {.provider=i ? SL("second") : SL("first"),
                              .model_id=SL("shared"),.api=SL("openai-completions")};
    assert(pg_session_set_model(pg_agent_app_session(app),&model) == PG_SESSION_OK);
    pangu_loop_config loop = {0};
    assert(pg_agent_app_run(app,&user,1,&loop) == PG_SESSION_OK);
  }
  pg_agent_app_close(app);
  virtual_session(plugin,argv[2],&user);
  if (argc==4) {
    /* Pi virtual-models.test.ts: resume after the extension was removed. */
    opts=(pg_session_options){.backend=PG_STORE_JSONL,.path={argv[2],strlen(argv[2])}};
    assert(pg_agent_app_open(&opts,&plugin,1,&app)==PG_OK);
    pangu_session *session=pg_agent_app_session(app);
    const pangu_core *history=pg_session_messages(session);
    const pangu_message *last=pangu_core_message_at(history,pangu_core_message_count(history)-1);
    assert(last && last->role==PANGU_ASSISTANT && last->stop_reason==PANGU_STOP);
    pg_session_model current=pg_session_model_state(session);
    int restored=same(current.provider,last->provider) && same(current.model_id,last->model);
    fprintf(stderr,"Resume without router: selected %.*s/%.*s, last successful %.*s/%.*s\n",
        (int)current.provider.len,current.provider.data,(int)current.model_id.len,current.model_id.data,
        (int)last->provider.len,last->provider.data,(int)last->model.len,last->model.data);
    pangu_loop_config loop={0};
    pg_session_status status=pg_agent_app_run(app,&user,1,&loop);
    fprintf(stderr,"Resume run status %d\n",(int)status);
    pg_agent_app_close(app);
    if (!restored || status!=PG_SESSION_OK) return 1;
  }
  return 0;
}
