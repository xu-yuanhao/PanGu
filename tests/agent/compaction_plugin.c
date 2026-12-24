#ifdef NDEBUG
#undef NDEBUG
#endif
#include <pangu/agent/app.h>
#include <pangu/agent/compaction.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>

static void append(pangu_session *s, pangu_role role, const char *text) {
  pangu_content c = {.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  pangu_message m = {.role = role,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  if (role == PANGU_ASSISTANT)
    m.usage = (pangu_usage){.output = 10, .total = 10, .total_cost = .1};
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
}

static int calls, releases, attempts;
static pangu_status truncated(void *ctx, pangu_core *owner, const pangu_core *input,
                              pangu_model_sink sink, void *target) {
  (void)ctx; (void)owner; (void)input;
  assert(++attempts <= 2);
  pangu_content text = {.kind=PANGU_TEXT,.data={"cut",3}};
  pangu_message reply = {.role=PANGU_ASSISTANT,.content=&text,.content_count=1,
      .stop_reason=PANGU_LENGTH,.usage={.input=100000,.output=0},
      .provider={"synthetic",9},.model={"test",4}};
  return sink(target,&reply,1);
}
static void release(void *ctx) {
  assert(ctx == &calls);
  releases++;
}
static pg_session_status window(void *ctx, const pangu_session *s,
    const pangu_core *core, const uint64_t *ids, size_t keep,
    const pangu_loop_config *cfg, pg_compaction_result *out) {
  assert(ctx == &calls && keep == 1 && cfg);
  assert(pangu_core_message_count(core) == (attempts ? 5u : 4u));
  out->first_kept = ids[2];
  out->summary = (pangu_slice){"window", 6};
  out->owner = ctx;
  out->release = release;
  if (++calls == 1) {
    pg_session_cancel((pangu_session *)s);
    assert(pg_session_is_cancelled(s));
  }
  return PG_SESSION_OK;
}
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  assert(!config && !size);
  static const pg_compaction_service provider = {sizeof(provider), window};
  return pg_service_register(scope, PG_NAME(PG_COMPACTION_SERVICE),
                             PG_COMPACTION_ABI, &provider, &calls);
}
int main(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"window", 6}, NULL, 0, install};
  pg_app_plugin selection = {&plugin, NULL, 0};
  remove("window.jsonl");
  pg_session_options options = {{"window.jsonl", 12}, PG_STORE_JSONL, 1, 0};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&options, &selection, 1, &app) == PG_OK);
  pangu_session *s = pg_agent_app_session(app);
  append(s, PANGU_USER, "one");
  append(s, PANGU_ASSISTANT, "first");
  append(s, PANGU_USER, "two");
  append(s, PANGU_ASSISTANT, "second");
  pangu_loop_config cfg = {0};
  pg_compaction_policy policy = {1, 11, 1, 1};
  assert(pg_session_set_compaction_policy(s, &policy) == PG_SESSION_OK);
  uint64_t before = pg_session_sequence(s);
  pangu_content content = {.kind = PANGU_TEXT, .data = {"new", 3}};
  pangu_message prompt = {.role = PANGU_USER, .content = &content, .content_count = 1};
  assert(pg_session_run(s, &prompt, 1, &cfg) == PG_SESSION_CANCELLED);
  assert(pg_session_sequence(s) == before);
  assert(pg_session_compact(s, 1, &cfg) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == before + 1 && calls == 2 && releases == 2);
  pg_agent_app_close(app);
  options.create = 0;
  selection.plugin = pg_compaction_off_plugin();
  assert(pg_agent_app_open(&options, &selection, 1, &app) == PG_OK);
  s = pg_agent_app_session(app);
  assert(pg_session_sequence(s) == before + 1);
  assert(pg_session_compact(s, 1, &cfg) == PG_SESSION_INVALID);
  assert(pg_session_sequence(s) == before + 1 && calls == 2);
  pg_agent_app_close(app);
#ifndef PANGU_TEST_EXTERNAL_WINDOW
  selection.plugin = pg_compaction_pi_plugin();
#ifdef PANGU_TEST_WITHOUT_PI
  assert(pg_agent_app_open(&options, &selection, 1, &app) == PG_NOT_FOUND);
  assert(!app);
#else
  assert(pg_agent_app_open(&options, &selection, 1, &app) == PG_OK);
  pg_agent_app_close(app);
#endif
#endif
  remove("window.jsonl");
  options.create = 1;
  selection.plugin = &plugin;
  assert(pg_agent_app_open(&options, &selection, 1, &app) == PG_OK);
  s = pg_agent_app_session(app);
  append(s, PANGU_USER, "old");
  append(s, PANGU_ASSISTANT, "response");
  append(s, PANGU_USER, "recent");
  append(s, PANGU_ASSISTANT, "response");
  policy.context_tokens = 100000;
  assert(pg_session_set_compaction_policy(s, &policy) == PG_SESSION_OK);
  cfg.request = truncated;
  cfg.model_config = (pangu_model_config){.provider={"synthetic",9},.id={"test",4}};
  assert(pg_agent_app_run(app, &prompt, 1, &cfg) == PG_SESSION_OK);
  assert(attempts == 2 && calls == 3 && releases == 3);
  pg_agent_app_close(app);
  remove("window.jsonl");
  return 0;
}
