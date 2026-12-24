#ifndef PG_AGENT_DURABLE_INTERNAL_H
#define PG_AGENT_DURABLE_INTERNAL_H
#include "internal.h"
#include <pangu/agent/durable.h>
#include <sqlite3.h>
#include <yyjson.h>

typedef struct {
  uint64_t id;
  uint64_t owner_task_id;
  size_t traced_entries;
  pangu_core *messages;
  char *codemode_store; /* committed private JSON, NULL means {} */
  uint64_t active_generation_id; /* 0 = idle */
  uint64_t *inbox_ids;           /* queued submission IDs in admission order */
  size_t inbox_count;
  size_t *steered;
  size_t steering_count;
  pangu_usage usage;
} pg_d_conv;

typedef struct {
  uint64_t id;
  uint64_t conversation_id;
  uint64_t trace_parent;
  char *request_id;
  size_t request_id_len;
  pg_durable_submission_status status;
  pg_durable_when_busy when_busy;
  int display_only;
  char *reason;
  size_t reason_len;
  uint64_t entry_id;
  uint64_t generation_task_id;
  pangu_core *message; /* single-message container for queued input */
} pg_d_sub;

typedef struct {
  uint64_t caller_task_id;
  char *key;
  size_t key_len;
  uint64_t child_task_id;
  int settled;
  pangu_core *result; /* owns one complete, immutable tool result */
} pg_d_nested;

typedef struct {
  uint64_t id;
  char *kind;
  size_t kind_len;
  uint32_t version;
  uint64_t conversation_id;
  uint64_t owner_task_id;
  int background;
  int abort_requested;
  int abandon_on_restart, restart_abort, needs_abandon;
  char *abort_reason;
  size_t abort_reason_len;
  uint32_t restarts;
  int in_flight_persisted; /* 1 when persisted while actively running -> crash increments restarts on reopen */
  pg_task_status status;
  pg_task_status pending_outcome; /* For PG_TASK_COMPLETING */
  int resumed, traced_active;
  uint64_t trace_parent;
  char *phase;
  size_t phase_len;
  uint64_t sleep_until_ms;
  pg_task_join_policy join_policy;
  uint64_t *waiting_on;
  size_t waiting_on_count;
  char *input_json;
  char *checkpoint_json;
  pangu_core *partial; /* published model or tool progress */
  pangu_core *pending; /* owned until publication or settlement */
  uint64_t publish_at;
  int paced, partial_truncated, pending_truncated;
  char *tool_replay_json; /* private VM snapshot and ordered observations */
  char *result_json;
  char *error_message;
  pangu_usage usage;
  uint64_t *owned_convs_cache;
  size_t owned_convs_count;
} pg_d_task;

typedef struct {
  char *name;
  size_t name_len;
  pg_durable_task_def def;
  char *initial_checkpoint;
} pg_d_reg_task;

typedef struct {
  uint64_t id;
  pg_durable_listener fn;
  void *ctx;
} pg_d_listener;

struct pg_durable_runtime {
  pg_durable *d;
  uint64_t task_id;
  pangu_core *running;
  int transitioned;
  int tool_cancelled, unsafe_caller;
  struct nested_op *pending, *starting;
  uint64_t completion_seq;
  int pumping;
  char *store_draft; /* execute stack only, never checkpointed */
};

typedef struct pg_d_span {
  struct pg_d_span *previous;
  uint64_t started;
  pg_durable_record record;
  char *label;
} pg_d_span;
void pg_d_trace(pg_durable *, pg_durable_record);
void pg_d_begin(pg_durable *, pg_d_span *, pg_d_task *, uint64_t, int);
void pg_d_end(pg_durable *, pg_d_span *, pg_durable_status);
void pg_d_entries(pg_durable *);
void pg_d_active_metrics(pg_durable *, int closing);
struct pg_durable {
  pg_durable_telemetry telemetry;
  pg_d_span *span;

  char *path;
  pg_durable_backend backend;
  int readonly, closed, dispatching, stepping, pending_abandon;
  pg_durable_status failure;
  sqlite3 *db;
  uint64_t seq;
  pg_durable_progress_policy progress;
  uint64_t persist_at;
  int dirty_progress;
  uint64_t next_conv_id, next_sub_id, next_task_id, next_listener_id;
  uint32_t restart_limit;
  uint32_t max_model_retries;
  uint64_t retry_base_delay_ms;
  pg_durable_clock_fn clock;
  void *clock_ctx;
  pg_durable_report_fn report;
  void *report_ctx;
  pg_durable_boundary_fn on_boundary;
  void *on_boundary_ctx;
  char *last_snapshot;
  size_t last_snapshot_len;

  pg_d_conv *convs;
  size_t conv_count;
  pg_d_sub *subs;
  size_t sub_count;
  pg_d_task *tasks;
  size_t task_count;
  pg_d_nested *nested;
  size_t nested_count;

  pg_d_reg_task *defs;
  size_t def_count;

  pg_d_listener *listeners;
  size_t listener_count;

  /* Borrowed execution configuration for built-in pi.generation & pi.tool */
  uint64_t driver_conversation;
  pangu_session *driver_session;
  size_t driver_initial_steering;
  int has_loop_cfg;
  pangu_loop_config loop_cfg;
  const pg_durable_tool *tools;
  size_t tool_count;
  const pangu_slice *output_schemas;
  pg_durable_schema_check_fn check_output;
  int has_hooks;
  pg_durable_tool_hooks hooks;
  pg_durable_runtime *active_tool;
  pg_durable_runtime *active_model;
};

int pg_d_is_native(const void *);
char *pg_d_strdup(const char *s, size_t n);
void pg_d_add_usage(pangu_usage *dst, const pangu_usage *src);
uint64_t pg_d_now(const pg_durable *d);
void pg_d_emit(pg_durable *d, pg_durable_event ev);
void pg_d_report(pg_durable *d, pg_durable_report_kind kind, uint64_t task_id,
                 const char *source, const char *msg);
void pg_d_boundary(pg_durable *d, pg_durable_boundary b, uint64_t id);

pg_d_conv *pg_d_find_conv(const pg_durable *d, uint64_t id);
pg_d_sub *pg_d_find_sub(const pg_durable *d, uint64_t id);
pg_d_task *pg_d_find_task(const pg_durable *d, uint64_t id);
pg_d_reg_task *pg_d_find_def(const pg_durable *d, pangu_slice name);
int pg_d_task_is_terminal(pg_task_status s);
pg_task_blocked_reason pg_d_blocked_reason(const pg_durable *d,
                                           const pg_d_task *t);
void pg_d_free_conv(pg_d_conv *c);
void pg_d_free_sub(pg_d_sub *s);
void pg_d_free_task(pg_d_task *t);
pg_durable_status pg_d_create_indexed_task(pg_durable *,
    const pg_durable_task_create_options *, pangu_slice nested_key, pg_task_restart_policy, uint64_t *);
void pg_d_free_nested(pg_d_nested *n);

pg_durable_status pg_d_commit_tool_store(pg_durable_runtime *, pangu_slice receipt);

/* Persistence (durable_store.c) */
pg_durable_status pg_d_store_open(pg_durable *d, int create,
                                  pangu_slice memory_snapshot);
pg_durable_status pg_d_store_persist(pg_durable *d);
void pg_d_clear_progress(pg_d_task *t);
pg_durable_status pg_d_progress(pg_durable *, uint64_t, const pangu_message *);
pg_durable_status pg_d_convert_partial(pg_durable *, pg_d_task *);
pangu_status pg_d_copy_bounded(pangu_core *, const pangu_message *, int *);
pg_durable_status pg_d_store_encode(const pg_durable *d, char **out,
                                    size_t *len);

/* Built-in tasks & execution (durable_exec.c) */
pg_durable_status pg_d_register_builtins(pg_durable *d);
pg_durable_status pg_d_start_generation_for_conv(pg_durable *d,
                                                 pg_d_conv *conv);
pg_durable_status pg_d_settle_conv_submissions(pg_durable *d, uint64_t conv_id,
                                               uint64_t gen_task_id,
                                               pg_durable_submission_status st,
                                               const char *reason);

#endif
