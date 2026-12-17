#ifndef PANGU_SERVICES_FAUX_H
#define PANGU_SERVICES_FAUX_H
#include <pangu/services/model.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_FAUX_SERVICE "pangu.model.faux"
/* Pi fauxProvider. Install in an isolated host or as a catalog replacement.
 * Zero config selects faux/faux-1, chunks of 3..5 estimated tokens, no delay.
 * Model entries and factory contexts are borrowed until plugin unload. Each
 * custom model needs a unique provider/id pair. All slices use byte lengths.
 * Hold leases throughout use. One request per instance (BUSY on overlap).
 * Queue operations are thread safe, replacement leaves active steps intact. */
typedef struct {
  const pg_model_entry *models;
  size_t count;
  unsigned min_tokens, max_tokens, tokens_per_second, pending_fetches, poll_after_ms;
} pg_faux_config;
typedef struct {
  uint64_t calls, fetches, cancellations;
  size_t queued;
} pg_faux_state;
/* Factory runs on the requesting thread, may poll owner for cancellation.
 * Return a borrowed assistant snapshot valid until request return. Inputs
 * expire at callback return. Non-OK signals failure. A deferred factory sees
 * the original transcript and model on first successful fetch. */
typedef pangu_status (*pg_faux_factory)(void *,pangu_core *owner,const pangu_core *input,
    const pg_model_entry *,pangu_slice options,pg_faux_state,pangu_message *out);
typedef struct {
  const pangu_message *message;
  pg_faux_factory factory;
  void *ctx;
} pg_faux_step;
/* queue copies messages transactionally. Exactly one of message/factory per
 * step. replace with zero steps clears the queue. Request JSON accepts
 * sessionId, cacheRetention, deferred:true or fetchDeferred:<handle id>.
 * cancel takes the id from deferred_json. Results remain until unload.
 * All operations are synchronous. Invalid inputs return INVALID, allocation
 * failures NOMEM. A cancelled fetch emits a model error. */
typedef struct {
  pangu_status (*queue)(void *,const pg_faux_step *,size_t,int replace);
  pg_faux_state (*state)(void *);
  pangu_status (*cancel)(void *,pangu_slice id);
} pg_faux_service;
extern const pg_plugin pg_faux_plugin;
#ifdef __cplusplus
}
#endif
#endif
