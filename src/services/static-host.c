#include "extension-internal.h"

/* Keep the host ABI available to common application code on static targets. */
pg_status pg_dynamic_plugin_load(pg_scope *parent, pg_name cwd, pg_name path,
                                 const void *config, size_t size, pg_scope **out,
                                 pg_dynamic_diagnostic *d) {
  (void)cwd;
  (void)path;
  if (out) *out = NULL;
  if (!out || !parent || (!config && size)) return PG_INVALID;
  if (d) *d = (pg_dynamic_diagnostic){PG_DYNAMIC_OPEN,
                                     "native plugin loading disabled"};
  return PG_NOT_FOUND;
}

pg_status pg_load_named(pg_scope *parent, pg_name cwd, pg_name path,
    pg_name expected, const void *config, size_t size, pg_scope **out,
    pg_dynamic_diagnostic *d) {
  (void)expected;
  return pg_dynamic_plugin_load(parent, cwd, path, config, size, out, d);
}
