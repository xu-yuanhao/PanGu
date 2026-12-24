/* Pi d5b3de22 SessionManager branch()/buildSessionContext, Durable compaction
 * and reset head markers. MIT notice: third-party/Pi-LICENSE. */
#include "internal.h"
#include <pangu/core/transcript.h>
#include <stdlib.h>
#include <string.h>
static char *dup_slice(pangu_slice s) {
  if (s.len == SIZE_MAX)
    return NULL;
  char *v = malloc(s.len + 1);
  if (v) {
    if (s.len)
      memcpy(v, s.data, s.len);
    v[s.len] = 0;
  }
  return v;
}
void pg_tree_clear(pg_tree *t) {
  if (t->edited_label) free(t->nodes[t->edited_label-1].label);
  for (size_t i = t->borrowed; i < t->count; i++) {
    pangu_core_destroy(t->nodes[i].value);
    pangu_core_destroy(t->nodes[i].input);
    free(t->nodes[i].label);
    free(t->nodes[i].model_provider);
    free(t->nodes[i].model_id);
    free(t->nodes[i].model_payload);
  }
  if (!t->shared_array) free(t->nodes);
  *t = (pg_tree){0};
}
static pg_session_status append_node(pg_tree *t, pg_entry_kind kind,
                                     const pangu_message *m, uint64_t kept,
                                     int retain) {
  if (t->count >= SIZE_MAX / sizeof(*t->nodes))
    return PG_SESSION_NOMEM;
  pangu_core *c = NULL;
  if (m) {
    pangu_status z = pangu_core_create_shared(&c);
    if (z != PANGU_OK)
      return PG_SESSION_NOMEM;
    z = retain ? pangu_core_retain_shared(c, m) : pangu_core_append(c, m);
    if (z != PANGU_OK) {
      pangu_core_destroy(c);
      return z == PANGU_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_INVALID;
    }
  }
  if (t->count == t->capacity) {
    const size_t limit = SIZE_MAX / sizeof(*t->nodes);
    size_t cap = !t->capacity ? 8 : t->capacity > limit/2 ? limit : t->capacity*2;
    pg_tree_node *nodes = malloc(cap * sizeof(*nodes));
    if (!nodes) {
      pangu_core_destroy(c);
      return PG_SESSION_NOMEM;
    }
    if (t->count) memcpy(nodes,t->nodes,t->count*sizeof(*nodes));
    if (!t->shared_array) free(t->nodes);
    t->shared_array = 0;
    t->nodes = nodes;
    t->capacity = cap;
  }
  t->nodes[t->count++] = (pg_tree_node){.parent=t->leaf, .first_kept=kept, .kind=kind, .value=c};
  t->leaf = t->count;
  return PG_SESSION_OK;
}
pg_session_status pg_tree_append(pg_tree *t, pg_entry_kind kind,
                                 const pangu_message *m, uint64_t kept) {
  return append_node(t, kind, m, kept, 0);
}
pg_session_status pg_tree_append_retain(pg_tree *t, pg_entry_kind kind,
                                        const pangu_message *m,
                                        uint64_t kept) {
  return append_node(t, kind, m, kept, 1);
}
static pg_session_status copy_node_meta(const pg_tree_node *src,
                                        pg_tree_node *dst) {
  dst->thinking_level = src->thinking_level;
  if (src->label && src->label_len) {
    dst->label = dup_slice((pangu_slice){src->label, src->label_len});
    if (!dst->label)
      return PG_SESSION_NOMEM;
    dst->label_len = src->label_len;
  }
  if (src->model_provider && src->model_provider_len) {
    dst->model_provider =
        dup_slice((pangu_slice){src->model_provider, src->model_provider_len});
    if (!dst->model_provider)
      return PG_SESSION_NOMEM;
    dst->model_provider_len = src->model_provider_len;
  }
  if (src->model_id && src->model_id_len) {
    dst->model_id = dup_slice((pangu_slice){src->model_id, src->model_id_len});
    if (!dst->model_id)
      return PG_SESSION_NOMEM;
    dst->model_id_len = src->model_id_len;
  }
  if (src->model_payload && src->model_payload_len) {
    dst->model_payload =
        dup_slice((pangu_slice){src->model_payload, src->model_payload_len});
    if (!dst->model_payload)
      return PG_SESSION_NOMEM;
    dst->model_payload_len = src->model_payload_len;
  }
  return PG_SESSION_OK;
}
pg_session_status pg_tree_clone(const pg_tree *src, pg_tree *dst) {
  /* A session has only one draft. It may append into unused slots; readers
   * can only access the committed count. Growth never frees the old array. */
  *dst = *src;
  dst->borrowed = src->count;
  dst->shared_array = 1;
  return PG_SESSION_OK;
}
yyjson_mut_val *pg_tree_encode(yyjson_mut_doc *d, const pg_tree *t) {
  yyjson_mut_val *r = yyjson_mut_obj(d), *a = yyjson_mut_arr(d);
  if (!r || !a)
    return NULL;
  if (!yyjson_mut_obj_add_uint(d, r, "leaf", t->leaf)) return NULL;
  if (t->edited_label) {
    const pg_tree_node *n=&t->nodes[t->edited_label-1];
    if (!yyjson_mut_obj_add_uint(d,r,"edited",t->edited_label) ||
        !yyjson_mut_obj_add_strncpy(d,r,"label",n->label ? n->label : "",n->label_len))
      return NULL;
  }
  for (size_t i = t->borrowed; i < t->count; i++) {
    const pg_tree_node *n = &t->nodes[i];
    yyjson_mut_val *v = yyjson_mut_obj(d);
    if (!v)
      return NULL;
    if (!yyjson_mut_obj_add_uint(d, v, "parent", n->parent) ||
        !yyjson_mut_obj_add_uint(d, v, "first_kept", n->first_kept) ||
        !yyjson_mut_obj_add_uint(d, v, "kind", n->kind))
      return NULL;
    if (n->label && n->label_len &&
        !yyjson_mut_obj_add_strncpy(d, v, "label", n->label, n->label_len))
      return NULL;
    if (n->kind == PG_ENTRY_MODEL || n->kind == PG_ENTRY_ROUTE) {
      yyjson_mut_val *mo = yyjson_mut_obj(d);
      if (!mo ||
          !yyjson_mut_obj_add_strncpy(d, mo, "provider",
                                      n->model_provider ? n->model_provider : "",
                                      n->model_provider_len) ||
          !yyjson_mut_obj_add_strncpy(d, mo, "id",
                                      n->model_id ? n->model_id : "",
                                      n->model_id_len))
        return NULL;
      if (n->model_payload && n->model_payload_len &&
          !yyjson_mut_obj_add_strncpy(d, mo, n->kind == PG_ENTRY_ROUTE ? "state" : "api", n->model_payload,
                                      n->model_payload_len))
        return NULL;
      if (!yyjson_mut_obj_add_val(d, v, "model", mo))
        return NULL;
    } else if (n->kind == PG_ENTRY_THINKING) {
      if (!yyjson_mut_obj_add_uint(d, v, "thinking_level", n->thinking_level))
        return NULL;
    }
    if (n->value) {
      yyjson_mut_val *m =
          pg_encode_message(d, pangu_core_message_at(n->value, 0));
      if (!m || !yyjson_mut_obj_add_val(d, v, "message", m))
        return NULL;
    }
    if (n->input) {
      pangu_slice raw = pangu_core_message_at(n->input, 0)->content[0].data;
      if (!yyjson_mut_obj_add_strncpy(d, v, "original_input",
                                       raw.data ? raw.data : "", raw.len))
        return NULL;
    }
    if (!yyjson_mut_arr_add_val(a, v))
      return NULL;
  }
  return yyjson_mut_obj_add_val(d,r,"nodes",a) ? r : NULL;
}
static pg_session_status add(pangu_core *c, uint64_t *ids, uint64_t id,
                             const pangu_message *m) {
  size_t n = pangu_core_message_count(c);
  pangu_status z = pangu_core_retain_shared(c, m);
  if (z == PANGU_OK)
    ids[n] = id;
  return z == PANGU_OK      ? PG_SESSION_OK
         : z == PANGU_NOMEM ? PG_SESSION_NOMEM
                            : PG_SESSION_CORRUPT;
}
pg_session_status pg_tree_project(const pg_tree *t, pangu_core **out,
                                  uint64_t **mapping) {
  *out = NULL;
  if (mapping)
    *mapping = NULL;
  if (t->leaf > t->count || t->count > SIZE_MAX / sizeof(uint64_t) - 2)
    return PG_SESSION_CORRUPT;
  uint64_t *path = malloc((t->count + 1) * sizeof(*path)),
           *ids = malloc((t->count + 2) * sizeof(*ids));
  if (!path || !ids) {
    free(path);
    free(ids);
    return PG_SESSION_NOMEM;
  }
  size_t count = 0;
  uint64_t leaf = t->leaf;
  while (leaf) {
    if (leaf > t->count || count >= t->count) {
      free(path);
      free(ids);
      return PG_SESSION_CORRUPT;
    }
    path[count++] = leaf;
    leaf = t->nodes[leaf - 1].parent;
  }
  pangu_core *c = NULL;
  pg_session_status z = pangu_core_create_shared(&c) == PANGU_OK
                            ? PG_SESSION_OK
                            : PG_SESSION_NOMEM;
  while (z == PG_SESSION_OK && count) {
    uint64_t id = path[--count];
    const pg_tree_node *n = &t->nodes[id - 1];
    if (n->kind == PG_ENTRY_MESSAGE) {
      if (!n->value) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      z = add(c, ids, id, pangu_core_message_at(n->value, 0));
      continue;
    }
    if (n->kind == PG_ENTRY_ROUTE || n->kind == PG_ENTRY_MODEL || n->kind == PG_ENTRY_THINKING) {
      if (n->value || n->first_kept) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      continue;
    }
    if (n->kind == PG_ENTRY_OMISSION) {
      size_t target = 0, total = pangu_core_message_count(c);
      while (target < total && ids[target] != n->first_kept)
        target++;
      const pangu_message *failed =
          target < total ? pangu_core_message_at(c, target) : NULL;
      if (!failed || failed->role != PANGU_ASSISTANT || n->value) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      pangu_core *next = NULL;
      if (pangu_core_create_shared(&next) != PANGU_OK) {
        z = PG_SESSION_NOMEM;
        break;
      }
      int in_results = 1;
      for (size_t j = 0; j < total && z == PG_SESSION_OK; j++) {
        const pangu_message *m = pangu_core_message_at(c, j);
        int omit = j == target;
        if (j > target && m->role == PANGU_ASSISTANT)
          in_results = 0;
        if (j > target && in_results && m->role == PANGU_TOOL_RESULT)
          for (size_t k = 0; k < failed->content_count; k++) {
            const pangu_content *call = &failed->content[k];
            if (call->kind == PANGU_TOOL_CALL &&
                call->id.len == m->tool_call_id.len &&
                (!call->id.len ||
                 !memcmp(call->id.data, m->tool_call_id.data, call->id.len)))
              omit = 1;
          }
        if (!omit)
          z = add(next, ids, ids[j], m);
      }
      pangu_core_destroy(c);
      c = next;
      continue;
    }
    pangu_core *prefix = NULL, *next = NULL;
    size_t cut = 0, total = pangu_core_message_count(c);
    if (n->kind == PG_ENTRY_RESET)
      cut = total;
    else if (n->kind == PG_ENTRY_COMPACTION) {
      while (cut < total && ids[cut] != n->first_kept)
        cut++;
      if (cut == total || !n->value) {
        z = PG_SESSION_CORRUPT;
        break;
      }
    } else {
      z = PG_SESSION_CORRUPT;
      break;
    }
    if (pangu_core_create_shared(&prefix) != PANGU_OK) {
      z = PG_SESSION_NOMEM;
      break;
    }
    for (size_t i = 0; i < cut && z == PG_SESSION_OK; i++) {
      pangu_status r = pangu_core_append(prefix, pangu_core_message_at(c, i));
      if (r != PANGU_OK)
        z = PG_SESSION_NOMEM;
    }
    if (z == PG_SESSION_OK &&
        pangu_core_system_snapshot(prefix, &next) != PANGU_OK)
      z = PG_SESSION_NOMEM;
    pangu_core_destroy(prefix);
    if (z != PG_SESSION_OK) {
      pangu_core_destroy(next);
      break;
    }
    /* Save the previous kept IDs before assigning the rebuilt baseline IDs. */
    size_t kept = n->kind == PG_ENTRY_COMPACTION ? total - cut : 0;
    uint64_t *oldids = NULL;
    if (kept) {
      oldids = malloc(kept * sizeof(*oldids));
      if (!oldids) {
        pangu_core_destroy(next);
        z = PG_SESSION_NOMEM;
        break;
      }
      memcpy(oldids, ids + cut, kept * sizeof(*oldids));
    }
    for (size_t i = 0; i < pangu_core_message_count(next); i++)
      ids[i] = 0;
    if (n->value)
      z = add(next, ids, id, pangu_core_message_at(n->value, 0));
    for (size_t i = 0; i < kept && z == PG_SESSION_OK; i++)
      z = add(next, ids, oldids[i], pangu_core_message_at(c, cut + i));
    free(oldids);
    pangu_core_destroy(c);
    c = next;
  }
  free(path);
  if (z != PG_SESSION_OK) {
    free(ids);
    pangu_core_destroy(c);
    return z;
  }
  *out = c;
  if (mapping)
    *mapping = ids;
  else
    free(ids);
  return PG_SESSION_OK;
}
pg_session_status pg_tree_decode(yyjson_val *v, pg_tree *t) {
  const size_t base=t->count;
  pg_session_status z = PG_SESSION_OK;
  yyjson_val *leaf = yyjson_obj_get(v, "leaf"), *a = yyjson_obj_get(v, "nodes"),
             *node;
  size_t i, max;
  if (!yyjson_is_obj(v) || !yyjson_is_uint(leaf) || !yyjson_is_arr(a))
    return PG_SESSION_CORRUPT;
  {
    yyjson_val *edited=yyjson_obj_get(v,"edited"), *label=yyjson_obj_get(v,"label");
    if (edited || label) {
      if (!yyjson_is_uint(edited) || !yyjson_get_uint(edited) ||
          yyjson_get_uint(edited)>base || !yyjson_is_str(label))
        return PG_SESSION_CORRUPT;
      pg_tree_node *n=&t->nodes[yyjson_get_uint(edited)-1];
      free(n->label);
      n->label_len=yyjson_get_len(label);
      n->label=n->label_len ? dup_slice((pangu_slice){yyjson_get_str(label),n->label_len}) : NULL;
      if (n->label_len && !n->label) return PG_SESSION_NOMEM;
    }
  }
  size_t index;
  yyjson_arr_foreach(a, index, max, node) {
    i=base+index;
    yyjson_val *parent = yyjson_obj_get(node, "parent"),
               *kind = yyjson_obj_get(node, "kind"),
               *kept = yyjson_obj_get(node, "first_kept"),
               *m = yyjson_obj_get(node, "message");
    if (!yyjson_is_obj(node) || !yyjson_is_uint(parent) ||
        yyjson_get_uint(parent) > i || !yyjson_is_uint(kind) ||
        yyjson_get_uint(kind) > PG_ENTRY_ROUTE || !yyjson_is_uint(kept) ||
        yyjson_get_uint(kept) > i) {
      z = PG_SESSION_CORRUPT;
      break;
    }
    pg_entry_kind k = (pg_entry_kind)yyjson_get_uint(kind);
    if ((k == PG_ENTRY_MESSAGE || k == PG_ENTRY_COMPACTION) && !m) {
      z = PG_SESSION_CORRUPT;
      break;
    }
    if ((k == PG_ENTRY_ROUTE || k == PG_ENTRY_MODEL || k == PG_ENTRY_THINKING) && (m || yyjson_get_uint(kept))) {
      z = PG_SESSION_CORRUPT;
      break;
    }
    pangu_core *c = NULL;
    if (m) {
      if (pangu_core_create_shared(&c) != PANGU_OK) {
        z = PG_SESSION_NOMEM;
        break;
      }
      z = pg_decode_message(m, c);
      if (z != PG_SESSION_OK) {
        pangu_core_destroy(c);
        break;
      }
    }
    t->leaf = yyjson_get_uint(parent);
    z = pg_tree_append_retain(t, k, pangu_core_message_at(c, 0),
                              yyjson_get_uint(kept));
    pangu_core_destroy(c);
    yyjson_val *lbl = yyjson_obj_get(node, "label");
    if (z == PG_SESSION_OK && lbl) {
      if (!yyjson_is_str(lbl))
        z = PG_SESSION_CORRUPT;
      else if (yyjson_get_len(lbl)) {
        t->nodes[i].label =
            dup_slice((pangu_slice){yyjson_get_str(lbl), yyjson_get_len(lbl)});
        if (!t->nodes[i].label) z = PG_SESSION_NOMEM;
        else t->nodes[i].label_len = yyjson_get_len(lbl);
      }
    }
    if (z == PG_SESSION_OK && (k == PG_ENTRY_MODEL || k == PG_ENTRY_ROUTE)) {
      yyjson_val *mo = yyjson_obj_get(node, "model");
      yyjson_val *mp = mo ? yyjson_obj_get(mo, "provider") : NULL,
                 *mi = mo ? yyjson_obj_get(mo, "id") : NULL,
                 *ma = mo ? yyjson_obj_get(mo, k == PG_ENTRY_ROUTE ? "state" : "api") : NULL;
      if (!yyjson_is_obj(mo) || !yyjson_is_str(mp) || !yyjson_is_str(mi) ||
          !yyjson_get_len(mi) || (k == PG_ENTRY_ROUTE && (!yyjson_get_len(mp) || !yyjson_is_str(ma) || !yyjson_get_len(ma))) || (ma && !yyjson_is_str(ma)))
        z = PG_SESSION_CORRUPT;
      else {
        if (yyjson_get_len(mp)) {
          t->nodes[i].model_provider = dup_slice(
              (pangu_slice){yyjson_get_str(mp), yyjson_get_len(mp)});
          if (!t->nodes[i].model_provider) z = PG_SESSION_NOMEM;
          else t->nodes[i].model_provider_len = yyjson_get_len(mp);
        }
        if (z == PG_SESSION_OK) {
          t->nodes[i].model_id = dup_slice(
              (pangu_slice){yyjson_get_str(mi), yyjson_get_len(mi)});
          if (!t->nodes[i].model_id) z = PG_SESSION_NOMEM;
          else t->nodes[i].model_id_len = yyjson_get_len(mi);
        }
        if (z == PG_SESSION_OK && ma && yyjson_get_len(ma)) {
          t->nodes[i].model_payload = dup_slice(
              (pangu_slice){yyjson_get_str(ma), yyjson_get_len(ma)});
          if (!t->nodes[i].model_payload) z = PG_SESSION_NOMEM;
          else t->nodes[i].model_payload_len = yyjson_get_len(ma);
        }
      }
    }
    if (z == PG_SESSION_OK && k == PG_ENTRY_THINKING) {
      yyjson_val *tl = yyjson_obj_get(node, "thinking_level");
      if (!yyjson_is_uint(tl) || yyjson_get_uint(tl) > PANGU_THINKING_XHIGH)
        z = PG_SESSION_CORRUPT;
      else
        t->nodes[i].thinking_level = (pangu_thinking_level)yyjson_get_uint(tl);
    }
    yyjson_val *raw = yyjson_obj_get(node, "original_input");
    if (z == PG_SESSION_OK && raw) {
      const pangu_message *stored = pangu_core_message_at(t->nodes[i].value, 0);
      if (!yyjson_is_str(raw) || k != PG_ENTRY_MESSAGE || !stored ||
          stored->role != PANGU_USER)
        z = PG_SESSION_CORRUPT;
      else {
        pangu_content text = {.kind=PANGU_TEXT,
                              .data={yyjson_get_str(raw), yyjson_get_len(raw)}};
        pangu_message original = {.role=PANGU_USER, .content=&text, .content_count=1};
        z = pg_input_copy(&original, &t->nodes[i].input);
      }
    }
    if (z != PG_SESSION_OK)
      break;
  }
  if (z == PG_SESSION_OK) {
    for (size_t j = base; j < t->count; j++) {
      const pg_tree_node *entry = &t->nodes[j];
      if (entry->kind == PG_ENTRY_MESSAGE && entry->first_kept) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      if (entry->kind == PG_ENTRY_RESET && entry->first_kept) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      const pangu_message *message = pangu_core_message_at(entry->value, 0);
      if (entry->kind == PG_ENTRY_OMISSION && message) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      if (entry->kind != PG_ENTRY_MESSAGE && message &&
          message->role != PANGU_USER) {
        z = PG_SESSION_CORRUPT;
        break;
      }
      if (entry->kind == PG_ENTRY_COMPACTION ||
          entry->kind == PG_ENTRY_OMISSION) {
        if (!entry->first_kept) {
          z = PG_SESSION_CORRUPT;
          break;
        }
        t->leaf = j + 1;
        pangu_core *check = NULL;
        z = pg_tree_project(t, &check, NULL);
        pangu_core_destroy(check);
        if (z != PG_SESSION_OK)
          break;
      }
    }
  }
  if (z == PG_SESSION_OK) {
    t->leaf = yyjson_get_uint(leaf);
    if (t->leaf>t->count) z=PG_SESSION_CORRUPT;
  }
  if (z != PG_SESSION_OK)
    pg_tree_clear(t);
  return z;
}
size_t pg_session_entry_count(const pangu_session *s) {
  return s && !s->closed ? s->tree.count : 0;
}
uint64_t pg_session_leaf(const pangu_session *s) {
  return s && !s->closed ? s->tree.leaf : 0;
}
pg_session_status pg_session_entry_at(const pangu_session *s, size_t i,
                                      pg_session_entry *out) {
  if (!s || s->closed || !out)
    return PG_SESSION_INVALID;
  if (i >= s->tree.count)
    return PG_SESSION_NOT_FOUND;
  const pg_tree_node *n = &s->tree.nodes[i];
  *out = (pg_session_entry){i + 1, n->parent, n->first_kept, n->kind,
                            pangu_core_message_at(n->value, 0)};
  return PG_SESSION_OK;
}
static pg_session_status mutation(pangu_session *s) {
  if (!s || s->closed)
    return PG_SESSION_INVALID;
  if (s->dispatch || s->running_flag || s->operation || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly)
    return PG_SESSION_READ_ONLY;
  return pg_session_begin_internal(s);
}
static pg_session_status finish(pangu_session *s) {
  pangu_core *c = NULL;
  pg_session_status z = pg_tree_project(&s->draft_tree, &c, NULL);
  if (z == PG_SESSION_OK) {
    pangu_core_destroy(s->draft);
    s->draft = c;
    s->context_changed = 1;
    z = pg_session_commit_internal(s);
  }
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}
/* Source _omitRecoveryAttempt: append a durable context edit, retaining the
 * attempt and usage in the archive. Projection also omits paired tool results.
 */
pg_session_status pg_session_omit_attempt(pangu_session *s, uint64_t target) {
  pg_session_status z = pg_session_begin_internal(s);
  if (z == PG_SESSION_OK)
    z = pg_tree_append(&s->draft_tree, PG_ENTRY_OMISSION, NULL, target);
  if (z == PG_SESSION_OK)
    return finish(s);
  pg_session_rollback_internal(s);
  return z;
}
pg_session_status pg_session_switch(pangu_session *s, uint64_t id) {
  if (!s || s->closed)
    return PG_SESSION_INVALID;
  if (id > s->tree.count)
    return PG_SESSION_NOT_FOUND;
  pg_session_status z = mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  s->draft_tree.leaf = id;
  return finish(s);
}
pg_session_status pg_session_reset(pangu_session *s, pangu_slice handoff) {
  if (!handoff.data && handoff.len)
    return PG_SESSION_INVALID;
  pg_session_status z = mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  pangu_content c = {.kind = PANGU_TEXT, .data = handoff};
  pangu_message m = {.role = PANGU_USER, .content = &c, .content_count = 1};
  z = pg_tree_append(&s->draft_tree, PG_ENTRY_RESET, handoff.len ? &m : NULL,
                     0);
  if (z == PG_SESSION_OK)
    return finish(s);
  pg_session_rollback_internal(s);
  return z;
}
pg_session_status pg_session_compact_summary_internal(pangu_session *s,
                                                      uint64_t kept,
                                                      pangu_slice summary,
                                                      const pangu_usage *usage,
                                                      pangu_slice details) {
  if (!summary.data || !summary.len || summary.len > SIZE_MAX - 120)
    return PG_SESSION_INVALID;
  if (!s || s->closed)
    return PG_SESSION_INVALID;
  pangu_core *view = NULL;
  uint64_t *ids = NULL;
  pg_session_status z = pg_tree_project(&s->tree, &view, &ids);
  if (z != PG_SESSION_OK)
    return z;
  size_t i = 0, total = pangu_core_message_count(view);
  while (i < total && ids[i] != kept)
    i++;
  int has_prefix = 0;
  for (size_t j = 0; j < i; j++)
    if (pangu_core_message_at(view, j)->role != PANGU_SYSTEM)
      has_prefix = 1;
  const pangu_message *anchor =
      i < total ? pangu_core_message_at(view, i) : NULL;
  int valid = anchor &&
              (anchor->role == PANGU_USER || anchor->role == PANGU_ASSISTANT) &&
              has_prefix && kept;
  /* A user injected between calls and their results cannot split that batch. */
  if (valid && anchor->role == PANGU_USER) {
    size_t prev = i;
    while (prev &&
           pangu_core_message_at(view, prev - 1)->role != PANGU_ASSISTANT)
      prev--;
    const pangu_message *a =
        prev ? pangu_core_message_at(view, prev - 1) : NULL;
    for (size_t j = i + 1;
         a && j < total &&
         pangu_core_message_at(view, j)->role != PANGU_ASSISTANT;
         j++) {
      const pangu_message *result = pangu_core_message_at(view, j);
      if (result->role != PANGU_TOOL_RESULT)
        continue;
      for (size_t k = 0; k < a->content_count; k++)
        if (a->content[k].kind == PANGU_TOOL_CALL &&
            a->content[k].id.len == result->tool_call_id.len &&
            !memcmp(a->content[k].id.data, result->tool_call_id.data,
                    result->tool_call_id.len))
          valid = 0;
    }
  }
  free(ids);
  pangu_core_destroy(view);
  if (!valid)
    return PG_SESSION_INVALID;
  if (s->dispatch || s->running_flag || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly)
    return PG_SESSION_READ_ONLY;
  z = pg_session_begin_internal(s);
  if (z != PG_SESSION_OK)
    return z;
  static const char prefix[] =
      "The conversation history before this point was compacted into the "
      "following summary:\n\n<summary>\n",
                    suffix[] = "\n</summary>";
  size_t n = sizeof(prefix) - 1 + summary.len + sizeof(suffix) - 1;
  char *text = malloc(n);
  if (!text) {
    pg_session_rollback_internal(s);
    return PG_SESSION_NOMEM;
  }
  memcpy(text, prefix, sizeof(prefix) - 1);
  memcpy(text + sizeof(prefix) - 1, summary.data, summary.len);
  memcpy(text + sizeof(prefix) - 1 + summary.len, suffix, sizeof(suffix) - 1);
  pangu_content c = {.kind = PANGU_TEXT, .data = {text, n}};
  pangu_message m = {.role = PANGU_USER, .content = &c, .content_count = 1};
  m.details_json = details;
  if (usage)
    m.usage = *usage;
  z = pg_tree_append(&s->draft_tree, PG_ENTRY_COMPACTION, &m, kept);
  free(text);
  if (z == PG_SESSION_OK)
    return finish(s);
  pg_session_rollback_internal(s);
  return z;
}
pg_session_status pg_session_compact_summary(pangu_session *s, uint64_t kept,
                                             pangu_slice summary,
                                             const pangu_usage *usage) {
  if (s && s->operation)
    return PG_SESSION_BUSY;
  return pg_session_compact_summary_internal(s, kept, summary, usage,
                                             (pangu_slice){0});
}
pangu_usage pg_session_usage(const pangu_session *s) {
  pangu_usage sum = {0};
  if (!s || s->closed)
    return sum;
  for (size_t i = 0; i < s->tree.count; i++) {
    const pangu_message *m = pangu_core_message_at(s->tree.nodes[i].value, 0);
    if (!m)
      continue;
#define TOTAL(f) sum.f += m->usage.f
    TOTAL(input);
    TOTAL(output);
    TOTAL(cache_read);
    TOTAL(cache_write);
    TOTAL(total);
    TOTAL(input_cost);
    TOTAL(output_cost);
    TOTAL(cache_read_cost);
    TOTAL(cache_write_cost);
    TOTAL(total_cost);
    TOTAL(cache_write_1h);
    TOTAL(reasoning);
#undef TOTAL
    sum.has_cache_write_1h |= m->usage.has_cache_write_1h;
    sum.has_reasoning |= m->usage.has_reasoning;
  }
  /* A sum has no single provider-origin total; provenance remains on entries.
   */
  return sum;
}
pangu_slice pg_session_name(const pangu_session *s) {
  return s && !s->closed && s->name
             ? (pangu_slice){s->name, strlen(s->name)}
             : (pangu_slice){0};
}
pg_session_status pg_session_set_name(pangu_session *s, pangu_slice name) {
  if ((name.len && !name.data) || (name.len && memchr(name.data, 0, name.len)))
    return PG_SESSION_INVALID;
  pg_session_status z = mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  s->draft_name = NULL;
  if (name.len) {
    s->draft_name = dup_slice(name);
    if (!s->draft_name) {
      pg_session_rollback_internal(s);
      return PG_SESSION_NOMEM;
    }
  }
  z = pg_session_commit_internal(s);
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}
pangu_slice pg_session_parent_path(const pangu_session *s) {
  return s && !s->closed && s->parent_path
             ? (pangu_slice){s->parent_path, strlen(s->parent_path)}
             : (pangu_slice){0};
}
uint64_t pg_session_parent_entry(const pangu_session *s) {
  return s && !s->closed ? s->parent_entry : 0;
}
pangu_slice pg_session_label(const pangu_session *s, uint64_t entry_id) {
  if (!s || s->closed || !entry_id || entry_id > s->tree.count)
    return (pangu_slice){0};
  const pg_tree_node *n = &s->tree.nodes[entry_id - 1];
  return n->label && n->label_len ? (pangu_slice){n->label, n->label_len}
                                  : (pangu_slice){0};
}
pg_session_status pg_session_set_label(pangu_session *s, uint64_t entry_id,
                                       pangu_slice label) {
  if (!s || s->closed || !entry_id || (label.len && !label.data))
    return PG_SESSION_INVALID;
  if (entry_id > s->tree.count)
    return PG_SESSION_NOT_FOUND;
  pg_session_status z = mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  /* A label is the sole in-place edit. Isolate the index, but leave all
   * other node payloads and metadata owned by the committed prefix. */
  pg_tree *draft = &s->draft_tree;
  pg_tree_node *index = malloc(draft->capacity * sizeof(*index));
  if (!index) {
    pg_session_rollback_internal(s);
    return PG_SESSION_NOMEM;
  }
  memcpy(index, draft->nodes, draft->count * sizeof(*index));
  draft->nodes = index;
  draft->shared_array = 0;
  draft->edited_label = (size_t)entry_id;
  pg_tree_node *n = &index[entry_id - 1];
  n->label = NULL;
  n->label_len = 0;
  if (label.len) {
    n->label = dup_slice(label);
    if (!n->label) {
      pg_session_rollback_internal(s);
      return PG_SESSION_NOMEM;
    }
    n->label_len = label.len;
  }
  z = pg_session_commit_internal(s);
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}
pg_session_status pg_session_find_label(const pangu_session *s,
                                        pangu_slice label, uint64_t *entry_id) {
  if (entry_id)
    *entry_id = 0;
  if (!s || s->closed || !entry_id || !label.data || !label.len)
    return PG_SESSION_INVALID;
  for (size_t i = s->tree.count; i > 0; i--) {
    const pg_tree_node *n = &s->tree.nodes[i - 1];
    if (n->label && n->label_len == label.len &&
        !memcmp(n->label, label.data, label.len)) {
      *entry_id = i;
      return PG_SESSION_OK;
    }
  }
  return PG_SESSION_NOT_FOUND;
}
static pg_session_status append_model(pangu_session *s, pg_entry_kind kind,
                                       const pg_session_model *m) {
  if (!m || !m->model_id.data || !m->model_id.len ||
      (m->provider.len && !m->provider.data) || (m->api.len && !m->api.data))
    return PG_SESSION_INVALID;
  pg_session_status z = kind == PG_ENTRY_ROUTE ? pg_session_begin_internal(s) : mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  z = pg_tree_append(&s->draft_tree, kind, NULL, 0);
  if (z == PG_SESSION_OK) {
    pg_tree_node *n = &s->draft_tree.nodes[s->draft_tree.count - 1];
    if (m->provider.len) {
      n->model_provider = dup_slice(m->provider);
      n->model_provider_len = m->provider.len;
      if (!n->model_provider) z = PG_SESSION_NOMEM;
    }
    if (z == PG_SESSION_OK) {
      n->model_id = dup_slice(m->model_id);
      n->model_id_len = m->model_id.len;
      if (!n->model_id) z = PG_SESSION_NOMEM;
    }
    if (z == PG_SESSION_OK && m->api.len) {
      n->model_payload = dup_slice(m->api);
      n->model_payload_len = m->api.len;
      if (!n->model_payload) z = PG_SESSION_NOMEM;
    }
  }
  if (z == PG_SESSION_OK)
    z = pg_session_commit_internal(s);
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}
pg_session_status pg_session_set_model(pangu_session *s, const pg_session_model *m) {
  return append_model(s, PG_ENTRY_MODEL, m);
}
pangu_slice pg_session_route_state(const pangu_session *s, pangu_slice provider,
                                   pangu_slice id) {
  if (s && !s->closed && provider.data && id.data && provider.len && id.len) {
    for (uint64_t i = s->tree.leaf; i; ) {
      const pg_tree_node *n = &s->tree.nodes[i - 1];
      if (n->kind == PG_ENTRY_ROUTE && n->model_provider_len == provider.len &&
          n->model_id_len == id.len &&
          !memcmp(n->model_provider, provider.data, provider.len) &&
          !memcmp(n->model_id, id.data, id.len))
        return (pangu_slice){n->model_payload, n->model_payload_len};
      i = n->parent;
    }
  }
  return (pangu_slice){0};
}
pg_session_status pg_commit_route(pangu_session *s, pangu_slice provider,
                                  pangu_slice id, pangu_slice json) {
  if (!provider.len || !provider.data || !json.len || !json.data)
    return PG_SESSION_INVALID;
  yyjson_read_err err;
  yyjson_doc *doc = yyjson_read_opts((char *)json.data, json.len, 0, NULL, &err);
  if (!doc)
    return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION
               ? PG_SESSION_NOMEM : PG_SESSION_INVALID;
  yyjson_doc_free(doc);
  return append_model(s, PG_ENTRY_ROUTE, &(pg_session_model){provider, id, json});
}
pg_session_status pg_session_set_route_state(pangu_session *s, pangu_slice provider,
                                             pangu_slice id, pangu_slice json) {
  if (!s || s->closed) return PG_SESSION_INVALID;
  if (s->dispatch || s->running_flag || s->operation || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly) return PG_SESSION_READ_ONLY;
  return pg_commit_route(s, provider, id, json);
}
void pg_session_bind_catalog(pangu_session *s, pg_branch_catalog catalog) {
  s->catalog = catalog;
  s->model_cache_valid = 0;
}
static int virtual_api(const pg_branch_catalog *catalog, pangu_slice api) {
  return api.len && api.len == catalog->virtual_api.len &&
         !memcmp(api.data, catalog->virtual_api.data, api.len);
}
static pg_session_model resolve_model_scan(const pangu_session *s,
                                           pg_session_model selected,
                                           pg_session_model response) {
  if (!selected.model_id.len)
    return (pg_session_model){0};
  /* CLI and /model can store only provider + ID. A known physical selection
   * must not be replaced by a one-request override. Catalog availability is
   * deliberately resolved on every read; only the immutable branch scan is
   * memoized. */
  if (response.model_id.len && selected.provider.len &&
      (!selected.api.len || virtual_api(&s->catalog, selected.api)))
    return s->catalog.resolve(s->catalog.ctx, selected, response);
  return selected;
}
pg_session_model pg_session_model_state(const pangu_session *s) {
  if (!s || s->closed)
    return (pg_session_model){0};
  if (s->model_cache_valid && s->model_cache_leaf == s->tree.leaf)
    return resolve_model_scan(s, s->model_cache_selected, s->model_cache_response);
  /* Pi getBranchSelection / findLatestResponse. Walk only the active ancestry:
   * the reply must follow the last selection, even across compaction. Nodes
   * are immutable after commit, so the raw scan for a leaf is stable. */
  pg_session_model selected = {0}, response = {0};
  uint64_t cur = s->tree.leaf;
  size_t steps = 0;
  while (cur && cur <= s->tree.count && steps++ < s->tree.count) {
    if (s->model_cache_valid && cur == s->model_cache_leaf) {
      if (!selected.model_id.len)
        selected = s->model_cache_selected;
      if (!response.model_id.len)
        response = s->model_cache_response;
      break;
    }
    const pg_tree_node *n = &s->tree.nodes[cur - 1];
    if (s->catalog.resolve && !response.model_id.len && n->kind == PG_ENTRY_MESSAGE) {
      const pangu_message *m = pangu_core_message_at(n->value, 0);
      if (m && m->role == PANGU_ASSISTANT && m->provider.len && m->model.len &&
          m->stop_reason != PANGU_ERROR && m->stop_reason != PANGU_ABORTED &&
          m->stop_reason != PANGU_PENDING && !virtual_api(&s->catalog, m->api))
        response = (pg_session_model){m->provider, m->model, m->api};
    }
    if (n->kind == PG_ENTRY_MODEL) {
      selected.provider = (pangu_slice){n->model_provider, n->model_provider_len};
      selected.model_id = (pangu_slice){n->model_id, n->model_id_len};
      selected.api = (pangu_slice){n->model_payload, n->model_payload_len};
      break;
    }
    cur = n->parent;
  }
  ((pangu_session *)s)->model_cache_leaf = s->tree.leaf;
  ((pangu_session *)s)->model_cache_selected = selected;
  ((pangu_session *)s)->model_cache_response = response;
  ((pangu_session *)s)->model_cache_valid = 1;
  return resolve_model_scan(s, selected, response);
}
pg_session_status pg_session_set_thinking_level(pangu_session *s,
                                                pangu_thinking_level level) {
  if (level < PANGU_THINKING_OFF || level > PANGU_THINKING_XHIGH)
    return PG_SESSION_INVALID;
  pg_session_status z = mutation(s);
  if (z != PG_SESSION_OK)
    return z;
  z = pg_tree_append(&s->draft_tree, PG_ENTRY_THINKING, NULL, 0);
  if (z == PG_SESSION_OK) {
    s->draft_tree.nodes[s->draft_tree.count - 1].thinking_level = level;
    z = pg_session_commit_internal(s);
  }
  if (z != PG_SESSION_OK)
    pg_session_rollback_internal(s);
  return z;
}
static void scan_thinking(const pangu_session *s) {
  pangu_session *mutable_session = (pangu_session *)s;
  if (!s || s->closed)
    return;
  if (s->thinking_cache_valid && s->thinking_cache_leaf == s->tree.leaf)
    return;
  uint64_t cur = s->tree.leaf;
  uint64_t cached_leaf = s->thinking_cache_leaf;
  int cached_present = s->thinking_cache_present;
  pangu_thinking_level cached_value = s->thinking_cache_value;
  size_t steps = 0;
  mutable_session->thinking_cache_present = 0;
  mutable_session->thinking_cache_value = PANGU_THINKING_OFF;
  while (cur && cur <= s->tree.count && steps++ < s->tree.count) {
    if (s->thinking_cache_valid && cur == cached_leaf) {
      if (!mutable_session->thinking_cache_present) {
        mutable_session->thinking_cache_present = cached_present;
        mutable_session->thinking_cache_value = cached_value;
      }
      break;
    }
    const pg_tree_node *n = &s->tree.nodes[cur - 1];
    if (n->kind == PG_ENTRY_THINKING) {
      mutable_session->thinking_cache_present = 1;
      mutable_session->thinking_cache_value = n->thinking_level;
      break;
    }
    cur = n->parent;
  }
  mutable_session->thinking_cache_leaf = s->tree.leaf;
  mutable_session->thinking_cache_valid = 1;
}
int pg_session_has_thinking_level(const pangu_session *s) {
  scan_thinking(s);
  return s && !s->closed && s->thinking_cache_present;
}
pangu_thinking_level pg_session_thinking_level(const pangu_session *s) {
  scan_thinking(s);
  return s && !s->closed ? s->thinking_cache_value : PANGU_THINKING_OFF;
}
pg_session_status pg_session_retry(pangu_session *s,
                                   const pangu_loop_config *cfg) {
  if (!s || s->closed || !cfg)
    return PG_SESSION_INVALID;
  if (s->dispatch || s->running_flag || s->operation || s->draft)
    return PG_SESSION_BUSY;
  if (s->readonly)
    return PG_SESSION_READ_ONLY;
  pangu_core *view = NULL;
  uint64_t *ids = NULL;
  pg_session_status z = pg_tree_project(&s->tree, &view, &ids);
  if (z != PG_SESSION_OK)
    return z;
  size_t total = pangu_core_message_count(view);
  size_t last_user = total, last_assistant = total;
  for (size_t i = total; i > 0; i--) {
    pangu_role r = pangu_core_message_at(view, i - 1)->role;
    if (r == PANGU_ASSISTANT && last_assistant == total)
      last_assistant = i - 1;
    if (r == PANGU_USER) {
      last_user = i - 1;
      break;
    }
  }
  uint64_t omit_id = 0;
  if (last_user == total) {
    z = PG_SESSION_INVALID;
  } else if (last_assistant != total && last_assistant > last_user) {
    omit_id = ids[last_assistant];
  }
  free(ids);
  pangu_core_destroy(view);
  if (z != PG_SESSION_OK)
    return z;
  if (omit_id) {
    z = pg_session_omit_attempt(s, omit_id);
    if (z != PG_SESSION_OK)
      return z;
  }
  return pg_session_run_attempt(s, NULL, 0, cfg, omit_id);
}
static pg_fork_doc_policy rule_policy(const pg_session_fork_options *o,
                                      const char *key, size_t len) {
  for (size_t i = 0; i < o->doc_rule_count; i++) {
    if (o->doc_rules[i].key.len == len &&
        (!len || !memcmp(o->doc_rules[i].key.data, key, len)))
      return o->doc_rules[i].policy;
  }
  return o->default_doc_policy;
}
static const char *docs_as_of(const pangu_session *src, const uint64_t *lineage,
                              size_t lineage_count) {
  /* Walk doc_history backwards for the newest snapshot whose entry_id is 0 or
   * lies on the forked lineage [root..at_entry]. */
  for (size_t i = src->doc_history_count; i > 0; i--) {
    uint64_t eid = src->doc_history[i - 1].entry_id;
    if (eid == 0)
      return src->doc_history[i - 1].documents;
    for (size_t j = 0; j < lineage_count; j++)
      if (lineage[j] == eid)
        return src->doc_history[i - 1].documents;
  }
  return "{}";
}
static pg_session_status build_fork_docs(const pangu_session *src,
                                         const pg_session_fork_options *o,
                                         const uint64_t *lineage,
                                         size_t lineage_count, char **out) {
  *out = NULL;
  const char *as_of_str = docs_as_of(src, lineage, lineage_count);
  yyjson_doc *cur_doc = yyjson_read(src->documents, strlen(src->documents), 0);
  yyjson_doc *asof_doc = yyjson_read(as_of_str, strlen(as_of_str), 0);
  yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
  pg_session_status z = PG_SESSION_NOMEM;
  if (!cur_doc || !asof_doc || !md)
    goto done;
  yyjson_mut_val *root = yyjson_mut_obj(md);
  if (!root)
    goto done;
  yyjson_mut_doc_set_root(md, root);
  yyjson_val *cur_root = yyjson_doc_get_root(cur_doc),
             *asof_root = yyjson_doc_get_root(asof_doc);
  yyjson_val *k, *v;
  size_t idx, max;
  yyjson_obj_foreach(cur_root, idx, max, k, v) {
    const char *ks = yyjson_get_str(k);
    size_t kl = yyjson_get_len(k);
    pg_fork_doc_policy p = rule_policy(o, ks, kl);
    if (p == PG_FORK_DOC_CURRENT) {
      yyjson_mut_val *mk = yyjson_mut_strncpy(md, ks, kl),
                     *mv = yyjson_val_mut_copy(md, v);
      if (!mk || !mv || !yyjson_mut_obj_put(root, mk, mv))
        goto done;
    }
  }
  yyjson_obj_foreach(asof_root, idx, max, k, v) {
    const char *ks = yyjson_get_str(k);
    size_t kl = yyjson_get_len(k);
    pg_fork_doc_policy p = rule_policy(o, ks, kl);
    if (p == PG_FORK_DOC_AS_OF) {
      yyjson_mut_val *mk = yyjson_mut_strncpy(md, ks, kl),
                     *mv = yyjson_val_mut_copy(md, v);
      if (!mk || !mv || !yyjson_mut_obj_put(root, mk, mv))
        goto done;
    }
  }
  *out = yyjson_mut_write(md, 0, NULL);
  z = *out ? PG_SESSION_OK : PG_SESSION_NOMEM;
done:
  yyjson_mut_doc_free(md);
  yyjson_doc_free(asof_doc);
  yyjson_doc_free(cur_doc);
  return z;
}
pg_session_status pg_session_fork(const pangu_session *src,
                                  const pg_session_fork_options *o,
                                  pangu_session **out,
                                  pg_session_diagnostic *diag) {
  if (src && src->custom_storage)
    return pg_session_fork_with_storage(src, o, src->storage,
                                        src->storage_context, out, diag);
  return pg_session_fork_with_storage(
      src, o, o ? pg_storage_builtin(o->target.backend) : NULL, NULL, out, diag);
}
pg_session_status pg_session_fork_with_storage(
    const pangu_session *src,
    const pg_session_fork_options *o,
    const pg_storage_service *storage,
    void *context,
    pangu_session **out,
    pg_session_diagnostic *diag) {
  if (out)
    *out = NULL;
  if (diag)
    *diag = (pg_session_diagnostic){0};
  if (!src || src->closed || !o || !out || !o->target.create ||
      o->target.read_only || o->default_doc_policy > PG_FORK_DOC_AS_OF ||
      (o->doc_rule_count && !o->doc_rules))
    return PG_SESSION_INVALID;
  for (size_t i = 0; i < o->doc_rule_count; i++) {
    if (!o->doc_rules[i].key.data || !o->doc_rules[i].key.len ||
        o->doc_rules[i].policy > PG_FORK_DOC_AS_OF)
      return PG_SESSION_INVALID;
  }
  uint64_t at = o->at_entry ? o->at_entry : src->tree.leaf;
  if (at > src->tree.count)
    return PG_SESSION_NOT_FOUND;
  uint64_t *lineage = NULL;
  size_t lineage_count = 0;
  if (at) {
    lineage = malloc(src->tree.count * sizeof(*lineage));
    if (!lineage)
      return PG_SESSION_NOMEM;
    uint64_t cur = at;
    while (cur) {
      if (cur > src->tree.count || lineage_count >= src->tree.count) {
        free(lineage);
        return PG_SESSION_CORRUPT;
      }
      lineage[lineage_count++] = cur;
      cur = src->tree.nodes[cur - 1].parent;
    }
  }
  char *fork_docs = NULL;
  pg_session_status z =
      build_fork_docs(src, o, lineage, lineage_count, &fork_docs);
  if (z != PG_SESSION_OK) {
    free(lineage);
    return z;
  }
  pangu_session *dst = NULL;
  z = pg_session_open_with_storage(&o->target, storage, context, &dst, diag);
  if (z != PG_SESSION_OK) {
    free(fork_docs);
    free(lineage);
    return z;
  }
  dst->parent_path =
      src->path ? dup_slice((pangu_slice){src->path, strlen(src->path)}) : NULL;
  if (src->path && !dst->parent_path) {
    z = PG_SESSION_NOMEM;
    goto fail;
  }
  dst->parent_entry = at;
  z = pg_session_begin_internal(dst);
  if (z != PG_SESSION_OK)
    goto fail;
  /* Map source entry IDs on the lineage to new 1..lineage_count IDs so
   * compaction/omission first_kept references stay exact in the forked tree. */
  uint64_t *id_map = calloc(src->tree.count + 1, sizeof(*id_map));
  if (!id_map) {
    z = PG_SESSION_NOMEM;
    goto fail;
  }
  for (size_t i = lineage_count; i > 0 && z == PG_SESSION_OK; i--) {
    uint64_t old_id = lineage[i - 1];
    const pg_tree_node *n = &src->tree.nodes[old_id - 1];
    uint64_t mapped_kept = n->first_kept ? id_map[n->first_kept] : 0;
    z = pg_tree_append(&dst->draft_tree, n->kind,
                       pangu_core_message_at(n->value, 0), mapped_kept);
    if (z == PG_SESSION_OK) {
      size_t idx = dst->draft_tree.count - 1;
      id_map[old_id] = idx + 1;
      if (n->input)
        z = pg_input_copy(pangu_core_message_at(n->input, 0),
                          &dst->draft_tree.nodes[idx].input);
      if (z == PG_SESSION_OK)
        z = copy_node_meta(n, &dst->draft_tree.nodes[idx]);
    }
  }
  free(id_map);
  if (z == PG_SESSION_OK) {
    if (strcmp(fork_docs, "{}") != 0)
      z = pg_stage_documents(dst,fork_docs);
    else
      dst->draft_documents = fork_docs;
    fork_docs = NULL;
  }
  if (z == PG_SESSION_OK)
    dst->draft_policy = src->policy;
  if (z == PG_SESSION_OK && o->copy_queues) {
    pangu_core_destroy(dst->draft_queues);
    dst->draft_queues = NULL;
    z = pg_queues_clone(pg_queue_source(src), &dst->draft_queues);
    if (z == PG_SESSION_OK) {
      pangu_core_destroy(dst->draft_raw_queues);
      dst->draft_raw_queues = NULL;
      z = pg_queues_clone(src->raw_queue_override ? src->raw_queue_override
                                                  : src->raw_queues,
                          &dst->draft_raw_queues);
    }
  }
  if (z == PG_SESSION_OK)
    z = finish(dst);
  if (z != PG_SESSION_OK)
    goto fail;
  free(lineage);
  *out = dst;
  return PG_SESSION_OK;
fail:
  free(fork_docs);
  free(lineage);
  pg_session_destroy(dst);
  return z;
}
