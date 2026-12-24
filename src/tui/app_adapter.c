/* Terminal ABI adapter. No terminal layout is visible to the app runtime. */
#include <pangu/agent/app.h>
#include <pangu/tui/plugin.h>
#include <string.h>

typedef struct {
  pg_tui_history_sink sink;
  void *ctx;
  pangu_tui_status status;
} app_history;
static pg_session_status history_emit(void *ctx, pangu_slice text) {
  app_history *h = ctx;
  h->status = h->sink(h->ctx, text.data, text.len);
  return h->status == PANGU_TUI_OK ? PG_SESSION_OK : PG_SESSION_INVALID;
}
static pangu_tui_status view_history(void *ctx, pg_tui_history_sink sink, void *sink_ctx) {
  pg_agent_app *a = ctx;
  if (!sink) return PANGU_TUI_INVALID;
  app_history h = {.sink = sink, .ctx = sink_ctx, .status = PANGU_TUI_OK};
  pg_session_status z = pg_session_input_history(pg_agent_app_session(a), history_emit, &h);
  if (h.status != PANGU_TUI_OK) return h.status;
  return z == PG_SESSION_OK ? PANGU_TUI_OK : z == PG_SESSION_NOT_FOUND ? PANGU_TUI_UNSUPPORTED : z == PG_SESSION_NOMEM ? PANGU_TUI_NOMEM : PANGU_TUI_INVALID;
}

typedef struct {
  const pg_plugin *plugin;
  pg_tui_config cfg;
  pg_scope *scope;
  pg_lease *lease;
  const pg_tui_service *service;
} adapter;
static pg_status start(void *ctx) {
  adapter *a = ctx;
  pg_status rc = pg_service_acquire(a->scope, PG_NAME(PG_TUI_SERVICE), PG_TUI_ABI, &a->lease);
  if (rc != PG_OK) return rc;
  const pg_tui_service *t = pg_lease_table(a->lease);
  if (!t || t->size < offsetof(pg_tui_service, chat) || t->abi != PG_TUI_ABI ||
      !t->start || !t->run || !t->poll || !t->stop) {
    pg_lease_release(a->lease);
    a->lease = NULL;
    return PG_ABI;
  }
  a->service = t;
  return a->service->start(pg_lease_context(a->lease)) == PANGU_TUI_OK ? PG_OK : PG_FAILED;
}
static pg_status run(void *ctx) {
  adapter *a = ctx;
  return a->service->run(pg_lease_context(a->lease)) == PANGU_TUI_OK ? PG_OK : PG_FAILED;
}
static void poll_view(void *ctx) {
  adapter *a = ctx;
  if (a->lease) a->service->poll(pg_lease_context(a->lease));
}
static void stop(void *ctx) {
  adapter *a = ctx;
  if (!a->lease) return;
  a->service->stop(pg_lease_context(a->lease));
  pg_lease_release(a->lease);
  a->lease = NULL;
}
static pg_status install(pg_scope *scope, const void *input, size_t size) {
  if (!input || size != sizeof(pg_view_config)) return PG_ABI;
  const pg_view_config *view = input;
  adapter *a = (adapter *)view->config;
  const pg_view_actions *v = view->actions;
  pg_tui_actions actions = {.size=sizeof(actions), .run=v->run, .enqueue=v->enqueue,
      .reload_resources=v->reload_resources, .command=v->command,
      .switch_session=v->switch_session, .compact=v->compact, .input_history=view_history};
  pg_tui_config cfg = a->cfg;
  cfg.actions = &actions;
  cfg.actions_ctx = view->actions_ctx;
  pg_lease *occupied = NULL;
  pg_status rc = pg_service_acquire(scope, PG_NAME(PG_TUI_SERVICE), PG_TUI_ABI, &occupied);
  if (rc == PG_OK) { pg_lease_release(occupied); return PG_INVALID; }
  if (rc != PG_NOT_FOUND) return rc;
  rc = a->plugin->apply(scope, &cfg, sizeof(cfg));
  if (rc != PG_OK) return rc;
  a->scope = scope;
  static const pg_view_service api = {sizeof(api), start, run, poll_view, stop};
  return pg_service_register(scope, PG_NAME(PG_PRESENTATION_SERVICE),
                             PG_PRESENTATION_ABI, &api, a);
}
pg_status pg_agent_app_present(pg_agent_app *app, const pg_plugin *plugin,
                               const void *config, size_t size) {
  const size_t prefix = offsetof(pg_tui_config, actions);
  if (!app || !plugin || plugin->size < sizeof(*plugin) || !plugin->apply ||
      !config || size < prefix || (size > prefix && size < sizeof(pg_tui_config)))
    return PG_INVALID;
  adapter a = {.plugin=plugin};
  memcpy(&a.cfg, config, size < sizeof(a.cfg) ? size : sizeof(a.cfg));
  pg_plugin wrapper = *plugin;
  wrapper.apply = install;
  return pg_agent_app_present_view(app, &wrapper, &a, sizeof(a));
}
