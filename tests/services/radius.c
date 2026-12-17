/* Exercise a live lease across a catalog replacement and run real Core dispatch. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pangu/services/model.h>
#include <pangu/services/resources.h>
#include <string.h>

#define SL(s) ((pangu_slice){s,sizeof(s)-1})
static const pg_model_entry *find(pg_lease *lease,pangu_slice id) {
  const pg_model_catalog_service *api=pg_lease_table(lease);
  return api->find(pg_lease_context(lease),SL("radius"),id);
}
static int cancel(void *ctx) { return !strcmp(ctx,"cancel"); }
int main(int argc,char **argv) {
  assert(argc==4);
  pg_host *host=NULL;
  assert(!pg_host_create(&host));
  pg_scope *root=pg_host_root(host),*scope=NULL;
  pg_resources_config resources={.user_directory=argv[1],.cwd=argv[1]};
  assert(!pg_plugin_install(root,&pg_resources_plugin,&resources,sizeof(resources),&scope));
  assert(!pg_plugin_install(root,&pg_model_catalog_plugin,NULL,0,&scope));
  pg_lease *old=NULL,*lease=NULL;
  assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&old));
  const pg_model_entry *before=find(old,SL("balanced"));
  if (!strcmp(argv[3],"legacy")) {
    assert(!before && find(old,SL("organization-only")));
  } else {
    assert(before);
    pg_radius_config alias={.provider=SL("radius-dev")};
    assert(!pg_plugin_install(root,&pg_radius_catalog_plugin,&alias,sizeof(alias),&scope));
    assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease));
    const pg_model_catalog_service *api=pg_lease_table(lease);
    assert(api->find(pg_lease_context(lease),alias.provider,SL("balanced")));
    pg_lease_release(lease);
    assert(!pg_scope_dispose(scope));
    pg_radius_config cfg={.gateway={argv[2],strlen(argv[2])},.catalog={.timeout_ms=3000},
      .allow_network=strcmp(argv[3],"offline") && strcmp(argv[3],"initial"),.ctx=argv[3],.cancel=cancel};
    pg_status st=pg_plugin_install(root,&pg_radius_catalog_plugin,&cfg,sizeof(cfg),&scope);
    assert(find(old,SL("balanced"))==before);
    if (!strcmp(argv[3],"cancel")) assert(st==PG_CLOSED);
    else if (!strcmp(argv[3],"error")) assert(st==PG_FAILED || st==PG_INVALID);
    else {
      assert(!st);
      assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease));
      assert(!find(lease,SL("balanced")));
      const pg_model_entry *model=find(lease,SL("organization-only"));
      if (!strcmp(argv[3],"empty") || !strcmp(argv[3],"initial")) assert(!model);
      else {
        assert(model && model->context_window==424242 && model->images && model->reasoning);
        assert(!find(lease,SL("invalid")));
        pg_lease *service=NULL;
        assert(!pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&service));
        pangu_loop_config loop={.model_config=model->model,
          .request_events=((const pg_model_service *)pg_lease_table(service))->request_events,
          .has_request_ctx=1,.request_ctx=pg_lease_context(service)};
        pangu_content text={.kind=PANGU_TEXT,.data=SL("hello")};
        pangu_message prompt={.role=PANGU_USER,.content=&text,.content_count=1};
        pangu_core *core=NULL;
        assert(!pangu_core_create(NULL,&core));
        assert(pangu_core_run(core,&prompt,1,&loop)==PANGU_OK);
        pangu_core_destroy(core);
        pg_lease_release(service);
      }
      pg_lease_release(lease);
      assert(!pg_scope_dispose(scope));
    }
  }
  pg_lease_release(old);
  pg_host_destroy(host);
  return 0;
}
