/* Pi d5b3de22 extensions/{codemode,tool-search,mcp}. The successful
 * tool_search message is the durable activation record on its branch. */
#include "codemode_internal.h"
#include "internal.h"
#include <pangu/services/codemode.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  pg_tool_exposure exposure;
  int loaded;
} code_slot;

struct pg_code_session {
  pg_agent_app *app;
  pg_app_codemode config;
  pg_name cwd, path;
  pg_scope *scope;
  pg_lease *lease;
  pangu_loop_config nested;
  pangu_tool *sources, *visible;
  code_slot *slots;
  const pangu_tool *extra;
  size_t count;
  unsigned flags;
  int dirty, replaced;
};

static int named(pangu_slice s, const char *name) {
  return s.len == strlen(name) && s.data && !memcmp(s.data, name, s.len);
}
static code_slot *lookup(pg_code_session *s, pangu_slice name) {
  for (size_t i = 0; i < s->nested.tool_count; ++i) {
    pangu_slice other = s->sources[i].name;
    if (other.len == name.len && !memcmp(other.data, name.data, name.len))
      return &s->slots[i];
  }
  return NULL;
}
static int deferred(void *ctx, pangu_slice name) {
  code_slot *slot = lookup(ctx, name);
  return slot && !slot->loaded && (slot->exposure == PG_EXPOSE_DEFERRED ||
                                   slot->exposure == PG_EXPOSE_CODEMODE);
}
static pangu_status activate(void *ctx, pangu_core *owner,
                             const pangu_slice *names, size_t count) {
  pg_code_session *s = ctx;
  if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  for (size_t i = 0; i < count; ++i)
    if (!deferred(s, names[i])) return PANGU_INVALID;
  /* The hook and the session commit can still fail. Only re-read committed
   * ancestors at the declaration boundary, never publish from the VM. */
  s->dirty = 1;
  return PANGU_OK;
}
static pangu_status poll_vm(void *ctx, pangu_core *owner) {
  pg_code_session *s = ctx;
  if (s->config.poll) return s->config.poll(s->config.poll_ctx, owner);
  pg_agent_app_poll(s->app, owner);
  return pangu_core_is_cancelled(owner) ? PANGU_CANCELLED : PANGU_OK;
}

pg_status pg_code_create(pg_agent_app *app, const pg_app_codemode *config,
                         pg_name cwd, pg_name path, pg_code_session **out) {
  if (!config || (!config->plugin && !path.size) || *out) return PG_INVALID;
  pg_code_session *s = calloc(1, sizeof(*s));
  if (!s) return PG_NOMEM;
  s->config = *config;
  s->cwd = cwd;
  s->path = path;
  s->app = app;
  *out = s;
  return PG_OK;
}

static pg_status install(pg_code_session *s) {
  if (s->lease) return PG_OK;
  pg_codemode_config cfg = {.loop = &s->nested, .ctx = s, .poll = poll_vm,
                            .activate = activate, .deferred = deferred};
  pg_dynamic_diagnostic diagnostic = {0};
  pg_status z = s->path.size
      ? pg_dynamic_plugin_load(pg_agent_app_scope(s->app), s->cwd, s->path,
                               &cfg, sizeof(cfg), &s->scope, &diagnostic)
      : pg_plugin_install(pg_agent_app_scope(s->app), s->config.plugin,
                                  &cfg, sizeof(cfg), &s->scope);
  if (z != PG_OK) return z;
  z = pg_service_acquire(s->scope, PG_NAME(PG_CODEMODE_TOOLS), 1, &s->lease);
  if (z != PG_OK) {
    pg_scope_dispose(s->scope);
    s->scope = NULL;
  }
  return z;
}

void pg_code_end(pg_code_session *s) {
  if (!s) return;
  pg_agent_app_session(s->app)->refresh_declarations = NULL;
  s->nested = (pangu_loop_config){0};
  free(s->sources);
  free(s->slots);
  free(s->visible);
  s->sources = s->visible = NULL;
  s->slots = NULL;
  s->extra = NULL;
  s->count = 0;
  s->dirty = s->replaced = 0;
}
void pg_code_reset(pg_code_session *s) {
  if (!s) return;
  pg_code_end(s);
  if (s->lease) pg_lease_release(s->lease);
  if (s->scope) pg_scope_dispose(s->scope);
  s->lease = NULL;
  s->scope = NULL;
}
void pg_code_destroy(pg_code_session *s) {
  pg_code_reset(s);
  free(s);
}

/* The app holds the current source lease and approval wrappers until end().
 * Only the plugin scope and its private store survive across runs. */
pg_status pg_code_begin(pg_code_session *s, unsigned flags,
                        const pangu_loop_config *cfg, pangu_loop_config *extra) {
  if (!s) return PG_OK;
  s->flags = flags | s->config.flags;
  if (s->flags & PG_APP_CODEMODE_ONLY) s->flags |= PG_APP_CODEMODE;
  if (cfg->tool_count > SIZE_MAX / sizeof(pangu_tool) - 2) return PG_NOMEM;
  if (cfg->tool_count && !cfg->tools) return PG_INVALID;
  if (cfg->tool_count) {
    s->sources = calloc(cfg->tool_count, sizeof(*s->sources));
    s->slots = calloc(cfg->tool_count, sizeof(*s->slots));
    if (!s->sources || !s->slots) return PG_NOMEM;
  }
  s->nested = *cfg;
  s->nested.tools = s->sources;
  s->nested.tool_count = 0;
  const unsigned defaults = s->flags;
  int filtered = 0;
  for (size_t i = 0; i < cfg->tool_count; ++i) {
    pangu_slice name = cfg->tools[i].name;
    if (!name.data || !name.len) return PG_INVALID;
    pg_tool_exposure e = s->config.exposure
        ? s->config.exposure(s->config.exposure_ctx, name) : PG_EXPOSE_DEFAULT;
    if (e < PG_EXPOSE_DEFAULT || e > PG_EXPOSE_HIDDEN) return PG_INVALID;
    if (e == PG_EXPOSE_HIDDEN) { filtered = 1; continue; }
    if (e == PG_EXPOSE_DEFAULT && name.len > 5 && !memcmp(name.data, "mcp__", 5)) {
      if (defaults & PG_APP_TOOL_SEARCH) e = PG_EXPOSE_DEFERRED;
      else if (defaults & PG_APP_CODEMODE) e = PG_EXPOSE_CODEMODE;
    }
    if (e == PG_EXPOSE_DEFERRED) s->flags |= PG_APP_TOOL_SEARCH;
    if (e == PG_EXPOSE_CODEMODE) s->flags |= PG_APP_CODEMODE;
    size_t j = s->nested.tool_count++;
    s->sources[j] = cfg->tools[i];
    s->slots[j].exposure = e;
  }
  if (!s->flags && !filtered) return PG_OK;
  s->visible = calloc(cfg->tool_count + 2, sizeof(*s->visible));
  if (!s->visible) return PG_NOMEM;
  if (!s->flags) return PG_OK;
  pg_status z = install(s);
  if (z != PG_OK) return z;
  const pg_tools_service *tools = pg_lease_table(s->lease);
  if (!tools || tools->count != 2 || !tools->tools ||
      !named(tools->tools[0].name, "codemode") ||
      !named(tools->tools[1].name, "tool_search")) return PG_ABI;
  if (lookup(s, tools->tools[0].name) || lookup(s, tools->tools[1].name))
    return PG_INVALID;
  extra->tools = tools->tools;
  extra->tool_count = tools->count;
  return PG_OK;
}

static pangu_status declarations(pg_code_session *s) {
  pangu_session *session = pg_agent_app_session(s->app);
  for (size_t i = 0; i < s->nested.tool_count; ++i) s->slots[i].loaded = 0;
  if (s->flags & PG_APP_TOOL_SEARCH) {
    for (uint64_t id = pg_session_leaf(session); id;) {
      pg_session_entry e;
      if (pg_session_entry_at(session, id - 1, &e) != PG_SESSION_OK)
        return PANGU_INVALID;
      id = e.parent;
      if (e.kind == PG_ENTRY_RESET) break;
      const pangu_message *m = e.message;
      if (!m || m->role != PANGU_TOOL_RESULT || m->is_error ||
          !named(m->tool_name, "tool_search") || !m->details_json.len) continue;
      yyjson_read_err err;
      yyjson_doc *doc = yyjson_read_opts((char *)m->details_json.data,
                                         m->details_json.len, 0, NULL, &err);
      if (!doc) {
        if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) return PANGU_NOMEM;
        continue;
      }
      yyjson_val *names = yyjson_obj_get(yyjson_doc_get_root(doc), "loaded"), *v;
      size_t i, n;
      yyjson_arr_foreach(names, i, n, v) {
        if (!yyjson_is_str(v)) continue;
        code_slot *slot = lookup(s, (pangu_slice){yyjson_get_str(v), yyjson_get_len(v)});
        if (slot && (slot->exposure == PG_EXPOSE_DEFERRED ||
                     slot->exposure == PG_EXPOSE_CODEMODE)) slot->loaded = 1;
      }
      yyjson_doc_free(doc);
    }
  }
  s->count = 0;
  for (size_t i = 0; i < s->nested.tool_count; ++i) {
    code_slot slot = s->slots[i];
    if (slot.loaded || (!(s->flags & PG_APP_CODEMODE_ONLY) &&
                        slot.exposure <= PG_EXPOSE_DIRECT))
      s->visible[s->count++] = s->sources[i];
  }
  if (s->flags & PG_APP_CODEMODE) s->visible[s->count++] = s->extra[0];
  if (s->flags & PG_APP_TOOL_SEARCH) s->visible[s->count++] = s->extra[1];
  s->dirty = 0;
  return PANGU_OK;
}

pg_status pg_code_bind(pg_code_session *s, pangu_loop_config *cfg,
                       const pangu_loop_config *extra, pangu_prepare_update_fn next) {
  if (!s || !s->visible) return PG_OK;
  s->extra = extra->tools;
  if (declarations(s) != PANGU_OK) return PG_FAILED;
  cfg->tools = s->visible;
  cfg->tool_count = s->count;
  cfg->override_fields |= PANGU_RUN_OVERRIDE_TOOLS;
  if (s->flags & PG_APP_TOOL_SEARCH)
    pg_agent_app_session(s->app)->refresh_declarations = next;
  return PG_OK;
}

pangu_status pg_code_refresh(pg_code_session *s, pangu_request_update *update) {
  if (!s || !s->visible) return PANGU_OK;
  /* An explicit caller tool replacement takes precedence over discovery. */
  if (update->fields & PANGU_UPDATE_TOOLS) s->replaced = 1;
  if (s->replaced || !s->dirty) return PANGU_OK;
  pangu_status z = declarations(s);
  if (z != PANGU_OK) return z;
  update->fields |= PANGU_UPDATE_TOOLS;
  update->tools = s->visible;
  update->tool_count = s->count;
  return PANGU_OK;
}
