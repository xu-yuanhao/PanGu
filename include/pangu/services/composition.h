#ifndef PANGU_SERVICES_COMPOSITION_H
#define PANGU_SERVICES_COMPOSITION_H
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct pg_composition pg_composition;
/* Explicit trusted native provider only. The resolved absolute cwd, path and
 * required service name are length-delimited, borrowed through install.
 * Plugin receives NULL/0 config. Reject an already bound slot or a module
 * which fails to supply that ABI. Same owner thread and cleanup as a static
 * component. Use a distinct component id for each provider. */
typedef struct {
  pg_name cwd, path;
  pg_dependency required;
} pg_native_provider;
const pg_plugin *pg_native_provider_plugin(void);
/* Only host-resolved descriptors, never load native paths from project data.
 * id defaults to plugin->name. Use one unique id per exclusive slot. ID
 * prerequisites order installation, service leases follow host.h. Optional
 * permits an absent provider or dependency, never an apply or ABI error. */
typedef struct {
  const pg_plugin *plugin;
  const void *config;
  size_t config_size;
  pg_name id;
  const pg_name *requires_ids;
  size_t requires_count;
  int optional;
} pg_component;
/* Serialized owner thread, synchronous, no implicit cancellation. Input arrays,
 * length-delimited names and config borrowed until return. Keep plugin code
 * and retained contexts alive through disposal. Effects visible during apply.
 * Failure unwinds new scopes, clears out and sets optional failed_index to
 * source index or SIZE_MAX for global errors. Cancel work and release caller
 * leases before disposing each success once, before host destruction. */
pg_status pg_composition_install(pg_scope *, const pg_component *, size_t,
                                 size_t *failed_index, pg_composition **out);
void pg_composition_dispose(pg_composition *);
#ifdef __cplusplus
}
#endif
#endif
