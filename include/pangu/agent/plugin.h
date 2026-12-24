#ifndef PANGU_AGENT_PLUGIN_H
#define PANGU_AGENT_PLUGIN_H
#include <pangu/agent/session.h>
#include <pangu/agent/approval.h>
#include <pangu/agent/tree.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_SESSION_SERVICE "pangu.session"
#define PG_SESSION_ABI 1u
/* Context is a borrowed pangu_session, held alive by the service lease. Release
 * lease after run returns, before disposing plugin scope. The function table
 * has process lifetime. Session close is scope-owned; consumers only cancel. */
typedef struct {
  uint32_t abi;
  size_t size;
  pg_session_status (*run)(pangu_session *, const pangu_message *, size_t,
                           const pangu_loop_config *);
  pg_session_status (*enqueue)(pangu_session *, pangu_queue_kind,
                               const pangu_message *);
  void (*cancel)(pangu_session *);
  pg_session_status (*subscribe)(pangu_session *, pg_session_listener, void *,
                                 uint64_t *);
  pg_session_status (*unsubscribe)(pangu_session *, uint64_t);
  const pangu_core *(*messages)(const pangu_session *);
  pangu_slice (*documents)(const pangu_session *);
  /* Appended capability slots; consumers check size before using them. */
  size_t (*entry_count)(const pangu_session *);
  pg_session_status (*entry_at)(const pangu_session *, size_t,
                                pg_session_entry *);
  uint64_t (*leaf)(const pangu_session *);
  pg_session_status (*switch_to)(pangu_session *, uint64_t);
  pg_session_status (*reset)(pangu_session *, pangu_slice);
  pg_session_status (*compact)(pangu_session *, size_t,
                               const pangu_loop_config *);
  pangu_usage (*usage)(const pangu_session *);
  /* Optional original-input provenance tail; check size before each slot.
   * Old drivers keep existing run/enqueue behavior and history unavailable. */
  pg_session_status (*run_inputs)(pangu_session *, const pangu_message *, size_t,
                                  const pangu_loop_config *, const pangu_message *);
  pg_session_status (*enqueue_input)(pangu_session *, pangu_queue_kind,
                                      const pangu_message *, const pangu_message *);
  pg_session_status (*input_history)(const pangu_session *, pg_input_history_sink, void *);
  /* Optional approval lifecycle tail. Check size and pointer before use.
   * Missing capability never grants permission. See approval.h for ownership. */
  pg_session_status (*approval_request)(pangu_session *, const pg_approval_question *,
      pg_approval_answerer, void *, pg_approval_outcome *);
  pg_session_status (*approval_reply)(pangu_session *, uint64_t, pg_approval_outcome);
  uint64_t (*approval_pending)(const pangu_session *);
  pg_session_status (*approval_events)(const pangu_session *, pg_approval_event_sink, void *);
  /* Optional R05 session properties, model/thinking switching, retry, fork,
   * queue visibility, and compaction policy tail. Check size before use. */
  pangu_slice (*name)(const pangu_session *);
  pg_session_status (*set_name)(pangu_session *, pangu_slice);
  pangu_slice (*label)(const pangu_session *, uint64_t);
  pg_session_status (*set_label)(pangu_session *, uint64_t, pangu_slice);
  pg_session_status (*find_label)(const pangu_session *, pangu_slice, uint64_t *);
  pg_session_model (*model_state)(const pangu_session *);
  pg_session_status (*set_model)(pangu_session *, const pg_session_model *);
  pangu_thinking_level (*thinking_level)(const pangu_session *);
  int (*has_thinking_level)(const pangu_session *);
  pg_session_status (*set_thinking_level)(pangu_session *, pangu_thinking_level);
  pg_session_status (*retry)(pangu_session *, const pangu_loop_config *);
  /* The caller owns the child and must destroy it before releasing this
   * session lease, which pins the selected storage provider and context. */
  pg_session_status (*fork)(const pangu_session *, const pg_session_fork_options *,
                            pangu_session **, pg_session_diagnostic *);
  size_t (*queue_count)(const pangu_session *, pangu_queue_kind);
  const pangu_message *(*queue_at)(const pangu_session *, pangu_queue_kind, size_t);
  pg_session_status (*clear_queue)(pangu_session *, pangu_queue_kind);
  pg_session_status (*queue_mode)(pangu_session *, pangu_queue_kind, pangu_queue_mode);
  pg_compaction_policy (*compaction_policy)(const pangu_session *);
  pg_session_status (*set_compaction_policy)(pangu_session *, const pg_compaction_policy *);
  size_t (*context_tokens)(const pangu_session *);
} pg_session_service;
#define PG_DRIVER_SERVICE "pangu.execution"
#define PG_DRIVER_ABI 1u
/* Register under PG_DRIVER_SERVICE. Factory runs
 * once per open/switch before storage creation, on the owner thread. Options
 * and output are call-duration borrows. Use pg_scope_defer for owned data,
 * including rollback on failure. Both output functions are required. */
typedef struct {
  size_t size;
  pg_status (*create)(void *, pg_scope *, const pg_session_options *,
                      pg_execution_driver *);
} pg_driver_factory;
const pg_plugin *pg_core_driver_plugin(void);
/* Both take no config. The optional provider classifier needs the overflow
 * library (returns PG_NOT_FOUND if omitted); off publishes no service.
 * Registered callbacks and parser state live until scope disposal. */
const pg_plugin *pg_context_classifier_plugin(void);
const pg_plugin *pg_context_classifier_off_plugin(void);
/* Session adapter consumes pg_session_options. Requires PG_DRIVER_SERVICE. */
const pg_plugin *pg_driver_session_plugin(void);
/* Config is pg_session_options, copied/consumed synchronously by installation.
 * This default plugin owns Core driver + selected storage and the session. */
const pg_plugin *pg_agent_core_plugin(void);
#ifdef __cplusplus
}
#endif
#endif
