#include <pangu/services/dynamic.h>
#include <pangu/services/resources.h>
#include <stdio.h>

static const pg_plugin_host_api *host;
static int generation;
static pg_status snapshot(void *ctx, pg_resource_snapshot **out) {
  (void)ctx;
  pg_resource prompt = {.kind=PG_RESOURCE_PROMPT, .name={"custom",6},
      .path={"external",8}, .body=generation ? (pangu_slice){"after reload",12}
                                            : (pangu_slice){"first prompt",12}};
  return pg_resource_snapshot_create((pangu_slice){0}, (pangu_slice){0}, &prompt, 1, out);
}
static pg_status reload(void *ctx) {
  (void)ctx;
  ++generation;
  return PG_OK;
}
static void stop(void *ctx) {
  (void)ctx;
  puts("resources released");
}
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  (void)config; (void)size;
  static const pg_resources_service service = {.snapshot=snapshot,.reload=reload};
  generation = 0;
  pg_status rc = host->defer(scope, stop, NULL);
  return rc == PG_OK ? host->register_service(scope, PG_NAME(PG_RESOURCES_SERVICE),
                                              1, &service, NULL) : rc;
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI,sizeof(pg_plugin),
      {"test.resources",14},NULL,0,install};
  host = api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
    PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
