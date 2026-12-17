/* Exercise the public catalog and the real Core request, not a credential API. */
#include <pangu/core/state.h>
#include <pangu/services/availability.h>
#include <pangu/services/model.h>
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include <uv.h>

#define SL(s) ((pangu_slice){s,sizeof(s)-1})
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"role assertion at line %d\n",__LINE__); return 1; } } while (0)

static pangu_status cancel_after(void *ctx,pangu_core *owner) {
  if (uv_hrtime()-*(uint64_t *)ctx>100000000) pangu_core_cancel(owner);
  return PANGU_OK;
}
static int redacted(pangu_slice v) {
  const char *marker="sensitive";
  for (size_t i=0;i+strlen(marker)<=v.len;++i)
    if (!memcmp(v.data+i,marker,strlen(marker))) return 0;
  return 1;
}
static pangu_status visit(void *ctx,pg_available_kind kind,const pangu_model_config *model,
                          pg_auth_source source) {
  (void)kind;
  (void)model;
  if (source!=PG_AUTH_AMBIENT) return PANGU_INVALID;
  ++*(size_t *)ctx;
  return PANGU_OK;
}
int main(int argc,char **argv) {
  CHECK(argc==2);
  const char *mode=argv[1];
  char input[16384];
  size_t n=fread(input,1,sizeof(input),stdin);
  CHECK(n && n<sizeof(input) && !ferror(stdin));
  CHECK(!curl_global_init(CURL_GLOBAL_DEFAULT));
  pg_host *host;
  pg_scope *scope;
  pg_lease *lease;
  uint64_t start=0;
  int cancel=!strcmp(mode,"cancel"),timeout=!strcmp(mode,"timeout");
  pg_catalog_config cfg={.json={input,n},.timeout_ms=timeout ? 80 : 3000,
                         .poll=cancel ? cancel_after : NULL,.poll_ctx=&start};
  CHECK(!pg_host_create(&host));
  CHECK(!pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope));
  if (!strcmp(mode,"probe") || !strcmp(mode,"missing")) {
    CHECK(!pg_service_acquire(pg_host_root(host),PG_NAME(PG_AVAILABLE_MODELS_SERVICE),1,&lease));
    const pg_available_models_service *api=pg_lease_table(lease);
    size_t count=0;
    CHECK(!api->visit(pg_lease_context(lease),SL("amazon-bedrock"),NULL,visit,&count));
    CHECK((count>0)==!strcmp(mode,"probe"));
  } else {
    CHECK(!pg_service_acquire(pg_host_root(host),PG_NAME(PG_MODEL_SERVICE),1,&lease));
    pangu_loop_config loop={
      .model_config={.provider=SL("amazon-bedrock"),.id=SL("anthropic.claude-sonnet-4-6")},
      .request_events=((const pg_model_service *)pg_lease_table(lease))->request_events,
      .has_request_ctx=1,.request_ctx=pg_lease_context(lease),
      .request_options_json=SL("{\"region\":\"eu-west-1\",\"headers\":{\"X-Model\":\"yes\"}}")};
    pangu_core *core;
    CHECK(!pangu_core_create(NULL,&core));
    pangu_content text={.kind=PANGU_TEXT,.data=SL("hello")};
    pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
    int refresh=!strcmp(mode,"refresh"),ok=refresh || !strcmp(mode,"ok");
    for (int i=0;i<1+refresh;i++) {
      if (i) uv_sleep(2100);
      start=uv_hrtime();
      pangu_status st=pangu_core_run(core,&user,1,&loop);
      CHECK(st==(ok ? PANGU_OK : cancel ? PANGU_CANCELLED : PANGU_MODEL_ERROR));
      if (cancel || timeout) CHECK(uv_hrtime()-start<800000000);
      const pangu_message *m=pangu_core_message_at(core,pangu_core_message_count(core)-1);
      CHECK(m && redacted(m->error) && redacted(m->diagnostics_json));
      if (ok) CHECK(m->stop_reason==PANGU_STOP && m->content_count==1 && m->content[0].data.len==5);
      if (!strcmp(mode,"redact")) CHECK(m->error.len && m->diagnostics_json.len);
    }
    pangu_core_destroy(core);
  }
  pg_lease_release(lease);
  pg_host_destroy(host);
  curl_global_cleanup();
  return 0;
}
