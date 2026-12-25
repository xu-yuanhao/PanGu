/* Pi d5b3de22 virtual-models.test.ts: resume after unregistering a router. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pangu/agent/app.h>
#include <pangu/services/virtual.h>
#include <stdio.h>
#include <string.h>

#define S(s) ((pangu_slice){s, sizeof(s) - 1})

static int same(pangu_slice a, pangu_slice b) {
  return a.len == b.len && (!a.len || !memcmp(a.data, b.data, a.len));
}

static pangu_status unexpected_route(void *ctx, const pg_virtual_request *q,
                                     pg_route_result *result) {
  (void)ctx;
  (void)q;
  (void)result;
  assert(0 && "restoring the selection must not invoke a router");
  return PANGU_INVALID;
}

static uint64_t turn(pangu_session *s, pg_session_model model, pangu_stop_reason reason) {
  pangu_content text = {.kind = PANGU_TEXT, .data = S("test")};
  pangu_message m = {.role = PANGU_USER, .content = &text, .content_count = 1};
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  m.role = PANGU_ASSISTANT;
  m.provider = model.provider;
  m.model = model.model_id;
  m.api = model.api;
  m.stop_reason = reason;
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  return pg_session_leaf(s);
}

static void expect(pangu_session *s, pg_session_model model) {
  pg_session_model state = pg_session_model_state(s);
  assert(same(state.provider, model.provider) && same(state.model_id, model.model_id));
  assert(same(state.api, model.api));
}

static pangu_status check_request(void *ctx, pangu_core *owner,
                                  pangu_model_sink sink, void *out) {
  const pg_session_model *expected = ctx;
  const pangu_model_config *active = pangu_core_active_model(owner);
  assert(active && same(active->provider, expected->provider));
  assert(same(active->id, expected->model_id) && same(active->api, expected->api));
  pangu_content text = {.kind = PANGU_TEXT, .data = S("reply")};
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &text, .content_count = 1,
                     .provider = active->provider, .model = active->id, .api = active->api,
                     .stop_reason = PANGU_STOP};
  return sink(out, &m, 1);
}

static void resume(pg_session_backend backend, const char *path, int tagged) {
  remove(path);
  pg_session_options opts = {{path, strlen(path)}, backend, 1, 0};
  pg_session_model selection = {S("logical"), S("auto"), S(PG_VIRTUAL_MODEL_API)};
  pg_session_model saved = selection;
  if (!tagged) saved.api = (pangu_slice){0}; /* /model */
  pg_session_model first = {S("first"), S("shared"), S("openai-completions")};
  pg_session_model second = {S("second"), S("shared"), S("anthropic-messages")};
  pangu_session *s = NULL;
  assert(pg_session_open(&opts, &s, NULL) == PG_SESSION_OK);
  assert(pg_session_set_model(s, &saved) == PG_SESSION_OK);
  uint64_t root = pg_session_leaf(s);
  assert(pg_session_set_route_state(s, saved.provider, saved.model_id, S("1")) == PG_SESSION_OK);
  turn(s, first, PANGU_STOP);
  pg_session_model recorded = second;
  if (!tagged) recorded.api = S("old-protocol");
  turn(s, recorded, PANGU_STOP);
  uint64_t keep = turn(s, first, PANGU_ABORTED) - 1;
  turn(s, first, PANGU_ERROR);
  turn(s, selection, PANGU_ERROR);
  assert(pg_session_compact_summary(s, keep, S("older turns"), NULL) == PG_SESSION_OK);
  uint64_t leaf = pg_session_leaf(s);
  assert(pg_session_switch(s, root) == PG_SESSION_OK);
  uint64_t sibling = turn(s, first, PANGU_STOP);
  assert(pg_session_switch(s, leaf) == PG_SESSION_OK);
  uint64_t seq = pg_session_sequence(s);
  pg_session_destroy(s);

  /* Keep an unrelated router registered. Its presence says nothing about auto. */
  pg_catalog_config config = {.json = S(
      "{\"providers\":{\"first\":{\"api\":\"openai-completions\","
      "\"baseUrl\":\"http://localhost/first\",\"models\":[{\"id\":\"shared\"}]},"
      "\"second\":{\"api\":\"anthropic-messages\",\"baseUrl\":\"http://localhost/second\","
      "\"models\":[{\"id\":\"shared\"}]}}}")};
  pg_virtual_model other = {.provider = saved.provider, .id = S("other"),
                            .name = S("Other"), .route = unexpected_route};
  pg_app_plugin plugins[] = {{&pg_model_catalog_plugin, &config, sizeof(config)},
                             {&pg_virtual_model_plugin, &other, sizeof(other)}};
  opts.create = 0;
  for (int readonly = 1; readonly >= 0; --readonly) {
    opts.read_only = readonly;
    pg_agent_app *app = NULL;
    assert(pg_agent_app_open(&opts, plugins, 2, &app) == PG_OK);
    s = pg_agent_app_session(app);
    pg_session_model resumed = second;
    if (!tagged) resumed.api = (pangu_slice){0}; /* Resolve the changed API at dispatch. */
    expect(s, resumed);
    pg_virtual_model restored = other;
    restored.id = saved.model_id;
    pg_scope *layer = NULL;
    assert(pg_plugin_install(pg_agent_app_scope(app), &pg_virtual_model_plugin,
                             &restored, sizeof(restored), &layer) == PG_OK);
    expect(s, saved);
    assert(pg_scope_dispose(layer) == PG_OK);
    expect(s, resumed);
    expect(s, resumed); /* repeated read uses the immutable leaf scan cache */
    assert(pg_session_sequence(s) == seq && pg_session_leaf(s) == leaf);
    assert(same(pg_session_route_state(s, saved.provider, saved.model_id), S("1")));
    if (!readonly) {
      assert(pg_session_switch(s, sibling) == PG_SESSION_OK);
      expect(s, first);
      expect(s, first); /* sibling cache must not reuse the original leaf scan */
      assert(pg_session_switch(s, leaf) == PG_SESSION_OK);
      expect(s, resumed);
      expect(s, resumed);
      pangu_content text = {.kind = PANGU_TEXT, .data = S("continue")};
      pangu_message m = {.role = PANGU_USER, .content = &text, .content_count = 1};
      pangu_loop_config loop = {.model = check_request, .ctx = &second};
      assert(pg_agent_app_run(app, &m, 1, &loop) == PG_SESSION_OK);
      loop.ctx = &first;
      loop.model_config.provider = first.provider;
      loop.model_config.id = first.model_id;
      assert(pg_agent_app_run(app, &m, 1, &loop) == PG_SESSION_OK);
      assert(pg_session_switch(s, leaf) == PG_SESSION_OK);
      assert(pg_session_set_model(s, &first) == PG_SESSION_OK);
      expect(s, first);
    }
    pg_agent_app_close(app);
  }
  remove(path);
}

int main(void) {
  resume(PG_STORE_JSONL, "resume-model.jsonl", 1);
  resume(PG_STORE_SQLITE, "resume-model.db", 0);
  return 0;
}
