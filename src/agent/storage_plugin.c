#include <pangu/agent/storage.h>
#include <string.h>
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  pg_session_backend backend;
  if (!config || size != sizeof(backend)) return PG_INVALID;
  memcpy(&backend, config, sizeof(backend));
  const pg_storage_service *storage = pg_storage_builtin(backend);
  if (!storage) return PG_NOT_FOUND;
  return pg_service_register(scope, PG_NAME(PG_STORAGE_SERVICE), PG_STORAGE_ABI,
                             storage, NULL);
}
const pg_plugin *pg_storage_plugin(void) {
  static const pg_plugin plugin = {
      PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.storage", sizeof("pangu.storage") - 1}, NULL, 0, install};
  return &plugin;
}
