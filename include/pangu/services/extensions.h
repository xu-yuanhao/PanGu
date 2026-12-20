#ifndef PANGU_SERVICES_EXTENSIONS_H
#define PANGU_SERVICES_EXTENSIONS_H
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_EXTENSIONS_SERVICE "pangu.extensions"
#define PG_EXTENSIONS_CHANGED "pangu.extensions.changed"
/* An explicitly trusted absolute directory, never an untrusted project root.
 * The manager reads extensions.json and discovers packages/NAME/pangu.json.
 * Each local package stays at its source on removal. Native code is trusted,
 * not sandboxed. The directory and its contents must not be attacker-writable.
 * Static descriptors and their array remain borrowed through manager disposal.
 * Configuration JSON is passed as length-delimited UTF-8 to apply (NULL/0
 * when absent), borrowed through apply only. All names exclude NUL. */
typedef struct {
  pg_name directory;
  const pg_plugin *const *builtins;
  size_t builtin_count;
} pg_extensions_config;
typedef enum {
  PG_EXTENSION_INSTALL, PG_EXTENSION_ENABLE, PG_EXTENSION_DISABLE,
  PG_EXTENSION_REMOVE, PG_EXTENSION_RELOAD
} pg_extension_action;
typedef struct {
  pg_name name;
  int installed, enabled, builtin;
  pg_status availability;
} pg_extension_info;
typedef pg_status (*pg_extension_visit)(void *, const pg_extension_info *);
/* Owner-thread synchronous calls outside event callbacks and active runs.
 * Hold the manager lease, release all managed service leases before mutating.
 * visit receives borrowed data for its duration. Returning a nonzero status
 * stops enumeration. No reentry or implicit cancellation. Install enables a
 * trusted package. Reload rereads the catalog and manifests (empty name).
 * Other operations require a name. Changes rebuild the ordered set, validate
 * dependencies and publish only after success. A committed change emits
 * PG_EXTENSIONS_CHANGED with no payload. Failed changes retain old bindings.
 * Callbacks must register reversible effects through the supplied scope. */
typedef struct {
  pg_status (*list)(void *, pg_extension_visit, void *);
  pg_status (*change)(void *, pg_extension_action, pg_name);
  pg_name platform, architecture;
} pg_extensions_service;
#define PG_EXTENSION_SETTINGS_SERVICE "pangu.extensions.settings"
typedef struct {
  /* Replace installed package settings with one UTF-8 JSON object. NULL/0
   * restores manifest defaults. Same atomicity and threading as change. */
  pg_status (*configure)(void *, pg_name name, pg_name json);
} pg_extension_settings_service;
extern const pg_plugin pg_extensions_plugin;
#ifdef __cplusplus
}
#endif
#endif
