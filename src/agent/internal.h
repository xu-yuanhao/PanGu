#ifndef PG_AGENT_INTERNAL_H
#define PG_AGENT_INTERNAL_H
#include <pangu/agent/recovery.h>
#include <pangu/agent/approval.h>
#include <pangu/agent/session.h>
#include <pangu/agent/tree.h>
#include "model_internal.h"

#include <yyjson.h>
/* In-tree Core ownership sharing; not part of the installed public ABI. */
/* Each successful copy or pin owns one immutable reference. Pin only
 * messages from the shared allocator, on their single owner thread.
 * Drop after the last use, including on draft rollback. NULL drop is safe. */
pangu_status pangu_shared_copy(const pangu_message *, const pangu_message **);
pangu_status pangu_shared_pin(const pangu_message *);
void pangu_shared_drop(const pangu_message *);
pangu_status pangu_core_create_shared(pangu_core **);
pangu_status pangu_core_retain_shared(pangu_core *, const pangu_message *);
typedef struct {
  uint64_t id;
  pg_session_listener fn;
  void *ctx;
} pg_listener;
typedef struct {
  uint64_t parent, first_kept;
  pg_entry_kind kind;
  const pangu_message *value, *input;
  char *label;
  size_t label_len;
  /* Tagged payload is API for MODEL, serialized JSON for ROUTE. */
  char *model_provider, *model_id, *model_payload;
  size_t model_provider_len, model_id_len, model_payload_len;
  pangu_thinking_level thinking_level;
} pg_tree_node;
typedef struct {
  uint64_t entry_id;
  char *documents;
} pg_doc_snapshot;
typedef struct {
  pg_tree_node *nodes;
  size_t count;
  uint64_t leaf;
  size_t capacity;
  size_t borrowed; /* immutable prefix shared with the committed tree */
  int shared_array;
  size_t edited_label; /* one-based, only a label transaction modifies a prefix */
} pg_tree;
typedef struct pg_notification {
  pg_session_event event;
  struct pg_notification *next;
} pg_notification;

struct pangu_session {
  pg_execution_driver driver;
  int driver_active;
  char *path, *documents, *draft_documents;
  char *name, *draft_name, *parent_path;
  uint64_t parent_entry;
  pg_doc_snapshot *doc_history, *draft_doc_history;
  /* The draft owns only the suffix after borrowed_docs. */
  size_t doc_history_count, doc_capacity, draft_doc_history_count, borrowed_docs;
  char *approval_events, *draft_approval_events;
  uint64_t approval_active;
  int approval_settling, approval_answered;
  pg_approval_outcome approval_result;
  pangu_core *committed, *draft, *running, *compaction_core;
  pangu_core *accepted, *draft_queues, *queue_override;
  pangu_core *raw_queues, *draft_raw_queues, *raw_queue_override;
  pangu_core *input_originals, *input_expected;
  const pangu_message *placed_input;
  int placed_queue;
  size_t input_cursor;
  pg_notification *notifications, *notification_tail;
  int draining, prepared_hook;
  int operation, cancel_requested, recovery_attempted;
  const pg_model_router *router;
  void *router_ctx;
  pg_branch_catalog catalog;
  uint64_t model_cache_leaf, thinking_cache_leaf;
  pg_session_model model_cache_selected, model_cache_response;
  pangu_thinking_level thinking_cache_value;
  int model_cache_valid, thinking_cache_valid, thinking_cache_present;
  const pg_context_classifier *classifier;
  void *classifier_ctx;
  uint64_t seq, next_listener;
  pg_tree tree, draft_tree;
  const struct pg_compaction_service *compactor;
  void *compactor_ctx;
  pg_compaction_policy policy, draft_policy;
  int context_changed, documents_set;
  pg_document_watch *watches;
  pg_listener *listeners;
  size_t listener_count;
  int readonly, closed, dispatch, running_flag;
  const pg_storage_service *storage;
  void *store_handle, *storage_context;
  int custom_storage;
  pg_session_status run_error;
  /* Internal declaration-only refresh cannot inject messages or own queues. */
  pangu_prepare_update_fn refresh_declarations;
};
void pg_document_watches_adopt(pangu_session *, yyjson_val *, int replay);
void pg_document_watches_close(pangu_session *);
pg_session_status pg_approval_decode(yyjson_val *, char **);
pg_session_status pg_approval_recover(pangu_session *);
pg_session_status pg_input_copy(const pangu_message *, const pangu_message **);
pg_session_status pg_node_set_input(pg_tree_node *, const pangu_message *);
pg_session_status pg_input_attach(pangu_session *, const pangu_message *);
pg_session_status pg_raw_queues_restore(yyjson_val *, const pangu_core *, pangu_core **);
pangu_status pg_run_summary(pangu_session *, pangu_core *, const pangu_message *,
                            pangu_loop_config *);
pg_session_status pg_session_run_attempt(pangu_session *, const pangu_message *,
                                         size_t, const pangu_loop_config *, uint64_t);
pg_session_status pg_commit_route(pangu_session *, pangu_slice, pangu_slice, pangu_slice);
pg_session_status pg_session_omit_attempt(pangu_session *, uint64_t);
size_t pg_estimate_tokens(const pangu_message *);
int pg_compaction_available(const pangu_session *);
extern const struct pg_compaction_service pg_pi_compaction;
size_t pg_estimate_message(const pangu_message *);
pg_session_status pg_session_compact_internal(pangu_session *, size_t,
                                              const pangu_loop_config *);
pg_session_status pg_session_compact_summary_internal(pangu_session *, uint64_t,
                                                      pangu_slice,
                                                      const pangu_usage *,
                                                      pangu_slice details);
pg_session_status pg_compaction_file_metadata(const pg_tree *,
                                              const pangu_core *,
                                              const uint64_t *, size_t, char **,
                                              size_t *, char **, size_t *);
pg_session_status pg_queues_place(pangu_session *, const pangu_message *);
const pangu_core *pg_queue_source(const pangu_session *);
pg_session_status pg_queues_clone(const pangu_core *, pangu_core **);
yyjson_mut_val *pg_queues_encode(yyjson_mut_doc *, const pangu_core *);
pg_session_status pg_queues_decode(yyjson_val *, pangu_core **);
void pg_doc_history_clear(pg_doc_snapshot **, size_t *);
pg_session_status pg_stage_documents(pangu_session *, char *);
pg_session_status pg_doc_history_record(pg_doc_snapshot **, size_t *,
                                        uint64_t entry_id, const char *docs);
void pg_tree_clear(pg_tree *);
pg_session_status pg_tree_clone(const pg_tree *, pg_tree *);
pg_session_status pg_tree_append(pg_tree *, pg_entry_kind,
                                 const pangu_message *, uint64_t);
pg_session_status pg_tree_append_retain(pg_tree *, pg_entry_kind,
                                        const pangu_message *, uint64_t);
yyjson_mut_val *pg_tree_encode(yyjson_mut_doc *, const pg_tree *);
pg_session_status pg_tree_decode(yyjson_val *, pg_tree *);
pg_session_status pg_tree_project(const pg_tree *, pangu_core **, uint64_t **);
pg_session_status pg_session_append_draft(pangu_session *,
                                          const pangu_message *);
pg_session_status pg_session_append_draft_shared(pangu_session *,
                                                 const pangu_message *, int);
pangu_session *pg_driver_session(pangu_core *);
pg_session_status pg_queues_consume(pangu_session *, pangu_queue_kind, size_t);
pangu_status pg_driver_publish(pangu_session *, const pangu_core *, size_t,
                               pangu_queue_kind, size_t, size_t, const size_t *, size_t);
pg_session_status pg_session_commit_internal(pangu_session *);
pg_session_status pg_session_begin_internal(pangu_session *);
void pg_session_rollback_internal(pangu_session *);
yyjson_mut_val *pg_encode_message(yyjson_mut_doc *, const pangu_message *);
pg_session_status pg_decode_message(yyjson_val *, pangu_core *);

#endif
