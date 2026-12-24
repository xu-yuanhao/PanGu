#include <pangu/agent/plugin.h>
#include <pangu/agent/compaction.h>
#include <pangu/agent/recovery.h>
#ifdef PANGU_AGENT_OVERFLOW
#include <pangu/core/overflow.h>
static void overflow_cleanup(void *ctx) { pangu_overflow_destroy(ctx); }
static pangu_status overflow_classify(void *ctx, const pangu_message *message,
                                      uint64_t capacity, int *out) {
  return pangu_message_is_context_overflow(ctx, message, capacity, out);
}
static int overflow_length(void *ctx, const pangu_message *message,
                           uint64_t desired) {
  (void)ctx;
  return pangu_message_is_recoverable_length(message, desired);
}
static const pg_context_classifier classifier = {
    sizeof(pg_context_classifier), overflow_classify, overflow_length};
#endif
static void cleanup(void *s) { pg_session_destroy(s); }
static const pg_session_service table = {.abi = PG_SESSION_ABI,
                                         .size = sizeof(pg_session_service),
                                         .run = pg_session_run,
                                         .enqueue = pg_session_enqueue,
                                         .cancel = pg_session_cancel,
                                         .subscribe = pg_session_subscribe,
                                         .unsubscribe = pg_session_unsubscribe,
                                         .messages = pg_session_messages,
                                         .documents = pg_session_documents,
                                         .entry_count = pg_session_entry_count,
                                         .entry_at = pg_session_entry_at,
                                         .leaf = pg_session_leaf,
                                         .switch_to = pg_session_switch,
                                         .reset = pg_session_reset,
                                         .compact = pg_session_compact,
                                         .usage = pg_session_usage,
                                         .run_inputs = pg_session_run_inputs,
                                         .enqueue_input = pg_session_enqueue_input,
                                         .input_history = pg_session_input_history,
                                         .approval_request = pg_session_approval_request,
                                         .approval_reply = pg_session_approval_reply,
                                         .approval_pending = pg_session_approval_pending,
                                         .approval_events = pg_session_approval_events,
                                         .name = pg_session_name,
                                         .set_name = pg_session_set_name,
                                         .label = pg_session_label,
                                         .set_label = pg_session_set_label,
                                         .find_label = pg_session_find_label,
                                         .model_state = pg_session_model_state,
                                         .set_model = pg_session_set_model,
                                         .thinking_level = pg_session_thinking_level,
                                         .has_thinking_level = pg_session_has_thinking_level,
                                         .set_thinking_level = pg_session_set_thinking_level,
                                         .retry = pg_session_retry,
                                         .fork = pg_session_fork,
                                         .queue_count = pg_session_queue_count,
                                         .queue_at = pg_session_queue_at,
                                         .clear_queue = pg_session_clear_queue,
                                         .queue_mode = pg_session_queue_mode,
                                         .compaction_policy = pg_session_compaction_policy,
                                         .set_compaction_policy = pg_session_set_compaction_policy,
                                         .context_tokens = pg_session_context_tokens};
static pg_status register_classifier(pg_scope *scope, const void *config, size_t size) {
  if (config || size) return PG_INVALID;
  (void)scope;
#ifdef PANGU_AGENT_OVERFLOW
  /* Preserve a classifier already provided to a legacy session scope. */
  pg_lease *existing = NULL;
  pg_status found =
      pg_service_acquire(scope, PG_NAME(PG_CONTEXT_CLASSIFIER_SERVICE),
                         PG_CONTEXT_CLASSIFIER_ABI, &existing);
  if (found == PG_OK)
    pg_lease_release(existing);
  else if (found == PG_NOT_FOUND) {
    pangu_overflow_classifier *owned = NULL;
    pangu_status created = pangu_overflow_create(NULL, &owned);
    if (created != PANGU_OK)
      return created == PANGU_NOMEM ? PG_NOMEM : PG_FAILED;
    pg_status registered = pg_scope_defer(scope, overflow_cleanup, owned);
    if (registered != PG_OK) {
      pangu_overflow_destroy(owned);
      return registered;
    }
    registered =
        pg_service_register(scope, PG_NAME(PG_CONTEXT_CLASSIFIER_SERVICE),
                            PG_CONTEXT_CLASSIFIER_ABI, &classifier, owned);
    if (registered != PG_OK)
      return registered;
  } else
    return found;
  return PG_OK;
#else
  return PG_NOT_FOUND;
#endif
}
static pg_status classifier_off(pg_scope *scope, const void *config, size_t size) {
  (void)scope;
  return (config || size) ? PG_INVALID : PG_OK;
}
const pg_plugin *pg_context_classifier_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.classifier", sizeof("pangu.classifier")-1}, NULL, 0, register_classifier};
  return &plugin;
}
const pg_plugin *pg_context_classifier_off_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.classifier.off", sizeof("pangu.classifier.off")-1}, NULL, 0, classifier_off};
  return &plugin;
}
const pg_compaction_service *pg_disabled_compactor(void);
void pg_session_bind_compactor(pangu_session *, const pg_compaction_service *, void *);
void pg_session_attach_driver(pangu_session *, pg_execution_driver);

static void release_lease(void *lease) { pg_lease_release(lease); }
static pg_status borrow(pg_scope *scope, pg_name name, uint32_t abi, pg_lease **lease) {
  pg_status rc = pg_service_acquire(scope, name, abi, lease);
  if (rc != PG_OK) return rc;
  rc = pg_scope_defer(scope, release_lease, *lease);
  if (rc != PG_OK) pg_lease_release(*lease);
  return rc;
}
static pangu_status core_run(void *ctx, pangu_core *draft,
    const pangu_message *prompts, size_t count, const pangu_loop_config *cfg) {
  (void)ctx;
  return pangu_core_run(draft, prompts, count, cfg);
}
static void core_cancel(void *ctx, pangu_core *draft) {
  (void)ctx;
  pangu_core_cancel(draft);
}
static pg_status core_create(void *ctx, pg_scope *scope,
    const pg_session_options *options, pg_execution_driver *out) {
  (void)ctx; (void)scope; (void)options;
  *out = (pg_execution_driver){NULL, core_run, core_cancel};
  return PG_OK;
}
static const pg_driver_factory core_factory = {sizeof(pg_driver_factory), core_create};
static pg_status register_core(pg_scope *scope, const void *config, size_t size) {
  if (size || config) return PG_INVALID;
  return pg_service_register(scope, PG_NAME(PG_DRIVER_SERVICE), PG_DRIVER_ABI,
                             &core_factory, NULL);
}
const pg_plugin *pg_core_driver_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.driver.core", sizeof("pangu.driver.core")-1}, NULL, 0, register_core};
  return &plugin;
}
static pg_status open_session(pg_scope *scope, const void *config, size_t size,
                              int require_driver) {
  if (!config || size != sizeof(pg_session_options)) return PG_INVALID;
  pg_lease *source = NULL;
  pg_status rc = borrow(scope, PG_NAME(PG_DRIVER_SERVICE), PG_DRIVER_ABI, &source);
  if (rc != PG_OK && (require_driver || rc != PG_NOT_FOUND)) return rc;
  const pg_driver_factory *factory = source ? pg_lease_table(source) : &core_factory;
  if (!factory || factory->size < sizeof(*factory) || !factory->create) return PG_ABI;
  pg_execution_driver driver = {0};
  rc = factory->create(source ? pg_lease_context(source) : NULL, scope, config, &driver);
  if (rc != PG_OK) return rc;
  if (!driver.run || !driver.cancel) return PG_ABI;
#ifdef PANGU_AGENT_OVERFLOW
  if (!require_driver) {
    rc = register_classifier(scope, NULL, 0);
    if (rc != PG_OK) return rc;
  }
#endif
  pg_lease *store = NULL;
  rc = borrow(scope, PG_NAME(PG_STORAGE_SERVICE), PG_STORAGE_ABI, &store);
  if (rc != PG_OK && (require_driver || rc != PG_NOT_FOUND)) return rc;
  const pg_storage_service *storage = store ? pg_lease_table(store) : NULL;
  if (store && (!storage || storage->size < sizeof(*storage) || !storage->open ||
                !storage->append || !storage->close)) return PG_ABI;
  /* Validate every provider before open can create a file or recover approvals. */
  pg_lease *compaction = NULL;
  rc = borrow(scope, PG_NAME(PG_COMPACTION_SERVICE), PG_COMPACTION_ABI, &compaction);
  if (rc != PG_OK && rc != PG_NOT_FOUND) return rc;
  const pg_compaction_service *strategy = compaction ? pg_lease_table(compaction)
      : require_driver ? pg_disabled_compactor() : NULL;
  if (compaction && (!strategy || strategy->size < sizeof(*strategy))) return PG_ABI;
  pangu_session *s = NULL;
  pg_session_status z = store
      ? pg_session_open_with_storage(config, storage,
                                     pg_lease_context(store), &s, NULL)
      : pg_session_open(config, &s, NULL);
  if (z != PG_SESSION_OK)
    return z == PG_SESSION_NOMEM ? PG_NOMEM : PG_FAILED;
  pg_session_attach_driver(s, driver);
  if (strategy)
    pg_session_bind_compactor(s, strategy, compaction ? pg_lease_context(compaction) : NULL);
  rc = pg_scope_defer(scope, cleanup, s);
  if (rc != PG_OK) {
    pg_session_destroy(s);
    return rc;
  }
  return pg_service_register(scope, PG_NAME(PG_SESSION_SERVICE), PG_SESSION_ABI,
                             &table, s);
}
static pg_status apply(pg_scope *scope, const void *config, size_t size) {
  return open_session(scope, config, size, 0);
}
static pg_status selected(pg_scope *scope, const void *config, size_t size) {
  return open_session(scope, config, size, 1);
}
const pg_plugin *pg_driver_session_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.driver.session", sizeof("pangu.driver.session")-1}, NULL, 0, selected};
  return &plugin;
}
const pg_plugin *pg_agent_core_plugin(void) {
  static const pg_plugin plugin = {
      PANGU_SERVICES_ABI,
      sizeof(pg_plugin),
      {"pangu.agent.core", sizeof("pangu.agent.core") - 1},
      NULL,
      0,
      apply};
  return &plugin;
}
