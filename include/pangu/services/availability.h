#ifndef PANGU_SERVICES_AVAILABILITY_H
#define PANGU_SERVICES_AVAILABILITY_H
#include <pangu/services/inference.h>
#include <pangu/services/resources.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_CREDENTIAL_PROBE_SERVICE "pangu.credentials.probe"
#define PG_AVAILABLE_MODELS_SERVICE "pangu.models.available"
typedef enum {
  PG_AUTH_NONE, PG_AUTH_STORED, PG_AUTH_OAUTH, PG_AUTH_ENVIRONMENT,
  PG_AUTH_CONFIG, PG_AUTH_AMBIENT
} pg_auth_source;
/* Optional companion to credentials, with the same context and lease lifetime.
 * check reports configured credentials only. Never refresh, prompt, execute
 * commands, send requests, or return secrets. PG_OK with NONE means missing.
 * Provider is a nonempty UTF-8 byte span borrowed until return. */
typedef struct {
  const pg_credentials_service *base;
  pg_status (*check)(void *,pangu_slice provider,pg_auth_source *);
} pg_credential_probe_service;

typedef enum { PG_AVAILABLE_CHAT, PG_AVAILABLE_CLASSIFIER, PG_AVAILABLE_IMAGE } pg_available_kind;
typedef pangu_status (*pg_available_visitor)(void *,pg_available_kind,
    const pangu_model_config *,pg_auth_source);
/* Installed by the catalog plugin. Hold the lease during synchronous calls.
 * check returns PG_NOT_FOUND for an unknown provider. visit accepts an empty
 * provider for all and invokes the visitor in catalog order on the calling
 * thread. Model and UTF-8 byte slices are borrowed until callback return.
 * Non-OK visitor status stops immediately. Optional owner is polled for
 * cancellation. Store failures map to MODEL_ERROR or NOMEM. Auth presence
 * is a local check, not a guarantee of successful authorization. A replacement
 * credential service should register its own probe to participate. */
typedef struct {
  pg_status (*check)(void *,pangu_slice provider,pg_auth_source *);
  pangu_status (*visit)(void *,pangu_slice provider,pangu_core *owner,pg_available_visitor,void *);
} pg_available_models_service;
#ifdef __cplusplus
}
#endif
#endif
