#ifndef PANGU_AGENT_RUNTIME_H
#define PANGU_AGENT_RUNTIME_H
/* R06 Unified runtime extension registry & product operations for pg_agent_app.
 * Connects prompt sections, tool hooks/wrappers, user slash commands, approval
 * replies, tool display data, task definitions, reload, and task observation
 * through scope-owned registrations so plugin unload/reload cleans up every
 * side effect automatically while preserving committed session state.
 *
 * Threading & ownership:
 * - Owner-thread only, matching pg_agent_app / pg_host.
 * - Registration APIs copy name/key/description/static content strings;
 *   callback contexts must outlive their registering pg_scope.
 * - Disposing the registering pg_scope automatically revokes all sections,
 *   hooks, commands, and task definitions contributed by that scope. */
#include <pangu/agent/app.h>
#include <pangu/agent/durable.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PG_AGENT_RUNTIME_SERVICE "pangu.agent.runtime"
#define PG_AGENT_RUNTIME_ABI 1u

/* Prompt section contributed by a plugin or host scope.
 * Rendered in ascending (priority, registration_order) into each run's
 * system prompt. If render != NULL, it allocates a UTF-8 buffer via malloc()
 * (caller frees); otherwise static content is used. */
typedef struct {
  pangu_slice key;
  int priority;
  pangu_slice content;
  pg_status (*render)(void *ctx, pangu_session *session, char **out_text,
                      size_t *out_len);
  void *ctx;
} pg_prompt_section;

/* Tool wrapper / lifecycle hook contributed by a plugin or host scope.
 * before_tool runs in registration order before tool execution (may rewrite
 * arguments JSON via malloc'd *out_args_json or block via malloc'd
 * *out_block_reason). after_tool runs in registration order after tool
 * execution (may replace text via malloc'd *out_text, details via malloc'd
 * *out_details_json, or flip *io_is_error). */
typedef struct {
  pangu_slice name;
  pg_status (*before_tool)(void *ctx, const pangu_content *call,
                           pangu_slice args_json, char **out_args_json,
                           char **out_block_reason);
  pg_status (*after_tool)(void *ctx, const pangu_content *call,
                          const pangu_message *result, char **out_text,
                          char **out_details_json, int *io_is_error);
  void *ctx;
} pg_runtime_tool_hook;

/* Unified tool display record emitted for TUI & external API observation. */
typedef struct {
  pangu_slice call_id;
  pangu_slice tool_name;
  pangu_slice summary;
  pangu_slice details_json;
  int completed;
  int is_error;
  uint64_t duration_ms;
} pg_tool_display;

typedef void (*pg_tool_display_fn)(void *ctx, const pg_tool_display *display);

/* Unified user slash command (/name args...). */
typedef enum {
  PG_CMD_OK,
  PG_CMD_NOT_COMMAND,
  PG_CMD_NOT_FOUND,
  PG_CMD_INVALID,
  PG_CMD_BUSY,
  PG_CMD_FAILED
} pg_command_status;

typedef struct {
  pg_command_status status;
  char *output; /* Optional owned UTF-8 message; free via pg_command_result_free */
  size_t output_len;
} pg_command_result;

typedef pg_command_status (*pg_user_command_fn)(void *ctx, pg_agent_app *app,
                                                pangu_slice args,
                                                char **out_text,
                                                size_t *out_len);

typedef struct {
  pangu_slice name;        /* Without leading '/', e.g. "status" */
  pangu_slice description; /* Short help text for TUI/API discovery */
  pg_user_command_fn run;
  void *ctx;
} pg_user_command;

/* Optional ABI 1 tail for native extensions. Check size before accessing
 * register_command. Hold the runtime lease during registration and pass the
 * contributing plugin scope. Names and descriptions are copied. The owner
 * thread calls run synchronously with borrowed args and app. Return output
 * allocated with malloc and its byte count, or NULL/0. Keep code and ctx
 * alive until scope disposal, never dispose the scope inside run. */
typedef struct {
  uint32_t abi;
  size_t size;
  pg_status (*register_command)(pg_scope *, const pg_user_command *);
} pg_agent_runtime_service;

typedef struct {
  pangu_slice name;
  pangu_slice description;
  int builtin;
} pg_user_command_info;

/* Scope-owned registrations (automatically revoked on pg_scope_dispose). */
pg_status pg_agent_register_prompt_section(pg_scope *scope,
                                           const pg_prompt_section *section);
pg_status pg_agent_register_tool_hook(pg_scope *scope,
                                      const pg_runtime_tool_hook *hook);
pg_status pg_agent_register_command(pg_scope *scope,
                                    const pg_user_command *command);
pg_status pg_agent_register_task_def(pg_scope *scope,
                                     const pg_durable_task_def *def);
pg_status pg_agent_register_tool_display(pg_scope *scope, pg_tool_display_fn fn,
                                         void *ctx);

/* Unified command execution & discovery (TUI + CLI + external API). */
pg_command_status pg_agent_app_execute_command(pg_agent_app *app,
                                               pangu_slice input,
                                               const pangu_loop_config *loop,
                                               pg_command_result *out);
void pg_command_result_free(pg_command_result *res);
size_t pg_agent_app_command_count(const pg_agent_app *app);
pg_status pg_agent_app_command_at(const pg_agent_app *app, size_t index,
                                  pg_user_command_info *out);

/* Unified task observation (queries installed pangu.durable service if present;
 * invokes sink once per task in order and returns OK with 0 calls if no durable
 * driver is installed). */
typedef pg_status (*pg_task_observe_fn)(void *ctx,
                                        const pg_durable_task_info *task);
pg_status pg_agent_app_observe_tasks(pg_agent_app *app, pg_task_observe_fn sink,
                                     void *ctx);

/* Render all registered prompt sections into one allocated UTF-8 string
 * (caller frees). Returns empty string (NULL, 0) if no sections registered. */
pg_status pg_agent_app_render_prompt_sections(pg_agent_app *app, char **out,
                                              size_t *out_len);

#ifdef __cplusplus
}
#endif
#endif
