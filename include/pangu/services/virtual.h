#ifndef PANGU_SERVICES_VIRTUAL_H
#define PANGU_SERVICES_VIRTUAL_H
#include <pangu/services/model.h>
#include <pangu/agent/tree.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_VIRTUAL_MODEL_API "pangu-virtual"
/* Agent integration, requires the PanGu Agent headers. Install one definition
 * per plugin scope after the catalog. Later definitions shadow the same
 * virtual ID, never a physical model. Dispose in reverse order. The host
 * withdraws dependent registrations if an earlier scope is removed.
 * UTF-8 byte spans exclude NUL. Definition strings are copied. ctx and
 * callbacks are borrowed until scope disposal completes. */
typedef struct {
  pg_route_request request; /* failed is NULL when no physical attempt exists */
  const pg_model_entry *selected,*previous,*failed;
  const pangu_message *previous_response;
  const pg_model_catalog_service *catalog;
  void *catalog_ctx;
} pg_virtual_request;
typedef struct {
  pangu_slice provider,id,name;
  uint64_t context_window,max_tokens; /* zero means unknown */
  unsigned thinking_levels; /* bit (1u << PANGU_THINKING_*), zero defaults to off */
  int text_only; /* zero accepts text and images */
  void *ctx;
  /* Synchronous on the request thread. Inputs borrowed only for the call.
   * Check pangu_core_is_cancelled(request.owner) during long work. Set
   * result.model.provider/id to a physical target. Thinking starts at the
   * selected level and is clamped to target capabilities. State is optional
   * JSON, ignored on DIRECT. Result slices must survive immediate copying
   * after return as in pg_model_router. Any non-OK stops dispatch. */
  pangu_status (*route)(void *,const pg_virtual_request *,pg_route_result *);
  /* Optional configured-auth check for a custom host. Return OK only if the
   * physical request can obtain credentials. Otherwise the catalog and
   * credential service are consulted. No secrets enter the routing result. */
  pangu_status (*check_auth)(void *,pangu_core *,const pg_model_entry *);
} pg_virtual_model;
extern const pg_plugin pg_virtual_model_plugin;

#define PG_VIRTUAL_REGISTRY_SERVICE "pangu.virtual.registry"
/* ABI 1. The model catalog provides this table to native extensions. Hold
 * its lease for each synchronous administration call. Pass the extension's
 * own apply scope. A candidate generation is visible only after commit.
 * set copies definition strings and borrows callbacks and ctx until scope
 * disposal, even across replacement and removal. remove hides only a virtual
 * ID, and succeeds for absent and physical IDs. Both publish new immutable
 * snapshots for subsequent leases. Existing leases retain their view.
 * Dispose the extension scope to revoke its whole registration history.
 * Do not mutate registrations from routing, teardown or worker callbacks. */
typedef struct {
  pg_status (*set)(pg_scope *,const pg_virtual_model *);
  pg_status (*remove)(pg_scope *,pangu_slice provider,pangu_slice id);
} pg_virtual_registry_service;
#ifdef __cplusplus
}
#endif
#endif
