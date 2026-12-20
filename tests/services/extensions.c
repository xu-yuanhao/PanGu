#include <pangu/services/ui.h>
#include <pangu/services/dynamic.h>
#include <pangu/services/extensions.h>
#include <pangu/services/tools.h>
#include <pangu/services/virtual.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define WORKFLOW PG_NAME("example.workflow")
static int changed, live;
static void notification(void *ctx, pg_name name, const void *data, size_t len) {
  (void)ctx; (void)name; (void)data; (void)len; ++changed;
}
static void revoke(void *ctx) { (void)ctx; --live; }
static pg_status consumer(pg_scope *s, const void *cfg, size_t size) {
  (void)cfg; (void)size;
  const pg_tools_service *tools = pg_lease_table(pg_scope_dependency(s, 0));
  if (tools->count != 1 || tools->tools[0].name.len != 8) return PG_FAILED;
  pg_status st = pg_scope_defer(s, revoke, NULL);
  if (!st) ++live;
  return st;
}
static pg_status visit(void *ctx, const pg_extension_info *info) {
  int *seen = ctx;
  if (info->installed) seen[0]++;
  if (info->enabled) seen[1]++;
  if (info->availability == PG_ABI) seen[2]++;
  if (info->availability == PG_INVALID) seen[3]++;
  if (info->builtin) seen[4]++;
  return PG_OK;
}
static pangu_status capture(void *ctx, const pangu_message *msg, int final) {
  const char *expected = ctx;
  CHECK(final && msg->content_count == 1);
  CHECK(msg->content[0].data.len == strlen(expected));
  CHECK(!memcmp(msg->content[0].data.data, expected, strlen(expected)));
  return PANGU_OK;
}
static size_t baseline;
static void verify_route(pg_scope *root,const char *expected) {
  pg_lease *models=NULL,*lease=NULL;
  CHECK(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&models));
  const pg_model_catalog_service *api=pg_lease_table(models);
  void *ctx=pg_lease_context(models);
  const pg_model_entry *selected=api->find(ctx,SL("workflow"),SL("auto"));
  CHECK(api->count(ctx)==baseline+(expected!=NULL));
  pg_status st=pg_service_acquire(root,PG_NAME(PG_MODEL_ROUTER_SERVICE),PG_MODEL_ROUTER_ABI,&lease);
  if (expected) {
    CHECK(selected && !st);
    const pg_model_router *router=pg_lease_table(lease);
    pangu_core *owner=NULL;
    CHECK(pangu_core_create(NULL,&owner)==PANGU_OK);
    pg_route_request q={.owner=owner,.messages=owner,.selection=selected->model,.reason=PG_ROUTE_DIRECT};
    pg_route_result result={0};
    CHECK(router->resolve(pg_lease_context(lease),&q,&result)==PANGU_OK);
    const char *id=!strcmp(expected,"\"pro\"") ? "deepseek-v4-pro" : "deepseek-flash";
    CHECK(result.model.id.len==strlen(id) && !memcmp(result.model.id.data,id,strlen(id)));
    pangu_core_destroy(owner);
    pg_lease_release(lease);
  } else CHECK(!selected && st==PG_NOT_FOUND);
  pg_lease_release(models);
}
static pangu_status unused(void *ctx,const pg_virtual_request *q,pg_route_result *out) {
  (void)ctx; (void)q; (void)out;
  return PANGU_MODEL_ERROR;
}
static void mutations(pg_scope *root) {
  pg_lease *lease=NULL,*old=NULL,*current=NULL;
  CHECK(!pg_service_acquire(root,PG_NAME(PG_VIRTUAL_REGISTRY_SERVICE),1,&lease));
  const pg_virtual_registry_service *r=pg_lease_table(lease);
  pg_scope *scope=NULL;
  CHECK(!pg_scope_create(root,&scope));
  pg_virtual_model v={.provider=SL("test"),.id=SL("one"),.name=SL("One"),.route=unused};
  CHECK(!r->set(scope,&v));
  CHECK(!pg_service_acquire(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&old));
  const pg_model_catalog_service *api=pg_lease_table(old);
  v.name=SL("Replacement");
  CHECK(!r->set(scope,&v));
  CHECK(!pg_service_acquire(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&current));
  CHECK(api->at(pg_lease_context(current),baseline)->name.len==11);
  pg_lease_release(current);
  v.id=SL("two");
  CHECK(!r->set(scope,&v));
  CHECK(!r->remove(scope,v.provider,SL("one")));
  CHECK(!r->remove(scope,v.provider,SL("one")));
  v.provider=SL("deepseek");
  v.id=SL("deepseek-flash");
  CHECK(r->set(scope,&v)==PG_INVALID);
  CHECK(!r->remove(scope,v.provider,v.id));
  CHECK(!pg_service_acquire(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&current));
  void *ctx=pg_lease_context(current);
  CHECK(api->count(ctx)==baseline+1 && !api->at(ctx,baseline+1));
  CHECK(api->find(ctx,SL("test"),SL("two"))==api->at(ctx,baseline));
  CHECK(!api->find(ctx,SL("test"),SL("one")) && api->find(ctx,v.provider,v.id));
  CHECK(api->at(pg_lease_context(old),baseline)->name.len==3);
  pg_lease_release(old);
  pg_lease_release(current);
  CHECK(!pg_scope_dispose(scope));
  pg_lease_release(lease);
}
static void verify(pg_scope *root, const char *expected) {
  verify_route(root,expected);
  pg_lease *lease = NULL;
  pg_status st = pg_service_acquire(root, PG_NAME(PG_TOOLS_SERVICE), 1, &lease);
  if (!expected) { CHECK(st == PG_NOT_FOUND); return; }
  CHECK(st == PG_OK);
  const pg_tools_service *table = pg_lease_table(lease);
  CHECK(table->count == 1);
  const pangu_tool *t = table->tools;
  CHECK(t->execute(t->ctx,NULL,NULL,capture,(void *)expected) == PANGU_OK);
  pg_lease_release(lease);
}
static void manifest(const char *dir, const pg_extensions_service *api, const char *config) {
  char path[4096];
  snprintf(path,sizeof(path),"%s/packages/example.workflow/pangu.json",dir);
  FILE *f = fopen(path,"wb");
  CHECK(f);
  fprintf(f,"{\"name\":\"example.workflow\",\"version\":\"2\",\"entry\":\"module.bin\","
            "\"platform\":\"%.*s\",\"arch\":\"%.*s\",\"abi\":%u%s}",
          (int)api->platform.size,api->platform.data,(int)api->architecture.size,
          api->architecture.data,PG_DYNAMIC_ABI,config);
  CHECK(!fclose(f));
}
typedef struct { uint64_t ids[7]; int configured; } view;
static pg_status capture_ui(void *ctx,const pg_ui_item *v) {
  view *seen=ctx;
  CHECK(!seen->ids[v->kind]);
  seen->ids[v->kind]=v->id;
  if (v->kind==PG_UI_PANEL && v->text.size==7 && !memcmp(v->text.data,"{\"x\":1}",7))
    seen->configured=1;
  return PG_OK;
}
static void exercise_ui(pg_scope *root,const pg_extensions_service *api,void *ctx) {
  pg_lease *a,*b;
  CHECK(!pg_service_acquire(root,PG_NAME(PG_UI_SERVICE),1,&a));
  CHECK(!pg_service_acquire(root,PG_NAME(PG_EXTENSION_SETTINGS_SERVICE),1,&b));
  const pg_ui_service *ui=pg_lease_table(a);
  const pg_extension_settings_service *settings=pg_lease_table(b);
  void *u=pg_lease_context(a),*s=pg_lease_context(b);
  pg_name name=PG_NAME("ui-demo");
  CHECK(!api->change(ctx,PG_EXTENSION_INSTALL,name));
  view v={0};
  CHECK(!ui->list(u,capture_ui,&v));
  uint64_t first=v.ids[PG_UI_SELECT];
  CHECK(first && v.ids[PG_UI_STATUS] && v.ids[PG_UI_PANEL] && v.ids[PG_UI_TOOL]);
  CHECK(settings->configure(s,name,PG_NAME("[]"))==PG_INVALID);
  CHECK(ui->answer(u,first,0,PG_NAME("Bad"))==PG_INVALID);
  CHECK(!settings->configure(s,name,PG_NAME("{\"x\":1}")));
  CHECK(ui->answer(u,first,1,(pg_name){0})==PG_NOT_FOUND);
  CHECK(!api->change(ctx,PG_EXTENSION_RELOAD,(pg_name){0}));
  pg_name replies[]={PG_NAME("Blue"),PG_NAME("yes"),PG_NAME("hello"),PG_NAME("")};
  pg_ui_kind kinds[]={PG_UI_SELECT,PG_UI_CONFIRM,PG_UI_INPUT,PG_UI_NOTIFY};
  for (int i=0;i<4;i++) {
    v=(view){0};
    CHECK(!ui->list(u,capture_ui,&v) && v.configured);
    CHECK(!ui->answer(u,v.ids[kinds[i]],0,replies[i]));
  }
  CHECK(!settings->configure(s,name,(pg_name){0}));
  v=(view){0};
  CHECK(!ui->list(u,capture_ui,&v) && !v.configured);
  CHECK(!ui->answer(u,v.ids[PG_UI_SELECT],1,(pg_name){0}));
  CHECK(!api->change(ctx,PG_EXTENSION_REMOVE,name));
  v=(view){0};
  CHECK(!ui->list(u,capture_ui,&v));
  for (int i=0;i<7;i++) CHECK(!v.ids[i]);
  pg_lease_release(b);
  pg_lease_release(a);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  pg_host *host = NULL;
  CHECK(pg_host_create(&host) == PG_OK);
  pg_scope *root = pg_host_root(host), *scope = NULL;
  pg_catalog_config catalog={.json=SL("{\"providers\":{\"deepseek\":{\"apiKey\":\"fixture\"}}}")};
  CHECK(!pg_plugin_install(root,&pg_model_catalog_plugin,&catalog,sizeof(catalog),&scope));
  pg_lease *models=NULL;
  CHECK(!pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&models));
  baseline=((const pg_model_catalog_service *)pg_lease_table(models))->count(pg_lease_context(models));
  pg_lease_release(models);
  mutations(root);
  CHECK(!pg_plugin_install(root,&pg_ui_plugin,NULL,0,&scope));
  CHECK(pg_event_on(root,PG_NAME(PG_EXTENSIONS_CHANGED),notification,NULL) == PG_OK);
  const pg_dependency dep = {PG_NAME(PG_TOOLS_SERVICE),1};
  const pg_plugin plugin = {PANGU_SERVICES_ABI,sizeof(pg_plugin),PG_NAME("consumer"),&dep,1,consumer};
  const pg_plugin *builtins[] = {&plugin};
  pg_extensions_config cfg = {{argv[1],strlen(argv[1])},builtins,1};
  for (int pass = 0; pass < 2; ++pass) {
    CHECK(pg_plugin_install(root,&pg_extensions_plugin,&cfg,sizeof(cfg),&scope)==PG_OK);
    pg_lease *lease;
    CHECK(pg_service_acquire(root,PG_NAME(PG_EXTENSIONS_SERVICE),1,&lease)==PG_OK);
    const pg_extensions_service *api = pg_lease_table(lease);
    void *ctx = pg_lease_context(lease);
    int seen[5] = {0};
    CHECK(api->list(ctx,visit,seen)==PG_OK);
    CHECK(seen[0]==pass*2 && seen[1]==pass*2 && seen[2]==2 && seen[3]==2 && seen[4]==1);
    if (!pass) {
      exercise_ui(root,api,ctx);
      int before = changed;
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("../invalid"))==PG_INVALID);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("escape"))==PG_INVALID);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("alias"))==PG_INVALID);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("foreign"))==PG_ABI);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("badabi"))==PG_ABI);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("wrong"))==PG_INVALID);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("consumer"))==PG_NOT_FOUND);
      CHECK(changed==before);
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,WORKFLOW)==PG_OK);
      verify(root,"{\"enabled\":true}");
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("wrong"))==PG_INVALID);
      verify(root,"{\"enabled\":true}");
      CHECK(api->change(ctx,PG_EXTENSION_INSTALL,PG_NAME("consumer"))==PG_OK);
      CHECK(changed==before+2 && live==1);
      CHECK(api->change(ctx,PG_EXTENSION_DISABLE,WORKFLOW)==PG_NOT_FOUND);
      CHECK(changed==before+2 && live==1);
      manifest(argv[1],api,"");
      CHECK(api->change(ctx,PG_EXTENSION_RELOAD,(pg_name){0})==PG_INVALID);
      verify(root,"{\"enabled\":true}");
      manifest(argv[1],api,",\"config\":\"pro\"");
      CHECK(api->change(ctx,PG_EXTENSION_RELOAD,(pg_name){0})==PG_OK);
      CHECK(live==1);
      verify(root,"\"pro\"");
    } else {
      CHECK(live==1);
      verify(root,"\"pro\"");
      CHECK(api->change(ctx,PG_EXTENSION_REMOVE,PG_NAME("consumer"))==PG_OK);
      CHECK(live==0);
      CHECK(api->change(ctx,PG_EXTENSION_DISABLE,WORKFLOW)==PG_OK);
      verify(root,NULL);
      CHECK(api->change(ctx,PG_EXTENSION_ENABLE,WORKFLOW)==PG_OK);
      verify(root,"\"pro\"");
      CHECK(api->change(ctx,PG_EXTENSION_REMOVE,WORKFLOW)==PG_OK);
    }
    pg_lease_release(lease);
    CHECK(pg_scope_dispose(scope)==PG_OK && !live);
    verify(root,NULL);
  }
  pg_host_destroy(host);
  puts("extensions: source checks, discovery, install, dependencies, rollback, reload, reopen and disposal passed");
}
