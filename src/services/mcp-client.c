/* Shared MCP client behavior for stdio and HTTP; Pi snapshot in service TODO.
 */
#include "mcp-client.h"
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s, sizeof(s) - 1})
static int same(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) &&
         !memcmp(yyjson_get_str(v), s, strlen(s));
}
static pangu_slice slice(yyjson_val *v) {
  return (pangu_slice){yyjson_get_str(v), yyjson_get_len(v)};
}
/* Pi protocol/content.ts blockToLlmContent. Keep embedded NUL bytes. */
static int label(pangu_content *block, char **owned, pangu_slice a,
                 pangu_slice b, pangu_slice c, pangu_slice d, pangu_slice e) {
  pangu_slice parts[] = {a, b, c, d, e};
  size_t len = 0;
  for (size_t i = 0; i < 5; ++i) {
    if (parts[i].len >= SIZE_MAX - len)
      return 0;
    len += parts[i].len;
  }
  char *text = malloc(len + 1);
  if (!text)
    return 0;
  *owned = text;
  block->data = (pangu_slice){text, len};
  for (size_t i = 0; i < 5; ++i) {
    if (parts[i].len)
      memcpy(text, parts[i].data, parts[i].len);
    text += parts[i].len;
  }
  *text = 0;
  return 1;
}
static pangu_slice field(yyjson_val *obj, const char *name) {
  yyjson_val *v = yyjson_obj_get(obj, name);
  return yyjson_is_str(v) ? slice(v) : SL("undefined");
}
int pg_mcp_progress_start(client *c, const char *method, uint64_t id,
                          yyjson_mut_doc *d, yyjson_mut_val *params) {
  if (!id || !c->cfg.progress || strcmp(method, "tools/call")) return 1;
  yyjson_mut_val *meta = yyjson_mut_obj_add_obj(d, params, "_meta");
  if (!meta || !yyjson_mut_obj_add_uint(d, meta, "progressToken", id)) return 0;
  c->progress_id = id;
  c->progress_ms = 0;
  return 1;
}
int pg_mcp_notification(client *c, yyjson_val *frame, uint64_t now_ms) {
  pg_mcp_events *events = &c->cfg.events;
  if (events->notification) {
    size_t len;
    char *json = yyjson_val_write(frame, 0, &len);
    if (!json) return 0;
    events->notification(events->ctx, (pangu_slice){json, len});
    free(json);
  }
  if (!c->progress_id || !same(yyjson_obj_get(frame, "method"), "notifications/progress"))
    return 1;
  yyjson_val *params = yyjson_obj_get(frame, "params");
  yyjson_val *token = yyjson_obj_get(params, "progressToken");
  if (!yyjson_is_uint(token) || yyjson_get_uint(token) != c->progress_id ||
      !yyjson_is_num(yyjson_obj_get(params, "progress"))) return 1;
  size_t n;
  char *json = yyjson_val_write(params, 0, &n);
  if (!json) return 0;
  c->progress_ms = now_ms;
  c->cfg.progress(c->cfg.progress_ctx, (pangu_slice){json, n});
  free(json);
  return 1;
}
static char *copy(const char *s, size_t n) {
  if (n == SIZE_MAX)
    return NULL;
  char *p = malloc(n + 1);
  if (p) {
    if (n)
      memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}
static pangu_status request(client *c, const char *m, yyjson_val *p,
                            pangu_core *core, yyjson_doc **out) {
  return c->request(c, m, p, core, out);
}
static pangu_status send_message(client *c, const char *m, yyjson_val *p,
                                 uint64_t id) {
  return c->send(c, m, p, id);
}
static pangu_status validate(void *ctx, pangu_slice schema, pangu_slice args) {
  tool_context *t = ctx;
  return t->client->cfg.validate(t->client->cfg.validator_ctx, schema, args);
}
static pangu_status tool_error(pangu_tool_sink sink, void *out,
                               const char *text) {
  pangu_content block = {.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  pangu_message m = {.role = PANGU_TOOL_RESULT,
                     .content = &block,
                     .content_count = 1,
                     .is_error = 1};
  return sink(out, &m, 1);
}
static pangu_status execute(void *ctx, pangu_core *core,
                            const pangu_content *call, pangu_tool_sink sink,
                            void *out) {
  tool_context *t = ctx;
  client *c = t->client;
  yyjson_doc *args = yyjson_read(call->data.data, call->data.len, 0);
  if (!args || !yyjson_is_obj(yyjson_doc_get_root(args))) {
    yyjson_doc_free(args);
    return tool_error(sink, out, "Invalid MCP tool arguments");
  }
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d) {
    yyjson_doc_free(args);
    return PANGU_NOMEM;
  }
  yyjson_mut_val *p = yyjson_mut_obj(d),
                 *a = yyjson_val_mut_copy(d, yyjson_doc_get_root(args));
  int ok = p && a && yyjson_mut_obj_add_str(d, p, "name", t->remote) &&
           yyjson_mut_obj_add_val(d, p, "arguments", a);
  yyjson_mut_doc_set_root(d, p);
  size_t n = 0;
  char *json = ok ? yyjson_mut_write(d, 0, &n) : NULL;
  yyjson_mut_doc_free(d);
  yyjson_doc_free(args);
  if (!json)
    return PANGU_NOMEM;
  yyjson_doc *params = yyjson_read(json, n, 0);
  free(json);
  if (!params)
    return PANGU_NOMEM;
  yyjson_doc *reply = NULL;
  pangu_status st =
      request(c, "tools/call", yyjson_doc_get_root(params), core, &reply);
  yyjson_doc_free(params);
  if (st == PANGU_CANCELLED || st == PANGU_NOMEM)
    return st;
  if (st != PANGU_OK)
    return tool_error(sink, out, c->last_error);
  yyjson_val *root = yyjson_doc_get_root(reply),
             *error = yyjson_obj_get(root, "error"),
             *result = yyjson_obj_get(root, "result");
  char *details = yyjson_val_write(error ? error : result, 0, &n);
  if (!details) {
    yyjson_doc_free(reply);
    return PANGU_NOMEM;
  }
  pangu_message m = {.role = PANGU_TOOL_RESULT, .details_json = {details, n}};
  pangu_content single = {.kind = PANGU_TEXT};
  pangu_content *blocks = NULL;
  char **owned = NULL;
  char *structured = NULL;
  if (error) {
    single.data = slice(yyjson_obj_get(error, "message"));
    m.is_error = 1;
    m.content = &single;
    m.content_count = 1;
  } else {
    yyjson_val *content = yyjson_obj_get(result, "content"),
               *sc = yyjson_obj_get(result, "structuredContent");
    if (!yyjson_is_obj(result) || (content && !yyjson_is_arr(content))) {
      free(details);
      yyjson_doc_free(reply);
      return tool_error(sink, out, "Invalid MCP tools/call result");
    }
    m.is_error = yyjson_is_true(yyjson_obj_get(result, "isError"));
    if (sc) {
      size_t len = 0;
      structured = yyjson_val_write(sc, YYJSON_WRITE_PRETTY_TWO_SPACES, &len);
      if (!structured) {
        free(details);
        yyjson_doc_free(reply);
        return PANGU_NOMEM;
      }
      m.structured_json = (pangu_slice){structured, len};
    }
    size_t count = yyjson_arr_size(content);
    if (count) {
      blocks = calloc(count, sizeof(*blocks));
      owned = calloc(count, sizeof(*owned));
      if (!blocks || !owned) {
        free(owned);
        free(blocks);
        free(structured);
        free(details);
        yyjson_doc_free(reply);
        return PANGU_NOMEM;
      }
      size_t i, max;
      yyjson_val *v;
      yyjson_arr_foreach(content, i, max, v) {
        blocks[i].kind = PANGU_TEXT;
        yyjson_val *type = yyjson_obj_get(v, "type");
        if (same(type, "text") && yyjson_is_str(yyjson_obj_get(v, "text")))
          blocks[i].data = slice(yyjson_obj_get(v, "text"));
        else if (same(type, "image") &&
                 yyjson_is_str(yyjson_obj_get(v, "data")) &&
                 yyjson_is_str(yyjson_obj_get(v, "mimeType"))) {
          blocks[i].kind = PANGU_IMAGE;
          blocks[i].data = slice(yyjson_obj_get(v, "data"));
          blocks[i].mime_type = slice(yyjson_obj_get(v, "mimeType"));
        } else {
          int ok = 1;
          if (same(type, "resource")) {
            yyjson_val *r = yyjson_obj_get(v, "resource");
            pangu_slice mime = field(r, "mimeType");
            if (yyjson_is_str(yyjson_obj_get(r, "text")))
              blocks[i].data = field(r, "text");
            else if (mime.len >= 6 && !memcmp(mime.data, "image/", 6) &&
                     yyjson_is_str(yyjson_obj_get(r, "blob"))) {
              blocks[i].kind = PANGU_IMAGE;
              blocks[i].mime_type = mime;
              blocks[i].data = field(r, "blob");
            } else {
              if (!yyjson_is_str(yyjson_obj_get(r, "mimeType")))
                mime = SL("unknown type");
              ok = label(blocks+i, owned+i, SL("[binary resource "),
                         field(r, "uri"), SL(" ("), mime, SL(") omitted]"));
            }
          } else if (same(type, "audio"))
            ok = label(blocks+i, owned+i, SL("[audio "), field(v, "mimeType"),
                       SL(" omitted]"), SL(""), SL(""));
          else if (same(type, "resource_link"))
            ok = label(blocks+i, owned+i, field(v, "name"), SL(": "),
                       field(v, "uri"), SL(""), SL(""));
          else
            ok = label(blocks+i, owned+i, SL("[unsupported MCP content "),
                       field(v, "type"), SL("]"), SL(""), SL(""));
          if (!ok) {
            st = PANGU_NOMEM;
            m.content_count = i;
            goto cleanup;
          }
        }
      }
      m.content = blocks;
      m.content_count = count;
    } else if (sc) {
      single.data = m.structured_json;
      m.content = &single;
      m.content_count = 1;
    }
  }
  st = sink(out, &m, 1);
cleanup:
  if (owned)
    for (size_t i = 0; i < m.content_count; ++i)
      free(owned[i]);
  free(owned);
  free(blocks);
  free(structured);
  free(details);
  yyjson_doc_free(reply);
  return st;
}
pangu_slice pg_mcp_tool_definition(const pangu_tool *tool) {
  if (!tool || tool->execute != execute || !tool->ctx)
    return (pangu_slice){0};
  return ((const tool_context *)tool->ctx)->definition;
}
static pg_status discover(client *connection, tool_catalog *c, pangu_core *core) {
  pg_name prefix = connection->prefix;
  char **cursors = NULL;
  size_t cursor_count = 0;
  pg_status st = PG_FAILED;
  for (size_t page = 0; page < 1000; ++page) {
    yyjson_mut_doc *pd = yyjson_mut_doc_new(NULL);
    if (!pd) {
      st = PG_NOMEM;
      break;
    }
    yyjson_mut_val *po = yyjson_mut_obj(pd);
    int ok = po && (!cursor_count ||
                    yyjson_mut_obj_add_str(pd, po, "cursor",
                                           cursors[cursor_count - 1]));
    yyjson_mut_doc_set_root(pd, po);
    size_t n;
    char *encoded = ok ? yyjson_mut_write(pd, 0, &n) : NULL;
    yyjson_mut_doc_free(pd);
    if (!encoded) {
      st = PG_NOMEM;
      break;
    }
    yyjson_doc *params = yyjson_read(encoded, n, 0);
    free(encoded);
    if (!params) {
      st = PG_NOMEM;
      break;
    }
    yyjson_doc *reply = NULL;
    pangu_status rs =
        request(connection, "tools/list", yyjson_doc_get_root(params), core, &reply);
    yyjson_doc_free(params);
    if (rs != PANGU_OK)
      break;
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(reply), "result"),
               *tools = yyjson_obj_get(result, "tools"),
               *cursor = yyjson_obj_get(result, "nextCursor");
    if (!yyjson_is_arr(tools) ||
        (cursor && !yyjson_is_null(cursor) && !yyjson_is_str(cursor))) {
      yyjson_doc_free(reply);
      break;
    }
    size_t i, max;
    yyjson_val *v;
    int invalid = 0;
    yyjson_arr_foreach(tools, i, max, v) {
      yyjson_val *name = yyjson_obj_get(v, "name"),
                 *schema = yyjson_obj_get(v, "inputSchema"),
                 *desc = yyjson_obj_get(v, "description");
      size_t len = yyjson_get_len(name);
      if (!yyjson_is_str(name) || !len ||
          memchr(yyjson_get_str(name), 0, len) || !yyjson_is_obj(schema) ||
          (desc && !yyjson_is_str(desc)) || len > SIZE_MAX - prefix.size - 1) {
        invalid = 1;
        break;
      }
      size_t index = c->service.count;
      if (index >= SIZE_MAX / sizeof(pangu_tool) - 1 ||
          index >= SIZE_MAX / sizeof(tool_context) - 1) {
        st = PG_NOMEM;
        invalid = 1;
        break;
      }
      pangu_tool *tt = realloc(c->tools, (index + 1) * sizeof(*tt));
      if (!tt) {
        st = PG_NOMEM;
        invalid = 1;
        break;
      }
      c->tools = tt;
      tool_context *cc = realloc(c->contexts, (index + 1) * sizeof(*cc));
      if (!cc) {
        st = PG_NOMEM;
        invalid = 1;
        break;
      }
      c->contexts = cc;
      char *local = malloc(prefix.size + len + 1),
           *remote = copy(yyjson_get_str(name), len),
           *description =
               copy(desc ? yyjson_get_str(desc) : "", yyjson_get_len(desc)),
           *sj = yyjson_val_write(schema, 0, &n);
      if (!local || !remote || !description || !sj) {
        free(local);
        free(remote);
        free(description);
        free(sj);
        st = PG_NOMEM;
        invalid = 1;
        break;
      }
      if (prefix.size)
        memcpy(local, prefix.data, prefix.size);
      memcpy(local + prefix.size, remote, len + 1);
      for (size_t j = 0; j < index; ++j)
        if (!strcmp(c->contexts[j].remote, remote))
          invalid = 1;
      if (invalid) {
        free(local);
        free(remote);
        free(description);
        free(sj);
        break;
      }
      size_t definition_len;
      char *definition = yyjson_val_write(v, 0, &definition_len);
      if (!definition) {
        free(local);
        free(remote);
        free(description);
        free(sj);
        st = PG_NOMEM;
        invalid = 1;
        break;
      }
      c->contexts[index] = (tool_context){connection, remote,
                                         {definition, definition_len}};
      c->tools[index] =
          (pangu_tool){.name = {local, prefix.size + len},
                       .description = {description, yyjson_get_len(desc)},
                       .schema_json = {sj, n},
                       .validate = validate,
                       .execute = execute,
                       .execution_mode = PANGU_TOOLS_SEQUENTIAL};
      ++c->service.count;
    }
    if (invalid) {
      yyjson_doc_free(reply);
      break;
    }
    if (!cursor || yyjson_is_null(cursor) || !yyjson_get_len(cursor)) {
      yyjson_doc_free(reply);
      st = PG_OK;
      break;
    }
    if (memchr(yyjson_get_str(cursor), 0, yyjson_get_len(cursor))) {
      yyjson_doc_free(reply);
      break;
    }
    char *next = copy(yyjson_get_str(cursor), yyjson_get_len(cursor));
    if (!next) {
      yyjson_doc_free(reply);
      st = PG_NOMEM;
      break;
    }
    for (size_t j = 0; j < cursor_count; ++j)
      if (!strcmp(cursors[j], next))
        invalid = 1;
    yyjson_doc_free(reply);
    if (invalid) {
      free(next);
      break;
    }
    char **cs = realloc(cursors, (cursor_count + 1) * sizeof(*cs));
    if (!cs) {
      free(next);
      st = PG_NOMEM;
      break;
    }
    cursors = cs;
    cursors[cursor_count++] = next;
  }
  for (size_t i = 0; i < cursor_count; ++i)
    free(cursors[i]);
  free(cursors);
  if (st == PG_OK) {
    c->service.tools = c->tools;
    for (size_t i = 0; i < c->service.count; ++i)
      c->tools[i].ctx = &c->contexts[i];
  }
  return st;
}
void pg_mcp_client_closed(client *c) {
  if (!c->published) return;
  c->published = 0;
  if (c->cfg.events.closed) c->cfg.events.closed(c->cfg.events.ctx);
}
static void clear_catalog(tool_catalog *c) {
  for (size_t i = 0; i < c->service.count; ++i) {
    free((void *)c->tools[i].name.data);
    free((void *)c->tools[i].description.data);
    free((void *)c->tools[i].schema_json.data);
    free(c->contexts[i].remote);
    free((void *)c->contexts[i].definition.data);
  }
  free(c->tools);
  free(c->contexts);
}
void pg_mcp_client_clear(client *c) {
  pg_mcp_client_closed(c);
  free((void *)c->info.data);
  yyjson_doc_free(c->roots);
  free((void *)c->prefix.data);
  clear_catalog(&c->initial);
}
/* Pi client.ts listPage/listAll and validateReadResourceResult. */
static pangu_status resource_query(void *ctx, pangu_core *core,
                                   pg_mcp_operation op, const pangu_slice *arg,
                                   pangu_slice *out) {
  if (!out) return PANGU_INVALID;
  *out = (pangu_slice){0};
  if (!ctx || (unsigned)op > PG_MCP_READ || (arg && arg->len && !arg->data) ||
      (op == PG_MCP_READ && (!arg || !arg->len)))
    return PANGU_INVALID;
  const char *methods[] = {"resources/list", "resources/templates/list", "resources/read"};
  const char *keys[] = {"resources", "resourceTemplates", "contents"};
  const char *uri = op == PG_MCP_TEMPLATES ? "uriTemplate" : "uri";
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d) return PANGU_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, root);
  yyjson_mut_val *items = root ? yyjson_mut_obj_add_arr(d, root, keys[op]) : NULL;
  yyjson_mut_val *seen = yyjson_mut_obj(d);
  pangu_status status = PANGU_NOMEM;
  pangu_slice input = arg ? *arg : (pangu_slice){0};
  yyjson_doc *reply = NULL;
  if (!seen || !items) goto done;
  for (size_t page = 0; page < 1000; ++page) {
    status = PANGU_NOMEM;
    yyjson_mut_val *params = yyjson_mut_obj(d);
    if (!params || (input.len && !yyjson_mut_obj_add_strn(d, params,
        op == PG_MCP_READ ? "uri" : "cursor", input.data, input.len))) goto done;
    size_t len;
    char *json = yyjson_mut_val_write(params, 0, &len);
    if (!json) goto done;
    yyjson_doc *request_doc = yyjson_read(json, len, 0);
    free(json);
    if (!request_doc) goto done;
    status = request(ctx, methods[op], yyjson_doc_get_root(request_doc), core, &reply);
    yyjson_doc_free(request_doc);
    if (status) goto done;
    status = PANGU_TOOL_ERROR;
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(reply), "result");
    yyjson_val *values = yyjson_obj_get(result, keys[op]);
    yyjson_val *cursor = op == PG_MCP_READ ? NULL : yyjson_obj_get(result, "nextCursor");
    if (!yyjson_is_arr(values) || (cursor && !yyjson_is_null(cursor) && !yyjson_is_str(cursor))) goto done;
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(values, i, n, v) {
      yyjson_val *u = yyjson_obj_get(v, uri), *name = yyjson_obj_get(v, "name");
      if (!yyjson_is_str(u)) goto done;
      if (op == PG_MCP_READ) {
        if (!yyjson_is_str(yyjson_obj_get(v, "text")) && !yyjson_is_str(yyjson_obj_get(v, "blob"))) goto done;
      } else if (name && !yyjson_is_str(name)) goto done;
      yyjson_mut_val *item = yyjson_val_mut_copy(d, v);
      if (!item || !yyjson_mut_arr_append(items, item) ||
          (op != PG_MCP_READ && !name && !yyjson_mut_obj_add_strncpy(
              d, item, "name", yyjson_get_str(u), yyjson_get_len(u)))) {
        status = PANGU_NOMEM;
        goto done;
      }
    }
    pangu_slice next = slice(cursor);
    if (!next.len || arg) {
      status = PANGU_NOMEM;
      if (next.len && !yyjson_mut_obj_add_strn(d, root, "nextCursor", next.data, next.len)) goto done;
      char *data = yyjson_mut_write(d, 0, &len);
      if (data) {
        *out = (pangu_slice){data, len};
        status = PANGU_OK;
      }
      goto done;
    }
    if (yyjson_mut_obj_getn(seen, next.data, next.len)) goto done;
    yyjson_mut_val *key = yyjson_mut_strncpy(d, next.data, next.len);
    if (!key || !yyjson_mut_obj_add(seen, key, yyjson_mut_true(d))) {
      status = PANGU_NOMEM;
      goto done;
    }
    input = (pangu_slice){yyjson_mut_get_str(key), next.len};
    yyjson_doc_free(reply);
    reply = NULL;
  }
done:
  yyjson_doc_free(reply);
  yyjson_mut_doc_free(d);
  return status;
}
static void release_resource(pangu_slice v) { free((void *)v.data); }
static pangu_slice server_info(void *ctx) { return ((client *)ctx)->info; }
static const pg_mcp_resources_service resources = {resource_query, release_resource, server_info};
static pg_status resource_key(pg_name tools, pg_name *key) {
  const char prefix[] = "pangu.mcp.resources.";
  size_t n = sizeof(prefix)-1;
  if (!tools.data || !tools.size || tools.size > SIZE_MAX-n) return PG_INVALID;
  char *name = malloc(n+tools.size);
  if (!name) return PG_NOMEM;
  memcpy(name, prefix, n);
  memcpy(name+n, tools.data, tools.size);
  *key = (pg_name){name, n+tools.size};
  return PG_OK;
}
static pg_status resource_binding(pg_scope *scope, pg_name tools, client *c, pg_lease **lease) {
  pg_name key;
  pg_status z = resource_key(tools, &key);
  if (z) return z;
  pg_status st = c ? pg_service_register(scope, key, 1, &resources, c)
                   : pg_service_acquire(scope, key, 1, lease);
  free((void *)key.data);
  return st;
}
pg_status pg_mcp_resources_acquire(pg_scope *scope, pg_name tools, pg_lease **lease) {
  if (!lease) return PG_INVALID;
  *lease = NULL;
  return resource_binding(scope, tools, NULL, lease);
}
typedef struct {
  pg_name tools;
  pangu_core *core;
} refresh_config;

static void release_catalog(void *ctx) {
  clear_catalog(ctx);
  free(ctx);
}

static pg_status refresh_apply(pg_scope *scope, const void *data, size_t size) {
  if (!data || size != sizeof(refresh_config)) return PG_INVALID;
  const refresh_config *cfg = data;
  const pg_lease *lease = pg_scope_dependency(scope, 0);
  if (pg_lease_table(lease) != &resources) return PG_ABI;
  client *connection = pg_lease_context(lease);
  if (!connection || !connection->published) return PG_CLOSED;
  tool_catalog *c = calloc(1, sizeof(*c));
  if (!c) return PG_NOMEM;
  pg_status st = pg_scope_defer(scope, release_catalog, c);
  if (st) { free(c); return st; }
  st = discover(connection, c, cfg->core);
  if (st) return st;
  if (cfg->core && pangu_core_is_cancelled(cfg->core)) return PG_FAILED;
  return pg_service_register(scope, cfg->tools, 1, &c->service, connection);
}

pg_status pg_mcp_tools_refresh(pg_scope *root, pg_name tools, pangu_core *core,
                               pg_scope **out) {
  if (!out) return PG_INVALID;
  *out = NULL;
  pg_dependency dep = {.abi = 1};
  pg_status z = resource_key(tools, &dep.name);
  if (z) return z;
  /* Depend on the stable transport, never on an older catalog generation. */
  pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
                      PG_NAME("pangu.mcp.refresh"), &dep, 1, refresh_apply};
  refresh_config cfg = {tools, core};
  z = pg_plugin_install(root, &plugin, &cfg, sizeof(cfg), out);
  free((void *)dep.name.data);
  return z;
}

pg_status pg_mcp_client_publish(client *c, pg_scope *scope,
                                pg_name service_name, pg_name prefix) {
  pangu_slice roots = c->cfg.events.roots_json;
  if (roots.len) {
    if (!roots.data) return PG_INVALID;
    c->roots = yyjson_read(roots.data, roots.len, 0);
    yyjson_val *list = yyjson_doc_get_root(c->roots), *v;
    if (!yyjson_is_arr(list)) return PG_INVALID;
    size_t i, n;
    yyjson_arr_foreach(list, i, n, v) {
      yyjson_val *name = yyjson_obj_get(v, "name");
      if (!yyjson_is_str(yyjson_obj_get(v, "uri")) || (name && !yyjson_is_str(name)))
        return PG_INVALID;
    }
  }
  const char *init = c->roots ?
      "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"roots\":{}},"
      "\"clientInfo\":{\"name\":\"PanGu\",\"version\":\"1\"}}" :
      "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
      "\"clientInfo\":{\"name\":\"PanGu\",\"version\":\"1\"}}";
  yyjson_doc *params = yyjson_read(init, strlen(init), 0), *reply = NULL;
  if (!params)
    return PG_NOMEM;
  pangu_status rs =
      request(c, "initialize", yyjson_doc_get_root(params), NULL, &reply);
  yyjson_doc_free(params);
  if (rs != PANGU_OK)
    return rs == PANGU_NOMEM ? PG_NOMEM : PG_FAILED;
  yyjson_val *r = yyjson_obj_get(yyjson_doc_get_root(reply), "result"),
             *version = yyjson_obj_get(r, "protocolVersion"),
             *info = yyjson_obj_get(r, "serverInfo"),
             *instructions = yyjson_obj_get(r, "instructions");
  int ok = yyjson_is_obj(r) &&
           yyjson_is_obj(yyjson_obj_get(r, "capabilities")) &&
           yyjson_is_str(yyjson_obj_get(info, "name")) &&
           yyjson_is_str(yyjson_obj_get(info, "version")) &&
           (!instructions || yyjson_is_str(instructions)) &&
           (same(version, "2025-11-25") || same(version, "2025-06-18") ||
            same(version, "2025-03-26") || same(version, "2024-11-05"));
  yyjson_val *caps = yyjson_obj_get(r, "capabilities");
  int resources_only = yyjson_is_obj(yyjson_obj_get(caps, "resources")) &&
                       !yyjson_obj_get(caps, "tools");
  if (ok && c->set_version)
    ok = c->set_version(c, slice(version)) == PANGU_OK;
  if (ok) c->info.data = yyjson_val_write(r, 0, &c->info.len);
  yyjson_doc_free(reply);
  if (!ok) return PG_FAILED;
  if (!c->info.data) return PG_NOMEM;
  if (send_message(c, "notifications/initialized", NULL, 0) != PANGU_OK)
    return PG_FAILED;
  if (prefix.size) {
    c->prefix = (pg_name){copy(prefix.data, prefix.size), prefix.size};
    if (!c->prefix.data) return PG_NOMEM;
  }
  pg_status st = resources_only ? PG_OK : discover(c, &c->initial, NULL);
  if (st)
    return st;
  st = resource_binding(scope, service_name, c, NULL);
  if (!st) st = pg_service_register(scope, service_name, 1, &c->initial.service, c);
  c->published = !st;
  return st;
}

/* Explicitly advertised roots and ping only. */
yyjson_mut_doc *pg_mcp_client_server_response(client *c, yyjson_val *root) {
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return NULL;
  yyjson_mut_val *r = yyjson_mut_obj(d),
                 *id = yyjson_val_mut_copy(d, yyjson_obj_get(root, "id")),
                 *result = yyjson_mut_obj(d);
  int ok = r && id && result &&
           yyjson_mut_obj_add_str(d, r, "jsonrpc", "2.0") &&
           yyjson_mut_obj_add_val(d, r, "id", id);
  if (c->roots && same(yyjson_obj_get(root, "method"), "roots/list")) {
    yyjson_mut_val *list = yyjson_val_mut_copy(d, yyjson_doc_get_root(c->roots));
    ok = ok && list && yyjson_mut_obj_add_val(d, result, "roots", list) &&
         yyjson_mut_obj_add_val(d, r, "result", result);
  } else if (same(yyjson_obj_get(root, "method"), "ping"))
    ok = ok && yyjson_mut_obj_add_val(d, r, "result", result);
  else
    ok = ok && yyjson_mut_obj_add_int(d, result, "code", -32601) &&
         yyjson_mut_obj_add_str(d, result, "message", "Method not found") &&
         yyjson_mut_obj_add_val(d, r, "error", result);
  if (!ok) {
    yyjson_mut_doc_free(d);
    return NULL;
  }
  yyjson_mut_doc_set_root(d, r);
  return d;
}
