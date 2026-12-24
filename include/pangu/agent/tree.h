#ifndef PANGU_AGENT_TREE_H
#define PANGU_AGENT_TREE_H
#include <pangu/agent/session.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Append-only session tree, Pi SessionManager branch semantics. IDs are local
 * monotonic integers (0 means before the root). A switch moves the active leaf;
 * the next append creates a child without deleting the abandoned branch.
 * All calls use the session owner thread. Mutation requires idle, writable,
 * no outstanding explicit transaction. Data/views are borrowed through the next
 * successful commit/close. Tree changes persist before CONTEXT_CHANGED events.
 * OMISSION is an append-only recovery context edit: first_kept identifies an
 * earlier assistant to omit with its paired tool results. Original entries and
 * usage remain archived; message is NULL. The journal retains the omission entry.
 */
typedef enum {
  PG_ENTRY_MESSAGE,
  PG_ENTRY_RESET,
  PG_ENTRY_COMPACTION,
  PG_ENTRY_OMISSION, /* first_kept is the omitted assistant ID; message NULL */
  PG_ENTRY_MODEL,    /* branch-local model change; message NULL */
  PG_ENTRY_THINKING, /* branch-local thinking level change; message NULL */
  PG_ENTRY_ROUTE /* provider + virtual ID + JSON state, no message */
} pg_entry_kind;
typedef struct {
  uint64_t id, parent, first_kept;
  pg_entry_kind kind;
  const pangu_message *message; /* NULL for plain reset/omission/model/thinking */
} pg_session_entry;
typedef struct {
  pangu_slice provider, model_id, api;
} pg_session_model;
/* Latest matching ancestor, empty when absent. Borrowed until commit/close.
 * State is one UTF-8 JSON value (including explicit null). Setter copies all
 * slices and commits synchronously under the normal idle mutation rules. */
pangu_slice pg_session_route_state(const pangu_session *, pangu_slice provider,
                                   pangu_slice id);
pg_session_status pg_session_set_route_state(pangu_session *, pangu_slice provider,
                                             pangu_slice id, pangu_slice json);

#define PG_MODEL_ROUTER_SERVICE "pangu.model_router"
#define PG_MODEL_ROUTER_ABI 1
typedef enum { PG_ROUTE_USER, PG_ROUTE_CONTINUATION, PG_ROUTE_RETRY, PG_ROUTE_DIRECT } pg_route_reason;
typedef struct {
  pangu_core *owner;
  const pangu_core *messages;
  pangu_model_config selection;
  pangu_thinking_level thinking;
  pg_route_reason reason;
  const pangu_message *failed;
  pangu_slice state_json;
} pg_route_request;
typedef struct {
  pangu_model_config model;
  pangu_thinking_level thinking;
  pangu_slice state_json;
} pg_route_result;
/* Synchronous on run thread before each conversational request. Inputs are
 * borrowed during resolve only. Check pangu_core_is_cancelled(owner). Result
 * starts with selection/thinking and no state change. Return OK to use this
 * model for one request and persist changed nonempty JSON before dispatch.
 * Output slices must reference inputs or router storage valid through copying
 * immediately after return. Errors stop dispatch. failed is the omitted
 * assistant on the first request of a retry, otherwise NULL.
 * DIRECT summary requests read the projected conversation without routing
 * state and ignore returned state. Model and thinking still apply.
 * Install caller-owned table/context until idle detach (NULL) or close.
 * Explicit router wins over app service, leased for run/retry. */
typedef struct {
  size_t size;
  pangu_status (*resolve)(void *, const pg_route_request *, pg_route_result *);
} pg_model_router;
pg_session_status pg_session_set_model_router(pangu_session *,
                                               const pg_model_router *, void *);
const pg_model_router *pg_session_model_router(const pangu_session *, void **ctx);
size_t pg_session_entry_count(const pangu_session *);
pg_session_status pg_session_entry_at(const pangu_session *, size_t,
                                      pg_session_entry *);
uint64_t pg_session_leaf(const pangu_session *);
pg_session_status pg_session_switch(pangu_session *, uint64_t entry_id);
/* Session display name and parent lineage metadata. Slices are borrowed until
 * next commit/close. Empty name clears the stored name. */
pangu_slice pg_session_name(const pangu_session *);
pg_session_status pg_session_set_name(pangu_session *, pangu_slice name);
pangu_slice pg_session_parent_path(const pangu_session *);
uint64_t pg_session_parent_entry(const pangu_session *);
/* Entry labels / named branches. Empty label clears the label on entry_id.
 * find_label returns the newest entry ID carrying an exact label match. */
pangu_slice pg_session_label(const pangu_session *, uint64_t entry_id);
pg_session_status pg_session_set_label(pangu_session *, uint64_t entry_id,
                                       pangu_slice label);
pg_session_status pg_session_find_label(const pangu_session *,
                                        pangu_slice label, uint64_t *entry_id);
/* Branch-local model and thinking-level state (Pi ModelChange/ThinkingLevel).
 * Appends an immutable entry on the active branch; switching branches restores
 * that branch's state. With an app catalog, a removed virtual selection
 * resolves to the latest successful physical reply since that selection if
 * its model is still available. Reads do not alter the tree or routing state.
 * Without a catalog the recorded selection is returned. Slices returned by
 * model_state borrow from the session until next commit/close. */
pg_session_status pg_session_set_model(pangu_session *,
                                       const pg_session_model *);
pg_session_model pg_session_model_state(const pangu_session *);
pg_session_status pg_session_set_thinking_level(pangu_session *,
                                                pangu_thinking_level);
pangu_thinking_level pg_session_thinking_level(const pangu_session *);
int pg_session_has_thinking_level(const pangu_session *);
/* Retry the last turn on the active branch without duplicating the user input.
 * If the trailing visible message is an assistant (with optional paired tool
 * results), appends an OMISSION entry targeting that assistant before re-running
 * Core. Returns INVALID when the active branch has no visible user prompt. */
pg_session_status pg_session_retry(pangu_session *,
                                   const pangu_loop_config *cfg);
/* Fork a session into a new store from at_entry (0 = active leaf), applying
 * Durable document fork policies (current / initial / as_of) per top-level
 * document key. Target options must request create=1, read_only=0. Approval
 * audit history is never carried into the fork. Caller owns returned session.
 * Both ordinary and manager forks inherit a custom provider and its borrowed
 * context. Keep both alive until all children close. Builtin sessions still
 * select target.backend. Use explicit *_with_storage to change providers. */
typedef enum {
  PG_FORK_DOC_CURRENT,
  PG_FORK_DOC_INITIAL,
  PG_FORK_DOC_AS_OF
} pg_fork_doc_policy;
typedef struct {
  pangu_slice key;
  pg_fork_doc_policy policy;
} pg_fork_doc_rule;
typedef struct {
  pg_session_options target;
  uint64_t at_entry; /* 0 = active leaf */
  pg_fork_doc_policy default_doc_policy;
  const pg_fork_doc_rule *doc_rules;
  size_t doc_rule_count;
  int copy_queues;
} pg_session_fork_options;
pg_session_status pg_session_fork(const pangu_session *source,
                                  const pg_session_fork_options *options,
                                  pangu_session **out,
                                  pg_session_diagnostic *diag);
/* Explicit destination provider, borrowed through destination close on the
 * owner thread as in pg_session_open_with_storage. No builtin fallback. */
pg_session_status pg_session_fork_with_storage(
    const pangu_session *src,
    const pg_session_fork_options *o,
    const pg_storage_service *storage,
    void *context,
    pangu_session **out,
    pg_session_diagnostic *diag);
/* Multi-session manager owning multiple open sessions on one owner thread.
 * Switching active session leaves other open sessions intact; destroy closes
 * and releases all managed sessions. */
typedef struct pg_session_manager pg_session_manager;
typedef struct {
  uint64_t id;
  pangu_slice path;
  pangu_slice name;
  pangu_slice parent_path;
  uint64_t parent_entry;
  uint64_t leaf;
  size_t entry_count;
  pangu_usage usage;
  int active;
} pg_session_info;
pg_session_status pg_session_manager_create(pg_session_manager **);
void pg_session_manager_destroy(pg_session_manager *);
pg_session_status pg_session_manager_open(pg_session_manager *,
                                          const pg_session_options *,
                                          uint64_t *id,
                                          pg_session_diagnostic *);
/* Explicit destination provider, borrowed through destination close on the
 * owner thread as in pg_session_open_with_storage. No builtin fallback. */
pg_session_status pg_session_manager_open_with_storage(
    pg_session_manager *m,
    const pg_session_options *opts,
    const pg_storage_service *storage,
    void *context,
    uint64_t *id,
    pg_session_diagnostic *diag);
pg_session_status pg_session_manager_fork(pg_session_manager *,
                                          uint64_t source_id,
                                          const pg_session_fork_options *,
                                          uint64_t *id,
                                          pg_session_diagnostic *);
/* Explicit destination provider, borrowed through destination close on the
 * owner thread as in pg_session_open_with_storage. No builtin fallback. */
pg_session_status pg_session_manager_fork_with_storage(
    pg_session_manager *m,
    uint64_t source_id,
    const pg_session_fork_options *opts,
    const pg_storage_service *storage,
    void *context,
    uint64_t *id,
    pg_session_diagnostic *diag);
pg_session_status pg_session_manager_switch(pg_session_manager *, uint64_t id);
pg_session_status pg_session_manager_close_session(pg_session_manager *,
                                                   uint64_t id);
pangu_session *pg_session_manager_active(pg_session_manager *);
pangu_session *pg_session_manager_get(pg_session_manager *, uint64_t id);
size_t pg_session_manager_count(const pg_session_manager *);
pg_session_status pg_session_manager_at(const pg_session_manager *, size_t,
                                        pg_session_info *);
/* Reset preserves the replayed system/tool baseline. An optional handoff user
 * message follows it. Previous history remains navigable in the tree. */
pg_session_status pg_session_reset(pangu_session *, pangu_slice handoff);
/* Commit a host/hook-provided summary. first_kept must be a visible user or
 * assistant message on this branch, with an older conversational prefix.
 * Tool results cannot be detached from their preceding calls. usage may be
 * NULL. Summary text is copied/wrapped using Durable's <summary> prefix/suffix.
 */
pg_session_status pg_session_compact_summary(pangu_session *,
                                             uint64_t first_kept,
                                             pangu_slice summary,
                                             const pangu_usage *usage);
/* Dispatch the selected compaction provider. Explicitly disabled or unavailable
 * providers return PG_SESSION_INVALID here and suppress automatic triggers.
 * The default Pi provider uses synchronous model summarization, no executable tools and
 * no transcript/live message side effects. cfg/contexts borrowed through
 * return. Clean STOP text only is accepted. Error, tool-call, length and
 * cancellation do not change the tree. Cancellation is same-thread via
 * pg_session_cancel. The summary model's usage is stored with the compaction
 * entry. Model-generated summaries append Pi <read-files>/<modified-files>
 * suffixes and store details_json={"readFiles":[...],"modifiedFiles":[...]}.
 * Lists use exact call paths, de-duplicated and sorted by UTF-16 code units;
 * modified (write/edit) wins over read, even for failed tool results. Only
 * compacted model-visible messages plus the previous generated details count;
 * kept/inactive/omitted attempts do not contribute new operations. Native
 * producers may put source toolResult.nestedCalls in details_json as
 * {"nestedCalls":{"calls":[{"name":"read","arguments":{"path":"..."}}]}}.
 * Incomplete argumentsBytes records are ignored; no nested executor is implied.
 * Host-supplied compact_summary has no generated details, matching source
 * hooks. All details/XML bytes are session-owned through the next commit/close.
 */
pg_session_status pg_session_compact(pangu_session *, size_t keep_recent_tokens,
                                     const pangu_loop_config *cfg);
typedef struct {
  int enabled;
  size_t context_tokens, reserve_tokens, keep_recent_tokens;
} pg_compaction_policy;
/* Policy is persisted without credentials. Automatic compaction runs before a
 * new session run at context_tokens-reserve_tokens. Zero/default is disabled.
 * After a model attempt, usage overflow on STOP compacts without replaying the
 * successful reply; ERROR overflow (optional classifier) or recoverable LENGTH
 * persistently omits the failed attempt, compacts and continues once. Original
 * model metadata.maxTokens supplies desired output before provider clamping.
 * Without a classifier only numeric usage/LENGTH cases are supported; no error
 * strings are inspected. An unchanged cut never causes uncompressed retry.
 * A second failed attempt is kept, not compacted/retried again; budget resets
 * on accepted new USER or a successful assistant, matching the source.
 * Cancellation stops all later phases and retains the durable prefix, including
 * an already committed omission or compaction. Failed storage adopts nothing
 * from that transaction and prevents the next request. Failed/cancelled summary
 * changes no compaction state; a prior omission remains committed. Estimates
 * use usage-after-compaction rules and UTF-16 / 3.5 via utf8proc. */
pg_compaction_policy pg_session_compaction_policy(const pangu_session *);
pg_session_status
pg_session_set_compaction_policy(pangu_session *, const pg_compaction_policy *);
size_t pg_session_context_tokens(const pangu_session *);
/* Complete archived usage, including inactive branches and summarization.
 * Each immutable message/summary is counted once; context replay adds nothing.
 */
pangu_usage pg_session_usage(const pangu_session *);
#ifdef __cplusplus
}
#endif
#endif
