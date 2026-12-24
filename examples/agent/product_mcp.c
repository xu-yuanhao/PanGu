#include "product.h"
#include "product_mcp.h"
#include <pangu/services/schema.h>
#include <pangu/services/tools.h>
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PANGU_AGENT_MCP
static void mcp_poll(void *ctx) {
  pg_agent_app *app = ctx;
  pg_agent_app_poll(app, NULL);
  if (pg_product_interrupted)
    pg_session_cancel(pg_agent_app_session(app));
}
#ifdef PANGU_AGENT_MCP_OAUTH
static pangu_status oauth_poll(void *ctx) {
  mcp_poll(ctx);
  if (pg_product_interrupted || pg_session_is_cancelled(pg_agent_app_session(ctx)))
    return PANGU_CANCELLED;
  return PANGU_OK;
}
#endif
typedef struct {
  int dirty;
  pg_scope *catalog;
} mcp_server;

typedef struct retired_mcp {
  struct retired_mcp *next;
  pg_scope *aggregate, *catalog;
} retired_mcp;

typedef struct {
  pg_agent_app *app;
  pg_cli_mcp_config *parsed;
  pg_scope *root, *aggregate;
  pg_dependency *sources;
  mcp_server *servers;
  size_t count, base;
  retired_mcp *retired;
} mcp_runtime;

static void mcp_notification(void *ctx, pangu_slice frame) {
  mcp_server *server = ctx;
  yyjson_doc *doc = yyjson_read(frame.data, frame.len, 0);
  yyjson_val *method = yyjson_obj_get(yyjson_doc_get_root(doc), "method");
  if (yyjson_equals_str(method, "notifications/tools/list_changed"))
    server->dirty = 1;
  yyjson_doc_free(doc);
}

static void mcp_drained(void *ctx) {
  mcp_runtime *m = ctx;
  while (m->retired) {
    retired_mcp *old = m->retired;
    m->retired = old->next;
    pg_scope_dispose(old->aggregate);
    if (old->catalog) pg_scope_dispose(old->catalog);
    free(old);
  }
}

static pg_status publish_mcp(mcp_runtime *m, pg_scope **out) {
  return pg_tools_aggregate_publish(m->root, PG_NAME(PG_TOOLS_SERVICE),
                                    m->sources, m->base + m->count, out);
}

static int refresh_mcp(void *ctx, pangu_core *core) {
  mcp_runtime *m = ctx;
  int changed = 0;
  for (size_t i = 0; i < m->count && !pangu_core_is_cancelled(core); ++i) {
    mcp_server *server = &m->servers[i];
    if (!server->dirty) continue;
    retired_mcp *old = malloc(sizeof(*old));
    if (!old) break;
    /* Coalesce notifications, but keep any arriving during this listing. */
    server->dirty = 0;
    pg_scope *catalog = NULL, *aggregate = NULL;
    pg_name name = m->sources[m->base + i].name;
    if (pg_mcp_tools_refresh(m->root, name, core, &catalog) != PG_OK ||
        publish_mcp(m, &aggregate) != PG_OK) {
      if (catalog) pg_scope_dispose(catalog);
      free(old);
      if (!pangu_core_is_cancelled(core))
        fputs("MCP tools refresh failed, keeping previous tools\n", stderr);
      continue;
    }
    *old = (retired_mcp){m->retired, m->aggregate, server->catalog};
    m->retired = old;
    m->aggregate = aggregate;
    server->catalog = catalog;
    changed = 1;
  }
  return changed;
}

static int install_mcp(pg_agent_app *app, const char *file, const char *cwd,
                       const char *agent_dir, pg_scope *parent, mcp_runtime *m) {
  (void)agent_dir;
  if (pg_cli_mcp_read(file, cwd, &m->parsed) != PG_OK) return 0;
  pg_cli_mcp_config *parsed = m->parsed;
  size_t count = m->count = pg_cli_mcp_count(parsed);
  if (count >= SIZE_MAX / sizeof(pg_dependency)) return 0;
  m->sources = calloc(count + 1, sizeof(*m->sources));
  m->servers = calloc(count, sizeof(*m->servers));
  if (!m->sources || (count && !m->servers)) return 0;
  pg_scope *root = m->root = parent, *scope = NULL;
  /* Preserve a stable local-only dependency. Using pangu.tools again would
   * pull the previous aggregate and its removed tools into the new one. */
  pg_dependency local = {PG_NAME(PG_TOOLS_SERVICE), 1};
  pg_name base = PG_NAME("pangu.agent.mcp.local");
  pg_status status = pg_tools_aggregate_install(root, base, &local, 1, &scope);
  if (status == PG_OK)
    m->sources[m->base++] = (pg_dependency){base, 1};
  else if (status == PG_NOT_FOUND)
    status = PG_OK;
  for (size_t i = 0; status == PG_OK && i < count; i++) {
    const pg_mcp_http_config *http = pg_cli_mcp_http_at(parsed, i);
    if (http) {
#ifdef PANGU_AGENT_MCP_HTTP
      pg_mcp_http_config config = *http;
      config.validate = pg_schema_validate;
      config.poll = mcp_poll;
      config.poll_ctx = app;
      config.events = (pg_mcp_events){.ctx = &m->servers[i],
                                       .notification = mcp_notification};
#ifdef PANGU_AGENT_MCP_OAUTH
      pg_cli_oauth *auth = pg_cli_oauth_at(parsed, i);
      if (auth)
        status = pg_cli_oauth_install(auth, root, &config, agent_dir, oauth_poll);
      else
#endif
        status = pg_plugin_install(root, &pg_mcp_http_plugin, &config,
                                 sizeof(config), &scope);
#else
      status = PG_NOT_FOUND;
#endif
    } else {
#ifdef PANGU_AGENT_MCP_STDIO
      pg_mcp_stdio_config config = *pg_cli_mcp_at(parsed, i);
      config.validate = pg_schema_validate;
      config.poll = mcp_poll;
      config.poll_ctx = app;
      config.events = (pg_mcp_events){.ctx = &m->servers[i],
                                       .notification = mcp_notification};
      status = pg_plugin_install(root, &pg_mcp_stdio_plugin, &config,
                                 sizeof(config), &scope);
#else
      status = PG_NOT_FOUND;
#endif
    }
    if (status == PG_OK)
      m->sources[m->base + i] = (pg_dependency){pg_cli_mcp_at(parsed, i)->service_name, 1};
  }
  return status == PG_OK && publish_mcp(m, &m->aggregate) == PG_OK &&
         pg_agent_app_set_tool_refresh(app, m, refresh_mcp, mcp_drained) == PG_OK;
}

static void mcp_cleanup(void *ctx) {
  mcp_runtime *m = ctx;
  pg_agent_app_set_tool_refresh(m->app, NULL, NULL, NULL);
  while (m->retired) {
    retired_mcp *old = m->retired;
    m->retired = old->next;
    free(old);
  }
  free(m->sources);
  free(m->servers);
  pg_cli_mcp_free(m->parsed);
  free(m);
}

static pg_status mcp_apply(pg_scope *scope, const void *config, size_t size) {
  if (!config || size != sizeof(mcp_start)) return PG_INVALID;
  const mcp_start *start = config;
  mcp_runtime *m = calloc(1, sizeof(*m));
  if (!m) return PG_NOMEM;
  m->app = start->app;
  pg_status z = pg_scope_defer(scope, mcp_cleanup, m);
  if (z != PG_OK) { free(m); return z; }
  const pg_product_options *o = start->options;
  if (!install_mcp(m->app, o->mcp_file, o->cwd, o->agent_dir, scope, m))
    return PG_FAILED;
  *start->parsed = m->parsed;
  return PG_OK;
}
const pg_plugin pg_product_mcp_plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
    {"pangu.product.mcp", sizeof("pangu.product.mcp")-1}, NULL, 0, mcp_apply};
#endif
