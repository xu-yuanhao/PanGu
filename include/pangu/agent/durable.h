#ifndef PANGU_AGENT_DURABLE_H
#define PANGU_AGENT_DURABLE_H
/* Optional Durable persistent execution runtime & plugin (Pi Durable port,
 * commit d5b3de22: src/tasks.ts, harness/{scheduler,generation,tool,submissions,
 * inbox,live,provider,task-graph}).
 *
 * Threading & ownership:
 * - All APIs are serialized on one owner thread. No hidden worker threads.
 * - Slices passed in are borrowed until return; outputs returned as slices
 *   borrow durable storage state until the next commit/step/close.
 * - Callbacks run synchronously on the owner thread; no callback may destroy
 *   the durable runtime while executing.
 * - Storage backends: Memory (in-process + snapshot export/import), JSONL
 *   (atomic temp+fsync+rename), and SQLite (transactional single-DB commit). */
#include <pangu/agent/plugin.h>
#include <pangu/agent/session.h>
#include <pangu/core/loop.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PG_DURABLE_SERVICE "pangu.durable"
#define PG_DURABLE_ABI 1u

typedef struct pg_durable pg_durable;
typedef struct pg_durable_runtime pg_durable_runtime;

typedef enum {
  PG_DURABLE_OK,
  PG_DURABLE_INVALID,
  PG_DURABLE_NOMEM,
  PG_DURABLE_IO,
  PG_DURABLE_NOT_FOUND,
  PG_DURABLE_CORRUPT,
  PG_DURABLE_READ_ONLY,
  PG_DURABLE_BUSY,
  PG_DURABLE_CANCELLED,
  PG_DURABLE_FAILED
} pg_durable_status;

typedef enum {
  PG_DURABLE_STORE_MEMORY,
  PG_DURABLE_STORE_JSONL,
  PG_DURABLE_STORE_SQLITE
} pg_durable_backend;

/* Durable submission admission semantics (Durable harness/submissions.ts). */
typedef enum {
  PG_DURABLE_WHEN_BUSY_STEER,
  PG_DURABLE_WHEN_BUSY_FOLLOW_UP,
  PG_DURABLE_WHEN_BUSY_REJECT
} pg_durable_when_busy;

typedef enum {
  PG_SUBMISSION_QUEUED,
  PG_SUBMISSION_PLACED,
  PG_SUBMISSION_DONE,
  PG_SUBMISSION_UNANSWERED
} pg_durable_submission_status;

typedef enum {
  PG_ABORT_ABORTED,
  PG_ABORT_ALREADY_PLACED,
  PG_ABORT_SETTLED,
  PG_ABORT_NOT_FOUND
} pg_durable_abort_result;

typedef struct {
  pangu_slice request_id; /* Optional idempotency key; duplicate returns existing ID */
  const pangu_message *message; /* Required user/display input */
  pg_durable_when_busy when_busy;
  int display_only; /* Settles DONE immediately unless behind queued reset */
} pg_durable_submission_draft;

typedef struct {
  uint64_t id;
  uint64_t conversation_id;
  pangu_slice request_id;
  pg_durable_submission_status status;
  pangu_slice reason; /* Non-empty for UNANSWERED (e.g. "aborted","failed","cancelled") */
  uint64_t entry_id;
  uint64_t generation_task_id;
} pg_durable_submission_record;

/* Durable task lifecycle (Durable types.ts & scheduler.ts). */
typedef enum {
  PG_TASK_PENDING,
  PG_TASK_RUNNING,
  PG_TASK_WAITING,
  PG_TASK_SLEEPING,
  PG_TASK_COMPLETING,
  PG_TASK_COMPLETED,
  PG_TASK_FAILED,
  PG_TASK_CANCELLED,
  PG_TASK_FAULTED,
  PG_TASK_ORPHANED
} pg_task_status;

typedef enum {
  PG_JOIN_ALL_SETTLED,
  PG_JOIN_ANY_SETTLED,
  PG_JOIN_ALL_SUCCEEDED
} pg_task_join_policy;

typedef enum {
  PG_BLOCKED_NONE,
  PG_BLOCKED_MISSING_TASK,
  PG_BLOCKED_TASK_TOO_OLD,
  PG_BLOCKED_MIGRATION_FAILED,
  PG_BLOCKED_RESTART_LIMIT
} pg_task_blocked_reason;

typedef enum {
  PG_TOOL_REPLAY_UNSAFE, /* Default: never replayed after crash past intent checkpoint */
  PG_TOOL_REPLAY_SAFE    /* Replayed ONLY when both stored intent and live def say SAFE */
} pg_tool_replay_policy;

/* Fault-injection / observability boundaries for deterministic crash testing
 * at the four R03 durability boundaries. */
typedef enum {
  PG_BOUNDARY_ADMISSION,
  PG_BOUNDARY_MODEL_REQUEST,
  PG_BOUNDARY_TOOL_INTENT,
  PG_BOUNDARY_OUTPUT_COMMIT
} pg_durable_boundary;

typedef void (*pg_durable_boundary_fn)(void *ctx, pg_durable_boundary boundary,
                                       uint64_t id);

/* Error reporting callback (Durable report() for host/task/hook faults). */
typedef enum {
  PG_REPORT_HOST,
  PG_REPORT_TASK,
  PG_REPORT_HOOK,
  PG_REPORT_MIGRATION
} pg_durable_report_kind;

typedef void (*pg_durable_report_fn)(void *ctx, pg_durable_report_kind kind,
                                     uint64_t task_id, pangu_slice source,
                                     pangu_slice message);

/* Optional owner-thread telemetry. Record and phase bytes are borrowed only
 * during callbacks. Task and phase names are public labels supplied by task definitions,
 * never put payloads in them. No message, request key, arguments or errors are
 * forwarded. Callbacks must not mutate or reenter the instance. The adapter is
 * copied, ctx stays borrowed until replacement or close. Install while idle,
 * NULL removes it. Both callbacks are optional. A metric callback receives
 * phase ends (duration), active task deltas and reports (count), without IDs.
 * Span IDs are opaque, nonzero. Input roots link to caller(), writes inherit
 * it. Only numeric parent IDs persist across reopen. Cancellation is reflected
 * in task_status, independently of scheduler errors in status. */
typedef enum {
  PG_TRACE_SUBMIT_BEGIN, PG_TRACE_SUBMIT_END, PG_TRACE_PHASE_BEGIN,
  PG_TRACE_PHASE_END, PG_TRACE_ENTRY, PG_TRACE_SETTLEMENT, PG_TRACE_CHECKPOINT,
  PG_TRACE_REPORT, PG_TRACE_REPLAY, PG_TRACE_ACTIVE
} pg_trace_kind;
typedef struct {
  pg_trace_kind kind;
  uint64_t span_id, parent_id, link_id, conversation_id, task_id, submission_id;
  uint64_t sequence, entry_id, duration_ns;
  pangu_slice phase, task_name;
  int active_delta;
  pg_task_status task_status;
  pg_durable_submission_status submission_status;
  pg_durable_report_kind report;
  pg_durable_status status;
  int resumed, aborting, duplicate, display_only;
} pg_durable_record;
typedef void (*pg_durable_record_fn)(void *, const pg_durable_record *);
typedef struct {
  void *ctx;
  pg_durable_record_fn record, metric;
  uint64_t (*caller)(void *);
} pg_durable_telemetry;
pg_durable_status pg_durable_set_telemetry(pg_durable *, const pg_durable_telemetry *);

/* Clock hook for deterministic sleep/retry/backoff testing. NULL uses uv_now. */
typedef uint64_t (*pg_durable_clock_fn)(void *ctx);

/* Tool descriptor extending pangu_tool with Durable replay & hook policy. */
typedef struct {
  pangu_tool tool;
  pg_tool_replay_policy replay;
  int sequential; /* 1 = run sequentially in round, 0 = batch-eligible */
} pg_durable_tool;

/* Tool hooks (beforeTool / afterTool) matching Durable harness/tool.ts. */
typedef struct {
  /* Inspect or rewrite args JSON (write replacement into out_args_buf if
   * rewritten) or block by writing non-empty reason into block_buf. */
  pg_durable_status (*before_tool)(void *ctx, uint64_t task_id,
                                   const pangu_content *call,
                                   char **rewritten_args_json,
                                   char **block_reason);
  /* Borrow the full result through callback return. A malloc-owned replacement
   * replaces the first text block (prepended if absent); other blocks and
   * metadata survive. The runtime frees replacement_text. */
  pg_durable_status (*after_tool)(void *ctx, uint64_t task_id,
                                  const pangu_content *call,
                                  const pangu_message *result,
                                  char **replacement_text, int *is_error);
  void *ctx;
} pg_durable_tool_hooks;

/* Live & durable event stream (Durable harness/live.ts + task-graph.ts). */
typedef enum {
  PG_DURABLE_EVENT_COMMITTED,
  PG_DURABLE_EVENT_SUBMISSION,
  PG_DURABLE_EVENT_TASK,
  PG_DURABLE_EVENT_LIVE,
  PG_DURABLE_EVENT_CLOSED
} pg_durable_event_kind;

typedef struct {
  pg_durable_event_kind kind;
  uint64_t sequence;
  uint64_t id; /* submission_id or task_id when applicable */
  uint64_t conversation_id;
  pg_task_status task_status;
  pg_durable_submission_status submission_status;
  const pangu_event *live; /* Valid only during callback for EVENT_LIVE */
} pg_durable_event;

typedef void (*pg_durable_listener)(void *ctx, pg_durable *d,
                                    const pg_durable_event *ev);

/* Task record snapshot for inspection & task-graph observation. */
typedef struct {
  uint64_t id;
  pangu_slice kind;
  uint32_t version;
  uint64_t conversation_id;
  uint64_t owner_task_id; /* 0 = conversation-owned */
  int background;
  int abort_requested;
  pangu_slice abort_reason;
  uint32_t restarts;
  pg_task_status status;
  pangu_slice phase;
  uint64_t sleep_until_ms;
  pg_task_join_policy join_policy;
  const uint64_t *waiting_on;
  size_t waiting_on_count;
  pg_task_blocked_reason blocked;
  pangu_slice input_json;
  pangu_slice checkpoint_json;
  pangu_slice result_json;
  pangu_slice error_message;
  pangu_usage usage;
  const uint64_t *owned_conversations;
  size_t owned_conversation_count;
} pg_durable_task_info;

/* Custom task definition (Durable defineTask() / src/tasks.ts).
 * - migrate: optional; upgrades (from_version, input_json, checkpoint_json) to
 *   def->version by allocating replacement JSON strings via malloc(). Returning
 *   non-OK blocks the task with PG_BLOCKED_MIGRATION_FAILED.
 * - run_phase: executes one step of task's current phase. Must call one of the
 *   pg_durable_runtime_* transition helpers (checkpoint, wait, sleep, complete,
 *   fail, cancel) before returning OK; returning non-OK without a transition
 *   faults the task.
 * - abort_phase: optional cleanup handler when abort_requested is set. If NULL,
 *   scheduler settles the task as CANCELLED directly. */
typedef struct {
  pangu_slice name;
  uint32_t version;
  pangu_slice initial_checkpoint_json; /* Default: "{\"phase\":\"run\"}" */
  pg_durable_status (*migrate)(void *ctx, uint32_t from_version,
                               pangu_slice input_json,
                               pangu_slice checkpoint_json,
                               char **out_input_json,
                               char **out_checkpoint_json);
  pg_durable_status (*run_phase)(void *ctx, const pg_durable_task_info *task,
                                 pg_durable_runtime *rt);
  pg_durable_status (*abort_phase)(void *ctx, const pg_durable_task_info *task,
                                   pg_durable_runtime *rt);
  void *ctx;
} pg_durable_task_def;

/* Opening options for pg_durable. */
typedef struct {
  pangu_slice path; /* Ignored for MEMORY */
  pg_durable_backend backend;
  int create;
  int read_only;
  uint32_t restart_limit; /* 0 = default (3 consecutive interrupted runs) */
  uint32_t max_model_retries; /* 0 = default (2 retryable assistant errors) */
  uint64_t retry_base_delay_ms; /* 0 = default (1000ms) */
  pg_durable_clock_fn clock;
  void *clock_ctx;
  pg_durable_report_fn report;
  void *report_ctx;
  pg_durable_boundary_fn on_boundary;
  void *on_boundary_ctx;
  /* Optional snapshot bytes to restore a MEMORY store from a prior crash. */
  pangu_slice memory_snapshot;
} pg_durable_options;

/* Lifecycle. A failed storage commit ends the runtime. Later operations and
 * close return that first failure, borrowed views are no longer available,
 * and destroy still releases all resources. Reopen to recover committed state.
 * An invalid request rejected before a commit does not end the runtime.
 * Terminal task and submission events are emitted after successful storage.
 */
pg_durable_status pg_durable_open(const pg_durable_options *opts,
                                  pg_durable **out);
pg_durable_status pg_durable_close(pg_durable *d);
void pg_durable_destroy(pg_durable *d);
uint64_t pg_durable_sequence(const pg_durable *d);
/* Export current durable snapshot JSON (caller frees via free()). Useful for
 * MEMORY crash-reopen tests and diagnostics. */
pg_durable_status pg_durable_export_snapshot(const pg_durable *d, char **out,
                                             size_t *len);

/* Instance clock, milliseconds. Defaults {100,100,1000}. Zero is immediate.
 * Copied on the owner thread while idle. NULL resets to defaults. */
typedef struct {
  uint64_t partial_interval_ms, output_interval_ms, persist_within_ms;
} pg_durable_progress_policy;
pg_durable_status pg_durable_set_progress_policy(
    pg_durable *, const pg_durable_progress_policy *);
/* Model and tool sinks advance timers automatically. During quiet periods
 * call from the owner-thread pump. Nonzero force persists all pending updates
 * synchronously. Storage errors end the runtime. No background thread. */
pg_durable_status pg_durable_poll_progress(pg_durable *, int force);

/* Execution configuration (reuses Core/services public model & tool contracts).
 * Caller keeps loop_config/tools alive through pg_durable_step/drain calls.
 * loop_config.tools, when supplied, names the ordered model-visible subset
 * of the durable registry. Other entries remain available to nested calls.
 * NULL retains the legacy host-supplied model prompt and tool selection.
 * Tools declaring input schemas require a Core validator. Preparation and
 * normalization run before before_tool; the rewritten input is checkpointed
 * and is not normalized again on replay. Rebind only while idle.
 * PANGU_DEFERRED stores deferred_json (object with id and optional unsigned
 * pollAfterMs). Keep the same model bound on reopen. After the wake deadline
 * the provider receives fetchDeferred (id) and deferredHandle (object) in
 * active options. The handle must be safe to persist and contain no secrets.
 * On the scheduler thread each non-final tool sink call replaces the task's
 * partial result with a deep copy before return. Snapshots are cumulative,
 * coalesced by the progress policy. Only persisted updates survive process
 * loss. Stop on sink error. Text is bounded to the first 2000 lines/50 KiB.
 * After restart, an interrupted unsafe call retains that content and details
 * with an error diagnostic. Safe replay uses the newly bound tool context
 * and clears the prior attempt before invoking the tool. */
pg_durable_status pg_durable_set_execution(pg_durable *d,
                                           const pangu_loop_config *loop_cfg,
                                           const pg_durable_tool *tools,
                                           size_t tool_count,
                                           const pg_durable_tool_hooks *hooks);

/* Optional strict output declarations, one schema per registered tool in
 * registration order. Empty slice = no schema. Pass pg_schema_check or an
 * equivalent synchronous validator (diagnostic bytes borrowed until sink
 * returns). Host owns slices and check until set_execution, replacement or
 * close. Owner thread, idle only. NULL/0 restores native adapters that
 * already validate structured_json. A model receives only rendered output.
 * Nested calls return validated JSON, or bounded content as JSON when no
 * schema is declared. A violation reports a model call to the host, or sets
 * is_error and error for a nested caller. */
typedef pangu_status (*pg_durable_schema_check_fn)(
    pangu_slice, pangu_slice, pangu_arguments_sink, void *);
pg_durable_status pg_durable_set_output_schemas(
    pg_durable *, const pangu_slice *, size_t, pg_durable_schema_check_fn);

/* Task definition registry (R04/R06). Re-registering same name replaces def. */
pg_durable_status pg_durable_register_task(pg_durable *d,
                                           const pg_durable_task_def *def);
pg_durable_status pg_durable_unregister_task(pg_durable *d, pangu_slice name);

/* Conversations (multi-conversation & task-owned child conversations).
 * Conversation 1 is created automatically as the root conversation. */
pg_durable_status pg_durable_create_conversation(pg_durable *d,
                                                 uint64_t owner_task_id,
                                                 uint64_t *conv_id);
const pangu_core *pg_durable_messages(const pg_durable *d, uint64_t conv_id);
pangu_usage pg_durable_usage(const pg_durable *d, uint64_t conv_id);
pangu_usage pg_durable_total_usage(const pg_durable *d);

/* Code Mode private state (Pi CodemodeStoreDoc). Owner thread only. Read
 * the committed JSON object for a conversation, initially {}. Code Mode
 * maps keys to JSON-encoded strings, as in Pi's VM store. The UTF-8
 * slice is borrowed until the next commit/step/close. Never sent to models.
 * During a tool execute callback, stage copies a complete replacement object
 * for the active task's conversation. The last successful stage wins. Only
 * a successful final result commits it, in the same snapshot. Cancellation,
 * failure or interruption discards the draft. No stage outside execute. */
pg_durable_status pg_durable_codemode_store(const pg_durable *d,
                                            uint64_t conversation_id,
                                            pangu_slice *out);
pg_durable_status pg_durable_stage_codemode_store(pg_durable *d,
                                                  uint64_t tool_task_id,
                                                  pangu_slice json);

/* Private startup snapshot and replay log for the active tool task only.
 * Call synchronously on its execution thread, outside observer callbacks.
 * Read returns an empty slice on first use, otherwise UTF-8 JSON borrowed
 * until replacement or close. Write copies a complete JSON object and
 * persists before returning OK, independently of result/store settlement.
 * Stop dispatch on failure (including CANCELLED). No model-visible output. */
pg_durable_status pg_durable_read_tool_replay(pg_durable *d, uint64_t task_id,
                                             pangu_slice *out);
pg_durable_status pg_durable_write_tool_replay(pg_durable *d, uint64_t task_id,
                                              pangu_slice json);

/* Submissions & inbox (R03) */
pg_durable_status pg_durable_submit(pg_durable *d, uint64_t conv_id,
                                    const pg_durable_submission_draft *draft,
                                    uint64_t *submission_id);
pg_durable_status pg_durable_submission_get(const pg_durable *d,
                                            uint64_t submission_id,
                                            pg_durable_submission_record *out);
pg_durable_status pg_durable_submission_abort(pg_durable *d,
                                              uint64_t submission_id,
                                              pg_durable_abort_result *out);

/* Task creation, scheduling & recovery controls (R03/R04) */
typedef struct {
  pangu_slice kind;
  uint64_t conversation_id;
  uint64_t owner_task_id; /* 0 = conversation-owned */
  int background;
  pangu_slice input_json; /* Valid JSON value; empty = "{}" */
} pg_durable_task_create_options;

pg_durable_status pg_durable_task_create(pg_durable *d,
                                         const pg_durable_task_create_options *o,
                                         uint64_t *task_id);
/* Same creation and ownership contract as task_create. The default inherits
 * abandonment for children created by a non-replayable tool. ABANDON marks
 * live tasks and ordinary descendants for cleanup on the first scheduling
 * pass after reopen, before any handler runs. Missing definitions wait for
 * registration unless explicitly cancelled. RESUME overrides inheritance.
 * Options and slices are borrowed until return, stored input is copied. */
typedef enum {
  PG_RESTART_INHERIT, PG_RESTART_RESUME, PG_RESTART_ABANDON
} pg_task_restart_policy;
pg_durable_status pg_durable_task_create_with_policy(
    pg_durable *, const pg_durable_task_create_options *, pg_task_restart_policy,
    uint64_t *task_id);

/* Advance scheduler by one runnable step (returns progressed=1 if work ran). */
pg_durable_status pg_durable_step(pg_durable *d, int *progressed);
/* Drain scheduler until no runnable tasks remain (waiting on future timers or
 * parked/blocked tasks stop draining and return OK). */
pg_durable_status pg_durable_drain(pg_durable *d);
/* Wake sleeping tasks whose until_ms <= clock now. Returns count woken. */
pg_durable_status pg_durable_wake_timers(pg_durable *d, size_t *woken);
/* Earliest sleep_until_ms among live SLEEPING tasks, or 0 if none. */
uint64_t pg_durable_next_wake_ms(const pg_durable *d);

/* Cancellation & recovery controls (R04):
 * - cancel_task: marks task and owned non-background descendants abort_requested
 *   and transitions them through abort_phase -> CANCELLED.
 * - cancel_wait: wakes a WAITING task WITHOUT cancelling the target tasks it
 *   was waiting on! Transitions the waiter back to RUNNING with phase preserved
 *   and wait list cleared so the waiter decides how to proceed.
 * - task_retry: resets restarts=0 on a restart_limit-parked task so it runs. */
pg_durable_status pg_durable_cancel_task(pg_durable *d, uint64_t task_id,
                                         pangu_slice reason);
pg_durable_status pg_durable_cancel_wait(pg_durable *d, uint64_t waiter_task_id);
pg_durable_status pg_durable_task_retry(pg_durable *d, uint64_t task_id);

/* Task graph & inspection (R04/R06) */
size_t pg_durable_task_count(const pg_durable *d);
pg_durable_status pg_durable_task_at(const pg_durable *d, size_t index,
                                     pg_durable_task_info *out);
pg_durable_status pg_durable_task_get(const pg_durable *d, uint64_t task_id,
                                      pg_durable_task_info *out);

/* Runtime helpers callable inside a task's run_phase / abort_phase callback. */
pg_durable *pg_durable_runtime_owner(pg_durable_runtime *rt);
uint64_t pg_durable_runtime_task_id(const pg_durable_runtime *rt);
uint64_t pg_durable_runtime_now_ms(const pg_durable_runtime *rt);
pg_durable_status pg_durable_runtime_checkpoint(pg_durable_runtime *rt,
                                                pangu_slice phase,
                                                pangu_slice checkpoint_json);
pg_durable_status pg_durable_runtime_wait(pg_durable_runtime *rt,
                                          pangu_slice phase,
                                          pangu_slice checkpoint_json,
                                          const uint64_t *on_task_ids,
                                          size_t on_count,
                                          pg_task_join_policy policy);
pg_durable_status pg_durable_runtime_sleep(pg_durable_runtime *rt,
                                           pangu_slice phase,
                                           pangu_slice checkpoint_json,
                                           uint64_t until_ms);
pg_durable_status pg_durable_runtime_complete(pg_durable_runtime *rt,
                                              pangu_slice result_json);
pg_durable_status pg_durable_runtime_fail(pg_durable_runtime *rt,
                                          pangu_slice error_message);
pg_durable_status pg_durable_runtime_cancel(pg_durable_runtime *rt,
                                            pangu_slice reason);
pg_durable_status pg_durable_runtime_add_usage(pg_durable_runtime *rt,
                                               const pangu_usage *usage);

/* Concurrent nested calls, owner thread only inside the active tool's
 * execute callback. Do not reenter from pump, hooks or release. Start copies
 * UTF-8 key and call spans, checkpoints intent, then starts the operation
 * without pumping. Synchronous tools run inline. Duplicate outstanding keys
 * return BUSY. Async start/pump receive NULL Core as in Durable execute.
 * next pumps at most once, returning BUSY for progress, NOT_FOUND if empty,
 * or OK with one committed result in final-sink order (cache hits are ready
 * immediately). Key and message are borrowed until Durable destruction.
 * cancel drops one outstanding delivery by key. release cancels all remaining
 * operations. Both quiesce handles synchronously, preserving completed results.
 * Returning from execute also releases leftovers. Stop on pump errors. */
pg_durable_status pg_durable_nested_start(pg_durable *, uint64_t caller_task_id,
                                           pangu_slice key, const pangu_content *);
pg_durable_status pg_durable_nested_next(pg_durable *, uint64_t caller_task_id,
                                          pangu_slice *key, const pangu_message **);
pg_durable_status pg_durable_nested_cancel(pg_durable *, uint64_t caller_task_id,
                                            pangu_slice key);
pg_durable_status pg_durable_nested_release(pg_durable *, uint64_t caller_task_id);

/* Nested durable tool execution (Durable harness/tool.ts NestedCallDoc).
 * Callable from inside a running durable tool callback. Keyed by
 * (caller_task_id, key): if a prior attempt already settled this key, returns
 * the durable cached result without re-executing the nested tool.
 * A reused key must name the same tool with equal JSON arguments, otherwise
 * INVALID. Unfinished children resume from their recorded intent.
 * Owner thread, synchronous. key and call slices are borrowed for this call.
 * The result is one immutable message borrowed until durable close/destruction,
 * NULL on failure. No separate cancellation handle; replay uses task policy.
 * Snapshots written before rich results restore their original text only. */
pg_durable_status pg_durable_execute_nested_tool_result(
    pg_durable *d, uint64_t caller_task_id, pangu_slice key,
    const pangu_content *call, const pangu_message **out_result);
/* Compatibility projection of the first text block (empty if absent).
 * Caller frees *out_result_text via free(). */
pg_durable_status pg_durable_execute_nested_tool(
    pg_durable *d, uint64_t caller_task_id, pangu_slice key,
    const pangu_content *call, char **out_result_text, int *out_is_error);
/* Returns the currently executing tool task ID on the owner thread, or 0. */
uint64_t pg_durable_active_tool_task(const pg_durable *d);

/* Event subscriptions */
pg_durable_status pg_durable_subscribe(pg_durable *d, pg_durable_listener fn,
                                       void *ctx, uint64_t *sub_id);
pg_durable_status pg_durable_unsubscribe(pg_durable *d, uint64_t sub_id);

/* Host plugin service table & optional plugin factory (R03).
 * Installing pg_agent_durable_plugin() with pg_durable_options registers
 * PG_DURABLE_SERVICE ("pangu.durable") on the host scope and disposes cleanly
 * when the scope is torn down. */
typedef struct {
  uint32_t abi;
  size_t size;
  pg_durable_status (*submit)(pg_durable *, uint64_t,
                              const pg_durable_submission_draft *, uint64_t *);
  pg_durable_status (*submission_get)(const pg_durable *, uint64_t,
                                      pg_durable_submission_record *);
  pg_durable_status (*submission_abort)(pg_durable *, uint64_t,
                                        pg_durable_abort_result *);
  pg_durable_status (*set_execution)(pg_durable *, const pangu_loop_config *,
                                     const pg_durable_tool *, size_t,
                                     const pg_durable_tool_hooks *);
  pg_durable_status (*register_task)(pg_durable *, const pg_durable_task_def *);
  pg_durable_status (*unregister_task)(pg_durable *, pangu_slice);
  pg_durable_status (*task_create)(pg_durable *,
                                   const pg_durable_task_create_options *,
                                   uint64_t *);
  pg_durable_status (*step)(pg_durable *, int *);
  pg_durable_status (*drain)(pg_durable *);
  pg_durable_status (*wake_timers)(pg_durable *, size_t *);
  pg_durable_status (*cancel_task)(pg_durable *, uint64_t, pangu_slice);
  pg_durable_status (*cancel_wait)(pg_durable *, uint64_t);
  pg_durable_status (*task_retry)(pg_durable *, uint64_t);
  size_t (*task_count)(const pg_durable *);
  pg_durable_status (*task_at)(const pg_durable *, size_t,
                               pg_durable_task_info *);
  pg_durable_status (*task_get)(const pg_durable *, uint64_t,
                                pg_durable_task_info *);
  const pangu_core *(*messages)(const pg_durable *, uint64_t);
  pangu_usage (*usage)(const pg_durable *, uint64_t);
  pg_durable_status (*subscribe)(pg_durable *, pg_durable_listener, void *,
                                 uint64_t *);
  pg_durable_status (*unsubscribe)(pg_durable *, uint64_t);
  /* Optional ABI 1 tail, check size before access. */
  uint64_t (*active_tool_task)(const pg_durable *);
  pg_durable_status (*codemode_store)(const pg_durable *, uint64_t, pangu_slice *);
  pg_durable_status (*stage_codemode_store)(pg_durable *, uint64_t, pangu_slice);
  pg_durable_status (*read_tool_replay)(pg_durable *, uint64_t, pangu_slice *);
  pg_durable_status (*write_tool_replay)(pg_durable *, uint64_t, pangu_slice);
  pg_durable_status (*nested_start)(pg_durable *, uint64_t, pangu_slice,
                                    const pangu_content *);
  pg_durable_status (*nested_next)(pg_durable *, uint64_t, pangu_slice *,
                                   const pangu_message **);
  pg_durable_status (*nested_cancel)(pg_durable *, uint64_t, pangu_slice);
  pg_durable_status (*nested_release)(pg_durable *, uint64_t);
  pg_durable_status (*set_progress_policy)(pg_durable *, const pg_durable_progress_policy *);
  pg_durable_status (*poll_progress)(pg_durable *, int force);
  pg_durable_status (*set_output_schemas)(pg_durable *, const pangu_slice *,
                                          size_t, pg_durable_schema_check_fn);
  pg_durable_status (*set_telemetry)(pg_durable *, const pg_durable_telemetry *);
  pg_durable_status (*task_create_with_policy)(pg_durable *,
      const pg_durable_task_create_options *, pg_task_restart_policy, uint64_t *);
} pg_durable_service;

const pg_plugin *pg_agent_durable_plugin(void);
/* Install after the built-in Durable service as PG_APP_DRIVER (NULL/0 config).
 * Owner-thread synchronous. A persistent session and its task DB form a pair.
 * Reopen the same path and submit the same input or resume with no input after
 * interruption. The driver journals model and unsafe tool phases before
 * publishing a settled turn atomically to the session. A pending timer returns
 * BUSY until a later resume. Cancellation signals the active operation.
 * Memory sessions, memory task stores and unnamed sessions are rejected.
 * Session steering precedes generation and is checked after tool batches.
 * Follow-ups start a new generation after the previous one settles.
 * ONE/ALL selection is checkpointed; queue removal and the resulting history
 * commit together. Enqueue through the session on the owner thread. As in
 * Core, a caller-provided prepare_next_turn_update owns its own mailbox. */
const pg_plugin *pg_agent_durable_driver_plugin(void);

#ifdef __cplusplus
}
#endif
#endif
