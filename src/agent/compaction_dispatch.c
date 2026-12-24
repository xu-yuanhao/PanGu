#include "../core/sampling.h"
/* Source: Pi Durable harness/compaction.ts, d5b3de22 (MIT). Prompt text and
 * summary wrapping preserved. Synchronous Core model consumer, no task
 * scheduler. */
#include "internal.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>
#include <pangu/agent/compaction.h>
static size_t units(pangu_slice text) {
  size_t result = 0, pos = 0;
  while (pos < text.len) {
    utf8proc_int32_t cp;
    size_t remaining = text.len - pos;
    utf8proc_ssize_t n = utf8proc_iterate(
        (const utf8proc_uint8_t *)text.data + pos,
        (utf8proc_ssize_t)(remaining > PTRDIFF_MAX ? PTRDIFF_MAX : remaining),
        &cp);
    size_t add = n > 0 && cp > 0xffff ? 2 : 1;
    result = add > SIZE_MAX - result ? SIZE_MAX : result + add;
    pos += n > 0 ? (size_t)n : 1;
  }
  return result;
}
static size_t plus(size_t a, size_t b) {
  return b > SIZE_MAX - a ? SIZE_MAX : a + b;
}
/* Pi estimate.ts uses UTF-16 length / 3.5, rounded upward. */
static size_t tokens(size_t chars) {
  return (chars / 7) * 2 + ((chars % 7) * 2 + 6) / 7;
}
static size_t tool_tokens(const pangu_message *m, int removed) {
  size_t count = removed ? m->tools_removed_count : m->tools_added_count;
  if (!count)
    return 0;
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return SIZE_MAX;
  yyjson_mut_val *array = yyjson_mut_arr(d);
  int ok = array != NULL;
  if (ok)
    yyjson_mut_doc_set_root(d, array);
  for (size_t i = 0; i < count && ok; i++) {
    if (removed) {
      pangu_slice name = m->tools_removed[i];
      ok = yyjson_mut_arr_add_strncpy(d, array, name.data ? name.data : "",
                                      name.len);
      continue;
    }
    const pangu_tool_declaration *t = &m->tools_added[i];
    yyjson_mut_val *v = yyjson_mut_obj(d);
    yyjson_doc *schema =
        yyjson_read(t->schema_json.data, t->schema_json.len, 0);
    ok = v && schema &&
         yyjson_mut_obj_add_strncpy(
             d, v, "name", t->name.data ? t->name.data : "", t->name.len) &&
         yyjson_mut_obj_add_strncpy(d, v, "description",
                                    t->description.data ? t->description.data
                                                        : "",
                                    t->description.len) &&
         yyjson_mut_obj_add_val(
             d, v, "parameters",
             yyjson_val_mut_copy(d, yyjson_doc_get_root(schema)));
    if (ok && t->sampling.kind != PANGU_SAMPLING_NONE)
      ok = yyjson_mut_obj_add_val(d, v, "constrainedSampling",
                                  pangu_sampling_json(d, t->sampling));
    else if (ok && t->has_constrained_sampling)
      ok = yyjson_mut_obj_add_bool(d, v, "constrainedSampling",
                                   t->constrained_sampling);
    if (ok)
      ok = yyjson_mut_arr_add_val(array, v);
    yyjson_doc_free(schema);
  }
  size_t len = 0;
  char *text = ok ? yyjson_mut_write(d, 0, &len) : NULL;
  size_t result = text ? tokens(units((pangu_slice){text, len})) : SIZE_MAX;
  free(text);
  yyjson_mut_doc_free(d);
  return result;
}
size_t pg_estimate_tokens(const pangu_message *m) {
  size_t chars = 0, text_count = 0;
  for (size_t i = 0; i < m->content_count; i++) {
    const pangu_content *c = &m->content[i];
    size_t add = c->kind == PANGU_IMAGE ? 4800 : units(c->data);
    if (m->role == PANGU_SYSTEM && c->kind != PANGU_TEXT)
      continue;
    if (c->kind == PANGU_TOOL_CALL)
      add = plus(add, units(c->name));
    chars = plus(chars, add);
    if (m->role == PANGU_SYSTEM)
      text_count++;
  }
  if (m->role == PANGU_SYSTEM) {
    if (text_count > 1)
      chars = plus(chars, text_count - 1);
    for (size_t i = 0; i < m->section_count; i++) {
      const pangu_system_section *section = &m->sections[i];
      if (section->removed || !section->value.len)
        continue;
      if (chars)
        chars = plus(chars, 2);
      chars = plus(chars, units(section->value));
    }
    return plus(tokens(chars), plus(tool_tokens(m, 0), tool_tokens(m, 1)));
  }
  return tokens(chars);
}

static const pg_compaction_service *provider(const pangu_session *s) {
  if (s->compactor) return s->compactor;
#ifdef PANGU_AGENT_PI_COMPACTION
  return &pg_pi_compaction;
#else
  return NULL;
#endif
}
int pg_compaction_available(const pangu_session *s) {
  const pg_compaction_service *p = provider(s);
  return p && p->generate;
}
pg_session_status pg_session_compact_internal(pangu_session *s, size_t keep,
                                              const pangu_loop_config *cfg) {
  if (!s || s->closed || !cfg)
    return PG_SESSION_INVALID;
  if (s->running_flag || s->dispatch || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly)
    return PG_SESSION_READ_ONLY;
  if (!pg_compaction_available(s)) return PG_SESSION_INVALID;
  pangu_core *view = NULL;
  uint64_t *ids = NULL;
  pg_session_status status = pg_tree_project(&s->tree, &view, &ids);
  if (status != PG_SESSION_OK)
    return status;

  pg_compaction_result result = {0};
  int manual = !s->operation;
  if (manual) {
    s->operation = 1;
    s->cancel_requested = 0;
  }
  s->running_flag = 1;
  status = provider(s)->generate(s->compactor_ctx, s, view, ids, keep, cfg, &result);
  s->running_flag = 0;
  free(ids);
  pangu_core_destroy(view);
  if (s->cancel_requested) status = PG_SESSION_CANCELLED;
  if (status == PG_SESSION_OK && result.first_kept) {
    if (result.details_json.len) {
      yyjson_doc *doc = result.details_json.data
          ? yyjson_read(result.details_json.data, result.details_json.len, 0) : NULL;
      if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc))) status = PG_SESSION_INVALID;
      yyjson_doc_free(doc);
    }
    if (status == PG_SESSION_OK)
      status = pg_session_compact_summary_internal(s, result.first_kept,
          result.summary, &result.usage, result.details_json);
  }
  if (result.release) result.release(result.owner);
  if (manual) s->operation = 0;
  return status;
}
pg_session_status pg_session_compact(pangu_session *s, size_t keep,
                                     const pangu_loop_config *cfg) {
  if (s && s->operation)
    return PG_SESSION_BUSY;
  return pg_session_compact_internal(s, keep, cfg);
}
size_t pg_session_context_tokens(const pangu_session *s) {
  if (!s || s->closed)
    return 0;
  pangu_core *view = NULL;
  uint64_t *ids = NULL;
  if (pg_tree_project(&s->tree, &view, &ids) != PG_SESSION_OK)
    return SIZE_MAX;
  size_t count = pangu_core_message_count(view), from = 0, total = 0;
  uint64_t marker = 0;
  for (size_t i = 0; i < count; i++)
    if (ids[i] && s->tree.nodes[ids[i] - 1].kind == PG_ENTRY_COMPACTION &&
        ids[i] > marker)
      marker = ids[i];
  for (size_t i = count; i; i--) {
    const pangu_message *m = pangu_core_message_at(view, i - 1);
    if (m->role != PANGU_ASSISTANT || ids[i - 1] <= marker ||
        m->stop_reason == PANGU_ERROR || m->stop_reason == PANGU_ABORTED)
      continue;
    uint64_t tokens = m->usage.total;
    if (!tokens) {
      uint64_t parts[] = {m->usage.input, m->usage.output, m->usage.cache_read,
                          m->usage.cache_write};
      for (size_t j = 0; j < 4; j++)
        tokens =
            parts[j] > UINT64_MAX - tokens ? UINT64_MAX : tokens + parts[j];
    }
    if (tokens) {
      total = tokens > SIZE_MAX ? SIZE_MAX : (size_t)tokens;
      from = i;
      break;
    }
  }
  for (size_t i = from; i < count; i++) {
    size_t n = pg_estimate_tokens(pangu_core_message_at(view, i));
    total = n > SIZE_MAX - total ? SIZE_MAX : total + n;
  }
  free(ids);
  pangu_core_destroy(view);
  return total;
}
pg_compaction_policy pg_session_compaction_policy(const pangu_session *s) {
  return s && !s->closed ? s->policy : (pg_compaction_policy){0};
}
pg_session_status
pg_session_set_compaction_policy(pangu_session *s,
                                 const pg_compaction_policy *policy) {
  if (!s || s->closed || !policy ||
      (policy->enabled && (!policy->context_tokens ||
                           policy->reserve_tokens >= policy->context_tokens)))
    return PG_SESSION_INVALID;
  if (s->dispatch || s->running_flag || s->operation || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly)
    return PG_SESSION_READ_ONLY;
  pg_session_status z = pg_session_begin_internal(s);
  if (z != PG_SESSION_OK)
    return z;
  s->draft_policy = *policy;
  z = pg_session_commit_internal(s);
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}

void pg_session_bind_compactor(pangu_session *s,
                               const pg_compaction_service *service, void *ctx) {
  s->compactor = service;
  s->compactor_ctx = ctx;
}
const pg_compaction_service *pg_builtin_compactor(void) {
#ifdef PANGU_AGENT_PI_COMPACTION
  return &pg_pi_compaction;
#else
  return NULL;
#endif
}
