/* Durable task scheduler, submissions/inbox, ownership/task graph, crash-count
 * parking, version migration, sleep/wake, cancel_task vs cancel_wait, and
 * subscriptions (Pi Durable harness/{scheduler,submissions,inbox,task-graph}). */
#include "durable_internal.h"
#include "sqlite_init.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

static int slice_eq(pangu_slice a, pangu_slice b) {
  return a.len == b.len &&
         (!a.len || (a.data && b.data && !memcmp(a.data, b.data, a.len)));
}

void pg_d_add_usage(pangu_usage *dst, const pangu_usage *src) {
  if (!dst || !src)
    return;
  dst->input += src->input;
  dst->output += src->output;
  dst->cache_read += src->cache_read;
  dst->cache_write += src->cache_write;
  dst->total += src->total;
  dst->input_cost += src->input_cost;
  dst->output_cost += src->output_cost;
  dst->cache_read_cost += src->cache_read_cost;
  dst->cache_write_cost += src->cache_write_cost;
  dst->total_cost += src->total_cost;
  dst->reasoning += src->reasoning;
  dst->has_reasoning |= src->has_reasoning;
  dst->cache_write_1h += src->cache_write_1h;
  dst->has_cache_write_1h |= src->has_cache_write_1h;
}

uint64_t pg_d_now(const pg_durable *d) {
  if (d && d->clock)
    return d->clock(d->clock_ctx);
  return uv_hrtime() / 1000000ULL;
}

void pg_d_emit(pg_durable *d, pg_durable_event ev) {
  if (!d || (d->failure && ev.kind != PG_DURABLE_EVENT_CLOSED))
    return;
  if (ev.kind == PG_DURABLE_EVENT_SUBMISSION &&
      (ev.submission_status == PG_SUBMISSION_DONE || ev.submission_status == PG_SUBMISSION_UNANSWERED))
    pg_d_trace(d, (pg_durable_record){.kind = PG_TRACE_SETTLEMENT,
        .submission_id = ev.id, .conversation_id = ev.conversation_id,
        .submission_status = ev.submission_status});
  ev.sequence = d->seq;
  d->dispatching++;
  size_t n = d->listener_count;
  for (size_t i = 0; i < n; i++) {
    pg_d_listener l = d->listeners[i];
    if (l.fn)
      l.fn(l.ctx, d, &ev);
  }
  d->dispatching--;
}

void pg_d_report(pg_durable *d, pg_durable_report_kind kind, uint64_t task_id,
                 const char *source, const char *msg) {
  if (d) pg_d_trace(d, (pg_durable_record){.kind = PG_TRACE_REPORT,
      .task_id = task_id, .report = kind});
  if (!d || !d->report)
    return;
  pangu_slice src = source ? (pangu_slice){source, strlen(source)}
                           : (pangu_slice){0};
  pangu_slice m = msg ? (pangu_slice){msg, strlen(msg)} : (pangu_slice){0};
  d->report(d->report_ctx, kind, task_id, src, m);
}

void pg_d_boundary(pg_durable *d, pg_durable_boundary b, uint64_t id) {
  if (d && d->on_boundary)
    d->on_boundary(d->on_boundary_ctx, b, id);
}

int pg_d_task_is_terminal(pg_task_status s) {
  return s >= PG_TASK_COMPLETED;
}

pg_d_conv *pg_d_find_conv(const pg_durable *d, uint64_t id) {
  if (!d || !id)
    return NULL;
  for (size_t i = 0; i < d->conv_count; i++)
    if (d->convs[i].id == id)
      return &d->convs[i];
  return NULL;
}

pg_d_sub *pg_d_find_sub(const pg_durable *d, uint64_t id) {
  if (!d || !id)
    return NULL;
  for (size_t i = 0; i < d->sub_count; i++)
    if (d->subs[i].id == id)
      return &d->subs[i];
  return NULL;
}

pg_d_task *pg_d_find_task(const pg_durable *d, uint64_t id) {
  if (!d || !id)
    return NULL;
  for (size_t i = 0; i < d->task_count; i++)
    if (d->tasks[i].id == id)
      return &d->tasks[i];
  return NULL;
}

pg_d_reg_task *pg_d_find_def(const pg_durable *d, pangu_slice name) {
  if (!d || !name.data || !name.len)
    return NULL;
  for (size_t i = 0; i < d->def_count; i++)
    if (slice_eq((pangu_slice){d->defs[i].name, d->defs[i].name_len}, name))
      return &d->defs[i];
  return NULL;
}

void pg_d_free_conv(pg_d_conv *c) {
  pangu_core_destroy(c->messages);
  free(c->codemode_store);
  free(c->inbox_ids);
  free(c->steered);
  *c = (pg_d_conv){0};
}

void pg_d_free_sub(pg_d_sub *s) {
  free(s->request_id);
  free(s->reason);
  pangu_core_destroy(s->message);
  *s = (pg_d_sub){0};
}

void pg_d_free_task(pg_d_task *t) {
  free(t->kind);
  free(t->abort_reason);
  free(t->phase);
  free(t->waiting_on);
  free(t->input_json);
  pg_d_clear_progress(t);
  free(t->tool_replay_json);
  free(t->checkpoint_json);
  free(t->result_json);
  free(t->error_message);
  free(t->owned_convs_cache);
  *t = (pg_d_task){0};
}

void pg_d_free_nested(pg_d_nested *n) {
  free(n->key);
  pangu_core_destroy(n->result);
  *n = (pg_d_nested){0};
}

pg_task_blocked_reason pg_d_blocked_reason(const pg_durable *d,
                                           const pg_d_task *t) {
  if (!t || pg_d_task_is_terminal(t->status) || t->status == PG_TASK_COMPLETING)
    return PG_BLOCKED_NONE;
  if (t->restarts >= d->restart_limit)
    return PG_BLOCKED_RESTART_LIMIT;
  pg_d_reg_task *reg = pg_d_find_def(d, (pangu_slice){t->kind, t->kind_len});
  if (!reg)
    return PG_BLOCKED_MISSING_TASK;
  if (t->version > reg->def.version)
    return PG_BLOCKED_TASK_TOO_OLD;
  if (t->version < reg->def.version && !reg->def.migrate)
    return PG_BLOCKED_MIGRATION_FAILED;
  return PG_BLOCKED_NONE;
}

static int task_owns_live_ordinary_work(const pg_durable *d, uint64_t task_id) {
  for (size_t i = 0; i < d->task_count; i++) {
    const pg_d_task *c = &d->tasks[i];
    if (c->id == task_id || pg_d_task_is_terminal(c->status) || c->background)
      continue;
    if (c->owner_task_id == task_id)
      return 1;
    const pg_d_conv *conv = pg_d_find_conv(d, c->conversation_id);
    if (conv && conv->owner_task_id == task_id)
      return 1;
  }
  return 0;
}

static void propagate_abort(pg_durable *d, uint64_t task_id, const char *reason,
                            size_t reason_len) {
  pg_d_task *parent = pg_d_find_task(d, task_id);
  for (size_t i = 0; i < d->task_count; i++) {
    pg_d_task *c = &d->tasks[i];
    if (c->id == task_id || pg_d_task_is_terminal(c->status) || c->background)
      continue;
    int owned = (c->owner_task_id == task_id);
    if (!owned) {
      const pg_d_conv *conv = pg_d_find_conv(d, c->conversation_id);
      if (conv && conv->owner_task_id == task_id)
        owned = 1;
    }
    if (owned && (!c->abort_requested ||
        (c->restart_abort && parent && !parent->restart_abort && parent->abort_requested))) {
      c->needs_abandon = 0;
      c->restart_abort = parent && parent->restart_abort;
      c->abort_requested = 1;
      free(c->abort_reason);
      c->abort_reason = reason_len ? pg_d_strdup(reason, reason_len) : NULL;
      c->abort_reason_len = c->abort_reason ? reason_len : 0;
      if (c->status == PG_TASK_WAITING || c->status == PG_TASK_SLEEPING) {
        free(c->waiting_on);
        c->waiting_on = NULL;
        c->waiting_on_count = 0;
        c->sleep_until_ms = 0;
        c->status = PG_TASK_RUNNING;
      }
      propagate_abort(d, c->id, reason, reason_len);
    }
  }
}

static pg_durable_status fill_task_info(const pg_durable *d, pg_d_task *t,
                                        pg_durable_task_info *out) {
  /* Refresh owned_convs_cache so caller gets a valid borrowed slice */
  size_t cnt = 0;
  for (size_t i = 0; i < d->conv_count; i++)
    if (d->convs[i].owner_task_id == t->id)
      cnt++;
  free(t->owned_convs_cache);
  t->owned_convs_cache = NULL;
  t->owned_convs_count = 0;
  if (cnt) {
    t->owned_convs_cache = malloc(cnt * sizeof(uint64_t));
    if (!t->owned_convs_cache)
      return PG_DURABLE_NOMEM;
    for (size_t i = 0; i < d->conv_count; i++)
      if (d->convs[i].owner_task_id == t->id)
        t->owned_convs_cache[t->owned_convs_count++] = d->convs[i].id;
  }
  *out = (pg_durable_task_info){
      .id = t->id,
      .kind = {t->kind, t->kind_len},
      .version = t->version,
      .conversation_id = t->conversation_id,
      .owner_task_id = t->owner_task_id,
      .background = t->background,
      .abort_requested = t->abort_requested,
      .abort_reason = {t->abort_reason, t->abort_reason_len},
      .restarts = t->restarts,
      .status = t->status,
      .phase = {t->phase, t->phase_len},
      .sleep_until_ms = t->sleep_until_ms,
      .join_policy = t->join_policy,
      .waiting_on = t->waiting_on,
      .waiting_on_count = t->waiting_on_count,
      .blocked = pg_d_blocked_reason(d, t),
      .input_json = t->input_json
                        ? (pangu_slice){t->input_json, strlen(t->input_json)}
                        : (pangu_slice){0},
      .checkpoint_json =
          t->checkpoint_json
              ? (pangu_slice){t->checkpoint_json, strlen(t->checkpoint_json)}
              : (pangu_slice){0},
      .result_json = t->result_json
                         ? (pangu_slice){t->result_json, strlen(t->result_json)}
                         : (pangu_slice){0},
      .error_message =
          t->error_message
              ? (pangu_slice){t->error_message, strlen(t->error_message)}
              : (pangu_slice){0},
      .usage = t->usage,
      .owned_conversations = t->owned_convs_cache,
      .owned_conversation_count = t->owned_convs_count};
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_open(const pg_durable_options *o,
                                  pg_durable **out) {
  if (out)
    *out = NULL;
  if (!out || !o || o->backend > PG_DURABLE_STORE_SQLITE ||
      (o->read_only && o->create))
    return PG_DURABLE_INVALID;
  if (o->backend != PG_DURABLE_STORE_MEMORY &&
      (!o->path.data || !o->path.len || memchr(o->path.data, 0, o->path.len)))
    return PG_DURABLE_INVALID;
  pg_durable *d = calloc(1, sizeof(*d));
  if (!d)
    return PG_DURABLE_NOMEM;
  pg_durable_set_progress_policy(d, NULL);
  d->backend = o->backend;
  d->readonly = o->read_only;
  d->restart_limit = o->restart_limit ? o->restart_limit : 3;
  d->max_model_retries = o->max_model_retries ? o->max_model_retries : 2;
  d->retry_base_delay_ms = o->retry_base_delay_ms ? o->retry_base_delay_ms : 1000;
  d->clock = o->clock;
  d->clock_ctx = o->clock_ctx;
  d->report = o->report;
  d->report_ctx = o->report_ctx;
  d->on_boundary = o->on_boundary;
  d->on_boundary_ctx = o->on_boundary_ctx;
  if (o->path.len) {
    d->path = pg_d_strdup(o->path.data, o->path.len);
    if (!d->path) {
      free(d);
      return PG_DURABLE_NOMEM;
    }
  }
  pg_durable_status z = pg_d_register_builtins(d);
  if (z == PG_DURABLE_OK)
    z = pg_d_store_open(d, o->create, o->memory_snapshot);
  if (z != PG_DURABLE_OK) {
    pg_durable_destroy(d);
    return z;
  }
  *out = d;
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_close(pg_durable *d) {
  if (!d)
    return PG_DURABLE_INVALID;
  if (d->closed)
    return d->failure;
  if (d->dispatching || d->stepping || d->span)
    return PG_DURABLE_BUSY;
  if (d->dirty_progress && !d->failure)
    pg_durable_poll_progress(d, 1);
  pg_d_active_metrics(d, 1);
  d->closed = 1;
  pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_CLOSED});
  if (d->db) {
    if (sqlite3_close_v2(d->db) != SQLITE_OK && !d->failure)
      d->failure = PG_DURABLE_IO;
    d->db = NULL;
  }
  return d->failure;
}

void pg_durable_destroy(pg_durable *d) {
  if (!d || d->dispatching || d->stepping || d->span)
    return;
  pg_durable_close(d);
  for (size_t i = 0; i < d->conv_count; i++)
    pg_d_free_conv(&d->convs[i]);
  free(d->convs);
  for (size_t i = 0; i < d->sub_count; i++)
    pg_d_free_sub(&d->subs[i]);
  free(d->subs);
  for (size_t i = 0; i < d->task_count; i++)
    pg_d_free_task(&d->tasks[i]);
  free(d->tasks);
  for (size_t i = 0; i < d->nested_count; i++)
    pg_d_free_nested(&d->nested[i]);
  free(d->nested);
  for (size_t i = 0; i < d->def_count; i++) {
    free(d->defs[i].name);
    free(d->defs[i].initial_checkpoint);
  }
  free(d->defs);
  free(d->listeners);
  free(d->last_snapshot);
  free(d->path);
  free(d);
}

uint64_t pg_durable_sequence(const pg_durable *d) {
  return d && !d->closed ? d->seq : 0;
}

pg_durable_status pg_durable_export_snapshot(const pg_durable *d, char **out,
                                             size_t *len) {
  if (out) *out = NULL;
  if (len) *len = 0;
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !out)
    return PG_DURABLE_INVALID;
  return pg_d_store_encode(d, out, len);
}

pg_durable_status pg_durable_set_execution(pg_durable *d,
                                           const pangu_loop_config *loop_cfg,
                                           const pg_durable_tool *tools,
                                           size_t tool_count,
                                           const pg_durable_tool_hooks *hooks) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || (tool_count && !tools))
    return PG_DURABLE_INVALID;
  if (d->stepping || d->dispatching) return PG_DURABLE_BUSY;
  if (loop_cfg && loop_cfg->tool_count && !loop_cfg->tools) return PG_DURABLE_INVALID;
  for (size_t i = 0; i < tool_count; i++) {
    if (!tools[i].tool.name.data || !tools[i].tool.name.len) return PG_DURABLE_INVALID;
  }
  for (size_t i = 0; loop_cfg && i < loop_cfg->tool_count; i++) {
    pangu_slice name = loop_cfg->tools[i].name;
    if (!name.data || !name.len) return PG_DURABLE_INVALID;
    size_t j = 0;
    while (j < tool_count && (tools[j].tool.name.len != name.len ||
           memcmp(tools[j].tool.name.data, name.data, name.len))) ++j;
    if (j == tool_count) return PG_DURABLE_INVALID;
  }
  d->output_schemas = NULL;
  d->check_output = NULL;
  d->has_loop_cfg = loop_cfg != NULL;
  if (loop_cfg)
    d->loop_cfg = *loop_cfg;
  else
    d->loop_cfg = (pangu_loop_config){0};
  d->tools = tools;
  d->tool_count = tool_count;
  d->has_hooks = hooks != NULL;
  if (hooks)
    d->hooks = *hooks;
  else
    d->hooks = (pg_durable_tool_hooks){0};
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_register_task(pg_durable *d,
                                           const pg_durable_task_def *def) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !def || !def->name.data || !def->name.len ||
      !def->version || !def->run_phase ||
      (def->initial_checkpoint_json.len && !def->initial_checkpoint_json.data))
    return PG_DURABLE_INVALID;
  const char *init =
      def->initial_checkpoint_json.len ? def->initial_checkpoint_json.data
                                       : "{\"phase\":\"run\"}";
  size_t init_len = def->initial_checkpoint_json.len
                        ? def->initial_checkpoint_json.len
                        : sizeof("{\"phase\":\"run\"}") - 1;
  pg_d_reg_task *existing = pg_d_find_def(d, def->name);
  if (existing) {
    char *ic = existing->initial_checkpoint;
    if (!ic || strlen(ic) != init_len || (init_len && memcmp(ic, init, init_len))) {
      ic = pg_d_strdup(init, init_len);
      if (!ic)
        return PG_DURABLE_NOMEM;
      free(existing->initial_checkpoint);
      existing->initial_checkpoint = ic;
    }
    existing->def = *def;
    existing->def.name = (pangu_slice){existing->name, existing->name_len};
    existing->def.initial_checkpoint_json = (pangu_slice){ic, init_len};
    return PG_DURABLE_OK;
  }
  pg_d_reg_task *arr = realloc(d->defs, (d->def_count + 1) * sizeof(*arr));
  if (!arr)
    return PG_DURABLE_NOMEM;
  d->defs = arr;
  pg_d_reg_task *r = &d->defs[d->def_count];
  r->name = pg_d_strdup(def->name.data, def->name.len);
  r->name_len = def->name.len;
  r->initial_checkpoint = pg_d_strdup(init, init_len);
  if (!r->name || !r->initial_checkpoint) {
    free(r->name);
    free(r->initial_checkpoint);
    return PG_DURABLE_NOMEM;
  }
  r->def = *def;
  r->def.name = (pangu_slice){r->name, r->name_len};
  r->def.initial_checkpoint_json = (pangu_slice){r->initial_checkpoint, init_len};
  d->def_count++;
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_unregister_task(pg_durable *d, pangu_slice name) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !name.data || !name.len)
    return PG_DURABLE_INVALID;
  for (size_t i = 0; i < d->def_count; i++) {
    if (slice_eq((pangu_slice){d->defs[i].name, d->defs[i].name_len}, name)) {
      free(d->defs[i].name);
      free(d->defs[i].initial_checkpoint);
      for (size_t j = i + 1; j < d->def_count; j++)
        d->defs[j - 1] = d->defs[j];
      d->def_count--;
      return PG_DURABLE_OK;
    }
  }
  return PG_DURABLE_NOT_FOUND;
}

pg_durable_status pg_durable_create_conversation(pg_durable *d,
                                                 uint64_t owner_task_id,
                                                 uint64_t *conv_id) {
  if (d && d->failure) return d->failure;
  if (conv_id)
    *conv_id = 0;
  if (!d || d->closed || !conv_id)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  if (owner_task_id && !pg_d_find_task(d, owner_task_id))
    return PG_DURABLE_NOT_FOUND;
  pg_d_conv *arr = realloc(d->convs, (d->conv_count + 1) * sizeof(*arr));
  if (!arr)
    return PG_DURABLE_NOMEM;
  d->convs = arr;
  pg_d_conv *c = &d->convs[d->conv_count];
  *c = (pg_d_conv){.id = ++d->next_conv_id, .owner_task_id = owner_task_id};
  if (pangu_core_create(NULL, &c->messages) != PANGU_OK)
    return PG_DURABLE_NOMEM;
  d->conv_count++;
  pg_durable_status z = pg_d_store_persist(d);
  if (z != PG_DURABLE_OK)
    return z;
  *conv_id = c->id;
  return PG_DURABLE_OK;
}

const pangu_core *pg_durable_messages(const pg_durable *d, uint64_t conv_id) {
  pg_d_conv *c = pg_d_find_conv(d, conv_id);
  return c && !d->failure && !d->closed ? c->messages : NULL;
}

pangu_usage pg_durable_usage(const pg_durable *d, uint64_t conv_id) {
  pg_d_conv *c = pg_d_find_conv(d, conv_id);
  return c && !d->failure && !d->closed ? c->usage : (pangu_usage){0};
}

pangu_usage pg_durable_total_usage(const pg_durable *d) {
  pangu_usage sum = {0};
  if (!d || d->closed || d->failure)
    return sum;
  for (size_t i = 0; i < d->conv_count; i++)
    pg_d_add_usage(&sum, &d->convs[i].usage);
  for (size_t i = 0; i < d->task_count; i++) {
    /* Non-generation custom tasks may record standalone usage directly */
    if (!slice_eq((pangu_slice){d->tasks[i].kind, d->tasks[i].kind_len},
                  (pangu_slice){"pi.generation", 13}))
      pg_d_add_usage(&sum, &d->tasks[i].usage);
  }
  return sum;
}

static pg_durable_status task_create_internal(
    pg_durable *d, const pg_durable_task_create_options *o, uint32_t version,
    pangu_slice phase, pangu_slice checkpoint_json, uint64_t *task_id) {
  pg_d_task *arr = realloc(d->tasks, (d->task_count + 1) * sizeof(*arr));
  if (!arr)
    return PG_DURABLE_NOMEM;
  d->tasks = arr;
  pg_d_task *t = &d->tasks[d->task_count];
  *t = (pg_d_task){.id = ++d->next_task_id,
                   .trace_parent = d->span ? d->span->record.span_id : 0,
                   .version = version,
                   .conversation_id = o->conversation_id ? o->conversation_id : 1,
                   .owner_task_id = o->owner_task_id,
                   .background = o->background ? 1 : 0,
                   .status = PG_TASK_PENDING};
  t->kind = pg_d_strdup(o->kind.data, o->kind.len);
  t->kind_len = o->kind.len;
  t->phase = pg_d_strdup(phase.data, phase.len);
  t->phase_len = phase.len;
  t->input_json = o->input_json.len
                      ? pg_d_strdup(o->input_json.data, o->input_json.len)
                      : pg_d_strdup("{}", 2);
  t->checkpoint_json = pg_d_strdup(checkpoint_json.data, checkpoint_json.len);
  if (!t->kind || !t->phase || !t->input_json || !t->checkpoint_json) {
    pg_d_free_task(t);
    return PG_DURABLE_NOMEM;
  }
  d->task_count++;
  if (task_id)
    *task_id = t->id;
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_task_create(pg_durable *d,
                                         const pg_durable_task_create_options *o,
                                         uint64_t *task_id) {
  if (d && d->failure) return d->failure;
  return pg_durable_task_create_with_policy(d, o, PG_RESTART_INHERIT, task_id);
}

pg_durable_status pg_durable_task_create_with_policy(
    pg_durable *d, const pg_durable_task_create_options *o,
    pg_task_restart_policy policy, uint64_t *task_id) {
  if (task_id) *task_id = 0;
  if (d && d->failure) return d->failure;
  if ((unsigned)policy > PG_RESTART_ABANDON) return PG_DURABLE_INVALID;
  return pg_d_create_indexed_task(d, o, (pangu_slice){0}, policy, task_id);
}

pg_durable_status pg_d_create_indexed_task(
    pg_durable *d, const pg_durable_task_create_options *o,
    pangu_slice nested_key, pg_task_restart_policy policy, uint64_t *task_id) {
  if (task_id)
    *task_id = 0;
  if (!d || d->closed || !o || !o->kind.data || !o->kind.len)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  uint64_t cid = o->conversation_id ? o->conversation_id : 1;
  if (!pg_d_find_conv(d, cid))
    return PG_DURABLE_NOT_FOUND;
  if (o->owner_task_id && !pg_d_find_task(d, o->owner_task_id))
    return PG_DURABLE_NOT_FOUND;
  pg_d_reg_task *reg = pg_d_find_def(d, o->kind);
  uint32_t ver = reg ? reg->def.version : 1;
  const char *cp = reg ? reg->initial_checkpoint : "{\"phase\":\"run\"}";
  pangu_slice phase = {"run", 3};
  yyjson_doc *cd = yyjson_read(cp, strlen(cp), 0);
  if (cd) {
    yyjson_val *pv = yyjson_obj_get(yyjson_doc_get_root(cd), "phase");
    if (yyjson_is_str(pv))
      phase = (pangu_slice){yyjson_get_str(pv), yyjson_get_len(pv)};
  }
  uint64_t tid = 0;
  pg_durable_status z = task_create_internal(
      d, o, ver, phase, (pangu_slice){cp, strlen(cp)}, &tid);
  yyjson_doc_free(cd);
  if (z != PG_DURABLE_OK)
    return z;
  pg_d_find_task(d, tid)->abandon_on_restart = policy == PG_RESTART_ABANDON ||
      (policy == PG_RESTART_INHERIT && d->active_tool && d->active_tool->unsafe_caller &&
       d->active_tool->task_id == o->owner_task_id);
  /* Publish the nested index and the child in one snapshot. A crash must
   * never leave a runnable child without its parent's replay key. */
  if (nested_key.len) {
    pg_d_nested *arr = realloc(d->nested, (d->nested_count + 1) * sizeof(*arr));
    if (!arr) goto no_index;
    d->nested = arr;
    char *key = pg_d_strdup(nested_key.data, nested_key.len);
    if (!key) goto no_index;
    d->nested[d->nested_count++] = (pg_d_nested){
        .caller_task_id = o->owner_task_id, .child_task_id = tid,
        .key = key, .key_len = nested_key.len};
  }
  z = pg_d_store_persist(d);
  if (z != PG_DURABLE_OK) {
    if (nested_key.len) pg_d_free_nested(&d->nested[--d->nested_count]);
    pg_d_free_task(&d->tasks[--d->task_count]);
    return z;
  }
  if (task_id)
    *task_id = tid;
  pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_TASK,
                                  .id = tid,
                                  .conversation_id = cid,
                                  .task_status = PG_TASK_PENDING});
  return PG_DURABLE_OK;
no_index:
  pg_d_free_task(&d->tasks[--d->task_count]);
  return PG_DURABLE_NOMEM;
}

pg_durable_status pg_d_start_generation_for_conv(pg_durable *d,
                                                 pg_d_conv *conv) {
  uint64_t conv_id = conv->id;
  pg_durable_task_create_options to = {
      .kind = {"pi.generation", 13},
      .conversation_id = conv_id,
      .owner_task_id = 0,
      .background = 0,
      .input_json = {"{}", 2}};
  uint64_t gid = 0;
  pg_durable_status z = task_create_internal(
      d, &to, 1, (pangu_slice){"prepare", 7},
      (pangu_slice){"{\"phase\":\"prepare\",\"attempt\":1}", 31}, &gid);
  if (z != PG_DURABLE_OK)
    return z;
  conv = pg_d_find_conv(d, conv_id);
  conv->active_generation_id = gid;
  return PG_DURABLE_OK;
}

pg_durable_status pg_d_settle_conv_submissions(pg_durable *d, uint64_t conv_id,
                                               uint64_t gen_task_id,
                                               pg_durable_submission_status st,
                                               const char *reason) {
  for (size_t i = 0; i < d->sub_count; i++) {
    pg_d_sub *s = &d->subs[i];
    if (s->conversation_id == conv_id && s->status == PG_SUBMISSION_PLACED &&
        (!gen_task_id || s->generation_task_id == gen_task_id)) {
      s->status = st;
      free(s->reason);
      s->reason = reason ? pg_d_strdup(reason, strlen(reason)) : NULL;
      s->reason_len = s->reason ? strlen(s->reason) : 0;
      if (reason && !s->reason) return PG_DURABLE_NOMEM;
    }
  }
  return PG_DURABLE_OK;
}

static pg_durable_status admit(pg_durable *d, uint64_t conv_id,
                                    const pg_durable_submission_draft *draft,
                                    uint64_t *submission_id) {
  if (submission_id) *submission_id = 0;
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !draft || !draft->message ||
      (draft->request_id.len && !draft->request_id.data))
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  uint64_t cid = conv_id ? conv_id : 1;
  pg_d_conv *conv = pg_d_find_conv(d, cid);
  if (!conv)
    return PG_DURABLE_NOT_FOUND;

  /* requestId deduplication (Durable harness/submissions.ts admitSubmission) */
  if (draft->request_id.len) {
    for (size_t i = 0; i < d->sub_count; i++) {
      pg_d_sub *s = &d->subs[i];
      if (s->conversation_id == cid &&
          slice_eq((pangu_slice){s->request_id, s->request_id_len},
                   draft->request_id)) {
        if (d->span) {
          d->span->record.duplicate = 1;
          d->span->record.submission_status = s->status;
        }
        if (submission_id)
          *submission_id = s->id;
        return PG_DURABLE_OK;
      }
    }
  }

  /* Busy check */
  if (!draft->display_only && conv->active_generation_id &&
      draft->when_busy == PG_DURABLE_WHEN_BUSY_REJECT)
    return PG_DURABLE_BUSY;

  pg_d_sub *arr = realloc(d->subs, (d->sub_count + 1) * sizeof(*arr));
  if (!arr)
    return PG_DURABLE_NOMEM;
  d->subs = arr;
  pg_d_sub *s = &d->subs[d->sub_count];
  *s = (pg_d_sub){.id = ++d->next_sub_id,
                  .conversation_id = cid,
                  .trace_parent = d->span ? d->span->record.span_id : 0,
                  .when_busy = draft->when_busy,
                  .display_only = draft->display_only ? 1 : 0};
  if (draft->request_id.len) {
    s->request_id = pg_d_strdup(draft->request_id.data, draft->request_id.len);
    s->request_id_len = draft->request_id.len;
    if (!s->request_id) {
      d->next_sub_id--;
      return PG_DURABLE_NOMEM;
    }
  }
  d->sub_count++;

  uint64_t sid = s->id;
  size_t old_tasks = d->task_count;
  uint64_t old_id = d->next_task_id;
  int queued = !draft->display_only && conv->active_generation_id;
  pg_durable_status z = PG_DURABLE_NOMEM;
  if (queued) {
    if (pangu_core_create(NULL, &s->message) != PANGU_OK) goto reject;
    uint64_t *ib =
        realloc(conv->inbox_ids, (conv->inbox_count + 1) * sizeof(uint64_t));
    if (!ib) goto reject;
    conv->inbox_ids = ib;
  } else if (!draft->display_only) {
    z = pg_d_start_generation_for_conv(d, conv);
    if (z) goto reject;
    s->generation_task_id = conv->active_generation_id;
  }
  /* All fallible setup precedes the append. Before storage is touched,
   * allocation/validation errors can still reject just this submission. */
  pangu_status rc = pangu_core_append(queued ? s->message : conv->messages, draft->message);
  if (rc != PANGU_OK) {
    z = rc == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_INVALID;
    goto reject;
  }
  if (queued) {
    conv->inbox_ids[conv->inbox_count++] = sid;
    s->status = PG_SUBMISSION_QUEUED;
  } else {
    s->entry_id = pangu_core_message_count(conv->messages);
    s->status = draft->display_only ? PG_SUBMISSION_DONE : PG_SUBMISSION_PLACED;
  }
  z = pg_d_store_persist(d);
  if (z) return z;
  if (submission_id)
    *submission_id = sid;
  s = pg_d_find_sub(d, sid);
  if (d->span) d->span->record.submission_status = s->status;
  pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_SUBMISSION,
                                  .id = sid,
                                  .conversation_id = cid,
                                  .submission_status = s->status});
  pg_d_boundary(d, PG_BOUNDARY_ADMISSION, sid);
  return PG_DURABLE_OK;
reject:
  if (d->task_count > old_tasks) {
    pg_d_free_task(&d->tasks[--d->task_count]);
    conv->active_generation_id = 0;
  }
  d->next_task_id = old_id;
  d->next_sub_id--;
  pg_d_free_sub(&d->subs[--d->sub_count]);
  return z;
}

pg_durable_status pg_durable_submission_get(const pg_durable *d, uint64_t id,
                                            pg_durable_submission_record *out) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !out)
    return PG_DURABLE_INVALID;
  pg_d_sub *s = pg_d_find_sub(d, id);
  if (!s)
    return PG_DURABLE_NOT_FOUND;
  *out = (pg_durable_submission_record){
      .id = s->id,
      .conversation_id = s->conversation_id,
      .request_id = {s->request_id, s->request_id_len},
      .status = s->status,
      .reason = {s->reason, s->reason_len},
      .entry_id = s->entry_id,
      .generation_task_id = s->generation_task_id};
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_submit(pg_durable *d, uint64_t cid,
                                    const pg_durable_submission_draft *draft,
                                    uint64_t *out) {
  if (!d || d->closed || d->failure || !draft) return admit(d, cid, draft, out);
  pg_d_span span = {0};
  pg_d_begin(d, &span, NULL, cid ? cid : 1, !!draft->display_only);
  uint64_t id = 0;
  pg_durable_status z = admit(d, cid, draft, &id);
  if (out) *out = id;
  span.record.submission_id = id;
  pg_d_end(d, &span, z);
  return z;
}

pg_durable_status pg_durable_submission_abort(pg_durable *d, uint64_t id,
                                              pg_durable_abort_result *out) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !out)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  pg_d_sub *s = pg_d_find_sub(d, id);
  if (!s) {
    *out = PG_ABORT_NOT_FOUND;
    return PG_DURABLE_OK;
  }
  if (s->status == PG_SUBMISSION_QUEUED) {
    s->status = PG_SUBMISSION_UNANSWERED;
    free(s->reason);
    s->reason = pg_d_strdup("aborted", 7);
    s->reason_len = s->reason ? 7 : 0;
    pg_d_conv *c = pg_d_find_conv(d, s->conversation_id);
    if (c) {
      for (size_t i = 0; i < c->inbox_count; i++) {
        if (c->inbox_ids[i] == id) {
          for (size_t j = i + 1; j < c->inbox_count; j++)
            c->inbox_ids[j - 1] = c->inbox_ids[j];
          c->inbox_count--;
          break;
        }
      }
    }
    pg_durable_status z = pg_d_store_persist(d);
    if (z != PG_DURABLE_OK)
      return z;
    *out = PG_ABORT_ABORTED;
    pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_SUBMISSION,
                                    .id = id,
                                    .conversation_id = s->conversation_id,
                                    .submission_status = s->status});
    return PG_DURABLE_OK;
  }
  *out = s->status == PG_SUBMISSION_PLACED ? PG_ABORT_ALREADY_PLACED
                                           : PG_ABORT_SETTLED;
  return PG_DURABLE_OK;
}

/* Pump next queued inbox item after a conversation's active generation ends. */
static pg_durable_status pump_inbox(pg_durable *d, uint64_t conv_id) {
  pg_d_conv *c = pg_d_find_conv(d, conv_id);
  if (!c || c->active_generation_id || !c->inbox_count)
    return PG_DURABLE_OK;
  uint64_t sid = c->inbox_ids[0];
  for (size_t j = 1; j < c->inbox_count; j++)
    c->inbox_ids[j - 1] = c->inbox_ids[j];
  c->inbox_count--;
  pg_d_sub *s = pg_d_find_sub(d, sid);
  if (!s || s->status != PG_SUBMISSION_QUEUED || !s->message ||
      !pangu_core_message_count(s->message))
    return pump_inbox(d, conv_id);
  if (pangu_core_append(c->messages, pangu_core_message_at(s->message, 0)) !=
      PANGU_OK)
    return PG_DURABLE_NOMEM;
  s->entry_id = pangu_core_message_count(c->messages);
  pg_durable_status z = pg_d_start_generation_for_conv(d, c);
  if (z != PG_DURABLE_OK)
    return z;
  c = pg_d_find_conv(d, conv_id);
  s = pg_d_find_sub(d, sid);
  s->status = PG_SUBMISSION_PLACED;
  s->generation_task_id = c->active_generation_id;
  pg_d_find_task(d, s->generation_task_id)->trace_parent = s->trace_parent;
  return PG_DURABLE_OK;
}

static pg_durable_status finalize_terminal_task(pg_durable *d, uint64_t task_id,
                                                pg_task_status outcome) {
  pg_d_task *t = pg_d_find_task(d, task_id);
  if (!t)
    return PG_DURABLE_OK;
  /* If task owns live ordinary children, hold in COMPLETING while draining! */
  if (task_owns_live_ordinary_work(d, task_id)) {
    t->status = PG_TASK_COMPLETING;
    t->pending_outcome = outcome;
    if (outcome == PG_TASK_CANCELLED || outcome == PG_TASK_FAILED ||
        outcome == PG_TASK_FAULTED)
      propagate_abort(d, task_id, "owner_ended", 11);
    return pg_d_store_persist(d);
  }
  pg_d_clear_progress(t);
  t->status = outcome;
  t->in_flight_persisted = 0;
  free(t->waiting_on);
  t->waiting_on = NULL;
  t->waiting_on_count = 0;
  t->sleep_until_ms = 0;
  uint64_t cid = t->conversation_id;
  pg_d_conv *conv = pg_d_find_conv(d, cid);
  int generation = conv && conv->active_generation_id == task_id;
  if (generation) {
    conv->active_generation_id = 0;
    pg_durable_submission_status ss =
        outcome == PG_TASK_COMPLETED ? PG_SUBMISSION_DONE
                                     : PG_SUBMISSION_UNANSWERED;
    const char *rsn = outcome == PG_TASK_COMPLETED   ? NULL
                      : outcome == PG_TASK_CANCELLED ? "cancelled"
                      : outcome == PG_TASK_FAULTED   ? "faulted"
                                                     : "failed";
    pg_durable_status pz = pg_d_settle_conv_submissions(d, cid, task_id, ss, rsn);
    if (!pz) pz = pump_inbox(d, cid);
    if (pz != PG_DURABLE_OK)
      return pz;
  }
  pg_durable_status stored = pg_d_store_persist(d);
  if (stored) return stored;
  for (size_t i = 0, end = generation ? d->sub_count : 0; i < end; ++i) {
    const pg_d_sub *s = &d->subs[i];
    if (s->generation_task_id == task_id && s->conversation_id == cid)
      pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_SUBMISSION,
                                      .id = s->id, .conversation_id = cid,
                                      .submission_status = s->status});
  }
  pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_TASK,
                                  .id = task_id,
                                  .conversation_id = cid,
                                  .task_status = outcome});
  return PG_DURABLE_OK;
}

/* Runtime transition helpers */
pg_durable *pg_durable_runtime_owner(pg_durable_runtime *rt) {
  return rt ? rt->d : NULL;
}
uint64_t pg_durable_runtime_task_id(const pg_durable_runtime *rt) {
  return rt ? rt->task_id : 0;
}
uint64_t pg_durable_runtime_now_ms(const pg_durable_runtime *rt) {
  return rt ? pg_d_now(rt->d) : 0;
}

pg_durable_status pg_durable_runtime_checkpoint(pg_durable_runtime *rt,
                                                pangu_slice phase,
                                                pangu_slice checkpoint_json) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt || !phase.data || !phase.len || !checkpoint_json.data ||
      !checkpoint_json.len)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  char *np = pg_d_strdup(phase.data, phase.len);
  char *nc = pg_d_strdup(checkpoint_json.data, checkpoint_json.len);
  if (!np || !nc) {
    free(np);
    free(nc);
    return PG_DURABLE_NOMEM;
  }
  int changed = !slice_eq((pangu_slice){t->phase, t->phase_len}, phase);
  free(t->phase);
  t->phase = np;
  t->phase_len = phase.len;
  free(t->checkpoint_json);
  t->checkpoint_json = nc;
  t->status = PG_TASK_RUNNING;
  t->restarts = 0;
  rt->transitioned = 1;
  pg_durable_status z = pg_d_store_persist(rt->d);
  if (!z && changed)
    pg_d_trace(rt->d, (pg_durable_record){.kind = PG_TRACE_CHECKPOINT,
        .task_id = rt->task_id, .phase = {np, t->phase_len}});
  return z;
}

pg_durable_status pg_durable_runtime_wait(pg_durable_runtime *rt,
                                          pangu_slice phase,
                                          pangu_slice checkpoint_json,
                                          const uint64_t *on_task_ids,
                                          size_t on_count,
                                          pg_task_join_policy policy) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt || !phase.data || !phase.len || !checkpoint_json.data ||
      !checkpoint_json.len || (on_count && !on_task_ids))
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  char *np = pg_d_strdup(phase.data, phase.len);
  char *nc = pg_d_strdup(checkpoint_json.data, checkpoint_json.len);
  uint64_t *wa = on_count ? malloc(on_count * sizeof(uint64_t)) : NULL;
  if (!np || !nc || (on_count && !wa)) {
    free(np);
    free(nc);
    free(wa);
    return PG_DURABLE_NOMEM;
  }
  if (on_count)
    memcpy(wa, on_task_ids, on_count * sizeof(uint64_t));
  free(t->phase);
  t->phase = np;
  t->phase_len = phase.len;
  free(t->checkpoint_json);
  t->checkpoint_json = nc;
  free(t->waiting_on);
  t->waiting_on = wa;
  t->waiting_on_count = on_count;
  t->join_policy = policy;
  t->status = PG_TASK_WAITING;
  t->restarts = 0;
  rt->transitioned = 1;
  return pg_d_store_persist(rt->d);
}

pg_durable_status pg_durable_runtime_sleep(pg_durable_runtime *rt,
                                           pangu_slice phase,
                                           pangu_slice checkpoint_json,
                                           uint64_t until_ms) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt || !phase.data || !phase.len || !checkpoint_json.data ||
      !checkpoint_json.len)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  char *np = pg_d_strdup(phase.data, phase.len);
  char *nc = pg_d_strdup(checkpoint_json.data, checkpoint_json.len);
  if (!np || !nc) {
    free(np);
    free(nc);
    return PG_DURABLE_NOMEM;
  }
  free(t->phase);
  t->phase = np;
  t->phase_len = phase.len;
  free(t->checkpoint_json);
  t->checkpoint_json = nc;
  t->sleep_until_ms = until_ms;
  t->status = PG_TASK_SLEEPING;
  t->restarts = 0;
  rt->transitioned = 1;
  return pg_d_store_persist(rt->d);
}

/* A synchronous tool has no pending joins when its result is ready. Keep
 * the previous task and private state until the result snapshot is durable.
 * No observer or nested commit may see the tentative state. */
pg_durable_status pg_d_commit_tool_store(pg_durable_runtime *rt,
                                          pangu_slice receipt) {
  pg_durable *d = rt->d;
  pg_d_task *t = pg_d_find_task(d, rt->task_id);
  pg_d_conv *c = t ? pg_d_find_conv(d, t->conversation_id) : NULL;
  if (!c || !rt->store_draft) return PG_DURABLE_INVALID;
  if (t->abort_requested) return PG_DURABLE_CANCELLED;
  if (task_owns_live_ordinary_work(d, t->id) || t->waiting_on_count ||
      c->active_generation_id == t->id)
    return PG_DURABLE_BUSY;
  char *result = pg_d_strdup(receipt.data, receipt.len);
  if (!result) return PG_DURABLE_NOMEM;
  pg_d_task previous = *t;
  t->partial = t->pending = NULL;
  char *old_store = c->codemode_store;
  c->codemode_store = rt->store_draft;
  t->result_json = result;
  t->status = PG_TASK_COMPLETED;
  t->restarts = t->in_flight_persisted = 0;
  t->sleep_until_ms = 0;
  pg_durable_status z = pg_d_store_persist(d);
  if (z != PG_DURABLE_OK) {
    c->codemode_store = old_store;
    *t = previous;
    free(result);
    return z;
  }
  free(old_store);
  pg_d_clear_progress(&previous);
  free(previous.result_json);
  rt->store_draft = NULL;
  rt->transitioned = 1;
  pg_d_emit(d, (pg_durable_event){.kind = PG_DURABLE_EVENT_TASK, .id = t->id,
                                  .conversation_id = c->id,
                                  .task_status = PG_TASK_COMPLETED});
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_runtime_complete(pg_durable_runtime *rt,
                                              pangu_slice result_json) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  char *rj = result_json.len ? pg_d_strdup(result_json.data, result_json.len)
                             : pg_d_strdup("{}", 2);
  if (!rj)
    return PG_DURABLE_NOMEM;
  free(t->result_json);
  t->result_json = rj;
  t->restarts = 0;
  rt->transitioned = 1;
  return finalize_terminal_task(rt->d, rt->task_id, PG_TASK_COMPLETED);
}

pg_durable_status pg_durable_runtime_fail(pg_durable_runtime *rt,
                                          pangu_slice error_message) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  char *em = error_message.len
                 ? pg_d_strdup(error_message.data, error_message.len)
                 : pg_d_strdup("task failed", 11);
  if (!em)
    return PG_DURABLE_NOMEM;
  free(t->error_message);
  t->error_message = em;
  t->restarts = 0;
  rt->transitioned = 1;
  return finalize_terminal_task(rt->d, rt->task_id, PG_TASK_FAILED);
}

pg_durable_status pg_durable_runtime_cancel(pg_durable_runtime *rt,
                                            pangu_slice reason) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  if (reason.len) {
    char *ar = pg_d_strdup(reason.data, reason.len);
    if (!ar)
      return PG_DURABLE_NOMEM;
    free(t->abort_reason);
    t->abort_reason = ar;
    t->abort_reason_len = reason.len;
  }
  t->restarts = 0;
  rt->transitioned = 1;
  return finalize_terminal_task(rt->d, rt->task_id, PG_TASK_CANCELLED);
}

pg_durable_status pg_durable_runtime_add_usage(pg_durable_runtime *rt,
                                               const pangu_usage *usage) {
  if (rt && rt->d->failure) return rt->d->failure;
  if (!rt || !usage)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(rt->d, rt->task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  pg_d_add_usage(&t->usage, usage);
  return PG_DURABLE_OK;
}

static int wait_satisfied(const pg_durable *d, const pg_d_task *t) {
  if (!t->waiting_on_count)
    return 1;
  size_t settled = 0, succeeded = 0, failed = 0;
  for (size_t i = 0; i < t->waiting_on_count; i++) {
    const pg_d_task *dep = pg_d_find_task(d, t->waiting_on[i]);
    if (!dep || pg_d_task_is_terminal(dep->status)) {
      settled++;
      if (dep && dep->status == PG_TASK_COMPLETED)
        succeeded++;
      else
        failed++;
    }
  }
  if (t->join_policy == PG_JOIN_ANY_SETTLED)
    return settled > 0;
  if (t->join_policy == PG_JOIN_ALL_SUCCEEDED)
    return failed > 0 || succeeded == t->waiting_on_count;
  return settled == t->waiting_on_count;
}

pg_durable_status pg_durable_wake_timers(pg_durable *d, size_t *woken) {
  if (d && d->failure) return d->failure;
  if (woken)
    *woken = 0;
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  uint64_t now = pg_d_now(d);
  size_t n = 0;
  for (size_t i = 0; i < d->task_count; i++) {
    pg_d_task *t = &d->tasks[i];
    if (t->status == PG_TASK_SLEEPING && t->sleep_until_ms <= now) {
      t->status = PG_TASK_RUNNING;
      t->sleep_until_ms = 0;
      n++;
    }
  }
  if (n) {
    pg_durable_status z = pg_d_store_persist(d);
    if (z != PG_DURABLE_OK)
      return z;
  }
  if (woken)
    *woken = n;
  return PG_DURABLE_OK;
}

uint64_t pg_durable_next_wake_ms(const pg_durable *d) {
  if (!d || d->closed || d->failure)
    return 0;
  uint64_t best = 0;
  for (size_t i = 0; i < d->task_count; i++) {
    const pg_d_task *t = &d->tasks[i];
    if (t->status == PG_TASK_SLEEPING && (!best || t->sleep_until_ms < best))
      best = t->sleep_until_ms;
  }
  return best;
}

/* Pi scheduler.ts reserve: commit the whole restart cascade before allowing
 * even an unrelated task to execute. Tasks are appended after their owners. */
static pg_durable_status abandon_loaded(pg_durable *d) {
  char **reasons = calloc(d->task_count, sizeof(*reasons));
  if (!reasons) return PG_DURABLE_NOMEM;
  for (size_t i = 0; i < d->task_count; ++i) {
    pg_d_task *t = &d->tasks[i];
    if (t->abort_requested || pg_d_task_is_terminal(t->status)) continue;
    if (!t->needs_abandon && !t->background) {
      pg_d_conv *c = pg_d_find_conv(d, t->conversation_id);
      pg_d_task *owner = pg_d_find_task(d, t->owner_task_id);
      pg_d_task *parent = c ? pg_d_find_task(d, c->owner_task_id) : NULL;
      t->needs_abandon = (owner && owner->needs_abandon) || (parent && parent->needs_abandon);
    }
    if (!t->needs_abandon) continue;
    reasons[i] = pg_d_strdup("restart", 7);
    if (!reasons[i]) {
      for (size_t j = 0; j < i; ++j) free(reasons[j]);
      free(reasons);
      return PG_DURABLE_NOMEM;
    }
  }
  for (size_t i = 0; i < d->task_count; ++i) {
    pg_d_task *t = &d->tasks[i];
    t->needs_abandon = 0;
    if (!reasons[i]) continue;
    t->abort_requested = t->restart_abort = 1;
    free(t->abort_reason);
    t->abort_reason = reasons[i];
    t->abort_reason_len = 7;
    t->restarts = 0;
    t->in_flight_persisted = 0;
    free(t->waiting_on);
    t->waiting_on = NULL;
    t->waiting_on_count = 0;
    t->sleep_until_ms = 0;
    if (t->status == PG_TASK_COMPLETING) t->pending_outcome = PG_TASK_CANCELLED;
    else t->status = PG_TASK_RUNNING;
  }
  free(reasons);
  return pg_d_store_persist(d);
}

pg_durable_status pg_durable_step(pg_durable *d, int *progressed) {
  if (d && d->failure) return d->failure;
  if (progressed)
    *progressed = 0;
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  if (d->stepping)
    return PG_DURABLE_BUSY;
  pg_d_span span = {0};
  d->stepping = 1;
  pg_durable_status z = PG_DURABLE_OK;

  if (d->pending_abandon) {
    z = abandon_loaded(d);
    if (!z) d->pending_abandon = 0;
    if (!z && progressed) *progressed = 1;
    goto out;
  }

  /* 1. Wake any due timers */
  size_t woken = 0;
  z = pg_durable_wake_timers(d, &woken);
  if (z != PG_DURABLE_OK)
    goto out;

  /* 2. Finalize any COMPLETING tasks whose owned ordinary children finished */
  for (size_t i = 0; i < d->task_count; i++) {
    pg_d_task *t = &d->tasks[i];
    if (d->driver_conversation && t->conversation_id != d->driver_conversation) continue;
    if (t->status == PG_TASK_COMPLETING &&
        !task_owns_live_ordinary_work(d, t->id)) {
      z = finalize_terminal_task(d, t->id, t->pending_outcome);
      if (progressed)
        *progressed = 1;
      goto out;
    }
  }

  /* 3. Wake any WAITING tasks whose join condition is now satisfied */
  for (size_t i = 0; i < d->task_count; i++) {
    pg_d_task *t = &d->tasks[i];
    if (d->driver_conversation && t->conversation_id != d->driver_conversation) continue;
    if (t->status == PG_TASK_WAITING && wait_satisfied(d, t)) {
      free(t->waiting_on);
      t->waiting_on = NULL;
      t->waiting_on_count = 0;
      t->status = PG_TASK_RUNNING;
      z = pg_d_store_persist(d);
      if (progressed)
        *progressed = 1;
      goto out;
    }
  }

  /* 4. Pick the first runnable PENDING or RUNNING task (not blocked) */
  for (size_t i = 0; i < d->task_count; i++) {
    pg_d_task *t = &d->tasks[i];
    if (d->driver_conversation && t->conversation_id != d->driver_conversation) continue;
    if (t->status != PG_TASK_PENDING && t->status != PG_TASK_RUNNING)
      continue;
    pg_task_blocked_reason blocked = pg_d_blocked_reason(d, t);
    if (blocked != PG_BLOCKED_NONE) {
      if (!t->abort_requested) continue;
      if (blocked == PG_BLOCKED_RESTART_LIMIT) {
        pg_d_report(d, PG_REPORT_TASK, t->id, t->kind, "abort restart limit");
        z = finalize_terminal_task(d, d->tasks[i].id, PG_TASK_FAULTED);
      } else if (!t->restart_abort) {
        z = finalize_terminal_task(d, t->id, PG_TASK_ORPHANED);
      } else continue;
      if (!z && progressed) *progressed = 1;
      goto out;
    }
    uint64_t tid = t->id;
    pg_d_reg_task *reg = pg_d_find_def(d, (pangu_slice){t->kind, t->kind_len});
    pg_durable_task_def def = reg->def;

    /* Version migration if task version < registered version */
    if (t->version < def.version) {
      char *new_in = NULL, *new_cp = NULL;
      pg_durable_status mz = def.migrate(
          def.ctx, t->version,
          (pangu_slice){t->input_json, strlen(t->input_json)},
          (pangu_slice){t->checkpoint_json, strlen(t->checkpoint_json)},
          &new_in, &new_cp);
      if (mz != PG_DURABLE_OK || !new_in || !new_cp) {
        free(new_in);
        free(new_cp);
        pg_d_report(d, PG_REPORT_MIGRATION, tid, t->kind,
                    "task version migration failed");
        /* Mark version higher than def or leave unmigrated? We fault or keep
         * blocked; Durable keeps it blocked as migration_failed! To avoid
         * re-invoking a failing migration on every drain loop, mark restarts =
         * restart_limit or track failed migration: we fault-report and skip! */
        continue;
      }
      free(t->input_json);
      t->input_json = new_in;
      free(t->checkpoint_json);
      t->checkpoint_json = new_cp;
      yyjson_doc *cd = yyjson_read(new_cp, strlen(new_cp), 0);
      if (cd) {
        yyjson_val *pv = yyjson_obj_get(yyjson_doc_get_root(cd), "phase");
        if (yyjson_is_str(pv)) {
          char *np = pg_d_strdup(yyjson_get_str(pv), yyjson_get_len(pv));
          if (np) {
            free(t->phase);
            t->phase = np;
            t->phase_len = yyjson_get_len(pv);
          }
        }
        yyjson_doc_free(cd);
      }
      t->version = def.version;
      z = pg_d_store_persist(d);
      if (z != PG_DURABLE_OK)
        goto out;
    }

    /* Mark in-flight durably before running handler so process crash counts */
    t = pg_d_find_task(d, tid);
    t->status = PG_TASK_RUNNING;
    t->in_flight_persisted = 1;
    z = pg_d_store_persist(d);
    if (z != PG_DURABLE_OK)
      goto out;

    pg_d_begin(d, &span, t, t->conversation_id, 0);
    /* A recovered request keeps its original cutoff. Never send the
     * interrupted fragment back to the provider on this attempt. */
    z = pg_d_convert_partial(d, t);
    if (z) goto out;
    pg_durable_task_info info = {0};
    z = fill_task_info(d, t, &info);
    if (z != PG_DURABLE_OK)
      goto out;

    pg_durable_runtime rt = {.d = d, .task_id = tid, .transitioned = 0};
    pg_durable_status hz = PG_DURABLE_OK;
    if (t->abort_requested) {
      propagate_abort(d, tid, t->abort_reason, t->abort_reason_len);
      if (def.abort_phase)
        hz = def.abort_phase(def.ctx, &info, &rt);
      else
        hz = pg_durable_runtime_cancel(&rt, (pangu_slice){t->abort_reason,
                                                          t->abort_reason_len});
    } else {
      hz = def.run_phase(def.ctx, &info, &rt);
    }

    if (d->failure) {
      z = d->failure;
      goto out;
    }
    t = pg_d_find_task(d, tid);
    if (t) {
      t->in_flight_persisted = 0;
      if (hz != PG_DURABLE_OK || !rt.transitioned) {
        free(t->error_message);
        t->error_message = pg_d_strdup("task handler faulted", 20);
        pg_d_report(d, PG_REPORT_TASK, tid, t->kind, "task handler faulted");
        z = finalize_terminal_task(d, tid, PG_TASK_FAULTED);
      } else if (!pg_d_task_is_terminal(t->status)) {
        z = pg_d_store_persist(d);
      }
    }
    if (progressed)
      *progressed = 1;
    goto out;
  }

  if (woken && progressed)
    *progressed = 1;
out:
  pg_d_end(d, &span, z);
  d->stepping = 0;
  return z;
}

pg_durable_status pg_durable_drain(pg_durable *d) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  int progressed = 1;
  while (progressed) {
    pg_durable_status z = pg_durable_step(d, &progressed);
    if (z != PG_DURABLE_OK)
      return z;
  }
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_cancel_task(pg_durable *d, uint64_t task_id,
                                         pangu_slice reason) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || (reason.len && !reason.data))
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  pg_d_task *t = pg_d_find_task(d, task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  if (pg_d_task_is_terminal(t->status))
    return PG_DURABLE_OK;
  char *copy = reason.len ? pg_d_strdup(reason.data, reason.len) : NULL;
  if (reason.len && !copy) return PG_DURABLE_NOMEM;
  t->abort_requested = 1;
  t->needs_abandon = t->restart_abort = 0;
  free(t->abort_reason);
  t->abort_reason = copy;
  t->abort_reason_len = reason.len;
  if (t->status == PG_TASK_WAITING || t->status == PG_TASK_SLEEPING) {
    free(t->waiting_on);
    t->waiting_on = NULL;
    t->waiting_on_count = 0;
    t->sleep_until_ms = 0;
    t->status = PG_TASK_RUNNING;
  }
  propagate_abort(d, task_id, copy, reason.len);
  if (d->active_model && d->active_model->running) {
    pg_d_task *model = pg_d_find_task(d, d->active_model->task_id);
    if (model && model->abort_requested) pangu_core_cancel(d->active_model->running);
  }
  if (d->active_tool && d->active_tool->running) {
    pg_d_task *active = pg_d_find_task(d, d->active_tool->task_id);
    if (active && active->abort_requested) pangu_core_cancel(d->active_tool->running);
  }
  return pg_d_store_persist(d);
}

pg_durable_status pg_durable_cancel_wait(pg_durable *d,
                                         uint64_t waiter_task_id) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  pg_d_task *t = pg_d_find_task(d, waiter_task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  if (t->status != PG_TASK_WAITING)
    return PG_DURABLE_INVALID;
  /* Distinct from cancel_task: clears ONLY the waiter's wait set and wakes it,
   * leaving every target task in waiting_on untouched! */
  free(t->waiting_on);
  t->waiting_on = NULL;
  t->waiting_on_count = 0;
  t->status = PG_TASK_RUNNING;
  return pg_d_store_persist(d);
}

pg_durable_status pg_durable_task_retry(pg_durable *d, uint64_t task_id) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  pg_d_task *t = pg_d_find_task(d, task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  if (pg_d_task_is_terminal(t->status))
    return PG_DURABLE_INVALID;
  t->restarts = 0;
  return pg_d_store_persist(d);
}

size_t pg_durable_task_count(const pg_durable *d) {
  return d && !d->closed && !d->failure ? d->task_count : 0;
}

pg_durable_status pg_durable_task_at(const pg_durable *d, size_t index,
                                     pg_durable_task_info *out) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !out)
    return PG_DURABLE_INVALID;
  if (index >= d->task_count)
    return PG_DURABLE_NOT_FOUND;
  return fill_task_info(d, &d->tasks[index], out);
}

pg_durable_status pg_durable_task_get(const pg_durable *d, uint64_t task_id,
                                      pg_durable_task_info *out) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !out)
    return PG_DURABLE_INVALID;
  pg_d_task *t = pg_d_find_task(d, task_id);
  if (!t)
    return PG_DURABLE_NOT_FOUND;
  return fill_task_info(d, t, out);
}

pg_durable_status pg_durable_subscribe(pg_durable *d, pg_durable_listener fn,
                                       void *ctx, uint64_t *sub_id) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed || !fn || !sub_id)
    return PG_DURABLE_INVALID;
  pg_d_listener *arr =
      realloc(d->listeners, (d->listener_count + 1) * sizeof(*arr));
  if (!arr)
    return PG_DURABLE_NOMEM;
  d->listeners = arr;
  *sub_id = ++d->next_listener_id;
  d->listeners[d->listener_count++] = (pg_d_listener){*sub_id, fn, ctx};
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_unsubscribe(pg_durable *d, uint64_t sub_id) {
  if (!d || d->closed)
    return PG_DURABLE_INVALID;
  for (size_t i = 0; i < d->listener_count; i++) {
    if (d->listeners[i].id == sub_id && d->listeners[i].fn) {
      d->listeners[i].fn = NULL;
      return PG_DURABLE_OK;
    }
  }
  return PG_DURABLE_NOT_FOUND;
}
