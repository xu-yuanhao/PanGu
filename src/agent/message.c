#include "../core/sampling.h"
/* Native adaptation of Pi message unions; Pi MIT license:
 * third-party/Pi-LICENSE. */
#include "internal.h"
#include <stdlib.h>
#include <string.h>
static pangu_slice slice(yyjson_val *v) {
  return (pangu_slice){yyjson_get_str(v), yyjson_get_len(v)};
}
static int str(yyjson_mut_doc *d, yyjson_mut_val *o, const char *k,
               pangu_slice v) {
  return yyjson_mut_obj_add_strncpy(d, o, k, v.data ? v.data : "", v.len);
}
/* NULL is absent; a non-NULL zero-length slice is explicitly empty. */
static int optional_str(yyjson_mut_doc *d, yyjson_mut_val *o,
                        const char *k, pangu_slice v) {
  return !v.data || str(d, o, k, v);
}
/* Journal encoding is sparse: values already represented by the C zero value
 * are omitted. Decode restores canonical explicit-empty strings, so this does
 * not change the message observable after reopen. Presence bits remain the
 * representation of explicit empty wire containers. */
static int sparse_str(yyjson_mut_doc *d, yyjson_mut_val *o,
                      const char *k, pangu_slice v) {
  return !v.len || str(d, o, k, v);
}
static int sparse_sint(yyjson_mut_doc *d, yyjson_mut_val *o,
                       const char *k, int64_t v) {
  return !v || yyjson_mut_obj_add_sint(d, o, k, v);
}
static int sparse_uint(yyjson_mut_doc *d, yyjson_mut_val *o,
                       const char *k, uint64_t v) {
  return !v || yyjson_mut_obj_add_uint(d, o, k, v);
}
static int sparse_real(yyjson_mut_doc *d, yyjson_mut_val *o,
                       const char *k, double v) {
  return v == 0.0 || yyjson_mut_obj_add_real(d, o, k, v);
}
static int sparse_bool(yyjson_mut_doc *d, yyjson_mut_val *o,
                       const char *k, int v) {
  return !v || yyjson_mut_obj_add_bool(d, o, k, v);
}
static int usage_present(const pangu_usage *u) {
  return u->input || u->output || u->cache_read || u->cache_write || u->total ||
         u->input_cost != 0.0 || u->output_cost != 0.0 ||
         u->cache_read_cost != 0.0 || u->cache_write_cost != 0.0 ||
         u->total_cost != 0.0 || u->has_cache_write_1h || u->has_reasoning ||
         u->has_total_from_provider || u->total_from_provider ||
         u->cache_write_1h || u->reasoning;
}
yyjson_mut_val *pg_encode_message(yyjson_mut_doc *d, const pangu_message *m) {
  yyjson_mut_val *o = yyjson_mut_obj(d), *a = yyjson_mut_arr(d), *u = NULL;
  if (!o || !a)
    return NULL;
  if (!yyjson_mut_obj_add_uint(d, o, "presence", m->presence))
    return NULL;
  if (!sparse_str(d, o, "custom_role", m->custom_role))
    return NULL;
  if (!sparse_str(d, o, "tool_call_id", m->tool_call_id))
    return NULL;
  if (!sparse_str(d, o, "tool_name", m->tool_name))
    return NULL;
  if (!sparse_str(d, o, "model", m->model))
    return NULL;
  if (!sparse_str(d, o, "provider", m->provider))
    return NULL;
  if (!sparse_str(d, o, "api", m->api))
    return NULL;
  if (!optional_str(d, o, "error", m->error))
    return NULL;
  if (!sparse_str(d, o, "details_json", m->details_json))
    return NULL;
  if (!sparse_str(d, o, "structured_json", m->structured_json))
    return NULL;
  if (!optional_str(d, o, "provider_thinking_level", m->provider_thinking_level))
    return NULL;
  if ((m->response_model.data &&
       !str(d, o, "response_model", m->response_model)) ||
      (m->response_id.data && !str(d, o, "response_id", m->response_id)) ||
      (m->raw_stop_reason.data &&
       !str(d, o, "raw_stop_reason", m->raw_stop_reason)))
    return NULL;
  if ((m->diagnostics_json.len &&
       !str(d, o, "diagnostics_json", m->diagnostics_json)) ||
      (m->deferred_json.len &&
       !str(d, o, "deferred_json", m->deferred_json)) ||
      (m->nested_calls_json.len &&
       !str(d, o, "nested_calls_json", m->nested_calls_json)) ||
      (m->has_end_turn &&
       !yyjson_mut_obj_add_bool(d, o, "end_turn", m->end_turn)))
    return NULL;
  if (!yyjson_mut_obj_add_sint(d, o, "role", (int64_t)m->role))
    return NULL;
  if (!sparse_sint(d, o, "stop_reason", (int64_t)m->stop_reason) ||
      ((m->thinking_level || (m->presence & PANGU_MESSAGE_HAS_THINKING_LEVEL)) &&
       !yyjson_mut_obj_add_sint(d, o, "thinking_level",
                                (int64_t)m->thinking_level)) ||
      !sparse_sint(d, o, "is_error", (int64_t)m->is_error) ||
      !sparse_sint(d, o, "terminate", (int64_t)m->terminate) ||
      !sparse_sint(d, o, "timestamp_ms", (int64_t)m->timestamp_ms) ||
      !sparse_sint(d, o, "has_duration", (int64_t)m->has_duration) ||
      !sparse_uint(d, o, "duration_ms", m->duration_ms))
    return NULL;
  if (usage_present(&m->usage) || (m->presence & PANGU_MESSAGE_HAS_USAGE)) {
    u = yyjson_mut_obj(d);
    if (!u ||
        !sparse_uint(d, u, "input", m->usage.input) ||
        !sparse_uint(d, u, "output", m->usage.output) ||
        !sparse_uint(d, u, "cache_read", m->usage.cache_read) ||
        !sparse_uint(d, u, "cache_write", m->usage.cache_write) ||
        !sparse_uint(d, u, "total", m->usage.total) ||
        !sparse_real(d, u, "input_cost", m->usage.input_cost) ||
        !sparse_real(d, u, "output_cost", m->usage.output_cost) ||
        !sparse_real(d, u, "cache_read_cost", m->usage.cache_read_cost) ||
        !sparse_real(d, u, "cache_write_cost", m->usage.cache_write_cost) ||
        !sparse_real(d, u, "total_cost", m->usage.total_cost) ||
        !sparse_bool(d, u, "has_cache_write_1h", m->usage.has_cache_write_1h) ||
        !sparse_bool(d, u, "has_reasoning", m->usage.has_reasoning) ||
        !sparse_bool(d, u, "has_total_from_provider",
                     m->usage.has_total_from_provider) ||
        !sparse_bool(d, u, "total_from_provider",
                     m->usage.total_from_provider) ||
        !sparse_uint(d, u, "cache_write_1h", m->usage.cache_write_1h) ||
        !sparse_uint(d, u, "reasoning", m->usage.reasoning) ||
        !yyjson_mut_obj_add_val(d, o, "usage", u))
      return NULL;
  }
  for (size_t i = 0; i < m->content_count; i++) {
    const pangu_content *c = &m->content[i];
    yyjson_mut_val *v = yyjson_mut_obj(d);
    if (!v || !sparse_uint(d, v, "kind", c->kind))
      return NULL;
    if (!sparse_str(d, v, "data", c->data))
      return NULL;
    if (!sparse_str(d, v, "mime_type", c->mime_type))
      return NULL;
    if (!sparse_str(d, v, "id", c->id))
      return NULL;
    if (!sparse_str(d, v, "name", c->name))
      return NULL;
    if (!optional_str(d, v, "signature", c->signature))
      return NULL;
    if (!optional_str(d, v, "tool_namespace", c->tool_namespace))
      return NULL;
    if (!sparse_bool(d, v, "has_redacted", c->has_redacted) ||
        !sparse_bool(d, v, "redacted", c->redacted))
      return NULL;
    if (!optional_str(d, v, "arguments_error", c->arguments_error))
      return NULL;
    if (!yyjson_mut_arr_add_val(a, v))
      return NULL;
  }
  if (m->content_count && !yyjson_mut_obj_add_val(d, o, "content", a))
    return NULL;
  a = yyjson_mut_arr(d);
  if (!a)
    return NULL;
  for (size_t i = 0; i < m->section_count; i++) {
    const pangu_system_section *v = &m->sections[i];
    yyjson_mut_val *x = yyjson_mut_obj(d);
    if (!x || !sparse_str(d, x, "name", v->name) ||
        !sparse_str(d, x, "value", v->value) ||
        !sparse_bool(d, x, "removed", v->removed) ||
        !yyjson_mut_arr_add_val(a, x))
      return NULL;
  }
  if (m->section_count && !yyjson_mut_obj_add_val(d, o, "sections", a))
    return NULL;
  a = yyjson_mut_arr(d);
  if (!a)
    return NULL;
  for (size_t i = 0; i < m->tools_added_count; i++) {
    const pangu_tool_declaration *v = &m->tools_added[i];
    yyjson_mut_val *x = yyjson_mut_obj(d);
    if (!x || !sparse_str(d, x, "name", v->name) ||
        !sparse_str(d, x, "description", v->description) ||
        !sparse_str(d, x, "schema_json", v->schema_json) ||
        !sparse_bool(d, x, "has_constrained_sampling",
                     v->has_constrained_sampling) ||
        !sparse_bool(d, x, "constrained_sampling",
                     v->constrained_sampling) ||
        (v->sampling.kind != PANGU_SAMPLING_NONE &&
         !yyjson_mut_obj_add_val(d, x, "sampling", pangu_sampling_json(d, v->sampling))) ||
        !yyjson_mut_arr_add_val(a, x))
      return NULL;
  }
  if (m->tools_added_count && !yyjson_mut_obj_add_val(d, o, "tools_added", a))
    return NULL;
  a = yyjson_mut_arr(d);
  if (!a)
    return NULL;
  for (size_t i = 0; i < m->tools_removed_count; i++) {
    pangu_slice v = m->tools_removed[i];
    if (!yyjson_mut_arr_add_strncpy(d, a, v.data ? v.data : "", v.len))
      return NULL;
  }
  if (m->tools_removed_count && !yyjson_mut_obj_add_val(d, o, "tools_removed", a))
    return NULL;
  return o;
}
static const char canonical_empty[] = "";
static pangu_slice read_sparse_str(yyjson_val *o, const char *key, int *bad) {
  yyjson_val *v = yyjson_obj_get(o, key);
  if (!v)
    return (pangu_slice){canonical_empty, 0};
  if (!yyjson_is_str(v)) {
    *bad = 1;
    return (pangu_slice){0};
  }
  return slice(v);
}
static int read_sparse_sint(yyjson_val *o, const char *key, int64_t *out) {
  yyjson_val *v = yyjson_obj_get(o, key);
  if (!v) {
    *out = 0;
    return 1;
  }
  if (!yyjson_is_int(v))
    return 0;
  *out = yyjson_get_sint(v);
  return 1;
}
static int read_sparse_uint(yyjson_val *o, const char *key, uint64_t *out) {
  yyjson_val *v = yyjson_obj_get(o, key);
  if (!v) {
    *out = 0;
    return 1;
  }
  if (!yyjson_is_uint(v))
    return 0;
  *out = yyjson_get_uint(v);
  return 1;
}
static int read_sparse_real(yyjson_val *o, const char *key, double *out) {
  yyjson_val *v = yyjson_obj_get(o, key);
  if (!v) {
    *out = 0.0;
    return 1;
  }
  if (!yyjson_is_num(v))
    return 0;
  *out = yyjson_get_num(v);
  return 1;
}
static int read_sparse_bool(yyjson_val *o, const char *key, int *out) {
  yyjson_val *v = yyjson_obj_get(o, key);
  if (!v) {
    *out = 0;
    return 1;
  }
  if (!yyjson_is_bool(v))
    return 0;
  *out = yyjson_get_bool(v);
  return 1;
}
pg_session_status pg_decode_message(yyjson_val *o, pangu_core *core) {
  pangu_message m = {0};
  pg_session_status status = PG_SESSION_CORRUPT;
  pangu_content *c = NULL;
  pangu_system_section *sections = NULL;
  pangu_tool_declaration *tools = NULL;
  pangu_slice *removed = NULL;
  yyjson_val *v, *a, *u;
  size_t i, max;
  if (!yyjson_is_obj(o))
    goto done;
  v = yyjson_obj_get(o, "presence");
  if (!yyjson_is_uint(v) || yyjson_get_uint(v) > UINT32_MAX)
    goto done;
  m.presence = (uint32_t)yyjson_get_uint(v);
  int sparse_bad = 0;
  m.custom_role = read_sparse_str(o, "custom_role", &sparse_bad);
  m.tool_call_id = read_sparse_str(o, "tool_call_id", &sparse_bad);
  m.tool_name = read_sparse_str(o, "tool_name", &sparse_bad);
  m.model = read_sparse_str(o, "model", &sparse_bad);
  m.provider = read_sparse_str(o, "provider", &sparse_bad);
  m.api = read_sparse_str(o, "api", &sparse_bad);
  if (sparse_bad)
    goto done;
  v = yyjson_obj_get(o, "error");
  if (v && !yyjson_is_str(v))
    goto done;
  m.error = slice(v);
  sparse_bad = 0;
  m.details_json = read_sparse_str(o, "details_json", &sparse_bad);
  m.structured_json = read_sparse_str(o, "structured_json", &sparse_bad);
  if (sparse_bad)
    goto done;
  v = yyjson_obj_get(o, "provider_thinking_level");
  if (v && !yyjson_is_str(v))
    goto done;
  m.provider_thinking_level = slice(v);
  v = yyjson_obj_get(o, "response_model");
  if (v && !yyjson_is_str(v))
    goto done;
  m.response_model = slice(v);
  v = yyjson_obj_get(o, "response_id");
  if (v && !yyjson_is_str(v))
    goto done;
  m.response_id = slice(v);
  v = yyjson_obj_get(o, "raw_stop_reason");
  if (v && !yyjson_is_str(v))
    goto done;
  m.raw_stop_reason = slice(v);
  v = yyjson_obj_get(o, "diagnostics_json");
  if (v && !yyjson_is_str(v))
    goto done;
  m.diagnostics_json = slice(v);
  v = yyjson_obj_get(o, "deferred_json");
  if (v && !yyjson_is_str(v))
    goto done;
  m.deferred_json = slice(v);
  v = yyjson_obj_get(o, "nested_calls_json");
  if (v && !yyjson_is_str(v))
    goto done;
  m.nested_calls_json = slice(v);
  v = yyjson_obj_get(o, "end_turn");
  if (v && !yyjson_is_bool(v))
    goto done;
  m.has_end_turn = v != NULL;
  m.end_turn = yyjson_get_bool(v);
  v = yyjson_obj_get(o, "role");
  if (!yyjson_is_int(v))
    goto done;
  m.role = yyjson_get_sint(v);
  int64_t scalar = 0;
  uint64_t scalar_u = 0;
  if (!read_sparse_sint(o, "stop_reason", &scalar))
    goto done;
  m.stop_reason = scalar;
  if (!read_sparse_sint(o, "thinking_level", &scalar))
    goto done;
  m.thinking_level = scalar;
  if (!read_sparse_sint(o, "is_error", &scalar))
    goto done;
  m.is_error = (int)scalar;
  if (!read_sparse_sint(o, "terminate", &scalar))
    goto done;
  m.terminate = (int)scalar;
  if (!read_sparse_sint(o, "timestamp_ms", &scalar))
    goto done;
  m.timestamp_ms = scalar;
  if (!read_sparse_sint(o, "has_duration", &scalar))
    goto done;
  m.has_duration = (int)scalar;
  if (!read_sparse_uint(o, "duration_ms", &scalar_u))
    goto done;
  m.duration_ms = scalar_u;
  if (m.role > PANGU_CUSTOM || m.stop_reason > PANGU_DEFERRED ||
      m.thinking_level > PANGU_THINKING_MAX)
    goto done;
  u = yyjson_obj_get(o, "usage");
  if (!u) {
    if (m.presence & PANGU_MESSAGE_HAS_USAGE)
      goto done;
  } else {
    if (!yyjson_is_obj(u))
      goto done;
    uint64_t usage_u = 0;
    double usage_d = 0.0;
    int usage_b = 0;
#define READ_USAGE_UINT(key, field) do {     if (!read_sparse_uint(u, key, &usage_u)) goto done;     field = usage_u;   } while (0)
#define READ_USAGE_REAL(key, field) do {     if (!read_sparse_real(u, key, &usage_d)) goto done;     field = usage_d;   } while (0)
#define READ_USAGE_BOOL(key, field) do {     if (!read_sparse_bool(u, key, &usage_b)) goto done;     field = usage_b;   } while (0)
    READ_USAGE_UINT("input", m.usage.input);
    READ_USAGE_UINT("output", m.usage.output);
    READ_USAGE_UINT("cache_read", m.usage.cache_read);
    READ_USAGE_UINT("cache_write", m.usage.cache_write);
    READ_USAGE_UINT("total", m.usage.total);
    READ_USAGE_REAL("input_cost", m.usage.input_cost);
    READ_USAGE_REAL("output_cost", m.usage.output_cost);
    READ_USAGE_REAL("cache_read_cost", m.usage.cache_read_cost);
    READ_USAGE_REAL("cache_write_cost", m.usage.cache_write_cost);
    READ_USAGE_REAL("total_cost", m.usage.total_cost);
    READ_USAGE_BOOL("has_cache_write_1h", m.usage.has_cache_write_1h);
    READ_USAGE_BOOL("has_reasoning", m.usage.has_reasoning);
    READ_USAGE_BOOL("has_total_from_provider", m.usage.has_total_from_provider);
    READ_USAGE_BOOL("total_from_provider", m.usage.total_from_provider);
    READ_USAGE_UINT("cache_write_1h", m.usage.cache_write_1h);
    READ_USAGE_UINT("reasoning", m.usage.reasoning);
#undef READ_USAGE_UINT
#undef READ_USAGE_REAL
#undef READ_USAGE_BOOL
  }
  a = yyjson_obj_get(o, "content");
  if (a && !yyjson_is_arr(a))
    goto done;
  m.content_count = a ? yyjson_arr_size(a) : 0;
  if (m.content_count && !(c = calloc(m.content_count, sizeof(*c)))) {
    status = PG_SESSION_NOMEM;
    goto done;
  }
  m.content = c;
  if (a) yyjson_arr_foreach(a, i, max, v) {
    yyjson_val *x = yyjson_obj_get(v, "kind");
    uint64_t kind = 0;
    if (!read_sparse_uint(v, "kind", &kind) || kind > PANGU_JSON)
      goto done;
    c[i].kind = kind;
    int content_bad = 0;
    c[i].data = read_sparse_str(v, "data", &content_bad);
    c[i].mime_type = read_sparse_str(v, "mime_type", &content_bad);
    c[i].id = read_sparse_str(v, "id", &content_bad);
    c[i].name = read_sparse_str(v, "name", &content_bad);
    if (content_bad)
      goto done;
    x = yyjson_obj_get(v, "signature");
    if (x && !yyjson_is_str(x))
      goto done;
    c[i].signature = slice(x);
    x = yyjson_obj_get(v, "tool_namespace");
    if (x && !yyjson_is_str(x))
      goto done;
    c[i].tool_namespace = slice(x);
    x = yyjson_obj_get(v, "arguments_error");
    if (x && !yyjson_is_str(x))
      goto done;
    c[i].arguments_error = slice(x);
    x = yyjson_obj_get(v, "has_redacted");
    if (x && !yyjson_is_bool(x))
      goto done;
    c[i].has_redacted = yyjson_get_bool(x);
    x = yyjson_obj_get(v, "redacted");
    if (x && !yyjson_is_bool(x))
      goto done;
    c[i].redacted = yyjson_get_bool(x);
  }
  a = yyjson_obj_get(o, "sections");
  if (a && !yyjson_is_arr(a))
    goto done;
  m.section_count = a ? yyjson_arr_size(a) : 0;
  if (m.section_count &&
      !(sections = calloc(m.section_count, sizeof(*sections)))) {
    status = PG_SESSION_NOMEM;
    goto done;
  }
  m.sections = sections;
  if (a) yyjson_arr_foreach(a, i, max, v) {
    int section_bad = 0, removed = 0;
    pangu_slice name = read_sparse_str(v, "name", &section_bad),
                value = read_sparse_str(v, "value", &section_bad);
    if (!read_sparse_bool(v, "removed", &removed) || section_bad)
      goto done;
    sections[i] = (pangu_system_section){name, value, removed};
  }
  a = yyjson_obj_get(o, "tools_added");
  if (a && !yyjson_is_arr(a))
    goto done;
  m.tools_added_count = a ? yyjson_arr_size(a) : 0;
  if (m.tools_added_count &&
      !(tools = calloc(m.tools_added_count, sizeof(*tools)))) {
    status = PG_SESSION_NOMEM;
    goto done;
  }
  m.tools_added = tools;
  if (a) yyjson_arr_foreach(a, i, max, v) {
    int tool_bad = 0, has_constrained = 0, constrained = 0;
    pangu_slice name = read_sparse_str(v, "name", &tool_bad),
                description = read_sparse_str(v, "description", &tool_bad),
                schema = read_sparse_str(v, "schema_json", &tool_bad);
    if (!read_sparse_bool(v, "has_constrained_sampling", &has_constrained) ||
        !read_sparse_bool(v, "constrained_sampling", &constrained) || tool_bad)
      goto done;
    tools[i] = (pangu_tool_declaration){.name=name, .description=description,
        .schema_json=schema, .has_constrained_sampling=has_constrained,
        .constrained_sampling=constrained};
    yyjson_val *sampling = yyjson_obj_get(v, "sampling");
    if (sampling && !pangu_sampling_read(sampling, &tools[i].sampling))
      goto done;
  }
  a = yyjson_obj_get(o, "tools_removed");
  if (a && !yyjson_is_arr(a))
    goto done;
  m.tools_removed_count = a ? yyjson_arr_size(a) : 0;
  if (m.tools_removed_count &&
      !(removed = calloc(m.tools_removed_count, sizeof(*removed)))) {
    status = PG_SESSION_NOMEM;
    goto done;
  }
  m.tools_removed = removed;
  if (a) yyjson_arr_foreach(a, i, max, v) {
    if (!yyjson_is_str(v))
      goto done;
    removed[i] = slice(v);
  }
  {
    pangu_status r = pangu_core_append(core, &m);
    status = r == PANGU_OK      ? PG_SESSION_OK
             : r == PANGU_NOMEM ? PG_SESSION_NOMEM
                                : PG_SESSION_CORRUPT;
  }
done:
  free(c);
  free(sections);
  free(tools);
  free(removed);
  return status;
}
