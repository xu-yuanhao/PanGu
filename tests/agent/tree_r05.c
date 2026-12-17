/* R05 regression: multi-session manager, session fork with document policies
 * (current/initial/as_of), session name & entry labels, branch-local model &
 * thinking switching, app precedence, turn retry, and pg_session_service slots. */
#include <assert.h>
#include <pangu/agent/app.h>
#include <pangu/agent/plugin.h>
#include <pangu/agent/tree.h>
#include <pangu/services/model.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define SL(s) ((pangu_slice){(s), sizeof(s) - 1})

static int slice_eq(pangu_slice a, const char *b) {
  size_t n = strlen(b);
  return a.len == n && (!n || (a.data && !memcmp(a.data, b, n)));
}

static void rm_file(const char *p) {
  uv_fs_t r;
  uv_fs_unlink(NULL, &r, p, NULL);
  uv_fs_req_cleanup(&r);
}

typedef struct {
  int calls;
  int fail_first;
  char last_model[64];
  char last_provider[64];
  pangu_thinking_level last_thinking;
  size_t last_prompt_count;
} fake_model_ctx;

static pangu_status fake_request(void *ctx, pangu_core *owner,
                                 const pangu_core *request,
                                 pangu_model_event_sink sink, void *sink_ctx) {
  fake_model_ctx *f = ctx;
  f->calls++;
  const pangu_model_config *mc = pangu_core_active_model(owner);
  f->last_thinking = pangu_core_active_thinking(owner);
  f->last_prompt_count = pangu_core_message_count(request);
  pangu_slice mid = mc ? mc->id : (pangu_slice){0};
  pangu_slice mprov = mc ? mc->provider : (pangu_slice){0};
  size_t ml = mid.len < sizeof(f->last_model) - 1 ? mid.len
                                                  : sizeof(f->last_model) - 1;
  if (ml)
    memcpy(f->last_model, mid.data, ml);
  f->last_model[ml] = 0;
  size_t pl = mprov.len < sizeof(f->last_provider) - 1
                  ? mprov.len
                  : sizeof(f->last_provider) - 1;
  if (pl)
    memcpy(f->last_provider, mprov.data, pl);
  f->last_provider[pl] = 0;

  pangu_assistant_event start = {.kind = PANGU_ASSISTANT_START};
  if (f->fail_first && f->calls == 1) {
    pangu_content c = {.kind = PANGU_TEXT, .data = SL("transient error")};
    pangu_message m = {.role = PANGU_ASSISTANT,
                       .content = &c,
                       .content_count = 1,
                       .stop_reason = PANGU_ERROR,
                       .error = SL("boom"),
                       .model = mid,
                       .provider = mprov,
                       .usage = {.input = 10, .output = 2, .total = 12, .total_cost = 0.01}};
    pangu_status z = sink(sink_ctx, &m, &start);
    if (z != PANGU_OK)
      return z;
    pangu_assistant_event err = {.kind = PANGU_ASSISTANT_ERROR,
                                 .reason = PANGU_ERROR};
    return sink(sink_ctx, &m, &err);
  }
  char reply[64];
  int n = snprintf(reply, sizeof(reply), "reply#%d:%s", f->calls, f->last_model);
  pangu_content c = {.kind = PANGU_TEXT, .data = {reply, (size_t)n}};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP,
                     .model = mid,
                     .provider = mprov,
                     .usage = {.input = 20, .output = 5, .total = 25, .total_cost = 0.02}};
  pangu_status z = sink(sink_ctx, &m, &start);
  if (z != PANGU_OK)
    return z;
  pangu_assistant_event done = {.kind = PANGU_ASSISTANT_DONE,
                                .reason = PANGU_STOP};
  return sink(sink_ctx, &m, &done);
}

static const pg_model_service fake_model_table = {fake_request};
static pg_status fake_model_apply(pg_scope *scope, const void *cfg, size_t sz) {
  (void)sz;
  return pg_service_register(scope, PG_NAME(PG_MODEL_SERVICE), 1,
                             &fake_model_table, (void *)cfg);
}
static const pg_plugin fake_model_plugin = {
    PANGU_SERVICES_ABI,
    sizeof(pg_plugin),
    {"test.fake.model", sizeof("test.fake.model") - 1},
    NULL,
    0,
    fake_model_apply};

static void test_backend(pg_session_backend backend, const char *base,
                         const char *fork_path) {
  rm_file(base);
  rm_file(fork_path);
  pg_session_options opt = {{base, strlen(base)}, backend, 1, 0};
  pangu_session *s = NULL;
  assert(pg_session_open(&opt, &s, NULL) == PG_SESSION_OK);

  /* Session name + reopen */
  assert(pg_session_name(s).len == 0);
  assert(pg_session_set_name(s, SL("Alpha Session")) == PG_SESSION_OK);
  assert(slice_eq(pg_session_name(s), "Alpha Session"));

  /* Turn 1 + documents v1 at entry 1 */
  pangu_content c1 = {.kind = PANGU_TEXT, .data = SL("hello")};
  pangu_message u1 = {.role = PANGU_USER, .content = &c1, .content_count = 1};
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &u1) == PG_SESSION_OK);
  assert(pg_session_set_documents(
             s, SL("{\"keep_cur\":1,\"as_of_key\":\"v1\",\"reset_me\":true}")) ==
         PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  uint64_t e1 = pg_session_leaf(s);
  assert(e1 == 1);

  /* Label entry 1 */
  assert(pg_session_set_label(s, e1, SL("checkpoint-1")) == PG_SESSION_OK);
  assert(slice_eq(pg_session_label(s, e1), "checkpoint-1"));
  uint64_t found = 0;
  assert(pg_session_find_label(s, SL("checkpoint-1"), &found) == PG_SESSION_OK);
  assert(found == e1);

  /* Set branch A model & thinking */
  pg_session_model m_a = {SL("deepseek"), SL("deepseek-chat"),
                          SL("openai-completions")};
  assert(pg_session_set_model(s, &m_a) == PG_SESSION_OK);
  assert(pg_session_set_thinking_level(s, PANGU_THINKING_HIGH) == PG_SESSION_OK);
  assert(slice_eq(pg_session_model_state(s).model_id, "deepseek-chat"));
  assert(pg_session_has_thinking_level(s) == 1);
  assert(pg_session_thinking_level(s) == PANGU_THINKING_HIGH);
  uint64_t branch_a_leaf = pg_session_leaf(s);

  /* Turn 2 + documents v2 */
  pangu_content c2 = {.kind = PANGU_TEXT, .data = SL("second")};
  pangu_message u2 = {.role = PANGU_USER, .content = &c2, .content_count = 1};
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &u2) == PG_SESSION_OK);
  assert(pg_session_set_documents(
             s, SL("{\"keep_cur\":2,\"as_of_key\":\"v2\",\"reset_me\":false}")) ==
         PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  uint64_t e_v2 = pg_session_leaf(s);

  /* Enqueue a steering item so we can test copy_queues on fork */
  pangu_content qs = {.kind = PANGU_TEXT, .data = SL("steer-item")};
  pangu_message qm = {.role = PANGU_USER, .content = &qs, .content_count = 1};
  assert(pg_session_enqueue(s, PANGU_STEERING, &qm) == PG_SESSION_OK);

  /* Branch B from e1 with different model & thinking */
  assert(pg_session_switch(s, e1) == PG_SESSION_OK);
  assert(pg_session_model_state(s).model_id.len == 0);
  assert(pg_session_has_thinking_level(s) == 0);
  pg_session_model m_b = {SL("openai"), SL("gpt-5"), SL("openai-responses")};
  assert(pg_session_set_model(s, &m_b) == PG_SESSION_OK);
  assert(pg_session_set_thinking_level(s, PANGU_THINKING_LOW) == PG_SESSION_OK);
  uint64_t branch_b_leaf = pg_session_leaf(s);

  /* Switch back to branch A: model & thinking restore automatically */
  assert(pg_session_switch(s, branch_a_leaf) == PG_SESSION_OK);
  assert(slice_eq(pg_session_model_state(s).model_id, "deepseek-chat"));
  assert(pg_session_thinking_level(s) == PANGU_THINKING_HIGH);
  assert(pg_session_switch(s, branch_b_leaf) == PG_SESSION_OK);
  assert(slice_eq(pg_session_model_state(s).model_id, "gpt-5"));
  assert(pg_session_thinking_level(s) == PANGU_THINKING_LOW);

  /* Fork from e1 (where as_of_key == "v1") while current docs have v2! */
  pg_fork_doc_rule rules[] = {
      {SL("keep_cur"), PG_FORK_DOC_CURRENT},
      {SL("as_of_key"), PG_FORK_DOC_AS_OF},
      {SL("reset_me"), PG_FORK_DOC_INITIAL},
  };
  pg_session_fork_options fopt = {
      .target = {{fork_path, strlen(fork_path)}, backend, 1, 0},
      .at_entry = e1,
      .default_doc_policy = PG_FORK_DOC_INITIAL,
      .doc_rules = rules,
      .doc_rule_count = 3,
      .copy_queues = 1,
  };
  pangu_session *forked = NULL;
  assert(pg_session_fork(s, &fopt, &forked, NULL) == PG_SESSION_OK);
  assert(pg_session_entry_count(forked) == 1);
  assert(slice_eq(pg_session_label(forked, 1), "checkpoint-1"));
  assert(slice_eq(pg_session_parent_path(forked), base));
  assert(pg_session_parent_entry(forked) == e1);
  assert(pg_session_queue_count(forked, PANGU_STEERING) == 1);
  pangu_slice fdocs = pg_session_documents(forked);
  assert(strstr(fdocs.data, "\"keep_cur\":2") != NULL);
  assert(strstr(fdocs.data, "\"as_of_key\":\"v1\"") != NULL);
  assert(strstr(fdocs.data, "reset_me") == NULL);
  pg_session_destroy(forked);

  /* Reopen both source and fork to verify durability */
  assert(pg_session_switch(s, e_v2) == PG_SESSION_OK);
  pg_session_destroy(s);

  opt.create = 0;
  assert(pg_session_open(&opt, &s, NULL) == PG_SESSION_OK);
  assert(slice_eq(pg_session_name(s), "Alpha Session"));
  assert(slice_eq(pg_session_model_state(s).model_id, "deepseek-chat"));
  assert(pg_session_thinking_level(s) == PANGU_THINKING_HIGH);
  assert(pg_session_find_label(s, SL("checkpoint-1"), &found) == PG_SESSION_OK);
  assert(found == e1);
  assert(pg_session_set_label(s, e1, SL("")) == PG_SESSION_OK);
  assert(pg_session_find_label(s, SL("checkpoint-1"), &found) ==
         PG_SESSION_NOT_FOUND);
  pg_session_destroy(s);

  pg_session_options fcheck = {{fork_path, strlen(fork_path)}, backend, 0, 0};
  assert(pg_session_open(&fcheck, &forked, NULL) == PG_SESSION_OK);
  assert(slice_eq(pg_session_parent_path(forked), base));
  assert(pg_session_parent_entry(forked) == e1);
  assert(pg_session_queue_count(forked, PANGU_STEERING) == 1);
  fdocs = pg_session_documents(forked);
  assert(strstr(fdocs.data, "\"as_of_key\":\"v1\"") != NULL);
  pg_session_destroy(forked);

  rm_file(base);
  rm_file(fork_path);
}

static void test_app_retry_and_service_slots(const char *path) {
  rm_file(path);
  fake_model_ctx fctx = {.fail_first = 1};
  pg_app_plugin plugins[] = {{&fake_model_plugin, &fctx, sizeof(fctx)}};
  pg_session_options opt = {{path, strlen(path)}, PG_STORE_JSONL, 1, 0};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&opt, plugins, 1, &app) == PG_OK);

  /* Verify pg_session_service R05 slots via service lease */
  pg_lease *lease = NULL;
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_SESSION_SERVICE),
                            PG_SESSION_ABI, &lease) == PG_OK);
  const pg_session_service *svc = pg_lease_table(lease);
  pangu_session *sess = pg_lease_context(lease);
  assert(svc->size == sizeof(pg_session_service));
  assert(svc->set_name(sess, SL("App Session")) == PG_SESSION_OK);
  assert(slice_eq(svc->name(sess), "App Session"));
  pg_session_model sm = {SL("deepseek"), SL("deepseek-reasoner"), SL("")};
  assert(svc->set_model(sess, &sm) == PG_SESSION_OK);
  assert(svc->set_thinking_level(sess, PANGU_THINKING_MEDIUM) == PG_SESSION_OK);
  pg_lease_release(lease);

  /* Run turn 1 with empty model_config/thinking_level: app applies branch defaults! */
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("solve 2+2")};
  pangu_message u = {.role = PANGU_USER, .content = &c, .content_count = 1};
  pangu_loop_config loop = {0};
  assert(pg_agent_app_run(app, &u, 1, &loop) == PG_SESSION_CORE_ERROR);
  assert(fctx.calls == 1);
  assert(strcmp(fctx.last_model, "deepseek-reasoner") == 0);
  assert(strcmp(fctx.last_provider, "deepseek") == 0);
  assert(fctx.last_thinking == PANGU_THINKING_MEDIUM);
  /* Assistant reply was PANGU_ERROR; retry omits it without duplicating user! */
  const pangu_core *msgs = pg_session_messages(pg_agent_app_session(app));
  assert(pangu_core_message_count(msgs) == 2);
  assert(pangu_core_message_at(msgs, 1)->stop_reason == PANGU_ERROR);

  assert(pg_agent_app_retry(app, &loop) == PG_SESSION_OK);
  assert(fctx.calls == 2);
  assert(fctx.last_prompt_count == 1); /* Only the single original user prompt! */
  msgs = pg_session_messages(pg_agent_app_session(app));
  assert(pangu_core_message_count(msgs) == 2);
  assert(pangu_core_message_at(msgs, 1)->stop_reason == PANGU_STOP);
  assert(slice_eq(pangu_core_message_at(msgs, 1)->content[0].data,
                  "reply#2:deepseek-reasoner"));
  /* Usage archive retains BOTH attempts (12 + 25 = 37 tokens)! */
  assert(pg_session_usage(pg_agent_app_session(app)).total == 37);

  /* Explicit caller model overrides branch model */
  pangu_loop_config override = {
      .model_config = {.provider = SL("custom"), .id = SL("override-v1")},
      .thinking_level = PANGU_THINKING_XHIGH};
  assert(pg_agent_app_retry(app, &override) == PG_SESSION_OK);
  assert(strcmp(fctx.last_model, "override-v1") == 0);
  assert(fctx.last_thinking == PANGU_THINKING_XHIGH);

  pg_agent_app_close(app);
  rm_file(path);
}

static void test_multi_session_manager(void) {
  const char *p1 = "r05-mgr-1.jsonl", *p2 = "r05-mgr-2.jsonl",
             *p3 = "r05-mgr-fork.jsonl";
  rm_file(p1);
  rm_file(p2);
  rm_file(p3);
  pg_session_manager *mgr = NULL;
  assert(pg_session_manager_create(&mgr) == PG_SESSION_OK);
  uint64_t id1 = 0, id2 = 0, id3 = 0;
  pg_session_options o1 = {{p1, strlen(p1)}, PG_STORE_JSONL, 1, 0};
  pg_session_options o2 = {{p2, strlen(p2)}, PG_STORE_JSONL, 1, 0};
  assert(pg_session_manager_open(mgr, &o1, &id1, NULL) == PG_SESSION_OK);
  assert(pg_session_set_name(pg_session_manager_active(mgr), SL("S1")) ==
         PG_SESSION_OK);
  assert(pg_session_manager_open(mgr, &o2, &id2, NULL) == PG_SESSION_OK);
  assert(pg_session_set_name(pg_session_manager_active(mgr), SL("S2")) ==
         PG_SESSION_OK);
  assert(pg_session_manager_count(mgr) == 2);
  assert(pg_session_manager_active(mgr) == pg_session_manager_get(mgr, id2));

  pg_session_fork_options fo = {
      .target = {{p3, strlen(p3)}, PG_STORE_JSONL, 1, 0},
      .default_doc_policy = PG_FORK_DOC_CURRENT};
  assert(pg_session_manager_fork(mgr, id1, &fo, &id3, NULL) == PG_SESSION_OK);
  assert(pg_session_manager_count(mgr) == 3);
  assert(pg_session_manager_switch(mgr, id1) == PG_SESSION_OK);
  pg_session_info info = {0};
  assert(pg_session_manager_at(mgr, 0, &info) == PG_SESSION_OK);
  assert(info.id == id1 && info.active == 1 && slice_eq(info.name, "S1"));
  assert(pg_session_manager_at(mgr, 2, &info) == PG_SESSION_OK);
  assert(info.id == id3 && info.active == 0 && slice_eq(info.parent_path, p1));

  assert(pg_session_manager_close_session(mgr, id1) == PG_SESSION_OK);
  assert(pg_session_manager_count(mgr) == 2);
  assert(pg_session_manager_active(mgr) != NULL);

  pg_session_manager_destroy(mgr);
  rm_file(p1);
  rm_file(p2);
  rm_file(p3);
}

int main(void) {
  test_backend(PG_STORE_JSONL, "r05-src.jsonl", "r05-fork.jsonl");
  test_backend(PG_STORE_SQLITE, "r05-src.db", "r05-fork.db");
  test_app_retry_and_service_slots("r05-app.jsonl");
  test_multi_session_manager();
  puts("R05_OK");
  return 0;
}
