#include <pangu/agent/app.h>
#include <pangu/agent/storage.h>
#include <pangu/agent/compaction.h>
#include "../core/sampling.h"
#include <pangu/agent/recovery.h>
#include <pangu/agent/tree.h>
#include <pangu/agent/approval.h>
#include "model_internal.h"
#include "runtime_internal.h"
#ifdef PANGU_AGENT_CODEMODE
#include "codemode_internal.h"
#endif
#include <pangu/services/approval.h>
#include <pangu/services/model.h>
#include <pangu/services/tools.h>
#include <pangu/services/virtual.h>
#include <stdlib.h>
#include <string.h>
#ifdef PANGU_AGENT_RESOURCES
#include "resources_internal.h"
#endif
#define SESSION_SLOT(a, slot) ((a)->service->size >= offsetof(pg_session_service, slot) + sizeof((a)->service->slot) && (a)->service->slot)
struct pg_agent_app {
  pg_scope *session_scope, *pending_scope;
  pg_lease *pending;
  char *path, *pending_path;
  pg_session_backend backend;
  int readonly;
  pg_host *host;
  pg_composition *composition;
  pg_agent_runtime *runtime;
  pg_app_approval_policy approval;
  int (*refresh)(void *, pangu_core *);
  void (*drained)(void *);
  void *refresh_ctx;
#ifdef PANGU_AGENT_CODEMODE
  pg_code_session *code;
#endif
  pg_lease *session;
  const pg_session_service *service;
  int running, presenting, actions_enabled;
#ifdef PANGU_AGENT_RESOURCES
  pg_agent_resources_run *active_resources;
#endif
  pg_lease *presentation;
  const pg_view_service *view;
};
static int slice_equal(pangu_slice a, pangu_slice b) {
  return a.len == b.len &&
         (!a.len || (a.data && b.data && !memcmp(a.data, b.data, a.len)));
}
static const pangu_slice virtual_api = {
    PG_VIRTUAL_MODEL_API, sizeof(PG_VIRTUAL_MODEL_API) - 1};
static pg_session_model resolve_branch_model(void *root, pg_session_model selected,
                                             pg_session_model response) {
  if (!selected.api.len && slice_equal(selected.provider, response.provider) &&
      slice_equal(selected.model_id, response.model_id))
    return selected;
  /* Recheck the current publication on each read. A router may survive the
   * removal of one model, and an extension may register again after open. */
  pg_lease *lease = NULL;
  if (pg_service_acquire(root, PG_NAME(PG_MODEL_CATALOG_SERVICE), 1, &lease) != PG_OK)
    return selected;
  const pg_model_catalog_service *cat = pg_lease_table(lease);
  void *ctx = pg_lease_context(lease);
  if (cat && cat->find) {
    const pg_model_entry *current = cat->find(ctx, selected.provider, selected.model_id);
    if (!current || (selected.api.len && !slice_equal(current->model.api, virtual_api))) {
      const pg_model_entry *target = cat->find(ctx, response.provider, response.model_id);
      if (target && !slice_equal(target->model.api, virtual_api)) {
        selected = response;
        /* Let apply_catalog_defaults copy a changed API under its own lease. */
        if (!slice_equal(response.api, target->model.api))
          selected.api = (pangu_slice){0};
      }
    }
  }
  pg_lease_release(lease);
  return selected;
}
pg_status pg_agent_app_defaults(const pg_session_options *options, pg_component *items) {
  if (!options || !items) return PG_INVALID;
  items[PG_APP_DRIVER] = (pg_component){.plugin=pg_core_driver_plugin()};
  items[PG_APP_STORAGE] = (pg_component){.plugin=pg_storage_plugin(), .config=&options->backend,
                            .config_size=sizeof(options->backend)};
#ifdef PANGU_AGENT_PI_COMPACTION
  items[PG_APP_COMPACTION] = (pg_component){.plugin=pg_compaction_pi_plugin()};
#else
  items[PG_APP_COMPACTION] = (pg_component){.plugin=pg_compaction_off_plugin()};
#endif
  return PG_OK;
}
pg_status pg_agent_app_defaults_v2(const pg_session_options *options, pg_component *items) {
  pg_status rc = pg_agent_app_defaults(options, items);
  if (rc != PG_OK) return rc;
#ifdef PANGU_AGENT_OVERFLOW
  items[PG_APP_CLASSIFIER] = (pg_component){.plugin=pg_context_classifier_plugin()};
#else
  items[PG_APP_CLASSIFIER] = (pg_component){.plugin=pg_context_classifier_off_plugin()};
#endif
  return PG_OK;
}
pg_status pg_agent_app_open(const pg_session_options *options,
                            const pg_app_plugin *plugins, size_t count,
                            pg_agent_app **out) {
  if (out) *out = NULL;
  if (!options || !out || (count && !plugins) ||
      count > SIZE_MAX / sizeof(pg_component) - PG_APP_DEFAULT_COUNT_V2) return PG_INVALID;
  pg_component *items = calloc(count + PG_APP_DEFAULT_COUNT_V2, sizeof(*items));
  if (!items) return PG_NOMEM;
  size_t *ids = count ? calloc(count, sizeof(*ids)) : NULL;
  if (count && !ids) { free(items); return PG_NOMEM; }
  pg_agent_app_defaults_v2(options, items);
  for (size_t i = 0; i < count; ++i) {
    items[i+PG_APP_DEFAULT_COUNT_V2].plugin = plugins[i].plugin;
    items[i+PG_APP_DEFAULT_COUNT_V2].config = plugins[i].config;
    items[i+PG_APP_DEFAULT_COUNT_V2].config_size = plugins[i].config_size;
    /* Legacy callers may install the same descriptor more than once. */
    ids[i] = i;
    items[i+PG_APP_DEFAULT_COUNT_V2].id = (pg_name){(const char *)&ids[i], sizeof(ids[i])};
  }
  pg_status z = pg_agent_app_open_composed(options, items, count+PG_APP_DEFAULT_COUNT_V2, NULL, out);
  free(ids);
  free(items);
  return z;
}
pg_status pg_agent_app_open_composed(const pg_session_options *options,
    const pg_component *items, size_t count, size_t *failed, pg_agent_app **out) {
  if (out) *out = NULL;
  if (failed) *failed = SIZE_MAX;
  if (!out || !options || (count && !items)) return PG_INVALID;
  pg_agent_app *a = calloc(1, sizeof(*a));
  if (!a) return PG_NOMEM;
  pg_status z = pg_host_create(&a->host);
  if (z == PG_OK)
    z = pg_agent_runtime_install(pg_host_root(a->host), a, &a->runtime);
  if (z == PG_OK)
    z = pg_composition_install(pg_host_root(a->host), items, count, failed,
                               &a->composition);
  pg_scope *scope = NULL;
  if (z == PG_OK)
    z = pg_plugin_install(pg_host_root(a->host), pg_driver_session_plugin(),
                          options, sizeof(*options), &scope);
  if (z == PG_OK)
    z = pg_service_acquire(scope, PG_NAME(PG_SESSION_SERVICE), PG_SESSION_ABI,
                           &a->session);
  if (z != PG_OK) {
    pg_agent_app_close(a);
    return z;
  }
  a->session_scope = scope;
  a->backend = options->backend;
  a->readonly = options->read_only;
  if (options->backend != PG_STORE_MEMORY) {
    a->path = malloc(options->path.len + 1);
    if (!a->path) { pg_agent_app_close(a); return PG_NOMEM; }
    memcpy(a->path, options->path.data, options->path.len);
    a->path[options->path.len] = 0;
  }
  pg_agent_runtime_sync_durable(a->runtime, pg_host_root(a->host));
  a->service = pg_lease_table(a->session);
  pg_session_bind_catalog(pg_agent_app_session(a),
      (pg_branch_catalog){pg_host_root(a->host), virtual_api, resolve_branch_model});
  *out = a;
  return PG_OK;
}
pangu_session *pg_agent_app_session(pg_agent_app *a) {
  return a && a->session ? pg_lease_context(a->session) : NULL;
}
pg_session_status pg_agent_app_fork(pg_agent_app *a,
                                    const pg_session_fork_options *options,
                                    pg_session_diagnostic *diag) {
  if (diag) *diag = (pg_session_diagnostic){0};
  if (!a || !a->session || !options) return PG_SESSION_INVALID;
  if (!SESSION_SLOT(a, fork)) return PG_SESSION_NOT_FOUND;
  pangu_session *child = NULL;
  pg_session_status status = a->service->fork(pg_agent_app_session(a), options,
                                               &child, diag);
  if (child) pg_session_destroy(child);
  return status;
}
pg_scope *pg_agent_app_scope(pg_agent_app *a) {
  return a ? pg_host_root(a->host) : NULL;
}
pg_status pg_agent_app_load_plugin(pg_agent_app *a, pg_name cwd, pg_name path,
                                   const void *config, size_t config_size,
                                   pg_dynamic_diagnostic *diagnostic) {
  if (diagnostic)
    memset(diagnostic, 0, sizeof(*diagnostic));
  if (!a || (config_size && !config))
    return PG_INVALID;
  if (a->running || a->presenting)
    return PG_FAILED;
  pg_scope *scope = NULL;
  return pg_dynamic_plugin_load(pg_host_root(a->host), cwd, path, config,
                                 config_size, &scope, diagnostic);
}
static pg_status resolve_tools(pg_agent_app *a, pangu_loop_config *config,
                               pg_lease **lease, int *use_defaults) {
  *lease = NULL;
  *use_defaults = 0;
  if (config->tools || config->tool_count ||
      (config->override_fields & PANGU_RUN_OVERRIDE_TOOLS))
    return PG_OK;
  pg_status z = pg_service_acquire(pg_host_root(a->host),
                                   PG_NAME(PG_TOOLS_SERVICE), 1, lease);
  if (z == PG_NOT_FOUND)
    return PG_OK;
  if (z != PG_OK)
    return z;
  const pg_tools_service *tools = pg_lease_table(*lease);
  if (!tools || (tools->count && !tools->tools)) {
    pg_lease_release(*lease);
    *lease = NULL;
    return PG_ABI;
  }
  config->tools = tools->tools;
  config->tool_count = tools->count;
  *use_defaults = 1;
  return PG_OK;
}
pg_status pg_agent_app_set_codemode(pg_agent_app *a, const pg_app_codemode *cfg) {
  if (!a || !cfg || a->running || a->presenting) return PG_INVALID;
#ifdef PANGU_AGENT_CODEMODE
  return pg_code_create(a, cfg, (pg_name){0}, (pg_name){0}, &a->code);
#else
  return PG_NOT_FOUND;
#endif
}
pg_status pg_agent_app_set_native_codemode(pg_agent_app *a, const pg_app_codemode *cfg,
                                           pg_name cwd, pg_name path) {
  if (!a || !cfg || cfg->plugin || a->running || a->presenting ||
      !cwd.data || !cwd.size || !path.data || !path.size) return PG_INVALID;
#if defined(PANGU_AGENT_CODEMODE) && defined(PANGU_APP_DYNAMIC)
  return pg_code_create(a, cfg, cwd, path, &a->code);
#else
  return PG_NOT_FOUND;
#endif
}
pg_status pg_agent_app_set_tool_refresh(pg_agent_app *a, void *ctx,
    int (*refresh)(void *, pangu_core *), void (*drained)(void *)) {
  if (!a || a->running || a->presenting) return PG_INVALID;
  a->refresh = refresh;
  a->drained = drained;
  a->refresh_ctx = ctx;
  return PG_OK;
}
pg_status pg_agent_app_set_approval(pg_agent_app *a, pg_app_approval_policy policy) {
  if (!a || policy < PG_APP_APPROVAL_DISABLED || policy > PG_APP_APPROVAL_NEVER)
    return PG_INVALID;
  if (a->running || (a->presenting && !a->actions_enabled)) return PG_FAILED;
  a->approval = policy;
  return PG_OK;
}
typedef struct { pg_agent_app *app; pangu_core *core; } approval_answer;
static pg_session_status approval_answerer(void *ctx, pangu_session *session,
    uint64_t id, const pg_approval_question *q, pg_approval_outcome *out) {
  (void)session; (void)id;
  approval_answer *a = ctx;
  if (a->app->approval == PG_APP_APPROVAL_NEVER) {
    *out = PG_APPROVAL_REJECTED; return PG_SESSION_OK;
  }
  pg_service_approval_question question = {q->tool_name, q->call_id, q->reason};
  pg_service_approval_outcome result = PG_SERVICE_UNAVAILABLE;
  pg_status z = pg_approval_ask(pg_agent_app_scope(a->app), a->core, &question, &result);
  *out = PG_APPROVAL_UNAVAILABLE;
  if (z != PG_OK) return PG_SESSION_CORE_ERROR;
  switch (result) {
  case PG_SERVICE_ALLOWED_ONCE: *out = PG_APPROVAL_ALLOWED_ONCE; break;
  case PG_SERVICE_REJECTED: *out = PG_APPROVAL_REJECTED; break;
  case PG_SERVICE_CANCELLED: *out = PG_APPROVAL_CANCELLED; break;
  case PG_SERVICE_UNAVAILABLE: break;
  }
  return PG_SESSION_OK;
}
static pg_status approval_request(void *ctx, pangu_core *core,
    const pg_service_approval_question *q, pg_service_approval_outcome *out) {
  pg_agent_app *a = ctx;
  *out = PG_SERVICE_UNAVAILABLE;
  approval_answer answer = {a, core};
  pg_approval_question question = {q->tool_name, q->call_id, q->reason};
  pg_approval_outcome result = PG_APPROVAL_UNAVAILABLE;
  pg_session_status z = pg_session_approval_request(pg_agent_app_session(a),
      &question, approval_answerer, &answer, &result);
  if (z != PG_SESSION_OK) return PG_FAILED;
  switch (result) {
  case PG_APPROVAL_ALLOWED_ONCE: *out = PG_SERVICE_ALLOWED_ONCE; break;
  case PG_APPROVAL_REJECTED: *out = PG_SERVICE_REJECTED; break;
  case PG_APPROVAL_CANCELLED: *out = PG_SERVICE_CANCELLED; break;
  case PG_APPROVAL_UNAVAILABLE: break;
  }
  return PG_OK;
}
/* Private run scope isolates the borrowed selection, including explicit tools.
 * Its wrapper dependency pins declarations until the entire run has settled. */
static pg_status approval_wrap(pg_agent_app *a, pangu_loop_config *config,
    pg_tools_service *source, pg_scope **scope, pg_lease **lease) {
  *scope = NULL; *lease = NULL;
  if (a->approval == PG_APP_APPROVAL_DISABLED || !config->tool_count) return PG_OK;
  *source = (pg_tools_service){config->tools, config->tool_count};
  pg_status z = pg_scope_create(pg_agent_app_scope(a), scope);
  if (z != PG_OK) return z;
  z = pg_service_register(*scope, PG_NAME("pangu.agent.approval.source"), 1, source, NULL);
  pg_scope *wrapper = NULL;
  pg_approval_tools_config cfg = {.policy = PG_APPROVAL_ASK,
      .reason = {"Tool execution", 14}, .request = approval_request, .context = a};
  if (z == PG_OK) z = pg_approval_tools_install(*scope,
      PG_NAME("pangu.agent.approval.tools"), PG_NAME("pangu.agent.approval.source"), &cfg, &wrapper);
  if (z == PG_OK) z = pg_service_acquire(*scope,
      PG_NAME("pangu.agent.approval.tools"), 1, lease);
  if (z == PG_OK) {
    const pg_tools_service *tools = pg_lease_table(*lease);
    config->tools = tools->tools; config->tool_count = tools->count;
  }
  return z;
}
/* Each generation owns declarations as well as the wrapper dependency. Core
 * copies declarations at the sink boundary but borrows callback contexts until
 * run return, including failed preparation transactions and agent_end. */
typedef struct approval_generation {
  struct approval_generation *next;
  pg_tools_service source;
  pangu_tool *owned;
  pg_scope *scope;
  pg_lease *lease;
} approval_generation;
typedef struct tool_generation {
  struct tool_generation *next;
  pg_lease *lease;
#ifdef PANGU_AGENT_RESOURCES
  pg_resource_binding binding;
#endif
} tool_generation;

typedef struct approval_run {
  tool_generation *published;
  pangu_loop_config *session_config;
  int explicit_tools;
  struct approval_run *previous;
  pg_agent_app *app;
  pangu_prepare_update_fn request, next;
  pangu_prepare_fn legacy_next;
  approval_generation *generations;
} approval_run;
/* Same owner-thread stack pattern as resources credentials: preserve every
 * caller ctx, including NULL and separate provider contexts; nested apps restore
 * the outer binding before returning to its callback. */
static _Thread_local approval_run *active_approval;
static void approval_release(approval_run *run) {
  while (run->generations) {
    approval_generation *g = run->generations;
    run->generations = g->next;
    if (g->lease) pg_lease_release(g->lease);
    if (g->scope) pg_scope_dispose(g->scope);
    for (size_t i = 0; i < g->source.count; ++i) {
      free((void *)g->owned[i].name.data);
      free((void *)g->owned[i].description.data);
      free((void *)g->owned[i].schema_json.data);
      free((void *)g->owned[i].sampling.openai_lark.data);
      free((void *)g->owned[i].sampling.openai_regex.data);
    }
    free(g->owned); free(g);
  }
  while (run->published) {
    tool_generation *g = run->published;
    run->published = g->next;
#ifdef PANGU_AGENT_RESOURCES
    pg_resource_binding_release(&g->binding);
#endif
    if (g->lease) pg_lease_release(g->lease);
    free(g);
  }
}
static pangu_status approval_selection(approval_run *run, pangu_loop_config *cfg) {
  if (!cfg->tool_count) return PANGU_OK;
  if (!cfg->tools) return PANGU_INVALID;
  if (cfg->tool_count > SIZE_MAX / sizeof(pangu_tool)) return PANGU_NOMEM;
  approval_generation *g = calloc(1, sizeof(*g));
  if (!g) return PANGU_NOMEM;
  g->next = run->generations; run->generations = g;
  g->owned = calloc(cfg->tool_count, sizeof(*g->owned));
  if (!g->owned) return PANGU_NOMEM;
  g->source.tools = g->owned;
  g->source.count = cfg->tool_count;
  for (size_t i = 0; i < cfg->tool_count; ++i) {
    if (!pangu_sampling_valid(cfg->tools[i].sampling)) return PANGU_INVALID;
    g->owned[i] = cfg->tools[i];
    g->owned[i].name = (pangu_slice){0};
    g->owned[i].description = (pangu_slice){0};
    g->owned[i].schema_json = (pangu_slice){0};
    g->owned[i].sampling.openai_lark = (pangu_slice){0};
    g->owned[i].sampling.openai_regex = (pangu_slice){0};
    pangu_slice input[] = {cfg->tools[i].name, cfg->tools[i].description, cfg->tools[i].schema_json,
        cfg->tools[i].sampling.openai_lark, cfg->tools[i].sampling.openai_regex};
    pangu_slice *output[] = {&g->owned[i].name, &g->owned[i].description, &g->owned[i].schema_json,
        &g->owned[i].sampling.openai_lark, &g->owned[i].sampling.openai_regex};
    for (size_t j = 0; j < sizeof(input)/sizeof(input[0]); ++j) {
      if (!input[j].len) continue;
      if (!input[j].data) return PANGU_INVALID;
      char *copy = malloc(input[j].len);
      if (!copy) return PANGU_NOMEM;
      memcpy(copy, input[j].data, input[j].len);
      *output[j] = (pangu_slice){copy, input[j].len};
    }
  }
  cfg->tools = g->owned;
  pg_status z = approval_wrap(run->app, cfg, &g->source, &g->scope, &g->lease);
  return z == PG_OK ? PANGU_OK : z == PG_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
}
typedef struct {
  approval_run *run;
  pangu_request_update_sink sink;
  void *ctx;
  pangu_status failure;
  int submitted;
} approval_update;
static pangu_status approval_update_sink(void *ctx, const pangu_request_update *u) {
  approval_update *a = ctx;
  if (a->failure != PANGU_OK) return a->failure;
  if (!u) return a->failure = PANGU_INVALID;
  pangu_request_update copy = *u;
  if (u->fields & PANGU_UPDATE_TOOLS) a->run->explicit_tools = 1;
  if ((u->fields & PANGU_UPDATE_TOOLS) &&
      a->run->app->approval != PG_APP_APPROVAL_DISABLED) {
    pangu_loop_config selection = {.tools = u->tools, .tool_count = u->tool_count};
    a->failure = approval_selection(a->run, &selection);
    if (a->failure != PANGU_OK) return a->failure;
    copy.tools = selection.tools;
  }
#ifdef PANGU_AGENT_CODEMODE
  a->failure = pg_code_refresh(a->run->app->code, &copy);
  if (a->failure != PANGU_OK) return a->failure;
#endif
  a->submitted = 1;
  return a->failure = a->sink(a->ctx, &copy);
}
static pangu_status approval_prepare(void *ctx, pangu_core *core,
    pangu_request_update_sink sink, void *out, int next) {
  approval_run *run = active_approval;
  if (!run) return PANGU_INVALID;
  approval_update update = {run, sink, out, PANGU_OK, 0};
  pangu_prepare_update_fn hook = next ? run->next : run->request;
  pangu_status z = hook ? hook(ctx, core, approval_update_sink, &update)
                        : run->legacy_next ? run->legacy_next(ctx, core) : PANGU_OK;
#ifdef PANGU_AGENT_CODEMODE
  if (z == PANGU_OK && !update.submitted && update.failure == PANGU_OK) {
    pangu_request_update u = {0};
    z = pg_code_refresh(run->app->code, &u);
    if (z == PANGU_OK && u.fields) z = sink(out, &u);
  }
#endif
  return update.failure != PANGU_OK ? update.failure : z;
}
static pangu_status approval_prepare_request(void *ctx, pangu_core *core,
    pangu_request_update_sink sink, void *out) {
  return approval_prepare(ctx, core, sink, out, 0);
}
static pangu_status approval_prepare_next(void *ctx, pangu_core *core,
    pangu_request_update_sink sink, void *out) {
  return approval_prepare(ctx, core, sink, out, 1);
}
#ifdef PANGU_AGENT_CODEMODE
static pg_status bind_code(approval_run *run, pangu_loop_config *config) {
  pg_agent_app *a = run->app;
  unsigned flags = 0;
#ifdef PANGU_AGENT_RESOURCES
  flags = pg_agent_resources_code_flags(a->active_resources);
#endif
  pangu_loop_config extra = {0};
  pg_status z = pg_code_begin(a->code, flags, config, &extra);
  if (z) return z;
  if (a->approval != PG_APP_APPROVAL_DISABLED &&
      approval_selection(run, &extra) != PANGU_OK) return PG_FAILED;
  z = pg_code_bind(a->code, config, &extra, approval_prepare_next);
  if (extra.tool_count && run->next) config->prepare_next_turn_update = approval_prepare_next;
  if (extra.tool_count && run->request) config->prepare_request_update = approval_prepare_request;
  return z;
}
#endif

/* Only between tool batches. Old provider leases remain pinned through
 * agent_end, including when Core rejects a preparation transaction. */
static pangu_status refresh_request(void *ctx, pangu_core *core,
    pangu_request_update_sink sink, void *out) {
  (void)ctx;
  approval_run *run = active_approval;
  pg_agent_app *a = run->app;
  if (run->explicit_tools || pangu_core_is_cancelled(core) ||
      !a->refresh(a->refresh_ctx, core)) return PANGU_OK;
  tool_generation *g = calloc(1, sizeof(*g));
  if (!g) return PANGU_NOMEM;
  g->next = run->published;
  run->published = g;
  pangu_loop_config cfg = *run->session_config;
  cfg.tools = NULL;
  cfg.tool_count = 0;
  cfg.override_fields &= ~PANGU_RUN_OVERRIDE_TOOLS;
  int defaults;
  pg_status z = resolve_tools(a, &cfg, &g->lease, &defaults);
  if (z || !defaults) return PANGU_INVALID;
#ifdef PANGU_AGENT_RESOURCES
  z = pg_agent_resources_rebind(a->active_resources, &cfg, &g->binding);
  if (z) return z == PG_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
#endif
  if (a->approval != PG_APP_APPROVAL_DISABLED) {
    pangu_status st = approval_selection(run, &cfg);
    if (st) return st;
  }
#ifdef PANGU_AGENT_CODEMODE
  if (a->code) {
    /* A recovery run may reuse the outer config after Core returns. */
    run->session_config->tools = NULL;
    run->session_config->tool_count = 0;
    pg_code_end(a->code);
    z = bind_code(run, &cfg);
    if (z) return z == PG_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
  }
#endif
  run->session_config->tools = cfg.tools;
  run->session_config->tool_count = cfg.tool_count;
  pangu_request_update update = {.fields = PANGU_UPDATE_TOOLS,
      .tools = cfg.tools, .tool_count = cfg.tool_count};
  return sink(out, &update);
}
static pg_status resolve_classifier(pg_agent_app *a, pg_lease **lease) {
  *lease = NULL;
  pangu_session *session = pg_agent_app_session(a);
  if (pg_session_context_classifier(session, NULL))
    return PG_OK; /* Explicit caller-owned classifier wins. */
  pg_status z = pg_service_acquire(pg_host_root(a->host),
      PG_NAME(PG_CONTEXT_CLASSIFIER_SERVICE), PG_CONTEXT_CLASSIFIER_ABI, lease);
  if (z == PG_NOT_FOUND)
    return PG_OK;
  if (z != PG_OK)
    return z;
  if (pg_session_set_context_classifier(session, pg_lease_table(*lease),
                                        pg_lease_context(*lease)) != PG_SESSION_OK) {
    pg_lease_release(*lease);
    *lease = NULL;
    return PG_ABI;
  }
  return PG_OK;
}
static void release_classifier(pg_agent_app *a, pg_lease *lease) {
  if (!lease)
    return;
  pg_session_set_context_classifier(pg_agent_app_session(a), NULL, NULL);
  pg_lease_release(lease);
}
static pg_status resolve_router(pg_agent_app *a, pg_lease **lease) {
  *lease = NULL;
  pangu_session *session = pg_agent_app_session(a);
  if (pg_session_model_router(session, NULL))
    return PG_OK; /* Explicit caller-owned router wins. */
  pg_status z = pg_service_acquire(pg_host_root(a->host),
      PG_NAME(PG_MODEL_ROUTER_SERVICE), PG_MODEL_ROUTER_ABI, lease);
  if (z == PG_NOT_FOUND)
    return PG_OK;
  if (z != PG_OK)
    return z;
  if (pg_session_set_model_router(session, pg_lease_table(*lease),
                                        pg_lease_context(*lease)) != PG_SESSION_OK) {
    pg_lease_release(*lease);
    *lease = NULL;
    return PG_ABI;
  }
  return PG_OK;
}
static void release_router(pg_agent_app *a, pg_lease *lease) {
  if (!lease)
    return;
  pg_session_set_model_router(pg_agent_app_session(a), NULL, NULL);
  pg_lease_release(lease);
}
typedef struct {
  char *provider, *model_id, *api;
} owned_session_model;
static void release_session_model(owned_session_model *m) {
  free(m->provider);
  free(m->model_id);
  free(m->api);
  *m = (owned_session_model){0};
}
static int dup_opt_slice(pangu_slice s, char **buf, pangu_slice *out) {
  if (!s.len)
    return 1;
  char *p = malloc(s.len + 1);
  if (!p)
    return 0;
  memcpy(p, s.data, s.len);
  p[s.len] = 0;
  *buf = p;
  *out = (pangu_slice){p, s.len};
  return 1;
}
static pg_session_status apply_session_defaults(pg_agent_app *a,
                                                pangu_loop_config *config,
                                                owned_session_model *owned) {
  *owned = (owned_session_model){0};
  pangu_session *session = pg_agent_app_session(a);
  if (SESSION_SLOT(a, model_state)) {
    pg_session_model sm = a->service->model_state(session);
    if (!config->model_config.id.len && sm.model_id.len &&
        !dup_opt_slice(sm.model_id, &owned->model_id,
                       &config->model_config.id))
      return PG_SESSION_NOMEM;
    if (!config->model_config.provider.len && sm.provider.len &&
        !dup_opt_slice(sm.provider, &owned->provider,
                       &config->model_config.provider)) {
      release_session_model(owned);
      return PG_SESSION_NOMEM;
    }
    if (!config->model_config.api.len && sm.api.len &&
        slice_equal(config->model_config.provider, sm.provider) &&
        slice_equal(config->model_config.id, sm.model_id) &&
        !dup_opt_slice(sm.api, &owned->api, &config->model_config.api)) {
      release_session_model(owned);
      return PG_SESSION_NOMEM;
    }
  }
  if (!(config->override_fields & PANGU_RUN_OVERRIDE_THINKING) &&
      !config->thinking_level && SESSION_SLOT(a, has_thinking_level) &&
      SESSION_SLOT(a, thinking_level) &&
      a->service->has_thinking_level(session)) {
    config->thinking_level = a->service->thinking_level(session);
    config->override_fields |= PANGU_RUN_OVERRIDE_THINKING;
  }
  return PG_SESSION_OK;
}
static pg_session_status apply_catalog_defaults(pg_agent_app *a,
                                                pangu_loop_config *config,
                                                owned_session_model *owned) {
  if (config->model_config.provider.len && config->model_config.id.len &&
      config->model_config.api.len)
    return PG_SESSION_OK;
  pg_lease *lease = NULL;
  pg_status z = pg_service_acquire(pg_host_root(a->host),
                                   PG_NAME(PG_MODEL_CATALOG_SERVICE), 1, &lease);
  if (z == PG_NOT_FOUND)
    return PG_SESSION_OK;
  if (z != PG_OK)
    return PG_SESSION_CORE_ERROR;
  const pg_model_catalog_service *cat = pg_lease_table(lease);
  void *ctx = pg_lease_context(lease);
  if (!cat || !cat->count || !cat->at || !cat->find) {
    pg_lease_release(lease);
    return PG_SESSION_CORE_ERROR;
  }
  const pg_model_entry *entry = NULL;
  if (config->model_config.provider.len && config->model_config.id.len) {
    entry = cat->find(ctx, config->model_config.provider,
                      config->model_config.id);
  } else if (!config->model_config.provider.len && !config->model_config.id.len) {
    entry = cat->at(ctx, 0);
  } else {
    size_t n = cat->count(ctx);
    for (size_t i = 0; i < n; i++) {
      const pg_model_entry *e = cat->at(ctx, i);
      if (!e)
        continue;
      if ((config->model_config.provider.len &&
           slice_equal(e->model.provider, config->model_config.provider)) ||
          (config->model_config.id.len &&
           slice_equal(e->model.id, config->model_config.id))) {
        entry = e;
        break;
      }
    }
  }
  pg_session_status st = PG_SESSION_OK;
  if (entry) {
    if (!config->model_config.provider.len && entry->model.provider.len &&
        !dup_opt_slice(entry->model.provider, &owned->provider,
                       &config->model_config.provider))
      st = PG_SESSION_NOMEM;
    if (st == PG_SESSION_OK && !config->model_config.id.len &&
        entry->model.id.len &&
        !dup_opt_slice(entry->model.id, &owned->model_id,
                       &config->model_config.id))
      st = PG_SESSION_NOMEM;
    if (st == PG_SESSION_OK && !config->model_config.api.len &&
        entry->model.api.len &&
        !dup_opt_slice(entry->model.api, &owned->api,
                       &config->model_config.api))
      st = PG_SESSION_NOMEM;
  }
  pg_lease_release(lease);
  return st;
}
static pg_session_status app_run(pg_agent_app *a, const pangu_message *m,
                                 size_t n, const pangu_loop_config *c,
                                 int presentation_action, int retry) {
  if (!a || !a->service)
    return PG_SESSION_INVALID;
  if (a->running || (a->presenting && !presentation_action))
    return PG_SESSION_BUSY;
  if (!c || (retry && !SESSION_SLOT(a, retry)))
    return PG_SESSION_INVALID;
  const pangu_message *originals = m;
  pangu_loop_config config = *c;
  owned_session_model owned_model = {0};
  if (apply_session_defaults(a, &config, &owned_model) != PG_SESSION_OK)
    return PG_SESSION_NOMEM;
  pg_lease *model = NULL;
  if (!config.model && !config.request && !config.request_events) {
    pg_status status = pg_service_acquire(pg_host_root(a->host),
                                          PG_NAME(PG_MODEL_SERVICE), 1, &model);
    if (status != PG_OK) {
      release_session_model(&owned_model);
      return PG_SESSION_CORE_ERROR;
    }
    const pg_model_service *provider = pg_lease_table(model);
    config.request_events = provider->request_events;
    config.has_request_ctx = 1;
    config.request_ctx = pg_lease_context(model);
  }
  pg_lease *tools = NULL;
  int use_default_tools = 0;
  if (resolve_tools(a, &config, &tools, &use_default_tools) != PG_OK) {
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return PG_SESSION_CORE_ERROR;
  }
  pg_lease *classifier = NULL;
  if (resolve_classifier(a, &classifier) != PG_OK) {
    if (tools)
      pg_lease_release(tools);
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return PG_SESSION_CORE_ERROR;
  }
#ifdef PANGU_AGENT_RESOURCES
  pg_agent_resources_run *resources = NULL;
  pg_status prepared =
      pg_agent_resources_prepare(pg_agent_app_scope(a), pg_agent_app_session(a),
                                 &config, use_default_tools, m, n, &resources,
                                 &m);
  if (prepared != PG_OK) {
    release_classifier(a, classifier);
    if (tools)
      pg_lease_release(tools);
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return prepared == PG_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_INVALID;
  }
#endif
  pg_session_status cat_status = apply_catalog_defaults(a, &config, &owned_model);
  if (cat_status != PG_SESSION_OK) {
#ifdef PANGU_AGENT_RESOURCES
    pg_agent_resources_release(resources);
#endif
    release_classifier(a, classifier);
    if (tools)
      pg_lease_release(tools);
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return cat_status;
  }
  approval_run approval = {.app = a, .request = config.prepare_request_update,
      .next = config.prepare_next_turn_update, .legacy_next = config.prepare_next_turn};
  pg_status wrapped = PG_OK;
  if (a->approval != PG_APP_APPROVAL_DISABLED) {
    pangu_status status = approval_selection(&approval, &config);
    wrapped = status == PANGU_OK ? PG_OK : status == PANGU_NOMEM ? PG_NOMEM : PG_INVALID;
    if (approval.request) config.prepare_request_update = approval_prepare_request;
    if (approval.next) config.prepare_next_turn_update = approval_prepare_next;
  }
  if (wrapped != PG_OK) {
    approval_release(&approval);
#ifdef PANGU_AGENT_RESOURCES
    pg_agent_resources_release(resources);
#endif
    release_classifier(a, classifier);
    if (tools) pg_lease_release(tools);
    if (model) pg_lease_release(model);
    release_session_model(&owned_model);
    return wrapped == PG_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_CORE_ERROR;
  }
  pg_agent_runtime_run *rt_run = NULL;
  if (pg_agent_runtime_prepare_run(a->runtime, a, &config, &rt_run) != PG_OK) {
    approval_release(&approval);
#ifdef PANGU_AGENT_RESOURCES
    pg_agent_resources_release(resources);
#endif
    release_classifier(a, classifier);
    if (tools) pg_lease_release(tools);
    if (model) pg_lease_release(model);
    release_session_model(&owned_model);
    return PG_SESSION_NOMEM;
  }
#ifdef PANGU_AGENT_RESOURCES
  a->active_resources = resources;
  pg_agent_resources_enter(resources);
#endif
  pg_lease *router = NULL;
  pg_status route_status = resolve_router(a, &router);
#ifdef PANGU_AGENT_CODEMODE
  int tools_disabled = !c->tool_count &&
                       (c->tools || (c->override_fields & PANGU_RUN_OVERRIDE_TOOLS));
  if (route_status == PG_OK && a->code && !tools_disabled)
    route_status = bind_code(&approval, &config);
#endif
  if (use_default_tools && a->refresh && !config.prepare_request_update &&
      !config.prepare_request) {
    approval.session_config = &config;
    config.prepare_request_update = refresh_request;
    if (approval.next) config.prepare_next_turn_update = approval_prepare_next;
  }
  pg_agent_runtime_enter_run(rt_run);
  approval.previous = active_approval;
  active_approval = &approval;
  a->running = 1;
  pg_session_status z = route_status == PG_NOMEM ? PG_SESSION_NOMEM
      : route_status != PG_OK ? PG_SESSION_CORE_ERROR : retry
      ? a->service->retry(pg_agent_app_session(a), &config)
      : SESSION_SLOT(a, run_inputs)
            ? a->service->run_inputs(pg_agent_app_session(a), m, n, &config, originals)
            : a->service->run(pg_agent_app_session(a), m, n, &config);
  a->running = 0;
  active_approval = approval.previous;
  release_router(a, router);
#ifdef PANGU_AGENT_CODEMODE
  pg_code_end(a->code);
#endif
  pg_agent_runtime_release_run(rt_run);
  approval_release(&approval);
#ifdef PANGU_AGENT_RESOURCES
  a->active_resources = NULL;
  pg_agent_resources_release(resources);
#endif
  if (tools)
    pg_lease_release(tools);
  if (a->drained) a->drained(a->refresh_ctx);
  if (model)
    pg_lease_release(model);
  release_classifier(a, classifier);
  release_session_model(&owned_model);
  return z;
}
pg_session_status pg_agent_app_run(pg_agent_app *a, const pangu_message *m,
                                   size_t n, const pangu_loop_config *c) {
  return app_run(a, m, n, c, 0, 0);
}
pg_session_status pg_agent_app_retry(pg_agent_app *a,
                                     const pangu_loop_config *c) {
  return app_run(a, NULL, 0, c, 0, 1);
}
static pg_session_status app_compact(pg_agent_app *a, size_t keep,
                                     const pangu_loop_config *cfg,
                                     int presentation_action) {
  if (!a || !cfg)
    return PG_SESSION_INVALID;
  if (a->running || (a->presenting && !presentation_action))
    return PG_SESSION_BUSY;
  pangu_loop_config config = *cfg;
  owned_session_model owned_model = {0};
  if (apply_session_defaults(a, &config, &owned_model) != PG_SESSION_OK)
    return PG_SESSION_NOMEM;
  pg_lease *model = NULL;
  if (!config.model && !config.request && !config.request_events) {
    pg_status z = pg_service_acquire(pg_host_root(a->host),
                                     PG_NAME(PG_MODEL_SERVICE), 1, &model);
    if (z != PG_OK) {
      release_session_model(&owned_model);
      return PG_SESSION_CORE_ERROR;
    }
    const pg_model_service *api = pg_lease_table(model);
    config.request_events = api->request_events;
    config.has_request_ctx = 1;
    config.request_ctx = pg_lease_context(model);
  }
#ifdef PANGU_AGENT_RESOURCES
  pg_agent_resources_run *resources = NULL;
  const pangu_message *unused = NULL;
  pg_status prepared =
      pg_agent_resources_prepare(pg_agent_app_scope(a), pg_agent_app_session(a),
                                 &config, 0, NULL, 0, &resources, &unused);
  if (prepared != PG_OK) {
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return prepared == PG_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_INVALID;
  }
#endif
  pg_session_status cat_status = apply_catalog_defaults(a, &config, &owned_model);
  if (cat_status != PG_SESSION_OK) {
#ifdef PANGU_AGENT_RESOURCES
    pg_agent_resources_release(resources);
#endif
    if (model)
      pg_lease_release(model);
    release_session_model(&owned_model);
    return cat_status;
  }
#ifdef PANGU_AGENT_RESOURCES
  a->active_resources = resources;
  pg_agent_resources_enter(resources);
#endif
  pg_lease *router = NULL;
  pg_status route_status = resolve_router(a, &router);
  a->running = 1;
  pg_session_status z = route_status == PG_OK
      ? a->service->compact(pg_agent_app_session(a), keep, &config)
      : PG_SESSION_CORE_ERROR;
  a->running = 0;
  release_router(a, router);
#ifdef PANGU_AGENT_RESOURCES
  a->active_resources = NULL;
  pg_agent_resources_release(resources);
#endif
  if (model)
    pg_lease_release(model);
  release_session_model(&owned_model);
  return z;
}
pg_session_status pg_agent_app_compact(pg_agent_app *a, size_t keep,
                                       const pangu_loop_config *cfg) {
  return app_compact(a, keep, cfg, 0);
}
void pg_agent_app_close(pg_agent_app *a) {
  if (!a || a->running || a->presenting)
    return;
#ifdef PANGU_AGENT_CODEMODE
  pg_code_destroy(a->code);
#endif
  if (a->session)
    pg_lease_release(a->session);
  if (a->host) {
    pg_scope_dispose(pg_host_root(a->host));
    if (a->composition) pg_composition_dispose(a->composition);
    pg_host_destroy(a->host);
  }
  free(a->path);
  free(a);
}

void pg_agent_app_poll(void *ctx, pangu_core *core) {
  (void)core;
  pg_agent_app *a = ctx;
  if (a && a->view && a->presentation)
    a->view->poll(pg_lease_context(a->presentation));
}
static pg_session_status view_run(void *ctx, const pangu_message *messages,
                                  size_t count, const pangu_loop_config *loop) {
  pg_agent_app *a = ctx;
  if (!a->presenting || !a->actions_enabled)
    return PG_SESSION_BUSY;
  if (count == 1 && messages && messages[0].role == PANGU_USER &&
      messages[0].content_count == 1 &&
      messages[0].content[0].kind == PANGU_TEXT) {
    pg_command_result cres = {0};
    pg_command_status cst = pg_agent_app_execute_command(
        a, messages[0].content[0].data, loop, &cres);
    pg_command_result_free(&cres);
    if (cst != PG_CMD_NOT_COMMAND && cst != PG_CMD_NOT_FOUND)
      return cst == PG_CMD_OK     ? PG_SESSION_OK
             : cst == PG_CMD_BUSY ? PG_SESSION_BUSY
                                  : PG_SESSION_INVALID;
  }
  return app_run(a, messages, count, loop, 1, 0);
}
static pg_status view_command(void *ctx, pangu_slice line,
                              const pangu_loop_config *loop,
                              pg_view_output sink, void *output) {
  pg_agent_app *a = ctx;
  if (!a->actions_enabled || a->running || !sink || !line.data)
    return PG_INVALID;
  if (slice_equal(line, (pangu_slice){"/retry", 6}))
    return app_run(a, NULL, 0, loop, 1, 1) == PG_SESSION_OK ? PG_OK : PG_FAILED;
  if (slice_equal(line, (pangu_slice){"/commands", 9})) {
    size_t n = pg_agent_app_command_count(a);
    for (size_t i = 0; i < n; ++i) {
      pg_user_command_info info;
      pg_status z = pg_agent_app_command_at(a, i, &info);
      if (z != PG_OK) return z;
      if (info.name.len > SIZE_MAX - 3 ||
          info.description.len > SIZE_MAX - 3 - info.name.len) return PG_NOMEM;
      size_t len = info.name.len + info.description.len + 3;
      char *entry = malloc(len);
      if (!entry) return PG_NOMEM;
      entry[0] = '/';
      memcpy(entry + 1, info.name.data, info.name.len);
      entry[info.name.len + 1] = ' ';
      if (info.description.len)
        memcpy(entry + 2 + info.name.len, info.description.data, info.description.len);
      entry[len - 1] = '\n';
      z = sink(output, (pangu_slice){entry, len});
      free(entry);
      if (z != PG_OK) return z;
    }
    static const char help[] = "/retry Retry last request\n/commands List commands\n";
    return sink(output, (pangu_slice){help, sizeof(help) - 1});
  }
  pg_command_result result = {0};
  pg_command_status st = pg_agent_app_execute_command(a, line, loop, &result);
  pg_status z = st == PG_CMD_OK ? PG_OK :
      st == PG_CMD_NOT_COMMAND || st == PG_CMD_NOT_FOUND ? PG_NOT_FOUND : PG_FAILED;
  if (result.output_len && result.output) {
    pg_status sent = sink(output, (pangu_slice){result.output, result.output_len});
    if (sent != PG_OK) z = sent;
  }
  pg_command_result_free(&result);
  return z;
}

static pg_status stage_switch(pg_agent_app *a, pangu_slice path, int create) {
  if (a->running || a->pending || !a->path ||
      (create && (!path.len || a->readonly))) return PG_INVALID;
  if (!path.len) path = (pangu_slice){a->path, strlen(a->path)};
  if (!path.data || path.len == SIZE_MAX || memchr(path.data, 0, path.len))
    return PG_INVALID;
  char *copy = malloc(path.len + 1);
  if (!copy) return PG_NOMEM;
  memcpy(copy, path.data, path.len);
  copy[path.len] = 0;
  pg_session_options options = {{copy, path.len}, a->backend, create, a->readonly};
  pg_scope *scope = NULL;
  pg_status z = pg_plugin_install(pg_agent_app_scope(a), pg_driver_session_plugin(),
                                  &options, sizeof(options), &scope);
  if (z == PG_OK)
    z = pg_service_acquire(scope, PG_NAME(PG_SESSION_SERVICE), PG_SESSION_ABI,
                           &a->pending);
  if (z != PG_OK) {
    if (scope) pg_scope_dispose(scope);
    free(copy);
    return z;
  }
  a->pending_scope = scope;
  a->pending_path = copy;
  return PG_OK;
}

static void commit_switch(pg_agent_app *a, pg_lease *next) {
#ifdef PANGU_AGENT_CODEMODE
    pg_code_reset(a->code);
#endif
    pg_lease_release(a->session);
    pg_scope_dispose(a->session_scope);
    free(a->path);
    a->path = a->pending_path;
    a->session_scope = a->pending_scope;
    a->session = next;
    a->service = pg_lease_table(next);
    pg_session_bind_catalog(pg_agent_app_session(a),
        (pg_branch_catalog){pg_host_root(a->host), virtual_api, resolve_branch_model});
}
static pg_status view_switch(void *ctx, pangu_slice path, int create) {
  pg_agent_app *a = ctx;
  return a->actions_enabled ? stage_switch(a, path, create) : PG_INVALID;
}
pg_status pg_agent_app_switch(pg_agent_app *a, pangu_slice path, int create) {
  if (!a || a->presenting) return PG_INVALID;
  pg_status rc = stage_switch(a, path, create);
  if (rc == PG_OK) {
    pg_lease *next = a->pending;
    a->pending = NULL;
    commit_switch(a, next);
  }
  return rc;
}

static pg_session_status view_enqueue(void *ctx, pangu_queue_kind kind,
                                      const pangu_message *message) {
  pg_agent_app *a = ctx;
  if (!a->presenting || !a->actions_enabled)
    return PG_SESSION_BUSY;
  return pg_agent_app_enqueue(a, kind, message);
}
static pg_status view_reload(void *ctx) {
  pg_agent_app *a = ctx;
  if (!a->presenting || !a->actions_enabled)
    return PG_FAILED;
  return pg_agent_app_reload_resources(a);
}
static pg_session_status view_compact(void *ctx, size_t keep,
                                      const pangu_loop_config *loop) {
  pg_agent_app *a = ctx;
  if (!a->presenting || !a->actions_enabled)
    return PG_SESSION_BUSY;
  return app_compact(a, keep, loop, 1);
}
static pg_status present_view(pg_agent_app *a, const pg_plugin *plugin,
                              pg_name cwd, pg_name path, const void *config,
                              size_t size, pg_dynamic_diagnostic *diagnostic) {
  if (!a || (!config && size)) return PG_INVALID;
  if (a->running || a->presenting) return PG_FAILED;
  static const pg_view_actions actions = {sizeof(actions), view_run, view_enqueue,
      view_reload, view_compact, view_command, view_switch};
  pg_view_config cfg = {&actions, a, NULL, config, size};
  /* Pin only presentation here. Each action resolves providers/tools/resources
   * afresh and holds their leases through that action's synchronous return. */
present_again:
  cfg.session = pg_agent_app_session(a);
  a->presenting = 1;
  pg_scope *scope = NULL;
  /* Do not borrow an unrelated root presentation if apply forgets to
   * publish its own service. A presentation owns the slot exclusively. */
  pg_lease *occupied = NULL;
  pg_status z = pg_service_acquire(pg_agent_app_scope(a), PG_NAME(PG_PRESENTATION_SERVICE),
                                   PG_PRESENTATION_ABI, &occupied);
  if (z == PG_OK) {
    pg_lease_release(occupied);
    z = PG_INVALID;
  } else if (z == PG_NOT_FOUND) {
    z = plugin
        ? pg_plugin_install(pg_agent_app_scope(a), plugin, &cfg, sizeof(cfg), &scope)
        : pg_dynamic_plugin_load(pg_agent_app_scope(a), cwd, path, &cfg,
                                 sizeof(cfg), &scope, diagnostic);
  }
  if (z == PG_OK)
    z = pg_service_acquire(pg_host_root(a->host), PG_NAME(PG_PRESENTATION_SERVICE),
                           PG_PRESENTATION_ABI, &a->presentation);
  if (z == PG_OK) {
    const pg_view_service *view = pg_lease_table(a->presentation);
    if (!view || view->size < sizeof(*view) || !view->start || !view->run ||
        !view->stop || !view->poll) {
      z = PG_ABI;
    } else {
      void *ctx = pg_lease_context(a->presentation);
      a->view = view;
      z = view->start(ctx);
      if (z == PG_OK) {
        a->actions_enabled = 1;
        z = view->run(ctx);
        a->actions_enabled = 0;
      }
      view->stop(ctx);
    }
    pg_lease_release(a->presentation);
    a->presentation = NULL;
    a->view = NULL;
  }
  if (scope)
    pg_scope_dispose(scope);
  a->presenting = 0;
  if (a->pending) {
    pg_lease *next = a->pending;
    a->pending = NULL;
    if (z != PG_OK) {
      pg_lease_release(next);
      pg_scope_dispose(a->pending_scope);
      free(a->pending_path);
      return z;
    }
    commit_switch(a, next);
    goto present_again;
  }
  return z;
}

pg_status pg_agent_app_present_view(pg_agent_app *a, const pg_plugin *plugin,
                                    const void *config, size_t size) {
  if (!plugin) return PG_INVALID;
  return present_view(a, plugin, (pg_name){0}, (pg_name){0}, config, size, NULL);
}
pg_status pg_agent_app_present_native(pg_agent_app *a, pg_name cwd, pg_name path,
                                      const void *config, size_t size,
                                      pg_dynamic_diagnostic *diagnostic) {
  if (diagnostic) *diagnostic = (pg_dynamic_diagnostic){0};
  if (!path.size || !path.data) return PG_INVALID;
  return present_view(a, NULL, cwd, path, config, size, diagnostic);
}

pg_status pg_agent_app_reload_resources(pg_agent_app *a) {
  if (!a)
    return PG_INVALID;
  if (a->running || (a->presenting && !a->actions_enabled))
    return PG_FAILED;
#ifdef PANGU_AGENT_RESOURCES
  return pg_agent_resources_reload(pg_agent_app_scope(a));
#else
  return PG_NOT_FOUND;
#endif
}
pg_status pg_agent_app_expand(pg_agent_app *a, pangu_slice input, char **out,
                              size_t *length) {
  if (!a || (a->presenting && !a->actions_enabled))
    return PG_INVALID;
#ifdef PANGU_AGENT_RESOURCES
  if (a->active_resources)
    return pg_agent_resources_expand_active(a->active_resources, input, out,
                                            length);
  return pg_agent_resources_expand(pg_agent_app_scope(a), input, out, length);
#else
  if (!out || !length || (!input.data && input.len))
    return PG_INVALID;
  *out = NULL;
  *length = 0;
  if (input.len == SIZE_MAX)
    return PG_NOMEM;
  *out = malloc(input.len + 1);
  if (!*out)
    return PG_NOMEM;
  if (input.len)
    memcpy(*out, input.data, input.len);
  (*out)[input.len] = 0;
  *length = input.len;
  return PG_OK;
#endif
}

pg_session_status pg_agent_app_enqueue(pg_agent_app *a, pangu_queue_kind kind,
                                       const pangu_message *message) {
  if (!a || !message || message->role != PANGU_USER ||
      (message->content_count && !message->content))
    return PG_SESSION_INVALID;
  if (a->presenting && !a->actions_enabled)
    return PG_SESSION_BUSY;
  size_t count = message->content_count;
  if (count > SIZE_MAX / sizeof(pangu_content) ||
      count > SIZE_MAX / sizeof(char *))
    return PG_SESSION_INVALID;
  pangu_content *content = count ? malloc(count * sizeof(*content)) : NULL;
  char **expanded = count ? calloc(count, sizeof(*expanded)) : NULL;
  if (count && (!content || !expanded)) {
    free(content);
    free(expanded);
    return PG_SESSION_NOMEM;
  }
  if (count)
    memcpy(content, message->content, count * sizeof(*content));
  pg_session_status status = PG_SESSION_OK;
  for (size_t i = 0; i < count; i++) {
    if (content[i].kind != PANGU_TEXT)
      continue;
    pg_status z = pg_agent_app_expand(a, content[i].data, &expanded[i],
                                      &content[i].data.len);
    if (z != PG_OK) {
      status = z == PG_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_INVALID;
      break;
    }
    content[i].data.data = expanded[i];
  }
  if (status == PG_SESSION_OK) {
    pangu_message owned = *message;
    owned.content = content;
    status = SESSION_SLOT(a, enqueue_input)
        ? a->service->enqueue_input(pg_agent_app_session(a), kind, &owned, message)
        : a->service->enqueue(pg_agent_app_session(a), kind, &owned);
  }
  for (size_t i = 0; i < count; i++)
    free(expanded[i]);
  free(expanded);
  free(content);
  return status;
}
