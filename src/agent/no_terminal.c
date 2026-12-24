#include <pangu/agent/app.h>
pg_status pg_agent_app_present(pg_agent_app *a, const pg_plugin *plugin,
                               const void *config, size_t size) {
  (void)size;
  return a && plugin && config ? PG_NOT_FOUND : PG_INVALID;
}
