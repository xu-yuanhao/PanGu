/* Durable storage layer: Memory, JSONL (atomic tmp+fsync+rename), and SQLite
 * (transactional). Encodes full durable state (conversations, submissions,
 * tasks, checkpoints, nested calls, usage) atomically on every commit. */
#include "durable_internal.h"
#include "sqlite_init.h"
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

char *pg_d_strdup(const char *s, size_t n) {
  if (n == SIZE_MAX)
    return NULL;
  char *p = malloc(n + 1);
  if (p) {
    if (n && s)
      memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}

static yyjson_mut_val *encode_usage(yyjson_mut_doc *doc, const pangu_usage *u) {
  yyjson_mut_val *o = yyjson_mut_obj(doc);
  if (!o)
    return NULL;
  if (!yyjson_mut_obj_add_uint(doc, o, "input", u->input) ||
      !yyjson_mut_obj_add_uint(doc, o, "output", u->output) ||
      !yyjson_mut_obj_add_uint(doc, o, "cache_read", u->cache_read) ||
      !yyjson_mut_obj_add_uint(doc, o, "cache_write", u->cache_write) ||
      !yyjson_mut_obj_add_uint(doc, o, "total", u->total) ||
      !yyjson_mut_obj_add_real(doc, o, "input_cost", u->input_cost) ||
      !yyjson_mut_obj_add_real(doc, o, "output_cost", u->output_cost) ||
      !yyjson_mut_obj_add_real(doc, o, "cache_read_cost", u->cache_read_cost) ||
      !yyjson_mut_obj_add_real(doc, o, "cache_write_cost", u->cache_write_cost) ||
      !yyjson_mut_obj_add_real(doc, o, "total_cost", u->total_cost) ||
      !yyjson_mut_obj_add_uint(doc, o, "reasoning", u->reasoning) ||
      !yyjson_mut_obj_add_bool(doc, o, "has_reasoning", u->has_reasoning))
    return NULL;
  return o;
}

static int decode_usage(yyjson_val *o, pangu_usage *u) {
  *u = (pangu_usage){0};
  if (!o)
    return 1;
  if (!yyjson_is_obj(o))
    return 0;
  yyjson_val *v;
  if ((v = yyjson_obj_get(o, "input")) && yyjson_is_uint(v)) u->input = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "output")) && yyjson_is_uint(v)) u->output = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "cache_read")) && yyjson_is_uint(v)) u->cache_read = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "cache_write")) && yyjson_is_uint(v)) u->cache_write = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "total")) && yyjson_is_uint(v)) u->total = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "input_cost")) && yyjson_is_num(v)) u->input_cost = yyjson_get_num(v);
  if ((v = yyjson_obj_get(o, "output_cost")) && yyjson_is_num(v)) u->output_cost = yyjson_get_num(v);
  if ((v = yyjson_obj_get(o, "cache_read_cost")) && yyjson_is_num(v)) u->cache_read_cost = yyjson_get_num(v);
  if ((v = yyjson_obj_get(o, "cache_write_cost")) && yyjson_is_num(v)) u->cache_write_cost = yyjson_get_num(v);
  if ((v = yyjson_obj_get(o, "total_cost")) && yyjson_is_num(v)) u->total_cost = yyjson_get_num(v);
  if ((v = yyjson_obj_get(o, "reasoning")) && yyjson_is_uint(v)) u->reasoning = yyjson_get_uint(v);
  if ((v = yyjson_obj_get(o, "has_reasoning")) && yyjson_is_bool(v)) u->has_reasoning = yyjson_get_bool(v);
  return 1;
}

pg_durable_status pg_d_store_encode(const pg_durable *d, char **out,
                                    size_t *len) {
  *out = NULL;
  if (len)
    *len = 0;
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc)
    return PG_DURABLE_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(doc);
  if (!root) {
    yyjson_mut_doc_free(doc);
    return PG_DURABLE_NOMEM;
  }
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_val *convs = yyjson_mut_arr(doc), *subs = yyjson_mut_arr(doc),
                 *tasks = yyjson_mut_arr(doc), *nested = yyjson_mut_arr(doc);
  if (!convs || !subs || !tasks || !nested ||
      !yyjson_mut_obj_add_str(doc, root, "format", "pangu.durable") ||
      !yyjson_mut_obj_add_uint(doc, root, "version", 1) ||
      !yyjson_mut_obj_add_uint(doc, root, "seq", d->seq) ||
      !yyjson_mut_obj_add_uint(doc, root, "next_conv_id", d->next_conv_id) ||
      !yyjson_mut_obj_add_uint(doc, root, "next_sub_id", d->next_sub_id) ||
      !yyjson_mut_obj_add_uint(doc, root, "next_task_id", d->next_task_id) ||
      !yyjson_mut_obj_add_val(doc, root, "conversations", convs) ||
      !yyjson_mut_obj_add_val(doc, root, "submissions", subs) ||
      !yyjson_mut_obj_add_val(doc, root, "tasks", tasks) ||
      !yyjson_mut_obj_add_val(doc, root, "nested_calls", nested))
    goto nomem;

  for (size_t i = 0; i < d->conv_count; i++) {
    const pg_d_conv *c = &d->convs[i];
    yyjson_mut_val *co = yyjson_mut_obj(doc), *msgs = yyjson_mut_arr(doc),
                   *inbox = yyjson_mut_arr(doc),
                   *usage = encode_usage(doc, &c->usage);
    if (!co || !msgs || !inbox || !usage ||
        !yyjson_mut_obj_add_uint(doc, co, "id", c->id) ||
        !yyjson_mut_obj_add_uint(doc, co, "owner_task_id", c->owner_task_id) ||
        !yyjson_mut_obj_add_uint(doc, co, "active_generation_id",
                                 c->active_generation_id) ||
        !yyjson_mut_obj_add_val(doc, co, "messages", msgs) ||
        !yyjson_mut_obj_add_val(doc, co, "inbox", inbox) ||
        !yyjson_mut_obj_add_val(doc, co, "usage", usage))
      goto nomem;
    if (c->steering_count) {
      yyjson_mut_val *positions = yyjson_mut_arr(doc);
      if (!positions || !yyjson_mut_obj_add_val(doc,co,"steered",positions))
        goto nomem;
      for (size_t j=0;j<c->steering_count;j++)
        if (!yyjson_mut_arr_add_uint(doc,positions,c->steered[j])) goto nomem;
    }
    if (c->codemode_store &&
        !yyjson_mut_obj_add_str(doc, co, "codemode_store", c->codemode_store))
      goto nomem;
    for (size_t j = 0; j < pangu_core_message_count(c->messages); j++) {
      yyjson_mut_val *mv =
          pg_encode_message(doc, pangu_core_message_at(c->messages, j));
      if (!mv || !yyjson_mut_arr_add_val(msgs, mv))
        goto nomem;
    }
    for (size_t j = 0; j < c->inbox_count; j++)
      if (!yyjson_mut_arr_add_uint(doc, inbox, c->inbox_ids[j]))
        goto nomem;
    if (!yyjson_mut_arr_add_val(convs, co))
      goto nomem;
  }

  for (size_t i = 0; i < d->sub_count; i++) {
    const pg_d_sub *s = &d->subs[i];
    yyjson_mut_val *so = yyjson_mut_obj(doc);
    if (!so ||
        !yyjson_mut_obj_add_uint(doc, so, "id", s->id) ||
        !yyjson_mut_obj_add_uint(doc, so, "conversation_id", s->conversation_id) ||
        !yyjson_mut_obj_add_uint(doc, so, "status", s->status) ||
        !yyjson_mut_obj_add_uint(doc, so, "when_busy", s->when_busy) ||
        !yyjson_mut_obj_add_bool(doc, so, "display_only", s->display_only) ||
        !yyjson_mut_obj_add_uint(doc, so, "entry_id", s->entry_id) ||
        (s->trace_parent && !yyjson_mut_obj_add_uint(doc, so, "traceParent", s->trace_parent)) ||
        !yyjson_mut_obj_add_uint(doc, so, "generation_task_id",
                                 s->generation_task_id))
      goto nomem;
    if (s->request_id && s->request_id_len &&
        !yyjson_mut_obj_add_strncpy(doc, so, "request_id", s->request_id,
                                    s->request_id_len))
      goto nomem;
    if (s->reason && s->reason_len &&
        !yyjson_mut_obj_add_strncpy(doc, so, "reason", s->reason, s->reason_len))
      goto nomem;
    if (s->message && pangu_core_message_count(s->message)) {
      yyjson_mut_val *mv =
          pg_encode_message(doc, pangu_core_message_at(s->message, 0));
      if (!mv || !yyjson_mut_obj_add_val(doc, so, "message", mv))
        goto nomem;
    }
    if (!yyjson_mut_arr_add_val(subs, so))
      goto nomem;
  }

  for (size_t i = 0; i < d->task_count; i++) {
    const pg_d_task *t = &d->tasks[i];
    yyjson_mut_val *to = yyjson_mut_obj(doc), *wa = yyjson_mut_arr(doc),
                   *usage = encode_usage(doc, &t->usage);
    if (!to || !wa || !usage ||
        !yyjson_mut_obj_add_uint(doc, to, "id", t->id) ||
        !yyjson_mut_obj_add_strncpy(doc, to, "kind", t->kind ? t->kind : "",
                                    t->kind_len) ||
        !yyjson_mut_obj_add_uint(doc, to, "version", t->version) ||
        !yyjson_mut_obj_add_uint(doc, to, "conversation_id", t->conversation_id) ||
        (t->trace_parent && !yyjson_mut_obj_add_uint(doc, to, "traceParent", t->trace_parent)) ||
        !yyjson_mut_obj_add_uint(doc, to, "owner_task_id", t->owner_task_id) ||
        !yyjson_mut_obj_add_bool(doc, to, "background", t->background) ||
        (t->abandon_on_restart && !yyjson_mut_obj_add_bool(doc, to, "abandonOnRestart", 1)) ||
        (t->restart_abort && !yyjson_mut_obj_add_bool(doc, to, "restartAbort", 1)) ||
        !yyjson_mut_obj_add_bool(doc, to, "abort_requested", t->abort_requested) ||
        !yyjson_mut_obj_add_uint(doc, to, "restarts", t->restarts) ||
        !yyjson_mut_obj_add_bool(doc, to, "in_flight", t->in_flight_persisted) ||
        !yyjson_mut_obj_add_uint(doc, to, "status", t->status) ||
        !yyjson_mut_obj_add_uint(doc, to, "pending_outcome", t->pending_outcome) ||
        !yyjson_mut_obj_add_strncpy(doc, to, "phase", t->phase ? t->phase : "",
                                    t->phase_len) ||
        !yyjson_mut_obj_add_uint(doc, to, "sleep_until_ms", t->sleep_until_ms) ||
        !yyjson_mut_obj_add_uint(doc, to, "join_policy", t->join_policy) ||
        !yyjson_mut_obj_add_val(doc, to, "waiting_on", wa) ||
        !yyjson_mut_obj_add_str(doc, to, "input_json",
                                t->input_json ? t->input_json : "{}") ||
        !yyjson_mut_obj_add_str(doc, to, "checkpoint_json",
                                t->checkpoint_json ? t->checkpoint_json : "{}") ||
        !yyjson_mut_obj_add_val(doc, to, "usage", usage))
      goto nomem;
    if (t->partial) {
      yyjson_mut_val *partial = pg_encode_message(doc, pangu_core_message_at(t->partial, 0));
      const char *field = pangu_core_message_at(t->partial, 0)->role == PANGU_ASSISTANT
                              ? "model_partial" : "tool_partial";
      if (!partial || !yyjson_mut_obj_add_val(doc, to, field, partial))
        goto nomem;
    }
    if (t->tool_replay_json &&
        !yyjson_mut_obj_add_str(doc, to, "tool_replay_json", t->tool_replay_json))
      goto nomem;
    if (t->abort_reason && t->abort_reason_len &&
        !yyjson_mut_obj_add_strncpy(doc, to, "abort_reason", t->abort_reason,
                                    t->abort_reason_len))
      goto nomem;
    if (t->result_json &&
        !yyjson_mut_obj_add_str(doc, to, "result_json", t->result_json))
      goto nomem;
    if (t->error_message &&
        !yyjson_mut_obj_add_str(doc, to, "error_message", t->error_message))
      goto nomem;
    for (size_t j = 0; j < t->waiting_on_count; j++)
      if (!yyjson_mut_arr_add_uint(doc, wa, t->waiting_on[j]))
        goto nomem;
    if (!yyjson_mut_arr_add_val(tasks, to))
      goto nomem;
  }

  for (size_t i = 0; i < d->nested_count; i++) {
    const pg_d_nested *n = &d->nested[i];
    yyjson_mut_val *no = yyjson_mut_obj(doc);
    if (!no ||
        !yyjson_mut_obj_add_uint(doc, no, "caller_task_id", n->caller_task_id) ||
        !yyjson_mut_obj_add_strncpy(doc, no, "key", n->key ? n->key : "",
                                    n->key_len) ||
        !yyjson_mut_obj_add_uint(doc, no, "child_task_id", n->child_task_id) ||
        !yyjson_mut_obj_add_bool(doc, no, "settled", n->settled) ||
        !yyjson_mut_obj_add_bool(doc, no, "is_error",
                                  n->settled && pangu_core_message_at(n->result, 0)->is_error))
      goto nomem;
    if (n->settled) {
      yyjson_mut_val *result = pg_encode_message(doc, pangu_core_message_at(n->result, 0));
      if (!result || !yyjson_mut_obj_add_val(doc, no, "result", result))
        goto nomem;
    }
    if (!yyjson_mut_arr_add_val(nested, no))
      goto nomem;
  }

  size_t n = 0;
  char *text = yyjson_mut_write(doc, 0, &n);
  yyjson_mut_doc_free(doc);
  if (!text)
    return PG_DURABLE_NOMEM;
  *out = text;
  if (len)
    *len = n;
  return PG_DURABLE_OK;
nomem:
  yyjson_mut_doc_free(doc);
  return PG_DURABLE_NOMEM;
}

static pg_durable_status decode_snapshot(pg_durable *d, const char *data,
                                         size_t len) {
  while (len && (data[len - 1] == '\n' || data[len - 1] == '\r'))
    len--;
  if (!len)
    return PG_DURABLE_CORRUPT;
  /* For JSONL logs containing multiple lines, validate each line and take the
   * last line as the authoritative committed snapshot. */
  const char *last_line = data;
  size_t last_len = len;
  if (d->backend == PG_DURABLE_STORE_JSONL) {
    size_t pos = 0;
    while (pos < len) {
      const char *nl = memchr(data + pos, '\n', len - pos);
      size_t line_len = nl ? (size_t)(nl - (data + pos)) : (len - pos);
      yyjson_doc *chk = yyjson_read(data + pos, line_len, 0);
      if (!chk)
        return PG_DURABLE_CORRUPT;
      yyjson_val *r = yyjson_doc_get_root(chk);
      if (!yyjson_equals_str(yyjson_obj_get(r, "format"), "pangu.durable")) {
        yyjson_doc_free(chk);
        return PG_DURABLE_CORRUPT;
      }
      yyjson_doc_free(chk);
      last_line = data + pos;
      last_len = line_len;
      pos += line_len + (nl ? 1 : 0);
    }
  }
  yyjson_doc *doc = yyjson_read(last_line, last_len, 0);
  if (!doc)
    return PG_DURABLE_CORRUPT;
  yyjson_val *root = yyjson_doc_get_root(doc);
  yyjson_val *fmt = yyjson_obj_get(root, "format"),
             *ver = yyjson_obj_get(root, "version"),
             *seq = yyjson_obj_get(root, "seq"),
             *nc = yyjson_obj_get(root, "next_conv_id"),
             *ns = yyjson_obj_get(root, "next_sub_id"),
             *nt = yyjson_obj_get(root, "next_task_id"),
             *convs = yyjson_obj_get(root, "conversations"),
             *subs = yyjson_obj_get(root, "submissions"),
             *tasks = yyjson_obj_get(root, "tasks"),
             *nested = yyjson_obj_get(root, "nested_calls");
  if (!yyjson_equals_str(fmt, "pangu.durable") || !yyjson_is_uint(ver) ||
      yyjson_get_uint(ver) != 1 || !yyjson_is_uint(seq) ||
      !yyjson_is_uint(nc) || !yyjson_is_uint(ns) || !yyjson_is_uint(nt) ||
      !yyjson_is_arr(convs) || !yyjson_is_arr(subs) || !yyjson_is_arr(tasks) ||
      !yyjson_is_arr(nested)) {
    yyjson_doc_free(doc);
    return PG_DURABLE_CORRUPT;
  }

  d->seq = yyjson_get_uint(seq);
  d->next_conv_id = yyjson_get_uint(nc);
  d->next_sub_id = yyjson_get_uint(ns);
  d->next_task_id = yyjson_get_uint(nt);

  size_t i, max;
  yyjson_val *item;
  yyjson_arr_foreach(convs, i, max, item) {
    yyjson_val *id = yyjson_obj_get(item, "id"),
               *own = yyjson_obj_get(item, "owner_task_id"),
               *gen = yyjson_obj_get(item, "active_generation_id"),
               *msgs = yyjson_obj_get(item, "messages"),
               *inbox = yyjson_obj_get(item, "inbox"),
               *usage = yyjson_obj_get(item, "usage");
    if (!yyjson_is_obj(item) || !yyjson_is_uint(id) || !yyjson_is_uint(own) ||
        !yyjson_is_uint(gen) || !yyjson_is_arr(msgs) || !yyjson_is_arr(inbox))
      goto corrupt;
    pg_d_conv *arr = realloc(d->convs, (d->conv_count + 1) * sizeof(*arr));
    if (!arr)
      goto nomem;
    d->convs = arr;
    pg_d_conv *c = &d->convs[d->conv_count++];
    *c = (pg_d_conv){.id = yyjson_get_uint(id),
                     .owner_task_id = yyjson_get_uint(own),
                     .active_generation_id = yyjson_get_uint(gen)};
    yyjson_val *store = yyjson_obj_get(item, "codemode_store");
    if (store) {
      if (!yyjson_is_str(store)) goto corrupt;
      yyjson_read_err err;
      yyjson_doc *values = yyjson_read_opts((char *)yyjson_get_str(store),
                                            yyjson_get_len(store), 0, NULL, &err);
      if (!values && err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) goto nomem;
      int valid = values && yyjson_is_obj(yyjson_doc_get_root(values));
      yyjson_doc_free(values);
      if (!valid) goto corrupt;
      c->codemode_store = pg_d_strdup(yyjson_get_str(store), yyjson_get_len(store));
      if (!c->codemode_store) goto nomem;
    }
    if (!decode_usage(usage, &c->usage))
      goto corrupt;
    if (pangu_core_create(NULL, &c->messages) != PANGU_OK)
      goto nomem;
    size_t j, jmax;
    yyjson_val *mv;
    yyjson_arr_foreach(msgs, j, jmax, mv) {
      pg_session_status mz = pg_decode_message(mv, c->messages);
      if (mz != PG_SESSION_OK) {
        yyjson_doc_free(doc);
        return mz == PG_SESSION_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_CORRUPT;
      }
    }
    yyjson_val *positions = yyjson_obj_get(item,"steered");
    if (positions && !yyjson_is_arr(positions)) goto corrupt;
    if (yyjson_arr_size(positions)) {
      c->steered = calloc(yyjson_arr_size(positions),sizeof(size_t));
      if (!c->steered) goto nomem;
      yyjson_arr_foreach(positions,j,jmax,mv) {
        uint64_t pos = yyjson_get_uint(mv);
        if (!yyjson_is_uint(mv) || pos >= pangu_core_message_count(c->messages) ||
            (j && pos <= c->steered[j-1]) ||
            pangu_core_message_at(c->messages,(size_t)pos)->role != PANGU_USER)
          goto corrupt;
        c->steered[c->steering_count++] = (size_t)pos;
      }
    }
    size_t in_n = yyjson_arr_size(inbox);
    if (in_n) {
      c->inbox_ids = malloc(in_n * sizeof(uint64_t));
      if (!c->inbox_ids)
        goto nomem;
      yyjson_arr_foreach(inbox, j, jmax, mv) {
        if (!yyjson_is_uint(mv))
          goto corrupt;
        c->inbox_ids[c->inbox_count++] = yyjson_get_uint(mv);
      }
    }
  }

  yyjson_arr_foreach(subs, i, max, item) {
    yyjson_val *id = yyjson_obj_get(item, "id"),
               *cid = yyjson_obj_get(item, "conversation_id"),
               *st = yyjson_obj_get(item, "status"),
               *wb = yyjson_obj_get(item, "when_busy"),
               *disp = yyjson_obj_get(item, "display_only"),
               *eid = yyjson_obj_get(item, "entry_id"),
               *gid = yyjson_obj_get(item, "generation_task_id"),
               *rid = yyjson_obj_get(item, "request_id"),
               *rsn = yyjson_obj_get(item, "reason"),
               *mv = yyjson_obj_get(item, "message");
    if (!yyjson_is_obj(item) || !yyjson_is_uint(id) || !yyjson_is_uint(cid) ||
        !yyjson_is_uint(st) || yyjson_get_uint(st) > PG_SUBMISSION_UNANSWERED ||
        !yyjson_is_uint(wb) || !yyjson_is_bool(disp) || !yyjson_is_uint(eid) ||
        !yyjson_is_uint(gid))
      goto corrupt;
    pg_d_sub *arr = realloc(d->subs, (d->sub_count + 1) * sizeof(*arr));
    if (!arr)
      goto nomem;
    d->subs = arr;
    pg_d_sub *s = &d->subs[d->sub_count++];
    *s = (pg_d_sub){
        .id = yyjson_get_uint(id),
        .conversation_id = yyjson_get_uint(cid),
        .status = (pg_durable_submission_status)yyjson_get_uint(st),
        .when_busy = (pg_durable_when_busy)yyjson_get_uint(wb),
        .display_only = yyjson_get_bool(disp),
        .entry_id = yyjson_get_uint(eid),
        .trace_parent = yyjson_get_uint(yyjson_obj_get(item, "traceParent")),
        .generation_task_id = yyjson_get_uint(gid)};
    if (rid) {
      if (!yyjson_is_str(rid))
        goto corrupt;
      s->request_id = pg_d_strdup(yyjson_get_str(rid), yyjson_get_len(rid));
      s->request_id_len = yyjson_get_len(rid);
      if (!s->request_id)
        goto nomem;
    }
    if (rsn) {
      if (!yyjson_is_str(rsn))
        goto corrupt;
      s->reason = pg_d_strdup(yyjson_get_str(rsn), yyjson_get_len(rsn));
      s->reason_len = yyjson_get_len(rsn);
      if (!s->reason)
        goto nomem;
    }
    if (mv) {
      if (pangu_core_create(NULL, &s->message) != PANGU_OK)
        goto nomem;
      pg_session_status mz = pg_decode_message(mv, s->message);
      if (mz != PG_SESSION_OK) {
        yyjson_doc_free(doc);
        return mz == PG_SESSION_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_CORRUPT;
      }
    }
  }

  yyjson_arr_foreach(tasks, i, max, item) {
    yyjson_val *id = yyjson_obj_get(item, "id"),
               *kind = yyjson_obj_get(item, "kind"),
               *ver_t = yyjson_obj_get(item, "version"),
               *cid = yyjson_obj_get(item, "conversation_id"),
               *own = yyjson_obj_get(item, "owner_task_id"),
               *bg = yyjson_obj_get(item, "background"),
               *ab = yyjson_obj_get(item, "abort_requested"),
               *ar = yyjson_obj_get(item, "abort_reason"),
               *rst = yyjson_obj_get(item, "restarts"),
               *infl = yyjson_obj_get(item, "in_flight"),
               *st = yyjson_obj_get(item, "status"),
               *po = yyjson_obj_get(item, "pending_outcome"),
               *ph = yyjson_obj_get(item, "phase"),
               *su = yyjson_obj_get(item, "sleep_until_ms"),
               *jp = yyjson_obj_get(item, "join_policy"),
               *wa = yyjson_obj_get(item, "waiting_on"),
               *ij = yyjson_obj_get(item, "input_json"),
               *cj = yyjson_obj_get(item, "checkpoint_json"),
               *rj = yyjson_obj_get(item, "result_json"),
               *em = yyjson_obj_get(item, "error_message"),
               *usage = yyjson_obj_get(item, "usage");
    if (!yyjson_is_obj(item) || !yyjson_is_uint(id) || !yyjson_is_str(kind) ||
        !yyjson_is_uint(ver_t) || !yyjson_is_uint(cid) || !yyjson_is_uint(own) ||
        !yyjson_is_bool(bg) || !yyjson_is_bool(ab) || !yyjson_is_uint(rst) ||
        !yyjson_is_uint(st) || yyjson_get_uint(st) > PG_TASK_ORPHANED ||
        !yyjson_is_str(ph) || !yyjson_is_uint(su) || !yyjson_is_uint(jp) ||
        !yyjson_is_arr(wa) || !yyjson_is_str(ij) || !yyjson_is_str(cj))
      goto corrupt;
    pg_d_task *arr = realloc(d->tasks, (d->task_count + 1) * sizeof(*arr));
    if (!arr)
      goto nomem;
    d->tasks = arr;
    pg_d_task *t = &d->tasks[d->task_count++];
    *t = (pg_d_task){
        .id = yyjson_get_uint(id),
        .version = (uint32_t)yyjson_get_uint(ver_t),
        .conversation_id = yyjson_get_uint(cid),
        .resumed = 1,
        .trace_parent = yyjson_get_uint(yyjson_obj_get(item, "traceParent")),
        .owner_task_id = yyjson_get_uint(own),
        .background = yyjson_get_bool(bg),
        .abandon_on_restart = yyjson_is_true(yyjson_obj_get(item, "abandonOnRestart")),
        .restart_abort = yyjson_is_true(yyjson_obj_get(item, "restartAbort")),
        .abort_requested = yyjson_get_bool(ab),
        .restarts = (uint32_t)yyjson_get_uint(rst),
        .in_flight_persisted = infl && yyjson_is_bool(infl) && yyjson_get_bool(infl),
        .status = (pg_task_status)yyjson_get_uint(st),
        .pending_outcome = po && yyjson_is_uint(po)
                               ? (pg_task_status)yyjson_get_uint(po)
                               : PG_TASK_COMPLETED,
        .sleep_until_ms = yyjson_get_uint(su),
        .join_policy = (pg_task_join_policy)yyjson_get_uint(jp)};
    /* Recovery rule (Durable scheduler.ts): a task that was actively in-flight
     * when the previous process crashed increments its consecutive restart
     * counter on reopen! When restarts reaches restart_limit, it is parked
     * (PG_BLOCKED_RESTART_LIMIT) until explicitly retried via task_retry. */
    t->needs_abandon = t->abandon_on_restart && !t->abort_requested &&
                       !pg_d_task_is_terminal(t->status);
    if (t->needs_abandon) d->pending_abandon = 1;
    if (t->in_flight_persisted && !pg_d_task_is_terminal(t->status)) {
      t->restarts++;
      t->in_flight_persisted = 0;
    }
    if (!decode_usage(usage, &t->usage))
      goto corrupt;
    t->kind = pg_d_strdup(yyjson_get_str(kind), yyjson_get_len(kind));
    t->kind_len = yyjson_get_len(kind);
    t->phase = pg_d_strdup(yyjson_get_str(ph), yyjson_get_len(ph));
    t->phase_len = yyjson_get_len(ph);
    t->input_json = pg_d_strdup(yyjson_get_str(ij), yyjson_get_len(ij));
    yyjson_val *partial = yyjson_obj_get(item, "tool_partial");
    yyjson_val *model_partial = yyjson_obj_get(item, "model_partial");
    if (model_partial && partial) goto corrupt;
    if (model_partial) partial = model_partial;
    if (partial) {
      if (pg_d_task_is_terminal(t->status) ||
          !yyjson_equals_str(kind, model_partial ? "pi.generation" : "pi.tool") ||
          (model_partial ? !yyjson_equals_str(ph, "request") && !yyjson_equals_str(ph, "poll")
                         : !yyjson_equals_str(ph, "execute"))) goto corrupt;
      if (pangu_core_create(NULL, &t->partial) != PANGU_OK) goto nomem;
      pg_session_status mz = pg_decode_message(partial, t->partial);
      if (mz == PG_SESSION_NOMEM) goto nomem;
      if (mz != PG_SESSION_OK ||
          pangu_core_message_at(t->partial, 0)->role !=
              (model_partial ? PANGU_ASSISTANT : PANGU_TOOL_RESULT))
        goto corrupt;
    }
    yyjson_val *journal = yyjson_obj_get(item, "tool_replay_json");
    if (journal) {
      if (!yyjson_is_str(journal) || !yyjson_get_len(journal) ||
          strlen(yyjson_get_str(journal)) != yyjson_get_len(journal)) goto corrupt;
      t->tool_replay_json = pg_d_strdup(yyjson_get_str(journal), yyjson_get_len(journal));
      if (!t->tool_replay_json) goto nomem;
    }
    t->checkpoint_json = pg_d_strdup(yyjson_get_str(cj), yyjson_get_len(cj));
    if (!t->kind || !t->phase || !t->input_json || !t->checkpoint_json)
      goto nomem;
    if (ar) {
      if (!yyjson_is_str(ar)) goto corrupt;
      t->abort_reason = pg_d_strdup(yyjson_get_str(ar), yyjson_get_len(ar));
      t->abort_reason_len = yyjson_get_len(ar);
      if (!t->abort_reason) goto nomem;
    }
    if (rj) {
      if (!yyjson_is_str(rj)) goto corrupt;
      t->result_json = pg_d_strdup(yyjson_get_str(rj), yyjson_get_len(rj));
      if (!t->result_json) goto nomem;
    }
    if (em) {
      if (!yyjson_is_str(em)) goto corrupt;
      t->error_message = pg_d_strdup(yyjson_get_str(em), yyjson_get_len(em));
      if (!t->error_message) goto nomem;
    }
    size_t wn = yyjson_arr_size(wa);
    if (wn) {
      t->waiting_on = malloc(wn * sizeof(uint64_t));
      if (!t->waiting_on) goto nomem;
      size_t j, jmax;
      yyjson_val *wv;
      yyjson_arr_foreach(wa, j, jmax, wv) {
        if (!yyjson_is_uint(wv)) goto corrupt;
        t->waiting_on[t->waiting_on_count++] = yyjson_get_uint(wv);
      }
    }
  }

  yyjson_arr_foreach(nested, i, max, item) {
    yyjson_val *cid = yyjson_obj_get(item, "caller_task_id"),
               *key = yyjson_obj_get(item, "key"),
               *child = yyjson_obj_get(item, "child_task_id"),
               *set = yyjson_obj_get(item, "settled"),
               *ie = yyjson_obj_get(item, "is_error"),
               *result = yyjson_obj_get(item, "result"),
               *rt = yyjson_obj_get(item, "result_text");
    if (!yyjson_is_obj(item) || !yyjson_is_uint(cid) || !yyjson_is_str(key) ||
        !yyjson_is_uint(child) || !yyjson_is_bool(set) || !yyjson_is_bool(ie))
      goto corrupt;
    pg_d_nested *arr = realloc(d->nested, (d->nested_count + 1) * sizeof(*arr));
    if (!arr) goto nomem;
    d->nested = arr;
    pg_d_nested *n = &d->nested[d->nested_count++];
    *n = (pg_d_nested){.caller_task_id = yyjson_get_uint(cid),
                       .child_task_id = yyjson_get_uint(child),
                       .settled = yyjson_get_bool(set)};
    n->key = pg_d_strdup(yyjson_get_str(key), yyjson_get_len(key));
    n->key_len = yyjson_get_len(key);
    if (!n->key) goto nomem;
    if (!n->settled) {
      if (result || rt) goto corrupt;
      continue;
    }
    if (pangu_core_create(NULL, &n->result) != PANGU_OK) goto nomem;
    if (result) {
      pg_session_status mz = pg_decode_message(result, n->result);
      if (mz == PG_SESSION_NOMEM) goto nomem;
      if (mz != PG_SESSION_OK ||
          pangu_core_message_at(n->result, 0)->role != PANGU_TOOL_RESULT)
        goto corrupt;
    } else {
      /* Legacy snapshots stored only the first text block and error bit. */
      if (!yyjson_is_str(rt)) goto corrupt;
      pangu_content block = {.kind = PANGU_TEXT,
                             .data = {yyjson_get_str(rt), yyjson_get_len(rt)}};
      pangu_message m = {.role = PANGU_TOOL_RESULT, .content = &block,
                         .content_count = 1, .is_error = yyjson_get_bool(ie)};
      if (pangu_core_append(n->result, &m) != PANGU_OK) goto nomem;
    }
  }

  yyjson_doc_free(doc);
  return PG_DURABLE_OK;
corrupt:
  yyjson_doc_free(doc);
  return PG_DURABLE_CORRUPT;
nomem:
  yyjson_doc_free(doc);
  return PG_DURABLE_NOMEM;
}

static int close_fd(int fd) {
  uv_fs_t r;
  int n = uv_fs_close(NULL, &r, fd, NULL);
  uv_fs_req_cleanup(&r);
  return n;
}
static int unlink_path(const char *p) {
  uv_fs_t r;
  int n = uv_fs_unlink(NULL, &r, p, NULL);
  uv_fs_req_cleanup(&r);
  return n;
}
static int write_all_fsync(int fd, const char *p, size_t n) {
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > INT_MAX) chunk = INT_MAX;
    uv_buf_t b = uv_buf_init((char *)p + off, (unsigned)chunk);
    uv_fs_t r;
    int z = uv_fs_write(NULL, &r, fd, &b, 1, (int64_t)off, NULL);
    uv_fs_req_cleanup(&r);
    if (z <= 0) return -1;
    off += (size_t)z;
  }
  uv_fs_t r;
  int z = uv_fs_fsync(NULL, &r, fd, NULL);
  uv_fs_req_cleanup(&r);
  return z;
}

static pg_durable_status persist_snapshot(pg_durable *d) {
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  d->seq++;
  char *text = NULL;
  size_t len = 0;
  pg_durable_status z = pg_d_store_encode(d, &text, &len);
  if (z != PG_DURABLE_OK) {
    d->seq--;
    return z;
  }
  if (d->backend == PG_DURABLE_STORE_MEMORY) {
    free(d->last_snapshot);
    d->last_snapshot = text;
    d->last_snapshot_len = len;
    return PG_DURABLE_OK;
  }
  if (d->backend == PG_DURABLE_STORE_SQLITE) {
    if (sqlite3_exec(d->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
      free(text);
      d->seq--;
      return PG_DURABLE_IO;
    }
    sqlite3_stmt *q = NULL;
    int rc = sqlite3_prepare_v2(
        d->db, "INSERT OR REPLACE INTO pangu_durable VALUES(1,?)", -1, &q, NULL);
    if (rc == SQLITE_OK)
      rc = sqlite3_bind_text64(q, 1, text, (sqlite3_uint64)len, SQLITE_STATIC,
                               SQLITE_UTF8);
    if (rc == SQLITE_OK)
      rc = sqlite3_step(q);
    sqlite3_finalize(q);
    if (rc == SQLITE_DONE &&
        sqlite3_exec(d->db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
      free(d->last_snapshot);
      d->last_snapshot = text;
      d->last_snapshot_len = len;
      return PG_DURABLE_OK;
    }
    sqlite3_exec(d->db, "ROLLBACK", NULL, NULL, NULL);
    free(text);
    d->seq--;
    return PG_DURABLE_IO;
  }
  /* JSONL atomic replacement (tmp + fsync + rename) */
  static uint64_t tmp_seq;
  size_t plen = strlen(d->path);
  char *temp = malloc(plen + 64);
  char *line = malloc(len + 2);
  if (!temp || !line) {
    free(temp);
    free(line);
    free(text);
    d->seq--;
    return PG_DURABLE_NOMEM;
  }
  memcpy(line, text, len);
  line[len] = '\n';
  line[len + 1] = 0;
  snprintf(temp, plen + 64, "%s.tmp.%llu.%llu", d->path,
           (unsigned long long)uv_hrtime(), (unsigned long long)++tmp_seq);
  uv_fs_t r;
  int fd = uv_fs_open(NULL, &r, temp, O_WRONLY | O_CREAT | O_EXCL, 0600, NULL);
  uv_fs_req_cleanup(&r);
  int rc = -1;
  if (fd >= 0) {
    rc = write_all_fsync(fd, line, len + 1);
    int cc = close_fd(fd);
    if (rc >= 0 && cc >= 0) {
      rc = uv_fs_rename(NULL, &r, temp, d->path, NULL);
      uv_fs_req_cleanup(&r);
    } else
      rc = -1;
    if (rc < 0)
      unlink_path(temp);
  }
  free(temp);
  free(line);
  if (rc < 0) {
    free(text);
    d->seq--;
    return PG_DURABLE_IO;
  }
  free(d->last_snapshot);
  d->last_snapshot = text;
  d->last_snapshot_len = len;
  return PG_DURABLE_OK;
}

pg_durable_status pg_d_store_open(pg_durable *d, int create,
                                  pangu_slice memory_snapshot) {
  if (d->backend == PG_DURABLE_STORE_MEMORY) {
    if (memory_snapshot.data && memory_snapshot.len)
      return decode_snapshot(d, memory_snapshot.data, memory_snapshot.len);
    if (!create)
      return PG_DURABLE_NOT_FOUND;
    /* Initialize root conversation 1 */
    pg_d_conv *c = calloc(1, sizeof(*c));
    if (!c) return PG_DURABLE_NOMEM;
    c->id = 1;
    if (pangu_core_create(NULL, &c->messages) != PANGU_OK) {
      free(c);
      return PG_DURABLE_NOMEM;
    }
    d->convs = c;
    d->conv_count = 1;
    d->next_conv_id = 1;
    return pg_d_store_persist(d);
  }
  if (d->backend == PG_DURABLE_STORE_JSONL) {
    if (create) {
      uv_fs_t r;
      int fd = uv_fs_open(NULL, &r, d->path, O_WRONLY | O_CREAT | O_EXCL, 0600,
                          NULL);
      uv_fs_req_cleanup(&r);
      if (fd < 0)
        return PG_DURABLE_IO;
      close_fd(fd);
      pg_d_conv *c = calloc(1, sizeof(*c));
      if (!c) { unlink_path(d->path); return PG_DURABLE_NOMEM; }
      c->id = 1;
      if (pangu_core_create(NULL, &c->messages) != PANGU_OK) {
        free(c);
        unlink_path(d->path);
        return PG_DURABLE_NOMEM;
      }
      d->convs = c;
      d->conv_count = 1;
      d->next_conv_id = 1;
      pg_durable_status z = pg_d_store_persist(d);
      if (z != PG_DURABLE_OK)
        unlink_path(d->path);
      return z;
    }
    uv_fs_t r;
    int fd = uv_fs_open(NULL, &r, d->path, O_RDONLY, 0, NULL);
    uv_fs_req_cleanup(&r);
    if (fd < 0)
      return fd == UV_ENOENT ? PG_DURABLE_NOT_FOUND : PG_DURABLE_IO;
    int n = uv_fs_fstat(NULL, &r, fd, NULL);
    uint64_t fsz = n < 0 ? 0 : r.statbuf.st_size;
    uv_fs_req_cleanup(&r);
    if (n < 0 || fsz > SIZE_MAX - 1) {
      close_fd(fd);
      return PG_DURABLE_IO;
    }
    char *buf = malloc((size_t)fsz + 1);
    if (!buf) {
      close_fd(fd);
      return PG_DURABLE_NOMEM;
    }
    size_t off = 0;
    while (off < fsz) {
      size_t chunk = (size_t)fsz - off;
      if (chunk > INT_MAX) chunk = INT_MAX;
      uv_buf_t b = uv_buf_init(buf + off, (unsigned)chunk);
      n = uv_fs_read(NULL, &r, fd, &b, 1, (int64_t)off, NULL);
      uv_fs_req_cleanup(&r);
      if (n <= 0) { free(buf); close_fd(fd); return PG_DURABLE_IO; }
      off += (size_t)n;
    }
    close_fd(fd);
    buf[off] = 0;
    pg_durable_status z = decode_snapshot(d, buf, off);
    free(buf);
    return z;
  }
  /* SQLite */
  if (create) {
    uv_fs_t r;
    int fd = uv_fs_open(NULL, &r, d->path, O_WRONLY | O_CREAT | O_EXCL, 0600,
                        NULL);
    uv_fs_req_cleanup(&r);
    if (fd < 0)
      return PG_DURABLE_IO;
    close_fd(fd);
  }
  int rc = pg_sqlite_initialize();
  if (rc == SQLITE_OK) rc = sqlite3_open_v2(
      d->path, &d->db,
      d->readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, NULL);
  if (rc != SQLITE_OK) {
    if (create) unlink_path(d->path);
    return rc == SQLITE_CANTOPEN ? PG_DURABLE_NOT_FOUND : PG_DURABLE_IO;
  }
  if (create) {
    rc = sqlite3_exec(
        d->db,
        "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; "
        "CREATE TABLE pangu_durable(id INTEGER PRIMARY KEY CHECK(id=1), "
        "snapshot TEXT NOT NULL);",
        NULL, NULL, NULL);
    if (rc != SQLITE_OK)
      return PG_DURABLE_IO;
    pg_d_conv *c = calloc(1, sizeof(*c));
    if (!c) return PG_DURABLE_NOMEM;
    c->id = 1;
    if (pangu_core_create(NULL, &c->messages) != PANGU_OK) {
      free(c);
      return PG_DURABLE_NOMEM;
    }
    d->convs = c;
    d->conv_count = 1;
    d->next_conv_id = 1;
    return pg_d_store_persist(d);
  }
  sqlite3_stmt *q = NULL;
  rc = sqlite3_prepare_v2(
      d->db, "SELECT snapshot FROM pangu_durable WHERE id=1", -1, &q, NULL);
  if (rc != SQLITE_OK) {
    sqlite3_finalize(q);
    return PG_DURABLE_CORRUPT;
  }
  rc = sqlite3_step(q);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(q);
    return PG_DURABLE_CORRUPT;
  }
  int slen = sqlite3_column_bytes(q, 0);
  const void *sp = sqlite3_column_blob(q, 0);
  pg_durable_status z = decode_snapshot(d, (const char *)sp, (size_t)slen);
  sqlite3_finalize(q);
  return z;
}

pg_durable_status pg_d_store_persist(pg_durable *d) {
  if (d->failure) return d->failure;
  pg_durable_status z = persist_snapshot(d);
  if (!z) {
    d->dirty_progress = 0;
    pg_d_entries(d);
  } else if (z != PG_DURABLE_READ_ONLY) {
    /* The effect of a failed backend operation may be unknown. Never
     * serialize staged state again or allow new work on this instance. */
    d->failure = z;
    if (d->active_model) pangu_core_cancel(d->active_model->running);
    if (d->active_tool) pangu_core_cancel(d->active_tool->running);
    d->dispatching++;
    pg_d_report(d, PG_REPORT_HOST, 0, "storage", "durable commit failed");
    d->dispatching--;
  }
  return z;
}
