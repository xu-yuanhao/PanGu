#include <pangu/agent/compaction.h>
#include <pangu/services/dynamic.h>
#include <stdio.h>

static const pg_plugin_host_api *host;
static void release(void *ctx) {
  ++*(unsigned *)ctx;
}
static void cleanup(void *ctx) {
  printf("window closed releases=%u\n", *(unsigned *)ctx);
}
static pg_session_status generate(void *ctx, const pangu_session *session,
    const pangu_core *core, const uint64_t *ids, size_t keep,
    const pangu_loop_config *cfg, pg_compaction_result *out) {
  if (!session || !cfg || keep != 7 || pangu_core_message_count(core) != 4)
    return PG_SESSION_INVALID;
  static const char summary[] = "native window summary";
  *out = (pg_compaction_result){.first_kept = ids[2],
      .summary = {summary, sizeof(summary)-1}, .owner = ctx, .release = release};
  return PG_SESSION_OK;
}
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  static const pg_compaction_service provider = {sizeof(provider), generate};
  static unsigned releases;
  if (config || size) return PG_INVALID;
  releases = 0;
  pg_status status = host->defer(scope, cleanup, &releases);
  if (status != PG_OK) return status;
  return host->register_service(scope, PG_NAME(PG_COMPACTION_SERVICE),
                                 PG_COMPACTION_ABI, &provider, &releases);
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"test.window",11}, NULL, 0, install};
  host = api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
    PG_DYNAMIC_ABI, sizeof(pg_dynamic_descriptor), factory};
