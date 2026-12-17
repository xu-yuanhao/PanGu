/* Outer approval must not authorize a nested side effect. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>
#include <pangu/agent/app.h>
#include <pangu/agent/approval.h>
#include <pangu/services/approval.h>
#include <pangu/services/codemode.h>
#include <pangu/services/schema.h>
#define S(x) ((pangu_slice){x, sizeof(x) - 1})

typedef struct {
  pg_agent_app *app;
  int calls, outer, inner, effects, allow, cancel;
} fixture;

static int eq(pangu_slice s, const char *text) {
  return s.len == strlen(text) && !memcmp(s.data, text, s.len);
}

static pg_status answer(void *ctx, pg_approval_provider *provider, uint64_t id,
                        pangu_core *owner, const pg_service_approval_question *q,
                        pg_service_approval_outcome *out) {
  (void)provider;
  fixture *f = ctx;
  assert(id && owner && pg_session_approval_pending(pg_agent_app_session(f->app)));
  *out = PG_SERVICE_ALLOWED_ONCE;
  if (eq(q->tool_name, "codemode")) {
    ++f->outer;
  } else {
    assert(eq(q->tool_name, "effect"));
    ++f->inner;
    if (f->cancel) pg_session_cancel(pg_agent_app_session(f->app));
    else if (!f->allow) *out = PG_SERVICE_REJECTED;
  }
  return PG_OK;
}

static pangu_status effect(void *ctx, pangu_core *owner, const pangu_content *call,
                           pangu_tool_sink sink, void *out) {
  fixture *f = ctx;
  assert(owner && eq(call->name, "effect") && f->allow && !f->cancel);
  ++f->effects;
  pangu_content block = {.kind = PANGU_TEXT, .data = S("executed")};
  pangu_message result = {.role = PANGU_TOOL_RESULT, .content = &block, .content_count = 1};
  return sink(out, &result, 1);
}

static pangu_status model(void *ctx, pangu_core *owner, const pangu_core *input,
                          pangu_model_sink sink, void *out) {
  fixture *f = ctx;
  assert(pangu_core_active_tool_count(owner) == 1);
  assert(eq(pangu_core_active_tool_at(owner, 0)->name, "codemode"));
  pangu_content block = {.kind = PANGU_TOOL_CALL, .name = S("codemode"),
      .id = S("script"), .data = S("{\"code\":\"text(await tools.effect({}))\"}")};
  if (f->calls++) {
    const pangu_message *last = pangu_core_message_at(input, pangu_core_message_count(input)-1);
    assert(f->calls == 2 && last->role == PANGU_TOOL_RESULT);
    assert(!!last->is_error == !f->allow);
    block = (pangu_content){.kind = PANGU_TEXT, .data = S("done")};
  }
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &block, .content_count = 1,
                     .stop_reason = f->calls == 1 ? PANGU_TOOL_USE : PANGU_STOP};
  return sink(out, &m, 1);
}

int main(void) {
  fixture f = {0};
  pg_session_options opts = {.backend = PG_STORE_MEMORY, .create = 1};
  assert(pg_agent_app_open(&opts, NULL, 0, &f.app) == PG_OK);
  pg_app_codemode code = {.plugin = &pg_codemode_plugin, .flags = PG_APP_CODEMODE_ONLY};
  assert(pg_agent_app_set_codemode(f.app, &code) == PG_OK);
  pg_approval_provider *provider = NULL;
  assert(pg_approval_provider_register(pg_agent_app_scope(f.app), answer, &f, &provider) == PG_OK);
  assert(pg_agent_app_set_approval(f.app, PG_APP_APPROVAL_ASK) == PG_OK);
  pangu_tool tool = {.name = S("effect"), .schema_json = S("{\"type\":\"object\"}"),
                     .validate = pg_schema_validate, .ctx = &f, .execute = effect};
  pangu_loop_config loop = {.ctx = &f, .request = model, .tools = &tool, .tool_count = 1};
  pangu_content text = {.kind = PANGU_TEXT, .data = S("go")};
  pangu_message prompt = {.role = PANGU_USER, .content = &text, .content_count = 1};
  for (int i = 0; i < 3; ++i) {
    f.calls = 0;
    f.allow = i == 1;
    f.cancel = i == 2;
    pg_session_status z = pg_agent_app_run(f.app, &prompt, 1, &loop);
    assert(z == (f.cancel ? PG_SESSION_CANCELLED : PG_SESSION_OK));
    assert(f.outer == i + 1 && f.inner == i + 1);
    assert(f.effects == (i >= 1));
    assert(!pg_session_approval_pending(pg_agent_app_session(f.app)));
  }
  pg_approval_provider_revoke(provider);
  pg_agent_app_close(f.app);
  return 0;
}
