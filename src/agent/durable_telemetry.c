/* Pi harness/telemetry.ts. The host owns export and aggregation. */
#include "durable_internal.h"
#include <stdlib.h>
#include <uv.h>

/* A replacement exporter gets a fresh baseline. Never count staged tasks
 * until the containing transaction is durable. */
void pg_d_active_metrics(pg_durable *d, int closing) {
  if (!d->telemetry.metric) return;
  for (size_t i = 0; i < d->task_count; ++i) {
    pg_d_task *t = &d->tasks[i];
    int active = !closing && !pg_d_task_is_terminal(t->status);
    if (active == t->traced_active) continue;
    t->traced_active = active;
    pg_durable_record e = {.kind = PG_TRACE_ACTIVE, .active_delta = active ? 1 : -1,
                            .task_name = {t->kind, t->kind_len}};
    ++d->dispatching;
    d->telemetry.metric(d->telemetry.ctx, &e);
    --d->dispatching;
  }
}

pg_durable_status pg_durable_set_telemetry(pg_durable *d, const pg_durable_telemetry *a) {
  if (!d || d->closed) return PG_DURABLE_INVALID;
  if (d->failure) return d->failure;
  if (d->dispatching || d->stepping || d->span || d->active_tool) return PG_DURABLE_BUSY;
  pg_d_active_metrics(d, 1);
  d->telemetry = a ? *a : (pg_durable_telemetry){0};
  pg_d_active_metrics(d, 0);
  for (size_t i = 0; i < d->conv_count; ++i)
    d->convs[i].traced_entries = pangu_core_message_count(d->convs[i].messages);
  return PG_DURABLE_OK;
}

void pg_d_trace(pg_durable *d, pg_durable_record e) {
  if (!d->telemetry.record && !d->telemetry.metric) return;
  if (d->span) {
    e.span_id = d->span->record.span_id;
    if (!e.task_id) e.task_id = d->span->record.task_id;
    if (!e.conversation_id) e.conversation_id = d->span->record.conversation_id;
  }
  e.sequence = d->seq;
  ++d->dispatching;
  if (d->telemetry.record) d->telemetry.record(d->telemetry.ctx, &e);
  if (d->telemetry.metric && (e.kind == PG_TRACE_PHASE_END || e.kind == PG_TRACE_REPORT)) {
    pg_durable_record metric = {.kind = e.kind, .report = e.report,
        .task_name = e.task_name, .phase = e.phase, .duration_ns = e.duration_ns, .task_status = e.task_status};
    d->telemetry.metric(d->telemetry.ctx, &metric);
  }
  --d->dispatching;
}

void pg_d_entries(pg_durable *d) {
  pg_d_active_metrics(d, 0);
  if (!d->telemetry.record) return;
  for (size_t i = 0; i < d->conv_count; ++i) {
    pg_d_conv *c = &d->convs[i];
    size_t count = pangu_core_message_count(c->messages);
    while (c->traced_entries < count)
      pg_d_trace(d, (pg_durable_record){.kind = PG_TRACE_ENTRY,
          .conversation_id = c->id, .entry_id = ++c->traced_entries});
    c->traced_entries = count;
  }
}

void pg_d_begin(pg_durable *d, pg_d_span *s, pg_d_task *t, uint64_t cid, int write) {
  if (!d->telemetry.record && !d->telemetry.metric) {
    if (t) t->resumed = 0;
    return;
  }
  uint64_t id = 0;
  if (uv_random(NULL, NULL, &id, sizeof(id), 0, NULL) || !id) return;
  s->previous = d->span;
  s->started = uv_hrtime();
  pg_durable_record *e = &s->record;
  *e = (pg_durable_record){.span_id = id, .conversation_id = cid};
  if (t) {
    e->kind = PG_TRACE_PHASE_BEGIN;
    e->parent_id = t->trace_parent;
    e->task_id = t->id;
    e->task_name = (pangu_slice){t->kind, t->kind_len};
    e->resumed = t->resumed;
    t->resumed = 0;
    e->aborting = t->abort_requested;
    s->label = pg_d_strdup(t->phase, t->phase_len);
    if (s->label) e->phase = (pangu_slice){s->label, t->phase_len};
  } else {
    e->kind = PG_TRACE_SUBMIT_BEGIN;
    e->display_only = write;
    uint64_t caller = d->span ? d->span->record.span_id : 0;
    if (!caller && d->telemetry.caller) {
      ++d->dispatching;
      caller = d->telemetry.caller(d->telemetry.ctx);
      --d->dispatching;
    }
    if (write) e->parent_id = caller;
    else e->link_id = caller;
  }
  d->span = s;
  pg_d_trace(d, *e);
}

void pg_d_end(pg_durable *d, pg_d_span *s, pg_durable_status status) {
  if (!s->record.span_id) return;
  pg_durable_record e = s->record;
  e.duration_ns = uv_hrtime() - s->started;
  e.status = d->failure ? d->failure : status;
  e.kind = e.task_id ? PG_TRACE_PHASE_END : PG_TRACE_SUBMIT_END;
  pg_d_task *t = e.task_id ? pg_d_find_task(d, e.task_id) : NULL;
  if (t) e.task_status = t->status;
  pg_d_trace(d, e);
  d->span = s->previous;
  free(s->label);
  *s = (pg_d_span){0};
}
