#include <pangu/agent/plugin.h>
#include <pangu/services/dynamic.h>
static const pg_plugin_host_api *host;
static pangu_status answer(void *ctx, pangu_core *c, const pangu_core *view,
                           pangu_model_sink sink, void *target) {
  (void)ctx; (void)c; (void)view;
  pangu_content text = {.kind=PANGU_TEXT,.data={"native driver",13}};
  pangu_message reply = {.role=PANGU_ASSISTANT,.content=&text,
                         .content_count=1,.stop_reason=PANGU_STOP};
  return sink(target,&reply,1);
}
static pangu_status run(void *ctx, pangu_core *c, const pangu_message *m,
                        size_t n, const pangu_loop_config *cfg) {
  (void)ctx;
  pangu_loop_config selected = *cfg;
  selected.request = answer;
  return pangu_core_run(c,m,n,&selected);
}
static void cancel(void *ctx,pangu_core *c) {
  (void)ctx;
  pangu_core_cancel(c);
}
static pg_status create(void *ctx,pg_scope *scope,const pg_session_options *options,
                        pg_execution_driver *driver) {
  (void)ctx; (void)scope; (void)options;
  *driver = (pg_execution_driver){NULL,run,cancel};
  return PG_OK;
}
static pg_status apply(pg_scope *scope, const void *config, size_t size) {
  (void)config; (void)size;
  static const pg_driver_factory table = {sizeof(table),create};
  return host->register_service(scope,PG_NAME(PG_DRIVER_SERVICE),PG_DRIVER_ABI,&table,NULL);
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),
      {"test.driver",11},NULL,0,apply};
  host=api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1={
    PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
