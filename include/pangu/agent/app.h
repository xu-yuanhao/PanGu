#ifndef PANGU_AGENT_APP_H
#define PANGU_AGENT_APP_H
#include <pangu/agent/plugin.h>
#include <pangu/services/composition.h>
#include <pangu/services/dynamic.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct pg_agent_app pg_agent_app;
/* Owner thread, between runs. Persist a branch through the selected storage
 * service and close its handle before returning. Source remains active.
 * Options and optional diagnostic borrowed for this synchronous call. */
pg_session_status pg_agent_app_fork(pg_agent_app *, const pg_session_fork_options *,
                                    pg_session_diagnostic *);
/* App owns host, installed scopes and leases. Additional model/tool plugins
 * are installed on root before the session plugin; presentation installs after
 * it. Descriptors/configs remain alive through open return; each plugin defines
 * retention of its own config. Open failure tears down in reverse order. Close
 * is called on owner thread after run, unsubscribes presentation before
 * releasing session and host. */
typedef struct {
  const pg_plugin *plugin;
  const void *config;
  size_t config_size;
} pg_app_plugin;
pg_status pg_agent_app_open(const pg_session_options *, const pg_app_plugin *,
                            size_t, pg_agent_app **);
/* Populate the three standard slots on the caller thread without allocation.
 * out and options must be non-null. Storage borrows options->backend through
 * install. Replace slots by index before passing them to open_composed. */
enum { PG_APP_DRIVER, PG_APP_STORAGE, PG_APP_COMPACTION, PG_APP_DEFAULT_COUNT };
pg_status pg_agent_app_defaults(const pg_session_options *, pg_component *out);
/* Extended product defaults, writing exactly PG_APP_DEFAULT_COUNT_V2 slots.
 * The original helper writes only three. Explicit compositions without a
 * classifier keep numeric-only recovery. Ownership follows the original helper. */
enum { PG_APP_CLASSIFIER = PG_APP_DEFAULT_COUNT, PG_APP_DEFAULT_COUNT_V2 };
pg_status pg_agent_app_defaults_v2(const pg_session_options *, pg_component *out);
/* Explicit composition requires PG_DRIVER_SERVICE and PG_STORAGE_SERVICE.
 * Missing PG_COMPACTION_SERVICE disables compaction. No implicit
 * fallback. Components, count and failed_index follow composition.h. Session
 * creation errors leave failed_index at SIZE_MAX. Same lifetime as app_open. */
pg_status pg_agent_app_open_composed(const pg_session_options *,
    const pg_component *, size_t count, size_t *failed_index, pg_agent_app **);
/* Owner thread while idle. Empty path reopens current persistent session.
 * Borrow path for call only. Failure leaves the current session installed. */
pg_status pg_agent_app_switch(pg_agent_app *, pangu_slice path, int create);
pangu_session *
pg_agent_app_session(pg_agent_app *); /* borrowed until TUI session switch or close */
pg_scope *
pg_agent_app_scope(pg_agent_app *); /* install/query optional capabilities */
/* Explicit trusted local native code, owner thread while idle only. Path/cwd
 * and config follow dynamic.h; no discovery, persistence or trust inference.
 * NULL/0 config requires a plugin that accepts it. Successful scope belongs
 * to app until close; registrations use normal host replacement semantics
 * (including pangu.tools, not implicit tool-array concatenation). Run acquires
 * the current provider/tools and holds leases until return. Close after run
 * releases leases before scope cleanup/dlclose. Failure rolls back this load,
 * preserving earlier installed plugins. PG_FAILED means app is busy.
 * Diagnostic is optional and copied; input slices borrowed through return. */
pg_status pg_agent_app_load_plugin(pg_agent_app *, pg_name cwd, pg_name path,
                                   const void *config, size_t config_size,
                                   pg_dynamic_diagnostic *);
/* Missing explicit provider is resolved from pangu.model. A NULL tools pointer
 * with zero count selects optional pangu.tools; a non-NULL empty array disables
 * automatic tools. Both service leases live through each actual request return.
 * When built with resource support, absent caller get_api_key selects optional
 * pangu.credentials ABI1. The explicit callback (with unchanged config.ctx)
 * takes precedence, including its empty result; credentials are not then read.
 * Otherwise the service is called with the current length-delimited provider
 * on each Core request, including tool continuations and summaries. NOT_FOUND
 * or an empty key preserves Core config.api_key fallback; other errors stop
 * that request with a generic error, without persisting credential details.
 * Service malloc output is copied into Core's request key, wiped then freed
 * before resolver return. Core wipes its copy after the request. Credentials
 * lease and resources snapshot remain held through synchronous run/compact;
 * callbacks run on that calling thread, including presentation actions. Nested
 * app calls on that thread restore the previous resolver binding. No caller
 * ctx, provider request_ctx, hook, or cancellation owner is replaced. Builds
 * without resource support keep caller/Core credential behavior unchanged.
 * Optional pangu.context_classifier ABI1 (recovery.h) is resolved per run and
 * held through recovery/summary/continuation. Explicit session classifier wins.
 * With PanGu::overflow selected, the execution plugin owns the default Core
 * classifier lifetime; without it recovery supports numeric usage/LENGTH only.
 * Classifier failures stop recovery instead of becoming a non-match.
 * Model protocol declarations must match this same tool set; providers with
 * an explicit config.tools (e.g. DeepSeek) are configured by the composition.
 */
/* Explicit deployment composition, owner thread while idle (also presentation
 * idle). Disabled by default to preserve the existing unguarded composition.
 * ASK gates every selected tool through durable session asked/decided then
 * pangu.approval ABI1; NEVER durably rejects without consulting providers.
 * Includes explicit loop tools, resolved pangu.tools and every committed
 * prepare_request_update/prepare_next_turn_update TOOLS replacement (including
 * empty sets). Core retains its preparation transaction/declaration ordering.
 * Caller callback/provider contexts are unchanged; tool contexts remain borrowed
 * through run return. App holds each wrapper generation and copied declarations
 * through run return, including failure, cancellation and agent_end callbacks.
 * Policy is
 * process-local: reopen must configure it again; audit grants never replay.
 * No callbacks/context retained by this setter. Providers register on app scope
 * and follow services/approval.h revoke/quiesce/lease/dispose lifetime. A UI
 * answerer may pump owner-thread input, reply via provider id and cancel the
 * session; it must return before its scope is disposed. Session audit ids and
 * provider reply ids are separate namespaces. Busy changes fail unchanged. */
typedef enum { PG_APP_APPROVAL_DISABLED, PG_APP_APPROVAL_ASK,
               PG_APP_APPROVAL_NEVER } pg_app_approval_policy;
pg_status pg_agent_app_set_approval(pg_agent_app *, pg_app_approval_policy);
/* Optional owner-thread publication hook for default tools. Install while
 * idle; ctx borrowed through app close. Before a model request, publish a
 * replacement pangu.tools and return 1, or leave it unchanged and return 0.
 * Do not dispose prior scopes here. drained runs after run leases release.
 * Explicit tool selections and caller request preparation take precedence. */
pg_status pg_agent_app_set_tool_refresh(pg_agent_app *, void *ctx,
    int (*refresh)(void *, pangu_core *), void (*drained)(void *));
/* Optional Code Mode composition. The host supplies pg_codemode_plugin so
 * embedders without QuickJS need no plugin link. Set once on the idle app.
 * Config copied, plugin, callback contexts and callbacks borrowed until close.
 * Callbacks run synchronously on the owner thread. Names borrowed for the
 * callback only. poll may pump input and return CANCELLED. Only registered,
 * selected tools can be called. Deferred tools become direct on this branch
 * after successful tool_search. Hidden tools are excluded even from scripts.
 * Resource defaultTools can additionally select codemode and tool_search. */
typedef enum {
  PG_EXPOSE_DEFAULT, PG_EXPOSE_DIRECT, PG_EXPOSE_CODEMODE,
  PG_EXPOSE_DEFERRED, PG_EXPOSE_HIDDEN
} pg_tool_exposure;
enum { PG_APP_CODEMODE = 1, PG_APP_TOOL_SEARCH = 2, PG_APP_CODEMODE_ONLY = 4 };
typedef struct {
  const pg_plugin *plugin;
  unsigned flags;
  pg_tool_exposure (*exposure)(void *, pangu_slice);
  void *exposure_ctx;
  pangu_status (*poll)(void *, pangu_core *);
  void *poll_ctx;
} pg_app_codemode;
pg_status pg_agent_app_set_codemode(pg_agent_app *, const pg_app_codemode *);
/* Same owner-thread contract. Set plugin to NULL. Nonempty cwd and path are
 * borrowed until close. The trusted library receives pg_codemode_config on
 * first use per session. A load or service failure aborts that run. */
pg_status pg_agent_app_set_native_codemode(pg_agent_app *, const pg_app_codemode *,
                                           pg_name cwd, pg_name path);

pg_session_status pg_agent_app_run(pg_agent_app *, const pangu_message *,
                                   size_t, const pangu_loop_config *);
/* Enqueue copies/expands USER text with the active run's resource snapshot
 * (or current snapshot while idle), then uses the same durable session mailbox.
 * May be called by same-thread run/provider/listener callbacks; no reload
 * occurs. Inputs are borrowed through return. Roles, persistence and errors
 * follow pg_session_enqueue. Non-text content and message metadata are
 * preserved. */
pg_session_status pg_agent_app_enqueue(pg_agent_app *, pangu_queue_kind,
                                       const pangu_message *);
pg_session_status pg_agent_app_compact(pg_agent_app *,
                                       size_t keep_recent_tokens,
                                       const pangu_loop_config *);
/* Retry the last turn through app's model/tools/resources/approval resolution. */
pg_session_status pg_agent_app_retry(pg_agent_app *,
                                     const pangu_loop_config *);
#define PG_PRESENTATION_SERVICE "pangu.presentation"
#define PG_PRESENTATION_ABI 1u
typedef pg_status (*pg_view_output)(void *, pangu_slice);
/* Owner thread, borrowed inputs through synchronous return. Use these actions
 * during run only. enqueue may also run during poll. A successful switch
 * stages the new session: return PG_OK from run to adopt it after cleanup,
 * or an error to discard it. command returns PG_NOT_FOUND for unknown input. */
typedef struct {
  size_t size;
  pg_session_status (*run)(void *, const pangu_message *, size_t, const pangu_loop_config *);
  pg_session_status (*enqueue)(void *, pangu_queue_kind, const pangu_message *);
  pg_status (*reload_resources)(void *);
  pg_session_status (*compact)(void *, size_t, const pangu_loop_config *);
  pg_status (*command)(void *, pangu_slice, const pangu_loop_config *, pg_view_output, void *);
  pg_status (*switch_session)(void *, pangu_slice, int);
} pg_view_actions;
/* The plugin receives this structure during apply. All referenced values
 * remain valid until scope cleanup. Subscribe to committed/live events and
 * read original input history via session, cancel with pg_session_cancel.
 * Register a scoped PG_APPROVAL_SERVICE for interactive approval if needed.
 * Unsubscribe and release resources during stop or scope cleanup. */
typedef struct {
  const pg_view_actions *actions;
  void *actions_ctx;
  pangu_session *session;
  const void *config;
  size_t config_size;
} pg_view_config;
typedef struct {
  size_t size;
  pg_status (*start)(void *);
  pg_status (*run)(void *);
  void (*poll)(void *);
  void (*stop)(void *);
} pg_view_service;
/* Installs a plugin providing PG_PRESENTATION_SERVICE ABI1. Owner thread only.
 * Borrow plugin and config bytes (NULL allowed for size zero) through return.
 * One stop per attempted start, even on failure. No nested present or close.
 * A switch reinstalls the plugin with fresh session state and the same config.
 * Provider progress pumps pg_agent_app_poll on this thread for cancellation. */
pg_status pg_agent_app_present_view(pg_agent_app *, const pg_plugin *,
                                    const void *, size_t);
/* Explicit trusted native library, never project discovery. Same synchronous
 * contract as present_view. UTF-8 paths, lengths and optional loader diagnostic
 * follow dynamic.h. Reloads the same library on session switch; no fallback.
 * The CLI passes a borrowed pangu_loop_config as pg_view_config.config.
 * Static-only hosts return PG_NOT_FOUND. */
pg_status pg_agent_app_present_native(pg_agent_app *, pg_name cwd, pg_name path,
                                      const void *config, size_t size,
                                      pg_dynamic_diagnostic *);
/* Legacy terminal adapter (PG_NOT_FOUND when built without TUI).
 * Install a presentation plugin after session creation. Config ABI is owned by
 * that plugin. Service must provide pangu.tui ABI1; starts, runs, stops and
 * disposes before return. Config and loop contexts live through return.
 * The pg_tui_config legacy prefix ending before actions is accepted, as are
 * complete/current or larger future configs; truncated tails are INVALID.
 * App supplies execution actions and keeps UI lifetime separate from requests:
 * external run/compact, close and nested present remain blocked until disposal;
 * action run/compact resolve fresh services/resources each time, while enqueue
 * may run synchronously from a provider poll using the active snapshot.
 * A successful file switch restarts presentation after disposing the old UI.
 * Session pointers and subscriptions must be reacquired after switching.
 * poll is callable only by a provider on the same run thread, never UI reader.
 */
pg_status pg_agent_app_present(pg_agent_app *, const pg_plugin *, const void *,
                               size_t);
/* Optional pangu.resources ABI1 is consumed for each run: unset model identity
 * and OFF thinking use settings defaults; system prompt replaces SYSTEM
 * messages in the provider-only request view, and USER text skill/template
 * expansion is committed as input. Resources require request/request_events (or
 * a model service), not raw-state legacy model. Snapshot and leases live
 * through run return. ctx, provider ctx and all caller hooks retain their
 * original meaning. Configure providers consistently with defaultProvider; this
 * does not install a provider or switch network protocols. A new run takes a
 * fresh snapshot. These owner-thread operations run on the caller thread;
 * reload is allowed while presentation is idle, but fails during actual
 * run/compact and leaves the service snapshot unchanged on service
 * reload failure. expand returns malloc UTF-8 bytes plus length; caller free()s
 * output. expand is also allowed in same-thread run callbacks and uses the
 * active snapshot. Without a resource service expansion copies input and reload
 * returns NOT_FOUND.
 */
pg_status pg_agent_app_reload_resources(pg_agent_app *);
pg_status pg_agent_app_expand(pg_agent_app *, pangu_slice input, char **output,
                              size_t *length);
void pg_agent_app_poll(void *, pangu_core *);
void pg_agent_app_close(
    pg_agent_app *); /* ignored during run or presentation; stop/settle first */
#ifdef __cplusplus
}
#endif
#endif
