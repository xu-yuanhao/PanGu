/* Pi d5b3de22 harness-deferred-progress and harness-generation-recovery.
 * Provider jobs intentionally outlive each reopened durable instance. */
#include <assert.h>
#include <pangu/agent/durable.h>
#include <pangu/services/faux.h>
#include <stdio.h>
#include <string.h>

#define S(x) ((pangu_slice){x, sizeof(x) - 1})
static uint64_t clock_ms(void *ctx) { return *(uint64_t *)ctx; }

static void submit(pg_durable *d) {
  pangu_content c = {.kind = PANGU_TEXT, .data = S("go")};
  pangu_message u = {.role = PANGU_USER, .content = &c, .content_count = 1};
  pg_durable_submission_draft draft = {.message = &u};
  uint64_t id;
  assert(!pg_durable_submit(d, 1, &draft, &id) && id == 1);
}

static void poll_job(pg_durable_backend backend, const char *path) {
  pg_host *host = NULL;
  pg_scope *scope = NULL;
  pg_lease *provider = NULL, *control = NULL;
  assert(!pg_host_create(&host));
  pg_model_entry entry = {.model = {S("stream"), S("test"), S("faux"), S("{}")}};
  pg_faux_config cfg = {.models = &entry, .count = 1, .pending_fetches = 1,
                        .poll_after_ms = 60};
  assert(!pg_plugin_install(pg_host_root(host), &pg_faux_plugin, &cfg, sizeof(cfg), &scope));
  assert(!pg_service_acquire(scope, PG_NAME(PG_MODEL_SERVICE), 1, &provider));
  assert(!pg_service_acquire(scope, PG_NAME(PG_FAUX_SERVICE), 1, &control));
  const pg_faux_service *api = pg_lease_table(control);
  void *ctx = pg_lease_context(control);
  pangu_content c = {.kind = PANGU_TEXT, .data = S("deferred answer")};
  pangu_message answer = {.role = PANGU_ASSISTANT, .content = &c,
                          .content_count = 1, .stop_reason = PANGU_STOP};
  pg_faux_step step = {.message = &answer};
  assert(!api->queue(ctx, &step, 1, 1));
  pangu_loop_config loop = {
      .model_config = entry.model, .request_options_json = S("{\"deferred\":true}"),
      .request_events = ((const pg_model_service *)pg_lease_table(provider))->request_events,
      .has_request_ctx = 1, .request_ctx = pg_lease_context(provider)};
  uint64_t now = 1000;
  remove(path);
  pg_durable_options opts = {.backend = backend, .path = {path, strlen(path)},
                             .clock = clock_ms, .clock_ctx = &now};
  for (unsigned pass = 0; pass < 3; pass++) {
    pg_durable *d = NULL;
    opts.create = !pass;
    assert(!pg_durable_open(&opts, &d));
    assert(!pg_durable_set_execution(d, &loop, NULL, 0, NULL));
    if (!pass) submit(d);
    else {
      uint64_t due = 1000 + 60 * pass;
      assert(pg_durable_next_wake_ms(d) == due);
      now = due - 1;
      assert(!pg_durable_drain(d));
      assert(api->state(ctx).fetches == pass - 1);
      now = due;
    }
    assert(!pg_durable_drain(d));
    pg_durable_submission_record rec;
    assert(!pg_durable_submission_get(d, 1, &rec));
    pg_faux_state state = api->state(ctx);
    assert(state.calls == 1 && state.fetches == pass);
    const pangu_core *log = pg_durable_messages(d, 1);
    if (pass < 2) {
      assert(rec.status == PG_SUBMISSION_PLACED && pangu_core_message_count(log) == 1);
    } else {
      assert(rec.status == PG_SUBMISSION_DONE && pangu_core_message_count(log) == 2);
      const pangu_message *m = pangu_core_message_at(log, 1);
      assert(m->stop_reason == PANGU_STOP && m->content_count == 1);
      assert(m->content[0].data.len == 15 && !memcmp(m->content[0].data.data, "deferred answer", 15));
    }
    pg_durable_destroy(d);
  }
  pg_lease_release(control);
  pg_lease_release(provider);
  pg_host_destroy(host);
  assert(!remove(path));
}

static void abort_stream(void *ctx, pg_durable *d, const pg_durable_event *e) {
  (void)ctx;
  if (e->live && e->live->kind == PANGU_MESSAGE_START) {
    assert(!pg_durable_poll_progress(d, 1));
    assert(!pg_durable_cancel_task(d, e->id, S("stop")));
  }
}

static pangu_status stream(void *ctx, pangu_core *core, pangu_model_sink sink, void *out) {
  (void)ctx;
  pangu_content c = {.kind = PANGU_TEXT, .data = S("partial")};
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &c, .content_count = 1};
  assert(!sink(out, &m, 0));
  assert(pangu_core_is_cancelled(core));
  return PANGU_CANCELLED;
}

int main(void) {
  poll_job(PG_DURABLE_STORE_JSONL, "deferred.jsonl");
  poll_job(PG_DURABLE_STORE_SQLITE, "deferred.db");
  pg_durable *d = NULL;
  pg_durable_options opts = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1};
  assert(!pg_durable_open(&opts, &d));
  pangu_loop_config cfg = {.model = stream};
  assert(!pg_durable_set_execution(d, &cfg, NULL, 0, NULL));
  uint64_t id;
  assert(!pg_durable_subscribe(d, abort_stream, NULL, &id));
  submit(d);
  assert(!pg_durable_drain(d));
  pg_durable_submission_record rec;
  assert(!pg_durable_submission_get(d, 1, &rec) && rec.status == PG_SUBMISSION_UNANSWERED);
  const pangu_core *log = pg_durable_messages(d, 1);
  assert(pangu_core_message_count(log) == 2);
  assert(pangu_core_message_at(log, 1)->stop_reason == PANGU_ABORTED);
  pg_durable_destroy(d);
  puts("DURABLE_DEFERRED_OK");
}
