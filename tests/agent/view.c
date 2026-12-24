/* Public-only, no TUI, resources, transport or database required. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <pangu/agent/app.h>
#include <pangu/services/approval.h>
#define S(s) ((pangu_slice){s, sizeof(s)-1})
static struct {
  pg_agent_app *app;
  pg_view_config view;
  uint64_t subscription;
  int starts, stops, commits, polls, cancel, commands, asks, fail, cleanup;
} f;
static const pg_plugin plugin;
static void listener(void *ctx,pangu_session *session,const pg_session_event *e) {
  assert(ctx == &f && session == f.view.session);
  if (e->kind == PG_SESSION_COMMITTED) ++f.commits;
}
static pg_status output(void *ctx, pangu_slice text) {
  assert(ctx == &f && text.data && text.len);
  ++f.commands;
  return PG_OK;
}
static pangu_status model(void *ctx,pangu_core *owner,const pangu_core *input,
                          pangu_model_sink sink,void *target) {
  (void)ctx; (void)input;
  pg_agent_app_poll(f.app,owner);
  if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  pangu_content block={.kind=PANGU_TEXT,.data=S("answer")};
  pangu_message reply={.role=PANGU_ASSISTANT,.content=&block,.content_count=1,.stop_reason=PANGU_STOP};
  return sink(target,&reply,1);
}
static pg_status start(void *ctx) {
  assert(ctx == &f);
  ++f.starts;
  assert(pg_session_subscribe(f.view.session,listener,ctx,&f.subscription)==PG_SESSION_OK);
  return PG_OK;
}
static void stop(void *ctx) {
  assert(ctx == &f);
  ++f.stops;
  assert(pg_session_unsubscribe(f.view.session,f.subscription)==PG_SESSION_OK);
}
static void poll_view(void *ctx) {
  assert(ctx == &f);
  ++f.polls;
  if (f.cancel) pg_session_cancel(f.view.session);
}
static pg_status answer(void *ctx,pg_approval_provider *provider,uint64_t id,
                        pangu_core *core,const pg_service_approval_question *question,
                        pg_service_approval_outcome *out) {
  (void)core;
  assert(ctx == &f && question->tool_name.len == 4);
  ++f.asks;
  *out=PG_SERVICE_REJECTED;
  return pg_approval_provider_reply(provider,id,*out);
}
static pg_status run(void *ctx) {
  assert(ctx == &f);
  const pg_view_actions *a=f.view.actions;
  void *v=f.view.actions_ctx;
  assert(pg_agent_app_present_view(f.app,&plugin,NULL,0)==PG_FAILED);
  pangu_loop_config cfg={.request=model};
  assert(a->command(v,S("/commands"),&cfg,output,&f)==PG_OK);
  if (f.starts==2) {
    assert(pangu_core_message_count(pg_session_messages(f.view.session))==2);
    return PG_OK;
  }
  pangu_content block={.kind=PANGU_TEXT,.data=S("question")};
  pangu_message m={.role=PANGU_USER,.content=&block,.content_count=1};
  f.cancel=f.starts>2;
  assert(a->run(v,&m,1,&cfg)==(f.cancel ? PG_SESSION_CANCELLED : PG_SESSION_OK));
  if (f.cancel) return PG_OK;
  assert(f.commits && f.polls);
  assert(a->switch_session(v,S("missing-parent-test/absent"),0)!=PG_OK);
  assert(a->switch_session(v,(pangu_slice){0},0)==PG_OK);
  return PG_OK;
}
static void cleanup(void *ctx) { assert(ctx == &f); ++f.cleanup; }
static pg_status install(pg_scope *scope,const void *config,size_t n) {
  assert(n==sizeof(f.view));
  memcpy(&f.view,config,n);
  assert(f.view.session==pg_agent_app_session(f.app));
  assert(pg_scope_defer(scope,cleanup,&f)==PG_OK);
  if (f.fail) return PG_FAILED;
  pg_approval_provider *provider=NULL;
  assert(pg_approval_provider_register(scope,answer,&f,&provider)==PG_OK);
  pg_service_approval_question question={S("test"),S("call"),S("reason")};
  pg_service_approval_outcome decision=PG_SERVICE_UNAVAILABLE;
  assert(pg_approval_ask(scope,NULL,&question,&decision)==PG_OK && decision==PG_SERVICE_REJECTED);
  static const pg_view_service service={sizeof(service),start,run,poll_view,stop};
  return pg_service_register(scope,PG_NAME(PG_PRESENTATION_SERVICE),PG_PRESENTATION_ABI,&service,&f);
}
static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"other.view",10},NULL,0,install};
int main(void) {
  remove("other-view.jsonl");
  pg_session_options options={S("other-view.jsonl"),PG_STORE_JSONL,1,0};
  assert(pg_agent_app_open(&options,NULL,0,&f.app)==PG_OK);
  f.fail=1;
  assert(pg_agent_app_present_view(f.app,&plugin,NULL,0)==PG_FAILED);
  f.fail=0;
  assert(pg_agent_app_present_view(f.app,&plugin,NULL,0)==PG_OK);
  assert(f.starts==2 && f.stops==2 && f.cleanup==3);
  assert(pg_agent_app_present_view(f.app,&plugin,NULL,0)==PG_OK);
  assert(f.starts==3 && f.stops==3 && f.cleanup==4 && f.commands>=3 && f.asks==3);
  pg_lease *lease=NULL;
  assert(pg_service_acquire(pg_agent_app_scope(f.app),PG_NAME(PG_APPROVAL_SERVICE),1,&lease)==PG_NOT_FOUND);
  int commits=f.commits;
  pangu_loop_config cfg={.request=model};
  pangu_content text={.kind=PANGU_TEXT,.data=S("headless")};
  pangu_message m={.role=PANGU_USER,.content=&text,.content_count=1};
  assert(pg_agent_app_run(f.app,&m,1,&cfg)==PG_SESSION_OK && commits==f.commits);
  pg_agent_app_close(f.app);
  remove("other-view.jsonl");
  return 0;
}
