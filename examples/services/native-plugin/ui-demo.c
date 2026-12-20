#include <pangu/services/dynamic.h>
#include <pangu/services/ui.h>
#include <pangu/agent/runtime.h>
#include <stdlib.h>
#include <string.h>
static const pg_plugin_host_api *host;
typedef struct { const pg_ui_service *ui; void *channel; } demo;
static void entered(void *ctx,uint64_t id,int cancelled,pg_name value) {
  (void)id;
  demo *d=ctx;
  if (!cancelled) {
    pg_ui_item item={.kind=PG_UI_NOTIFY,.text=value};
    d->ui->post(d->channel,&item,NULL,NULL,NULL);
  }
}
static void confirmed(void *ctx,uint64_t id,int cancelled,pg_name value) {
  (void)id;
  demo *d=ctx;
  if (!cancelled && value.size==3 && !memcmp(value.data,"yes",3)) {
    pg_ui_item item={.kind=PG_UI_INPUT,.text=PG_NAME("Enter a message")};
    d->ui->post(d->channel,&item,entered,d,NULL);
  }
}
static void selected(void *ctx,uint64_t id,int cancelled,pg_name value) {
  (void)id;
  demo *d=ctx;
  if (!cancelled) {
    pg_ui_item item={.kind=PG_UI_STATUS,.key=PG_NAME("color"),.text=value};
    if (d->ui->post(d->channel,&item,NULL,NULL,NULL)) return;
    item.kind=PG_UI_CONFIRM;
    item.text=PG_NAME("Send a message?");
    d->ui->post(d->channel,&item,confirmed,d,NULL);
  }
}
static pg_command_status show_status(void *ctx,pg_agent_app *app,pangu_slice args,
                                     char **out,size_t *len) {
  (void)ctx; (void)app; (void)args;
  static const char message[]="UI demo ready";
  *len=0;
  *out=malloc(sizeof(message));
  if (!*out) return PG_CMD_FAILED;
  memcpy(*out,message,sizeof(message));
  *len=sizeof(message)-1;
  return PG_CMD_OK;
}
static pg_status register_status(pg_scope *scope) {
  pg_lease *lease=NULL;
  pg_status st=host->acquire(scope,PG_NAME(PG_AGENT_RUNTIME_SERVICE),PG_AGENT_RUNTIME_ABI,&lease);
  if (st==PG_NOT_FOUND) return PG_OK;
  if (st) return st;
  const pg_agent_runtime_service *rt=host->table(lease);
  if (rt && rt->abi==PG_AGENT_RUNTIME_ABI &&
      rt->size>=offsetof(pg_agent_runtime_service,register_command)+sizeof(rt->register_command)
      && rt->register_command) {
    const pg_user_command cmd={.name={"ui-demo",sizeof("ui-demo")-1},
      .description={"Show UI demo status",sizeof("Show UI demo status")-1},.run=show_status};
    st=rt->register_command(scope,&cmd);
  }
  host->release(lease);
  return st;
}
static pg_status apply(pg_scope *scope,const void *config,size_t size) {
  const pg_lease *lease=host->dependency(scope,0);
  demo *d=calloc(1,sizeof(*d));
  if (!d) return PG_NOMEM;
  pg_status st=host->defer(scope,free,d);
  if (st) { free(d); return st; }
  d->ui=host->table(lease);
  st=d->ui->bind(host->context(lease),scope,PG_NAME("ui-demo"),&d->channel);
  pg_name colors[]={PG_NAME("Red"),PG_NAME("Blue")};
  pg_ui_item items[]={
    {.kind=PG_UI_STATUS,.key=PG_NAME("color"),.text=PG_NAME("Ready")},
    {.kind=PG_UI_PANEL,.key=PG_NAME("demo"),.text=size ? (pg_name){config,size} : PG_NAME("UI demo")},
    {.kind=PG_UI_TOOL,.key=PG_NAME("read"),.text=PG_NAME("Read file")},
    {.kind=PG_UI_SELECT,.text=PG_NAME("Choose a color"),.choices=colors,.count=2}
  };
  for (size_t i=0;!st && i<4;i++)
    st=d->ui->post(d->channel,&items[i],i==3 ? selected : NULL,d,NULL);
  return st ? st : register_status(scope);
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_dependency dep={{PG_UI_SERVICE,8},1};
  static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"ui-demo",7},&dep,1,apply};
  if (!api || api->abi!=PG_DYNAMIC_ABI || api->size<sizeof(*api)) return NULL;
  host=api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1={
  PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
