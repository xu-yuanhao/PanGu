#include "slices.h"
#include <assert.h>
#include <pangu/agent/app.h>
#include <pangu/services/model.h>
#include <pangu/services/resources.h>
#include <pangu/services/tools.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#define SL(s) ((pangu_slice){s, sizeof(s) - 1})
typedef struct {
  pg_agent_app *app;
  int calls, hooks, summaries, check_history;
  const char *expected_model, *expected_system, *expected_input;
} state;
static state caller;
static int provider_context;
static const char *expected_key = "synthetic-key";
static void observe(void *ctx, pangu_core *owner, const pangu_event *event) {
  (void)owner;
  (void)event;
  assert(ctx == &caller);
}
static pangu_status key(void *ctx, pangu_core *owner, pangu_slice provider,
                        pangu_api_key_sink sink, void *out) {
  (void)owner;
  assert(ctx == &caller && provider.len == 8 &&
         !memcmp(provider.data, "deepseek", 8));
  caller.hooks++;
  if (caller.hooks < 0)
    return PANGU_OK;
  return sink(out, SL("synthetic-key"));
}
static int eq(pangu_slice s, const char *text) {
  return s.len == strlen(text) && !memcmp(s.data, text, s.len);
}
static pangu_status provider(void *ctx, pangu_core *owner,
                             const pangu_core *request,
                             pangu_model_event_sink sink, void *out) {
  assert(ctx == &provider_context);
  state *s = &caller;
  assert(pg_agent_app_reload_resources(s->app) == PG_FAILED);
  const pangu_model_config *m = pangu_core_active_model(owner);
  assert(m && eq(m->id, s->expected_model));
  assert(pangu_core_active_thinking(owner) == PANGU_THINKING_HIGH);
  assert(eq(pangu_core_active_api_key(owner), expected_key));
  const pangu_message *system = pangu_core_message_at(request, 0);
  assert(system && system->role == PANGU_SYSTEM);
  int summary = slice_contains(system->content[0].data,
                               "You are a context summarization assistant");
  if (summary)
    s->summaries++;
  else
    assert(slice_contains(system->content[0].data, s->expected_system));
  const pangu_message *last =
      pangu_core_message_at(request, pangu_core_message_count(request) - 1);
  if (!summary) {
    assert(last->role == PANGU_USER &&
           eq(last->content[0].data, s->expected_input));
    if (s->check_history)
      assert(pangu_core_message_count(pg_session_messages(
                 pg_agent_app_session(s->app))) == (size_t)(s->calls * 2 + 1));
    s->calls++;
  }
  pangu_content text = {.kind = PANGU_TEXT,
                        .data = SL("app resources response")};
  pangu_message answer = {.role = PANGU_ASSISTANT,
                          .content = &text,
                          .content_count = 1,
                          .stop_reason = PANGU_STOP};
  pangu_assistant_event start = {.kind = PANGU_ASSISTANT_START};
  pangu_status z = sink(out, &answer, &start);
  if (z != PANGU_OK)
    return z;
  pangu_assistant_event done = {.kind = PANGU_ASSISTANT_DONE,
                                .reason = PANGU_STOP};
  return sink(out, &answer, &done);
}
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  (void)config;
  (void)size;
  static const pg_model_service service = {provider};
  return pg_service_register(scope, PG_NAME(PG_MODEL_SERVICE), 1, &service,
                             &provider_context);
}
static const pg_plugin model = {
    1, sizeof(pg_plugin), {"test.resources.model", 20}, NULL, 0, install};
static void write_path(const char *dir, const char *name, const char *text) {
  size_t n = strlen(dir) + strlen(name) + 2;
  char *path = malloc(n);
  assert(path);
  snprintf(path, n, "%s/%s", dir, name);
  FILE *f = fopen(path, "wb");
  assert(f);
  assert(fwrite(text, 1, strlen(text), f) == strlen(text));
  assert(!fclose(f));
  free(path);
}
typedef struct isolated isolated;
struct isolated {
  pg_agent_app *app;
  isolated *nested;
  const char *secret;
  int keys, requests, caller_ctx;
};
static pg_status isolated_key(void *ctx, pangu_slice provider, char **out,
                              size_t *length) {
  isolated *s = ctx;
  /* Deliberately non-NUL-terminated provider, passed through unchanged. */
  assert(provider.len == 3 && !memcmp(provider.data, "cut", 3));
  s->keys++;
  *length = strlen(s->secret);
  *out = malloc(*length);
  assert(*out);
  memcpy(*out, s->secret, *length);
  return PG_OK;
}
static pangu_status isolated_request(void *ctx, pangu_core *owner,
                                     const pangu_core *input,
                                     pangu_model_sink sink, void *out);
static void isolated_run(isolated *s) {
  char provider[] = {'c', 'u', 't', 'X'};
  pangu_loop_config cfg = {.ctx = &s->caller_ctx,
                           .request = isolated_request,
                           .has_request_ctx = 1,
                           .request_ctx = s,
                           .model_config = {.provider = {provider, 3}}};
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("isolated")};
  pangu_message m = {.role = PANGU_USER, .content = &c, .content_count = 1};
  assert(pg_agent_app_run(s->app, &m, 1, &cfg) == PG_SESSION_OK);
}
static pangu_status isolated_request(void *ctx, pangu_core *owner,
                                     const pangu_core *input,
                                     pangu_model_sink sink, void *out) {
  (void)input;
  isolated *s = ctx;
  assert(eq(pangu_core_active_api_key(owner), s->secret));
  s->requests++;
  if (s->nested && s->requests == 1) {
    isolated_run(s->nested);
    /* A second request in this outer run must restore the outer binding. */
    pangu_content c = {.kind = PANGU_TEXT, .data = SL("outer continuation")};
    pangu_message m = {.role = PANGU_USER, .content = &c, .content_count = 1};
    assert(pg_agent_app_enqueue(s->app, PANGU_FOLLOW_UP, &m) == PG_SESSION_OK);
  }
  assert(eq(pangu_core_active_api_key(owner), s->secret));
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("isolated reply")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(out, &m, 1);
}
static void independent_credentials(const char *path, int sqlite) {
  size_t n = strlen(path) + 16;
  char *outer_path = malloc(n), *inner_path = malloc(n);
  assert(outer_path && inner_path);
  snprintf(outer_path, n, "%s.outer", path);
  snprintf(inner_path, n, "%s.inner", path);
  isolated outer = {.secret = "synthetic-outer"},
           inner = {.secret = "synthetic-inner"};
  outer.nested = &inner;
  pg_session_options opts = {{outer_path, strlen(outer_path)},
                             sqlite ? PG_STORE_SQLITE : PG_STORE_JSONL,
                             1,
                             0};
  assert(pg_agent_app_open(&opts, NULL, 0, &outer.app) == PG_OK);
  opts.path = (pangu_slice){inner_path, strlen(inner_path)};
  assert(pg_agent_app_open(&opts, NULL, 0, &inner.app) == PG_OK);
  static const pg_credentials_service api = {isolated_key, NULL};
  assert(pg_service_register(pg_agent_app_scope(outer.app),
                             PG_NAME(PG_CREDENTIALS_SERVICE), 1, &api,
                             &outer) == PG_OK);
  assert(pg_service_register(pg_agent_app_scope(inner.app),
                             PG_NAME(PG_CREDENTIALS_SERVICE), 1, &api,
                             &inner) == PG_OK);
  isolated_run(&outer);
  assert(outer.keys == 2 && outer.requests == 2);
  assert(inner.keys == 1 && inner.requests == 1);
  pg_agent_app_close(inner.app);
  pg_agent_app_close(outer.app);
  free(inner_path);
  free(outer_path);
}
static pg_session_status raw_item(void *ctx, pangu_slice text) {
  size_t *n = ctx;
  assert(eq(text, "/hello 'one two'"));
  (*n)++;
  return PG_SESSION_OK;
}
static pangu_status allow_tool_args(void *ctx, pangu_slice schema,
                                    pangu_slice args) {
  (void)ctx;
  (void)schema;
  (void)args;
  return PANGU_OK;
}
static pangu_status stub_tool_exec(void *ctx, pangu_core *core,
                                   const pangu_content *call,
                                   pangu_tool_sink sink, void *out) {
  (void)ctx;
  (void)core;
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("stub-ok")};
  pangu_message r = {.role = PANGU_TOOL_RESULT,
                     .tool_call_id = call->id,
                     .tool_name = call->name,
                     .content = &c,
                     .content_count = 1};
  return sink(out, &r, 1);
}
static pangu_tool make_tool(pangu_slice name) {
  return (pangu_tool){.name = name,
                      .description = name,
                      .schema_json = SL("{\"type\":\"object\"}"),
                      .validate = allow_tool_args,
                      .execute = stub_tool_exec};
}
typedef struct {
  int turn;
  int emit_tool_calls;
  size_t tool_counts[4];
  char tool_names[4][128];
  char prompts[4][4096];
} bind_spy;
static pangu_status bind_request(void *ctx, pangu_core *owner,
                                 const pangu_core *request,
                                 pangu_model_sink sink, void *out) {
  bind_spy *s = ctx;
  assert(s->turn < 4);
  int idx = s->turn++;
  size_t tc = pangu_core_active_tool_count(owner);
  s->tool_counts[idx] = tc;
  s->tool_names[idx][0] = 0;
  for (size_t i = 0; i < tc; i++) {
    const pangu_tool *t = pangu_core_active_tool_at(owner, i);
    assert(t);
    if (i)
      strcat(s->tool_names[idx], ",");
    strncat(s->tool_names[idx], t->name.data, t->name.len);
  }
  const pangu_message *sys = pangu_core_message_at(request, 0);
  assert(sys && sys->role == PANGU_SYSTEM && sys->content_count);
  size_t plen = sys->content[0].data.len < sizeof(s->prompts[idx]) - 1
                    ? sys->content[0].data.len
                    : sizeof(s->prompts[idx]) - 1;
  memcpy(s->prompts[idx], sys->content[0].data.data, plen);
  s->prompts[idx][plen] = 0;
  if (idx < s->emit_tool_calls) {
    pangu_content call = {.kind = PANGU_TOOL_CALL,
                          .id = idx == 0 ? SL("b1") : SL("b2"),
                          .name = idx == 0 ? SL("custom_ping") : SL("write"),
                          .data = SL("{}")};
    pangu_message asst = {.role = PANGU_ASSISTANT,
                          .content = &call,
                          .content_count = 1,
                          .stop_reason = PANGU_TOOL_USE};
    return sink(out, &asst, 1);
  }
  pangu_content text = {.kind = PANGU_TEXT, .data = SL("bind-reply")};
  pangu_message asst = {.role = PANGU_ASSISTANT,
                        .content = &text,
                        .content_count = 1,
                        .stop_reason = PANGU_STOP};
  return sink(out, &asst, 1);
}
typedef struct {
  pangu_tool *next_tools;
  size_t next_count;
  int step;
} dyn_update_ctx;
static pangu_status dyn_next_turn(void *ctx, pangu_core *owner,
                                  pangu_request_update_sink sink, void *out) {
  (void)owner;
  dyn_update_ctx *u = ctx;
  u->step++;
  if (u->step == 1) {
    pangu_request_update upd = {.fields = PANGU_UPDATE_TOOLS,
                                .tools = u->next_tools,
                                .tool_count = u->next_count};
    return sink(out, &upd);
  }
  if (u->step == 2) {
    pangu_request_update upd = {
        .fields = PANGU_UPDATE_TOOLS, .tools = NULL, .tool_count = 0};
    return sink(out, &upd);
  }
  return PANGU_OK;
}
typedef struct {
  const pangu_tool *tools;
  size_t count;
} test_tools_cfg;
static pg_status install_test_tools(pg_scope *scope, const void *cfg_ptr,
                                    size_t sz) {
  assert(cfg_ptr && sz == sizeof(test_tools_cfg));
  const test_tools_cfg *c = cfg_ptr;
  pg_tools_service *svc = malloc(sizeof(*svc));
  assert(svc);
  svc->tools = c->tools;
  svc->count = c->count;
  assert(pg_scope_defer(scope, free, svc) == PG_OK);
  return pg_service_register(scope, PG_NAME(PG_TOOLS_SERVICE), 1, svc, NULL);
}
static const pg_plugin test_tools_plugin = {
    1, sizeof(pg_plugin), {"test.bind.tools", 15}, NULL, 0, install_test_tools};
static void tool_binding_suite(const char *user_dir, const char *project_dir,
                               const char *base_path, int sqlite) {
  size_t n = strlen(user_dir) + 64;
  char *buser = malloc(n), *bproj = malloc(n), *bpangu = malloc(n),
       *bskills = malloc(n), *bskill = malloc(n), *bpath = malloc(strlen(base_path) + 32);
  assert(buser && bproj && bpangu && bskills && bskill && bpath);
  snprintf(buser, n, "%s/bind_u", user_dir);
  snprintf(bproj, n, "%s/bind_p", project_dir);
  snprintf(bpangu, n, "%s/.pangu", bproj);
  snprintf(bskills, n, "%s/skills", buser);
  snprintf(bskill, n, "%s/skills/vis", buser);
  snprintf(bpath, strlen(base_path) + 32, "%s.bind", base_path);
  uv_fs_t req;
  uv_fs_mkdir(NULL, &req, buser, 0700, NULL); uv_fs_req_cleanup(&req);
  uv_fs_mkdir(NULL, &req, bproj, 0700, NULL); uv_fs_req_cleanup(&req);
  uv_fs_mkdir(NULL, &req, bpangu, 0700, NULL); uv_fs_req_cleanup(&req);
  uv_fs_mkdir(NULL, &req, bskills, 0700, NULL); uv_fs_req_cleanup(&req);
  uv_fs_mkdir(NULL, &req, bskill, 0700, NULL); uv_fs_req_cleanup(&req);
  write_path(bskill, "SKILL.md",
             "---\nname: vis\ndescription: Visible skill\n---\nSkill body\n");
  write_path(buser, "settings.json", "{\"defaultProvider\":\"deepseek\"}");

  pangu_tool all_tools[] = {make_tool(SL("read")), make_tool(SL("write")),
                            make_tool(SL("edit")), make_tool(SL("grep")),
                            make_tool(SL("find")), make_tool(SL("ls")),
                            make_tool(SL("custom_ping"))};
  test_tools_cfg tcfg = {all_tools, sizeof(all_tools) / sizeof(*all_tools)};
  pg_resources_config rcfg = {
      .user_directory = buser, .cwd = bproj, .project_trusted = 1};
  pg_app_plugin plugins[] = {
      {&pg_resources_plugin, &rcfg, sizeof(rcfg)},
      {&test_tools_plugin, &tcfg, sizeof(tcfg)}};
  pg_session_options opts = {{bpath, strlen(bpath)},
                             sqlite ? PG_STORE_SQLITE : PG_STORE_JSONL,
                             1,
                             0};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&opts, plugins, 2, &app) == PG_OK);

  pangu_content uc = {.kind = PANGU_TEXT, .data = SL("check tools")};
  pangu_message um = {.role = PANGU_USER, .content = &uc, .content_count = 1};

  /* 1. Default service tools without defaultTools -> read,write,edit + custom_ping */
  bind_spy spy = {0};
  pangu_loop_config cfg = {
      .request = bind_request, .has_request_ctx = 1, .request_ctx = &spy};
  assert(pg_agent_app_run(app, &um, 1, &cfg) == PG_SESSION_OK);
  assert(!strcmp(spy.tool_names[0], "read,write,edit,custom_ping"));
  assert(strstr(spy.prompts[0], "- read:") && strstr(spy.prompts[0], "- write:") &&
         strstr(spy.prompts[0], "- edit:") && !strstr(spy.prompts[0], "- grep:") &&
         strstr(spy.prompts[0], "<available_skills>"));

  /* 2. Reload settings with defaultTools=["read","grep"] -> prompt & tools match */
  write_path(bpangu, "settings.json", "{\"defaultTools\":[\"read\",\"grep\"]}");
  assert(pg_agent_app_reload_resources(app) == PG_OK);
  memset(&spy, 0, sizeof(spy));
  assert(pg_agent_app_run(app, &um, 1, &cfg) == PG_SESSION_OK);
  assert(!strcmp(spy.tool_names[0], "read,grep,custom_ping"));
  assert(strstr(spy.prompts[0], "- read:") && strstr(spy.prompts[0], "- grep:") &&
         !strstr(spy.prompts[0], "- write:") && strstr(spy.prompts[0], "<available_skills>"));

  /* 3. Explicit caller tool selection ignores defaultTools and renders matching prompt */
  pangu_tool explicit_tools[] = {make_tool(SL("write")), make_tool(SL("ls"))};
  pangu_loop_config ecfg = cfg;
  ecfg.tools = explicit_tools;
  ecfg.tool_count = 2;
  memset(&spy, 0, sizeof(spy));
  assert(pg_agent_app_run(app, &um, 1, &ecfg) == PG_SESSION_OK);
  assert(!strcmp(spy.tool_names[0], "write,ls"));
  assert(strstr(spy.prompts[0], "- write:") && strstr(spy.prompts[0], "- ls:") &&
         !strstr(spy.prompts[0], "- read:") && !strstr(spy.prompts[0], "<available_skills>"));

  /* 4. Explicit empty override PANGU_RUN_OVERRIDE_TOOLS bypasses PG_TOOLS_SERVICE */
  pangu_loop_config empty_cfg = cfg;
  empty_cfg.override_fields = PANGU_RUN_OVERRIDE_TOOLS;
  memset(&spy, 0, sizeof(spy));
  assert(pg_agent_app_run(app, &um, 1, &empty_cfg) == PG_SESSION_OK);
  assert(spy.tool_counts[0] == 0);
  assert(strstr(spy.prompts[0], "(none)") && !strstr(spy.prompts[0], "- read:") &&
         !strstr(spy.prompts[0], "<available_skills>"));

  /* 5. Dynamic mid-run replacement via PANGU_UPDATE_TOOLS updates request_view prompt */
  pangu_tool next_only[] = {make_tool(SL("write"))};
  dyn_update_ctx dctx = {next_only, 1, 0};
  pangu_loop_config dcfg = cfg;
  dcfg.ctx = &dctx;
  dcfg.prepare_next_turn_update = dyn_next_turn;
  memset(&spy, 0, sizeof(spy));
  spy.emit_tool_calls = 2;
  assert(pg_agent_app_run(app, &um, 1, &dcfg) == PG_SESSION_OK);
  assert(spy.turn == 3);
  assert(!strcmp(spy.tool_names[0], "read,grep,custom_ping") &&
         strstr(spy.prompts[0], "- read:") && strstr(spy.prompts[0], "<available_skills>"));
  assert(!strcmp(spy.tool_names[1], "write") &&
         strstr(spy.prompts[1], "- write:") && !strstr(spy.prompts[1], "- read:") &&
         !strstr(spy.prompts[1], "<available_skills>"));
  assert(spy.tool_counts[2] == 0 &&
         strstr(spy.prompts[2], "(none)") && !strstr(spy.prompts[2], "- write:"));

  /* 6. Dynamic PG_TOOLS_SERVICE replacement & scope unload cleanup */
  pangu_tool alt_tools[] = {make_tool(SL("grep")), make_tool(SL("ls"))};
  test_tools_cfg acfg = {alt_tools, 2};
  pg_scope *child = NULL;
  assert(pg_plugin_install(pg_agent_app_scope(app), &test_tools_plugin, &acfg,
                           sizeof(acfg), &child) == PG_OK);
  memset(&spy, 0, sizeof(spy));
  assert(pg_agent_app_run(app, &um, 1, &cfg) == PG_SESSION_OK);
  assert(!strcmp(spy.tool_names[0], "grep"));
  assert(strstr(spy.prompts[0], "- grep:") && !strstr(spy.prompts[0], "- read:") &&
         !strstr(spy.prompts[0], "<available_skills>"));
  pg_scope_dispose(child);
  memset(&spy, 0, sizeof(spy));
  assert(pg_agent_app_run(app, &um, 1, &cfg) == PG_SESSION_OK);
  assert(!strcmp(spy.tool_names[0], "read,grep,custom_ping"));

  /* 7. Invalid tool descriptor fails cleanly without leaking binding */
  pangu_tool bad_tool = make_tool((pangu_slice){"", 0});
  pangu_loop_config bcfg = cfg;
  bcfg.tools = &bad_tool;
  bcfg.tool_count = 1;
  assert(pg_agent_app_run(app, &um, 1, &bcfg) == PG_SESSION_INVALID);

  pg_agent_app_close(app);
  free(buser);
  free(bproj);
  free(bpangu);
  free(bskills);
  free(bskill);
  free(bpath);
}
typedef struct {
  int legacy_calls;
  int request_calls;
  int cancel_on_request;
  int register_request;
  int mismatch_base;
  int mismatch_ctx;
  pangu_core *seen_owner;
  char last_key[32];
  size_t last_key_len;
  pg_credentials_service creds;
  pg_credentials_service other_creds;
  pg_credential_request_service req;
} cred_req_state;
static pg_status cr_legacy_get(void *ctx, pangu_slice provider, char **out,
                               size_t *len) {
  (void)provider;
  cred_req_state *s = ctx;
  s->legacy_calls++;
  const char *k = "legacy-key";
  size_t n = strlen(k);
  *out = malloc(n);
  if (!*out)
    return PG_NOMEM;
  memcpy(*out, k, n);
  *len = n;
  return PG_OK;
}
static pg_status cr_legacy_put(void *ctx, pangu_slice provider,
                               pangu_slice key) {
  (void)ctx;
  (void)provider;
  (void)key;
  return PG_OK;
}
static pangu_status cr_request_get(void *ctx, pangu_core *owner,
                                   pangu_slice provider,
                                   pangu_api_key_sink sink, void *out) {
  (void)provider;
  cred_req_state *s = ctx;
  s->request_calls++;
  s->seen_owner = owner;
  if (s->cancel_on_request) {
    assert(owner != NULL);
    pangu_core_cancel(owner);
    return PANGU_CANCELLED;
  }
  return sink(out, SL("req-key"));
}
static pg_status cr_install(pg_scope *scope, const void *cfg, size_t size) {
  assert(size == sizeof(cred_req_state *));
  cred_req_state *s = *(cred_req_state *const *)cfg;
  s->creds = (pg_credentials_service){cr_legacy_get, cr_legacy_put};
  s->other_creds = (pg_credentials_service){cr_legacy_get, cr_legacy_put};
  pg_status st = pg_service_register(scope, PG_NAME(PG_CREDENTIALS_SERVICE), 1,
                                     &s->creds, s);
  if (st != PG_OK || !s->register_request)
    return st;
  s->req = (pg_credential_request_service){
      s->mismatch_base ? &s->other_creds : &s->creds, cr_request_get};
  return pg_service_register(scope, PG_NAME(PG_CREDENTIAL_REQUEST_SERVICE), 1,
                             &s->req, s->mismatch_ctx ? (void *)&s->req : s);
}
static const pg_plugin cr_plugin = {
    1, sizeof(pg_plugin), {"test.cred.request", 17}, NULL, 0, cr_install};
static pangu_status cr_model(void *ctx, pangu_core *owner,
                             const pangu_core *input, pangu_model_sink sink,
                             void *out) {
  (void)input;
  cred_req_state *s = ctx;
  pangu_slice k = pangu_core_active_api_key(owner);
  assert(k.len < sizeof(s->last_key));
  if (k.len)
    memcpy(s->last_key, k.data, k.len);
  s->last_key[k.len] = 0;
  s->last_key_len = k.len;
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("ok")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(out, &m, 1);
}
static void credential_request_suite(const char *base_path,
                                     pg_session_backend backend) {
  for (int mode = 0; mode < 5; mode++) {
    char session_path[512];
    int n = snprintf(session_path, sizeof(session_path), "%s.cr.%d", base_path,
                     mode);
    assert(n > 0 && (size_t)n < sizeof(session_path));
    remove(session_path);
    cred_req_state st = {.register_request = mode != 0,
                         .cancel_on_request = mode == 2,
                         .mismatch_base = mode == 3,
                         .mismatch_ctx = mode == 4};
    cred_req_state *sp = &st;
    pg_app_plugin plugins[] = {{&cr_plugin, &sp, sizeof(sp)}};
    pg_session_options opts = {
        {session_path, strlen(session_path)}, backend, 1, 0};
    pg_agent_app *app = NULL;
    assert(pg_agent_app_open(&opts, plugins, 1, &app) == PG_OK);
    pangu_loop_config cfg = {
        .ctx = &st,
        .request = cr_model,
        .model_config = {.provider = SL("xai"), .id = SL("test")}};
    pangu_content tc = {.kind = PANGU_TEXT, .data = SL("hi")};
    pangu_message pm = {.role = PANGU_USER, .content = &tc, .content_count = 1};
    pg_session_status z = pg_agent_app_run(app, &pm, 1, &cfg);
    if (mode == 1) {
      assert(z == PG_SESSION_OK && st.request_calls == 1 &&
             st.legacy_calls == 0 && st.seen_owner != NULL &&
             strcmp(st.last_key, "req-key") == 0);
    } else if (mode == 2) {
      assert(z == PG_SESSION_CANCELLED && st.request_calls == 1 &&
             st.legacy_calls == 0 && st.seen_owner != NULL);
    } else {
      assert(z == PG_SESSION_OK && st.request_calls == 0 &&
             st.legacy_calls == 1 && strcmp(st.last_key, "legacy-key") == 0);
    }
    pg_agent_app_close(app);
    remove(session_path);
  }
}
int main(int argc, char **argv) {
  assert(argc == 5);
  independent_credentials(argv[3], atoi(argv[4]));
  tool_binding_suite(argv[1], argv[2], argv[3], atoi(argv[4]));
  pg_resources_config resources = {
      .user_directory = argv[1], .cwd = argv[2], .project_trusted = 1};
  pg_app_plugin plugins[] = {
      {&pg_resources_plugin, &resources, sizeof(resources)}, {&model, NULL, 0}};
  pg_session_options options = {{argv[3], strlen(argv[3])},
                                atoi(argv[4]) ? PG_STORE_SQLITE
                                              : PG_STORE_JSONL,
                                1,
                                0};
  assert(pg_agent_app_open(&options, plugins, 2, &caller.app) == PG_OK);
  pangu_loop_config cfg = {
      .ctx = &caller, .get_api_key = key, .event = observe};
  pangu_content content = {.kind = PANGU_TEXT, .data = SL("/hello 'one two'")};
  pangu_message prompt = {
      .role = PANGU_USER, .content = &content, .content_count = 1};
  caller.check_history = 1;
  caller.expected_model = "project-model";
  caller.expected_system = "project-system";
  caller.expected_input = "before one two";
  /* Explicit caller hook must bypass even unreadable/malformed credentials. */
  write_path(argv[1], "auth.json", "invalid synthetic-private-marker");
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  write_path(argv[2], ".pangu/settings.json", "invalid");
  assert(pg_agent_app_reload_resources(caller.app) == PG_INVALID);
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  write_path(argv[2], ".pangu/settings.json",
             "{\"defaultModel\":\"reloaded-model\"}");
  write_path(argv[2], ".pangu/SYSTEM.md", "reloaded-system");
  write_path(argv[1], "prompts/hello.md", "after $1");
  assert(pg_agent_app_reload_resources(caller.app) == PG_OK);
  caller.expected_model = "reloaded-model";
  caller.expected_system = "reloaded-system";
  caller.expected_input = "after one two";
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  assert(caller.calls == 3 && caller.hooks == 3);
  pg_agent_app_close(caller.app);
  options.create = 0;
  assert(pg_agent_app_open(&options, plugins, 2, &caller.app) == PG_OK);
  size_t raw_count = 0;
  assert(pg_session_input_history(pg_agent_app_session(caller.app), raw_item,
                                  &raw_count) == PG_SESSION_OK);
  assert(raw_count == 3);
  const pangu_core *history =
      pg_session_messages(pg_agent_app_session(caller.app));
  assert(pangu_core_message_count(history) == 6);
  assert(
      eq(pangu_core_message_at(history, 4)->content[0].data, "after one two"));
  for (size_t i = 0; i < 6; i++)
    assert(pangu_core_message_at(history, i)->role != PANGU_SYSTEM);
  caller.check_history = 0;
  pg_compaction_policy policy = {1, 2, 1, 1};
  assert(pg_session_set_compaction_policy(pg_agent_app_session(caller.app),
                                          &policy) == PG_SESSION_OK);
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
#ifdef PANGU_TEST_WITHOUT_PI
  assert(caller.calls == 4 && caller.summaries == 0 && caller.hooks == 4);
#else
  assert(caller.calls == 4 && caller.summaries == 1 && caller.hooks == 5);
#endif
  /* Implicit service refresh, then Core fallback on NOT_FOUND/empty result. */
  cfg.get_api_key = NULL;
  caller.expected_model = "reloaded-model";
  caller.expected_system = "reloaded-system";
  expected_key = "synthetic-file-key";
  write_path(
      argv[1], "auth.json",
      "{\"deepseek\":{\"type\":\"api_key\",\"key\":\"synthetic-file-key\"}}");
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  expected_key = "synthetic-fallback";
  cfg.api_key = SL("synthetic-fallback");
  write_path(argv[1], "auth.json", "{}");
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  write_path(argv[1], "auth.json",
             "{\"deepseek\":{\"type\":\"api_key\",\"key\":\"\"}}");
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  /* Both provider env fallback and auth env literals refresh per request. */
  write_path(argv[1], "auth.json", "{}");
  assert(!uv_os_setenv("DEEPSEEK_API_KEY", "synthetic-env-first"));
  expected_key = "synthetic-env-first";
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  assert(!uv_os_setenv("DEEPSEEK_API_KEY", "synthetic-env-next"));
  expected_key = "synthetic-env-next";
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  write_path(
      argv[1], "auth.json",
      "{\"deepseek\":{\"type\":\"api_key\",\"key\":\"${DEEPSEEK_API_KEY}\"}}");
  assert(!uv_os_setenv("DEEPSEEK_API_KEY", "synthetic-env-literal"));
  expected_key = "synthetic-env-literal";
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  assert(!uv_os_unsetenv("DEEPSEEK_API_KEY"));
  /* Explicit callback returning no key uses caller fallback, not the service.
   */
  cfg.get_api_key = key;
  caller.hooks = -10;
  expected_key = "synthetic-fallback";
  write_path(argv[1], "auth.json", "invalid synthetic-private-marker");
  assert(pg_agent_app_run(caller.app, &prompt, 1, &cfg) == PG_SESSION_OK);
  pg_agent_app_close(caller.app);
  credential_request_suite(argv[3], options.backend);
  puts("app resource model lease/context, reload rollback, request-only "
       "prompt, persisted expansion passed");
}
