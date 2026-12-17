/* Separate processes exercise the same user credential store and lock. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <pangu/services/model.h>
#include <pangu/services/inference.h>
#include <pangu/services/availability.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static pangu_status cancel_wait(void *ctx, pangu_core *owner) {
  int *polls = ctx;
  if (++*polls == 2) pangu_core_cancel(owner);
  return PANGU_OK;
}
static pangu_status unreachable_model(void *ctx, pangu_core *owner, pangu_model_sink sink, void *out) {
  (void)ctx; (void)owner; (void)sink; (void)out;
  assert(0);
  return PANGU_INVALID;
}
typedef struct { const char *mode; int notified; } login_test;
static pangu_status notify(void *ctx,pangu_slice url,pangu_slice code,uint64_t ms,uint64_t ttl) {
  login_test *test=ctx;
  assert(!test->notified++ && ms>=1000 && ttl);
  assert(code.len==4 && !memcmp(code.data,"TEST",4));
  assert(url.len>=8 && !memcmp(url.data,"https://",8));
  return PANGU_OK;
}
static pangu_status login_poll(void *ctx) {
  login_test *test=ctx;
  if (!strcmp(test->mode,"device-interrupt") || !strcmp(test->mode,"device-policy-cancel")) {
    FILE *marker=fopen("interrupt","rb");
    if (marker) { fclose(marker); return PANGU_CANCELLED; }
  }
  return test->notified && !strcmp(test->mode,"device-cancel") ? PANGU_CANCELLED : PANGU_OK;
}
static pangu_status browser_notify(void *ctx,pangu_slice url) {
  login_test *test=ctx;
  assert(!test->notified++);
  assert(fwrite(url.data,1,url.len,stdout)==url.len);
  puts("");
  fflush(stdout);
  return !strcmp(test->mode,"browser-cancel") ? PANGU_CANCELLED : PANGU_OK;
}
static pangu_status paste(void *ctx,char *dest,size_t capacity,size_t *len) {
  (void)ctx;
  assert(fgets(dest,(int)capacity,stdin));
  *len=strlen(dest);
  return PANGU_OK;
}
static void device(pg_scope *root,pangu_slice provider,const char *origin,const char *mode) {
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  assert(pg_service_acquire(root,PG_NAME(PG_DEVICE_LOGIN_SERVICE),1,&lease)==PG_OK);
  pg_lease_release(lease);
  assert(pg_plugin_install(root,&pg_device_login_plugin,origin,strlen(origin),&scope)==PG_OK);
  assert(pg_service_acquire(root,PG_NAME(PG_DEVICE_LOGIN_SERVICE),1,&lease)==PG_OK);
  login_test test={mode,0};
  pg_device_login_request q={provider,&test,notify,login_poll};
  pangu_status st;
  if (!strncmp(mode,"browser-",8)) {
    pg_lease_release(lease);
    assert(pg_service_acquire(root,PG_NAME(PG_BROWSER_LOGIN_SERVICE),1,&lease)==PG_OK);
    const pg_browser_login_service *api=pg_lease_table(lease);
    pg_browser_login_request request={provider,&test,browser_notify,
      strstr(mode,"paste") ? paste : NULL,login_poll,strstr(mode,"copy")!=NULL,{"ABCDEF01-0123-4567-89ab-0123456789ab",36}};
    st=api->login(pg_lease_context(lease),&request);
  } else if (strstr(mode,"enterprise") || strstr(mode,"policy")) {
    pg_lease_release(lease);
    assert(pg_service_acquire(root,PG_NAME(PG_COPILOT_DEVICE_SERVICE),1,&lease)==PG_OK);
    const pg_copilot_device_service *api=pg_lease_table(lease);
    const char *bad="https://user@example.org";
    assert(api->login(pg_lease_context(lease),&q,(pangu_slice){bad,strlen(bad)},0)==PANGU_INVALID);
    assert(!test.notified);
    const char *host=strstr(mode,"enterprise") ? " https://GHE.Example.org:8443/login " : "";
    st=api->login(pg_lease_context(lease),&q,(pangu_slice){host,strlen(host)},strstr(mode,"policy")!=NULL);
  } else {
    const pg_device_login_service *api=pg_lease_table(lease);
    st=api->login(pg_lease_context(lease),&q);
  }
  pg_lease_release(lease);
  assert(test.notified==!!strcmp(mode,"device-invalid"));
  if (strstr(mode,"-ok")) {
    assert(st==PANGU_OK);
    assert(pg_service_acquire(root,PG_NAME(PG_CREDENTIALS_SERVICE),1,&lease)==PG_OK);
    const pg_credentials_service *store=pg_lease_table(lease);
    char *key=NULL;
    size_t len=0;
    assert(store->get_api_key(pg_lease_context(lease),provider,&key,&len)==PG_OK && len);
    free(key);
    pg_lease_release(lease);
  } else assert(st==((strstr(mode,"-cancel") || !strcmp(mode,"device-interrupt")) ? PANGU_CANCELLED : PANGU_MODEL_ERROR));
}
static pangu_status count_classifiers(void *ctx,pg_available_kind kind,const pangu_model_config *model,
                                      pg_auth_source source) {
  assert(model->id.len && source==PG_AUTH_STORED);
  if (kind==PG_AVAILABLE_CLASSIFIER) ++*(int *)ctx;
  return PANGU_OK;
}
static pangu_status stop_after_chat(void *ctx,pg_available_kind kind,const pangu_model_config *model,
                                     pg_auth_source source) {
  assert(kind==PG_AVAILABLE_CHAT && model->id.len && source==PG_AUTH_OAUTH);
  ++*(int *)ctx;
  return PANGU_CANCELLED;
}
int main(int argc, char **argv) {
  assert(argc == 5 || argc == 6);
  pg_host *host = NULL;
  pg_scope *scope = NULL;
  assert(pg_host_create(&host) == PG_OK);
  pg_scope *root = pg_host_root(host);
  pg_resources_config resources = {.user_directory=argv[1],.cwd=argv[1]};
  assert(pg_plugin_install(root,&pg_resources_plugin,&resources,sizeof(resources),&scope) == PG_OK);
  pg_catalog_config catalog = {0};
  if (argc == 6) catalog.json=(pangu_slice){argv[5],strlen(argv[5])};
  assert(pg_plugin_install(root,&pg_model_catalog_plugin,&catalog,sizeof(catalog),&scope) == PG_OK);
  pg_lease *lease = NULL;
  if (!strcmp(argv[4],"classifier-guard")) {
    assert(!pg_service_acquire(root,PG_NAME(PG_INFERENCE_SERVICE),1,&lease));
    const pg_inference_service *api=pg_lease_table(lease);
    void *ctx=pg_lease_context(lease);
    size_t initial=api->count(ctx);
    pg_lease *available=NULL;
    assert(!pg_service_acquire(root,PG_NAME(PG_AVAILABLE_MODELS_SERVICE),1,&available));
    const pg_available_models_service *models=pg_lease_table(available);
    void *view=pg_lease_context(available);
    pg_auth_source source;
    pangu_slice openai={"openai",6};
    assert(!models->check(view,openai,&source) && source==PG_AUTH_STORED);
    assert(models->check(view,(pangu_slice){"unknown",7},&source)==PG_NOT_FOUND);
    char path[4096];
    int n=snprintf(path,sizeof(path),"%s/auth.json",argv[1]);
    assert(n>0 && (size_t)n<sizeof(path));
    FILE *f=fopen(path,"wb");
    assert(f);
    assert(fputs("{\"openai\":{\"type\":\"oauth\",\"access\":\"old\",\"refresh\":\"test\",\"expires\":4102444800000}}",f)>=0);
    assert(!fclose(f));
    assert(!models->check(view,openai,&source) && source==PG_AUTH_OAUTH);
    int visited=0;
    assert(models->visit(view,openai,NULL,stop_after_chat,&visited)==PANGU_CANCELLED && visited==1);
    pg_lease_release(available);
    pg_inference_request q={.kind=PG_CLASSIFIER,.provider={"openai",6},.id={"gpt-6-luna",10},.context_json={"{}",2}};
    pangu_slice out={0};
    assert(api->run(ctx,&q,&out)==PANGU_MODEL_ERROR && !out.data);
    assert(!pg_plugin_install(root,&pg_model_catalog_plugin,&catalog,sizeof(catalog),&scope));
    pg_lease *next=NULL;
    assert(!pg_service_acquire(root,PG_NAME(PG_INFERENCE_SERVICE),1,&next));
    const pg_inference_service *updated=pg_lease_table(next);
    void *current=pg_lease_context(next);
    assert(api->count(ctx)==initial && updated->count(current)>0 && updated->count(current)<initial);
    for (size_t i=0;i<updated->count(current);i++) {
      const pg_inference_entry *e=updated->at(current,i);
      assert(e && (e->kind!=PG_CLASSIFIER || e->model.provider.len!=6 || memcmp(e->model.provider.data,"openai",6)));
    }
    assert(!pg_service_acquire(root,PG_NAME(PG_AVAILABLE_MODELS_SERVICE),1,&available));
    models=pg_lease_table(available);
    view=pg_lease_context(available);
    f=fopen(path,"wb");
    assert(f);
    assert(fputs("{\"openai\":{\"type\":\"api_key\",\"key\":\"test\"}}",f)>=0);
    assert(!fclose(f));
    visited=0;
    assert(!models->visit(view,openai,NULL,count_classifiers,&visited) && visited==1);
    assert(updated->count(current)<initial);
    pg_lease_release(available);
    pg_lease_release(next);
    pg_lease_release(lease);
    pg_host_destroy(host);
    return 0;
  }
  assert(pg_service_acquire(root,PG_NAME(PG_OAUTH_SERVICE),1,&lease) == PG_OK);
  pg_lease_release(lease);
  pangu_slice provider = {argv[2],strlen(argv[2])};
  if (!strncmp(argv[4],"device-",7) || !strncmp(argv[4],"browser-",8)) {
    device(root,provider,argv[3],argv[4]);
    pg_host_destroy(host);
    return 0;
  }
  int polls = 0;
  pg_oauth_config config = {provider,{argv[3],strlen(argv[3])},cancel_wait,&polls};
  if (argc == 6) config.poll=NULL;
  assert(pg_plugin_install(root,&pg_oauth_plugin,&config,sizeof(config),&scope) == PG_OK);
  assert(pg_service_acquire(root,PG_NAME(PG_CREDENTIALS_SERVICE),1,&lease) == PG_OK);
  const pg_credentials_service *service = pg_lease_table(lease);
  if (argc == 6 || !strcmp(argv[4],"cancel")) {
    pg_lease *extra;
    assert(pg_service_acquire(root,PG_NAME(PG_CREDENTIAL_REQUEST_SERVICE),1,&extra) == PG_OK);
    const pg_credential_request_service *api = pg_lease_table(extra);
    assert(api->base == service && pg_lease_context(extra) == pg_lease_context(lease));
    pangu_core *core;
    assert(pangu_core_create(NULL,&core) == PANGU_OK);
    pangu_loop_config loop = {.ctx=pg_lease_context(extra),.get_api_key=api->get_api_key,
        .model=unreachable_model,.model_config={.provider=provider,.id={"test",4}}};
    pangu_content text = {.kind=PANGU_TEXT,.data={"test",4}};
    pangu_message prompt = {.role=PANGU_USER,.content=&text,.content_count=1};
    if (argc == 6) {
      pg_lease *model;
      assert(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&model) == PG_OK);
      loop.model=NULL;
      const char *options=getenv("PANGU_TEST_VERTEX_OPTIONS");
      if (options) loop.request_options_json=(pangu_slice){options,strlen(options)};
      loop.model_config.id=(pangu_slice){"gemini-2.5-flash",16};
      loop.request_events=((const pg_model_service *)pg_lease_table(model))->request_events;
      loop.request_ctx=pg_lease_context(model);
      loop.has_request_ctx=1;
      pangu_status result=pangu_core_run(core,&prompt,1,&loop);
      assert(result == (!strcmp(argv[4],"ok") ? PANGU_OK : PANGU_MODEL_ERROR));
      pg_lease_release(model);
    } else assert(pangu_core_run(core,&prompt,1,&loop) == PANGU_CANCELLED && polls == 2);
    pangu_core_destroy(core);
    pg_lease_release(extra);
    pg_lease_release(lease);
    pg_host_destroy(host);
    return 0;
  }
  char *out = NULL;
  size_t len = 0;
  pg_status status = service->get_api_key(pg_lease_context(lease),provider,&out,&len);
  if (!strcmp(argv[4],"error")) {
    assert(status != PG_OK && status != PG_NOT_FOUND && !out && !len);
  } else {
    assert(status == PG_OK && out && len == strlen(argv[4]));
    assert(!memcmp(out,argv[4],len));
    free(out);
  }
  pg_lease_release(lease);
  pg_host_destroy(host);
  return 0;
}
