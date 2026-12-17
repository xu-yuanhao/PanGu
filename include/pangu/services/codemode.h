#ifndef PANGU_SERVICES_CODEMODE_H
#define PANGU_SERVICES_CODEMODE_H
#include <pangu/services/tools.h>
#include <pangu/services/inference.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_CODEMODE_TOOLS "pangu.tools.codemode"
/* Optional model globals. Borrow immutable service tables and their contexts
 * under leases for the entire plugin lifetime. available checks configured
 * auth synchronously on the caller thread, without exposing credentials.
 * Absent available means no authenticated entries. poll must observe the
 * enclosing cancellation in Durable mode where owner is NULL. */
typedef struct {
  const pg_model_catalog_service *chat;
  void *chat_ctx;
  const pg_inference_service *inference;
  void *inference_ctx;
  void *ctx;
  int (*available)(void *,const pangu_model_config *);
  pangu_status (*poll)(void *,pangu_core *);
} pg_codemode_models;
/* Fill two caller-owned internal tools for the nested loop and Durable
 * registry only. Do not advertise them to the model. models and leases must
 * outlive both tools. Returns INVALID for missing inference or output. */
pangu_status pg_codemode_model_tools(const pg_codemode_models *models,pangu_tool out[2]);
/* Optional QuickJS plugin. ABI 1 pg_tools_service under PG_CODEMODE_TOOLS.
 * Install before aggregating with the model's direct tools. Calls are
 * sequential on the Core owner thread. Hold the service lease through return.
 * Configuration copied, loop, ctx, tools and hook contexts borrowed through
 * disposal. Only loop->tools are callable, excluding codemode and tool_search.
 * Supply the same before/after hooks as the enclosing run. No OS modules.
 * Each execution gets a fresh VM and a snapshot of this scope's small store.
 * Use a separate scope per conversation. VM limits default to 64 MiB and
 * 30 seconds. Long synchronous host calls must observe Core cancellation.
 * poll returns CANCELLED to interrupt JS. Other failures propagate.
 * Durable supplies a NULL Core to callbacks. Use poll for its cancellation.
 * nested replaces Core dispatch for Durable. key is cN in script call order.
 * Submit one borrowed final TOOL_RESULT to sink before returning OK.
 * All strings are UTF-8 byte spans. No callback may retain inputs, dispose
 * the scope, or reenter this plugin. Tool errors are returned to the script
 * as rejections. Store changes commit only on successful tool completion.
 * When activate is supplied, tool_search ranks only tools for which deferred
 * returns true. activate receives the ordered names to expose on the next
 * request. The host owns branch persistence and declaration updates. */
typedef struct {
  const pangu_loop_config *loop;
  void *ctx;
  size_t memory_bytes;
  uint32_t timeout_ms;
  pangu_status (*poll)(void *,pangu_core *);
  pangu_status (*nested)(void *,pangu_core *,pangu_slice key,const pangu_content *,
                         pangu_tool_sink,void *);
  int (*deferred)(void *,pangu_slice);
  pangu_status (*activate)(void *,pangu_core *,const pangu_slice *,size_t);
  /* Optional pair, synchronous on the tool thread. read_store returns the
   * current conversation's private JSON object (keys to JSON-encoded strings)
   * borrowed until copied into the VM before script execution. stage_store
   * must copy its slice before return and commit only with the successful
   * tool result. Return CANCELLED to abort. Neither callback exposes values
   * to the model. Without both callbacks the plugin uses its local store. */
  pangu_status (*read_store)(void *,pangu_slice *snapshot);
  pangu_status (*stage_store)(void *,pangu_slice snapshot);
  /* Optional synchronous output writer on the tool thread. Inputs borrowed
   * for this call: fixed basename, raw image bytes or UTF-8 output.txt.
   * Use a private per-run directory and replace files on replay. Return a
   * UTF-8 display path valid until the next callback or tool return.
   * An empty path reports a write failure without losing the tool result.
   * Cancellation is checked through poll before and after the write. */
  pangu_slice (*write_output)(void *,pangu_slice name,pangu_slice bytes);
  const pg_codemode_models *models; /* borrowed, paired with nested model tools */
  /* Optional synchronous pair on the tool thread for Durable execution.
   * Read the active task's private UTF-8 JSON journal (empty on first run),
   * borrowed until copied into JS. Write copies and commits the full journal
   * before returning OK. Errors including cancellation stop nested dispatch. */
  pangu_status (*read_replay)(void *,pangu_slice *);
  pangu_status (*write_replay)(void *,pangu_slice);
  /* Optional concurrent alternative to nested. Supply all three, on the
   * execution thread. start copies key and call before returning. next
   * returns BUSY for progress or OK with one final result and key borrowed
   * until the next callback. release quiesces all unfinished calls on every
   * exit following a start attempt, before the outer sink runs. */
  pangu_status (*nested_start)(void *,pangu_slice,const pangu_content *);
  pangu_status (*nested_next)(void *,pangu_slice *,const pangu_message **);
  pangu_status (*nested_release)(void *);
} pg_codemode_config;
extern const pg_plugin pg_codemode_plugin;
#ifdef __cplusplus
}
#endif
#endif
