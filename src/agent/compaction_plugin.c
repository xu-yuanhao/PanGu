#include <pangu/agent/compaction.h>
const pg_compaction_service *pg_builtin_compactor(void);

static const pg_compaction_service off = {sizeof(off), NULL};
const pg_compaction_service *pg_disabled_compactor(void) { return &off; }

static pg_status disable(pg_scope *scope, const void *config, size_t size) {
  if (config || size) return PG_INVALID;
  return pg_service_register(scope, PG_NAME(PG_COMPACTION_SERVICE),
                             PG_COMPACTION_ABI, &off, NULL);
}
const pg_plugin *pg_compaction_off_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.compaction.off", sizeof("pangu.compaction.off") - 1}, NULL, 0, disable};
  return &plugin;
}

static pg_status install_pi(pg_scope *scope, const void *config, size_t size) {
  if (config || size) return PG_INVALID;
  const pg_compaction_service *service = pg_builtin_compactor();
  if (!service) return PG_NOT_FOUND;
  return pg_service_register(scope, PG_NAME(PG_COMPACTION_SERVICE),
                             PG_COMPACTION_ABI, service, NULL);
}
const pg_plugin *pg_compaction_pi_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.compaction.pi", sizeof("pangu.compaction.pi") - 1}, NULL, 0, install_pi};
  return &plugin;
}
