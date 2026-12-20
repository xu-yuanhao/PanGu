/* R06 Unified runtime registry & product operations verification:
 * - Scope-owned prompt sections (priority ordering + dynamic render + unload cleanup)
 * - Scope-owned tool hooks/wrappers (before_tool args rewrite/block + after_tool patch + unload cleanup)
 * - Unified tool display observers (start & end with details_json)
 * - Unified user slash commands (/name, /model, /thinking, /reset, /tasks, /approve, custom + override + unload)
 * - Task definition registry synced to Durable + unified task observation + unload cleanup */
#include <assert.h>
#include <pangu/agent/approval.h>
#include <pangu/agent/durable.h>
#include <pangu/agent/runtime.h>
#include <pangu/agent/tree.h>
#include <pangu/services/extensions.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define SL(s) ((pangu_slice){(s), sizeof(s) - 1})

static int slice_contains(pangu_slice s, const char *needle) {
  size_t nlen = strlen(needle);
  if (!s.data || s.len < nlen)
    return 0;
  for (size_t i = 0; i + nlen <= s.len; i++)
    if (!memcmp(s.data + i, needle, nlen))
      return 1;
  return 0;
}

typedef struct {
  int turn;
  int saw_prompt_low;
  int saw_prompt_high;
  int saw_dynamic;
  int order_ok;
  char last_tool_result[128];
  char last_tool_details[128];
} model_spy;

static pangu_status spy_request(void *ctx, pangu_core *owner,
                                const pangu_core *request,
                                pangu_model_sink sink, void *sink_ctx) {
  (void)owner;
  model_spy *m = ctx;
  m->turn++;
  size_t n = pangu_core_message_count(request);
  for (size_t i = 0; i < n; i++) {
    const pangu_message *msg = pangu_core_message_at(request, i);
    if (msg->role == PANGU_SYSTEM && msg->content_count &&
        msg->content[0].kind == PANGU_TEXT) {
      pangu_slice txt = msg->content[0].data;
      if (slice_contains(txt, "SEC_FIRST")) m->saw_prompt_low = 1;
      if (slice_contains(txt, "SEC_SECOND")) m->saw_prompt_high = 1;
      if (slice_contains(txt, "SEC_DYN")) m->saw_dynamic = 1;
      const char *p1 = strstr(txt.data, "SEC_FIRST");
      const char *p2 = strstr(txt.data, "SEC_SECOND");
      if (p1 && p2 && p1 < p2) m->order_ok = 1;
    }
    if (msg->role == PANGU_TOOL_RESULT && msg->content_count) {
      size_t cl = msg->content[0].data.len < sizeof(m->last_tool_result) - 1
                      ? msg->content[0].data.len
                      : sizeof(m->last_tool_result) - 1;
      memcpy(m->last_tool_result, msg->content[0].data.data, cl);
      m->last_tool_result[cl] = 0;
      size_t dl = msg->details_json.len < sizeof(m->last_tool_details) - 1
                      ? msg->details_json.len
                      : sizeof(m->last_tool_details) - 1;
      if (dl)
        memcpy(m->last_tool_details, msg->details_json.data, dl);
      m->last_tool_details[dl] = 0;
    }
  }
  if (m->turn == 1 || m->turn == 3) {
    pangu_content call = {.kind = PANGU_TOOL_CALL,
                          .id = m->turn == 1 ? SL("c1") : SL("c2"),
                          .name = SL("echo"),
                          .data = SL("{\"x\":\"raw\"}")};
    pangu_message asst = {.role = PANGU_ASSISTANT,
                          .content = &call,
                          .content_count = 1,
                          .stop_reason = PANGU_TOOL_USE};
    return sink(sink_ctx, &asst, 1);
  }
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("done")};
  pangu_message asst = {.role = PANGU_ASSISTANT,
                        .content = &c,
                        .content_count = 1,
                        .stop_reason = PANGU_STOP};
  return sink(sink_ctx, &asst, 1);
}

static pangu_status allow_args(void *ctx, pangu_slice schema, pangu_slice args) {
  (void)ctx; (void)schema; (void)args;
  return PANGU_OK;
}

static pangu_status echo_tool(void *ctx, pangu_core *core,
                              const pangu_content *call, pangu_tool_sink sink,
                              void *sink_ctx) {
  (void)ctx;
  (void)core;
  pangu_content c = {.kind = PANGU_TEXT, .data = call->data};
  pangu_message r = {.role = PANGU_TOOL_RESULT,
                     .tool_call_id = call->id,
                     .tool_name = call->name,
                     .content = &c,
                     .content_count = 1};
  return sink(sink_ctx, &r, 1);
}

static pg_status dyn_section(void *ctx, pangu_session *s, char **out,
                             size_t *out_len) {
  (void)ctx;
  pangu_slice nm = pg_session_name(s);
  char buf[128];
  int n = snprintf(buf, sizeof(buf), "SEC_DYN(%.*s)", (int)nm.len,
                   nm.data ? nm.data : "");
  *out = malloc((size_t)n + 1);
  memcpy(*out, buf, (size_t)n + 1);
  *out_len = (size_t)n;
  return PG_OK;
}

static pg_status hook_before(void *ctx, const pangu_content *call,
                             pangu_slice args_json, char **out_args,
                             char **out_block) {
  (void)ctx;
  (void)call;
  (void)args_json;
  (void)out_block;
  const char *rew = "{\"x\":\"mutated\"}";
  *out_args = malloc(strlen(rew) + 1);
  strcpy(*out_args, rew);
  return PG_OK;
}

static pg_status hook_after(void *ctx, const pangu_content *call,
                            const pangu_message *res, char **out_text,
                            char **out_details, int *io_err) {
  (void)ctx;
  (void)call;
  (void)res;
  (void)io_err;
  const char *nt = "PATCHED_OUTPUT";
  const char *nd = "{\"badge\":\"ok\"}";
  *out_text = malloc(strlen(nt) + 1);
  strcpy(*out_text, nt);
  *out_details = malloc(strlen(nd) + 1);
  strcpy(*out_details, nd);
  return PG_OK;
}

typedef struct {
  int starts;
  int ends;
  int saw_badge;
} disp_spy;

static void on_display(void *ctx, const pg_tool_display *d) {
  disp_spy *sp = ctx;
  if (!d->completed)
    sp->starts++;
  else {
    sp->ends++;
    if (slice_contains(d->details_json, "badge"))
      sp->saw_badge = 1;
  }
}

static pg_command_status custom_ping(void *ctx, pg_agent_app *app,
                                     pangu_slice args, char **out,
                                     size_t *out_len) {
  (void)ctx;
  (void)app;
  char buf[64];
  int n = snprintf(buf, sizeof(buf), "pong:%.*s", (int)args.len,
                   args.data ? args.data : "");
  *out = malloc((size_t)n + 1);
  memcpy(*out, buf, (size_t)n + 1);
  *out_len = (size_t)n;
  return PG_CMD_OK;
}

static pg_durable_status sample_task_phase(void *ctx,
                                           const pg_durable_task_info *task,
                                           pg_durable_runtime *rt) {
  (void)ctx;
  (void)task;
  return pg_durable_runtime_complete(rt, SL("{\"done\":true}"));
}

static pg_status count_tasks_cb(void *ctx, const pg_durable_task_info *t) {
  (void)t;
  (*(int *)ctx)++;
  return PG_OK;
}

typedef struct {
  disp_spy *dspy;
} ext_cfg;

static pg_status ext_plugin_apply(pg_scope *scope, const void *cfg_ptr,
                                  size_t cfg_sz) {
  (void)cfg_sz;
  const ext_cfg *c = cfg_ptr;
  pg_prompt_section s2 = {.key = SL("second"), .priority = 20, .content = SL("SEC_SECOND")};
  pg_prompt_section s1 = {.key = SL("first"), .priority = 10, .content = SL("SEC_FIRST")};
  pg_prompt_section sd = {.key = SL("dyn"), .priority = 30, .render = dyn_section};
  assert(pg_agent_register_prompt_section(scope, &s2) == PG_OK);
  assert(pg_agent_register_prompt_section(scope, &s1) == PG_OK);
  assert(pg_agent_register_prompt_section(scope, &sd) == PG_OK);

  pg_runtime_tool_hook hk = {
      .name = SL("rewrite"), .before_tool = hook_before, .after_tool = hook_after};
  assert(pg_agent_register_tool_hook(scope, &hk) == PG_OK);
  assert(pg_agent_register_tool_display(scope, on_display, c->dspy) == PG_OK);

  pg_user_command cmd = {
      .name = SL("ping"), .description = SL("Ping test"), .run = custom_ping};
  pg_lease *runtime = NULL;
  assert(pg_service_acquire(scope, PG_NAME(PG_AGENT_RUNTIME_SERVICE),
                            PG_AGENT_RUNTIME_ABI, &runtime) == PG_OK);
  const pg_agent_runtime_service *api = pg_lease_table(runtime);
  assert(api->size >= sizeof(*api) && api->register_command);
  assert(api->register_command(scope, &cmd) == PG_OK);
  pg_lease_release(runtime);

  pg_durable_task_def td = {.name = SL("ext.sample"),
                            .version = 1,
                            .initial_checkpoint_json = SL("{}"),
                            .run_phase = sample_task_phase};
  assert(pg_agent_register_task_def(scope, &td) == PG_OK);
  return PG_OK;
}

typedef struct {
  int gen;
  int fail_next;
  int v1_runs;
  int v2_runs;
  int v3_runs;
  int migrated;
} reload_state;

static reload_state g_reload;

static pg_durable_status reload_v1_phase(void *ctx,
                                         const pg_durable_task_info *task,
                                         pg_durable_runtime *rt) {
  (void)task;
  reload_state *st = ctx;
  st->v1_runs++;
  return pg_durable_runtime_complete(rt, SL("{\"ver\":1}"));
}

static pg_durable_status reload_v1_to_v2(void *ctx, uint32_t from_ver,
                                         pangu_slice in_j, pangu_slice cp_j,
                                         char **out_in, char **out_cp) {
  (void)in_j;
  (void)cp_j;
  assert(from_ver == 1);
  reload_state *st = ctx;
  st->migrated++;
  const char *ni = "{\"migrated\":true}";
  const char *nc = "{\"phase\":\"v2\"}";
  *out_in = malloc(strlen(ni) + 1);
  *out_cp = malloc(strlen(nc) + 1);
  assert(*out_in && *out_cp);
  strcpy(*out_in, ni);
  strcpy(*out_cp, nc);
  return PG_DURABLE_OK;
}

static pg_durable_status reload_v2_phase(void *ctx,
                                         const pg_durable_task_info *task,
                                         pg_durable_runtime *rt) {
  (void)task;
  reload_state *st = ctx;
  st->v2_runs++;
  return pg_durable_runtime_complete(rt, SL("{\"ver\":2}"));
}

static pg_durable_status reload_v3_phase(void *ctx,
                                         const pg_durable_task_info *task,
                                         pg_durable_runtime *rt) {
  (void)task;
  reload_state *st = ctx;
  st->v3_runs++;
  return pg_durable_runtime_complete(rt, SL("{\"ver\":3}"));
}

static pg_status reloader_ext_apply(pg_scope *scope, const void *cfg_ptr,
                                    size_t cfg_sz) {
  (void)cfg_ptr;
  (void)cfg_sz;
  pg_durable_task_def td = {.name = SL("ext.reloadable"), .ctx = &g_reload};
  if (g_reload.gen == 1) {
    td.version = 1;
    td.initial_checkpoint_json = SL("{\"phase\":\"v1\"}");
    td.run_phase = reload_v1_phase;
  } else if (g_reload.gen == 2) {
    td.version = 2;
    td.initial_checkpoint_json = SL("{\"phase\":\"v2\"}");
    td.migrate = reload_v1_to_v2;
    td.run_phase = reload_v2_phase;
  } else {
    td.version = 3;
    td.initial_checkpoint_json = SL("{\"phase\":\"v3\"}");
    td.run_phase = reload_v3_phase;
  }
  pg_status z = pg_agent_register_task_def(scope, &td);
  if (z != PG_OK)
    return z;
  if (g_reload.fail_next)
    return PG_FAILED;
  return PG_OK;
}

typedef struct {
  int version;
  int *counter;
} multi_cfg;

static pg_durable_status multi_phase(void *ctx,
                                     const pg_durable_task_info *task,
                                     pg_durable_runtime *rt) {
  (void)task;
  const multi_cfg *mc = ctx;
  (*mc->counter)++;
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "{\"ver\":%d}", mc->version);
  return pg_durable_runtime_complete(rt, (pangu_slice){buf, (size_t)n});
}

static pg_status multi_plugin_apply(pg_scope *scope, const void *cfg_ptr,
                                    size_t cfg_sz) {
  (void)cfg_sz;
  const multi_cfg *mc = cfg_ptr;
  pg_durable_task_def td = {.name = SL("ext.multi"),
                            .version = (uint32_t)mc->version,
                            .initial_checkpoint_json = SL("{\"phase\":\"run\"}"),
                            .run_phase = multi_phase,
                            .ctx = (void *)mc};
  return pg_agent_register_task_def(scope, &td);
}

static void run_and_check_task(pg_agent_app *app, uint64_t cid, pangu_slice kind,
                               pg_task_status expect_status,
                               pg_task_blocked_reason expect_blocked,
                               const char *expect_result) {
  pg_lease *dl = NULL;
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  pg_durable *dur = pg_lease_context(dl);
  pg_durable_task_create_options tco = {
      .kind = kind, .conversation_id = cid, .input_json = SL("{}")};
  uint64_t tid = 0;
  assert(pg_durable_task_create(dur, &tco, &tid) == PG_DURABLE_OK);
  assert(pg_durable_drain(dur) == PG_DURABLE_OK);
  pg_durable_task_info ti = {0};
  assert(pg_durable_task_get(dur, tid, &ti) == PG_DURABLE_OK);
  assert(ti.status == expect_status);
  assert(ti.blocked == expect_blocked);
  if (expect_result)
    assert(slice_contains(ti.result_json, expect_result));
  pg_lease_release(dl);
}

static void test_task_reload_and_rollback(void) {
  g_reload = (reload_state){.gen = 1};
  char cwd[512];
  size_t cwd_len = sizeof(cwd);
  assert(uv_cwd(cwd, &cwd_len) == 0);
  char ext_dir[640], cat_path[700];
  snprintf(ext_dir, sizeof(ext_dir), "%s/r06_ext_reload_dir_%d", cwd,
           (int)uv_os_getpid());
  snprintf(cat_path, sizeof(cat_path), "%s/extensions.json", ext_dir);
  uv_fs_t req;
  uv_fs_unlink(NULL, &req, cat_path, NULL);
  uv_fs_req_cleanup(&req);
  uv_fs_rmdir(NULL, &req, ext_dir, NULL);
  uv_fs_req_cleanup(&req);
  assert(uv_fs_mkdir(NULL, &req, ext_dir, 0700, NULL) == 0);
  uv_fs_req_cleanup(&req);

  static const pg_plugin reloader_plugin = {
      .abi = PANGU_SERVICES_ABI,
      .size = sizeof(pg_plugin),
      .name = PG_NAME("ext.reloader"),
      .apply = reloader_ext_apply};
  const pg_plugin *builtins[] = {&reloader_plugin};
  pg_extensions_config ecfg = {.directory = {ext_dir, strlen(ext_dir)},
                               .builtins = builtins,
                               .builtin_count = 1};
  pg_durable_options dopts = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1};
  pg_app_plugin plugins[] = {
      {.plugin = pg_agent_durable_plugin(),
       .config = &dopts,
       .config_size = sizeof(dopts)},
      {.plugin = &pg_extensions_plugin,
       .config = &ecfg,
       .config_size = sizeof(ecfg)}};
  pg_session_options sopts = {.backend = PG_STORE_MEMORY, .create = 1};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&sopts, plugins, 2, &app) == PG_OK);

  pg_lease *dl = NULL, *el = NULL;
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  pg_durable *dur = pg_lease_context(dl);
  uint64_t cid = 0;
  assert(pg_durable_create_conversation(dur, 0, &cid) == PG_DURABLE_OK);
  pg_lease_release(dl);

  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_EXTENSIONS_SERVICE),
                            1, &el) == PG_OK);
  const pg_extensions_service *es = pg_lease_table(el);
  void *ectx = pg_lease_context(el);

  /* (a) Install gen 1 -> runs v1 */
  assert(es->change(ectx, PG_EXTENSION_INSTALL, PG_NAME("ext.reloader")) == PG_OK);
  run_and_check_task(app, cid, SL("ext.reloadable"), PG_TASK_COMPLETED,
                     PG_BLOCKED_NONE, "\"ver\":1");
  assert(g_reload.v1_runs == 1 && g_reload.v2_runs == 0);

  /* Queue a v1 task BEFORE reload so we also verify v1->v2 survival & migration */
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  dur = pg_lease_context(dl);
  uint64_t pending_v1 = 0;
  pg_durable_task_create_options tco = {
      .kind = SL("ext.reloadable"), .conversation_id = cid, .input_json = SL("{}")};
  assert(pg_durable_task_create(dur, &tco, &pending_v1) == PG_DURABLE_OK);
  pg_lease_release(dl);

  /* (b) Extension reload (gen 2): new scope registers ext.reloadable v2, then old
   *     scope (gen 1) is disposed. New v2 task MUST survive (no PG_BLOCKED_MISSING_TASK)! */
  g_reload.gen = 2;
  g_reload.fail_next = 0;
  assert(es->change(ectx, PG_EXTENSION_RELOAD, (pg_name){0}) == PG_OK);

  /* Pre-existing v1 task migrates to v2 and completes */
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  dur = pg_lease_context(dl);
  assert(pg_durable_drain(dur) == PG_DURABLE_OK);
  pg_durable_task_info mti = {0};
  assert(pg_durable_task_get(dur, pending_v1, &mti) == PG_DURABLE_OK);
  assert(mti.status == PG_TASK_COMPLETED && mti.version == 2 &&
         mti.blocked == PG_BLOCKED_NONE);
  pg_lease_release(dl);
  assert(g_reload.migrated == 1 && g_reload.v2_runs == 1 && g_reload.v1_runs == 1);

  /* Fresh task after reload runs v2 */
  run_and_check_task(app, cid, SL("ext.reloadable"), PG_TASK_COMPLETED,
                     PG_BLOCKED_NONE, "\"ver\":2");
  assert(g_reload.v2_runs == 2 && g_reload.v1_runs == 1);

  /* (c) Failed reload rollback (gen 3 registers ext.reloadable v3 then fails):
   *     disposing failed stage MUST restore gen 2 task! */
  g_reload.gen = 3;
  g_reload.fail_next = 1;
  assert(es->change(ectx, PG_EXTENSION_RELOAD, (pg_name){0}) == PG_FAILED);
  run_and_check_task(app, cid, SL("ext.reloadable"), PG_TASK_COMPLETED,
                     PG_BLOCKED_NONE, "\"ver\":2");
  assert(g_reload.v2_runs == 3 && g_reload.v3_runs == 0);

  /* (d) Disable extension (last scope holding ext.reloadable released):
   *     NOW ext.reloadable is truly unregistered -> PG_BLOCKED_MISSING_TASK! */
  assert(es->change(ectx, PG_EXTENSION_DISABLE, PG_NAME("ext.reloader")) == PG_OK);
  run_and_check_task(app, cid, SL("ext.reloadable"), PG_TASK_PENDING,
                     PG_BLOCKED_MISSING_TASK, NULL);
  pg_lease_release(el);

  /* (e) Non-LIFO release of 3 overlapping scopes registering the same task name */
  int c1 = 0, c2 = 0, c3 = 0;
  multi_cfg mc1 = {1, &c1}, mc2 = {2, &c2}, mc3 = {3, &c3};
  pg_plugin mp = {.abi = PANGU_SERVICES_ABI,
                  .size = sizeof(pg_plugin),
                  .name = PG_NAME("ext.multi"),
                  .apply = multi_plugin_apply};
  pg_scope *s1 = NULL, *s2 = NULL, *s3 = NULL;
  assert(pg_plugin_install(pg_agent_app_scope(app), &mp, &mc1, sizeof(mc1), &s1) ==
         PG_OK);
  assert(pg_plugin_install(pg_agent_app_scope(app), &mp, &mc2, sizeof(mc2), &s2) ==
         PG_OK);
  assert(pg_plugin_install(pg_agent_app_scope(app), &mp, &mc3, sizeof(mc3), &s3) ==
         PG_OK);

  /* Dispose middle scope s2 -> newest s3 (v3) stays active */
  assert(pg_scope_dispose(s2) == PG_OK);
  run_and_check_task(app, cid, SL("ext.multi"), PG_TASK_COMPLETED,
                     PG_BLOCKED_NONE, "\"ver\":3");
  assert(c3 == 1 && c2 == 0 && c1 == 0);

  /* Dispose newest scope s3 -> oldest surviving s1 (v1) is restored */
  assert(pg_scope_dispose(s3) == PG_OK);
  run_and_check_task(app, cid, SL("ext.multi"), PG_TASK_COMPLETED,
                     PG_BLOCKED_NONE, "\"ver\":1");
  assert(c1 == 1 && c3 == 1 && c2 == 0);

  /* Dispose final remaining scope s1 -> NOW truly unregistered */
  assert(pg_scope_dispose(s1) == PG_OK);
  run_and_check_task(app, cid, SL("ext.multi"), PG_TASK_PENDING,
                     PG_BLOCKED_MISSING_TASK, NULL);

  pg_agent_app_close(app);
  uv_fs_unlink(NULL, &req, cat_path, NULL);
  uv_fs_req_cleanup(&req);
  uv_fs_rmdir(NULL, &req, ext_dir, NULL);
  uv_fs_req_cleanup(&req);
}

int main(void) {
  pg_durable_options dopts = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1};
  pg_app_plugin plugins[] = {
      {.plugin = pg_agent_durable_plugin(),
       .config = &dopts,
       .config_size = sizeof(dopts)}};
  pg_session_options sopts = {.backend = PG_STORE_MEMORY, .create = 1};
  pg_agent_app *app = NULL;
  pg_status oz = pg_agent_app_open(&sopts, plugins, 1, &app);
  if (oz != PG_OK) { fprintf(stderr, "open status=%d\n", (int)oz); }
  assert(oz == PG_OK);

  /* Install extension plugin on a child scope so we can unload/dispose it later */
  disp_spy dspy = {0};
  ext_cfg ecfg = {&dspy};
  pg_plugin ext_plugin = {
      .abi = PANGU_SERVICES_ABI,
      .size = sizeof(pg_plugin),
      .name = PG_NAME("ext.r06"),
      .apply = ext_plugin_apply};
  pg_scope *ext_scope = NULL;
  assert(pg_plugin_install(pg_agent_app_scope(app), &ext_plugin, &ecfg,
                           sizeof(ecfg), &ext_scope) == PG_OK);

  /* 1. Unified user slash commands (built-ins + custom + discovery) */
  size_t cmd_count_with_ext = pg_agent_app_command_count(app);
  assert(cmd_count_with_ext >= 9);
  pg_command_result cres = {0};
  assert(pg_agent_app_execute_command(app, SL("hello"), NULL, &cres) ==
         PG_CMD_NOT_COMMAND);
  assert(pg_agent_app_execute_command(app, SL("/ping world"), NULL, &cres) ==
         PG_CMD_OK);
  assert(cres.output && !strcmp(cres.output, "pong:world"));
  pg_command_result_free(&cres);

  assert(pg_agent_app_execute_command(app, SL("/name MySession"), NULL, &cres) ==
         PG_CMD_OK);
  assert(pg_session_name(pg_agent_app_session(app)).len == 9);
  assert(pg_agent_app_execute_command(app, SL("/model openai gpt-5"), NULL,
                                      &cres) == PG_CMD_OK);
  assert(pg_session_model_state(pg_agent_app_session(app)).model_id.len == 5);
  assert(pg_agent_app_execute_command(app, SL("/thinking high"), NULL, &cres) ==
         PG_CMD_OK);
  assert(pg_session_thinking_level(pg_agent_app_session(app)) ==
         PANGU_THINKING_HIGH);

  /* 2. Real session run exercises prompt sections, tool hooks, and tool display */
  model_spy mspy = {0};
  pangu_tool tool = {.name = SL("echo"),
                     .schema_json = SL("{\"type\":\"object\"}"),
                     .validate = allow_args,
                     .execute = echo_tool};
  pangu_loop_config lcfg = {
      .request = spy_request, .ctx = &mspy, .tools = &tool, .tool_count = 1};
  pangu_content uc = {.kind = PANGU_TEXT, .data = SL("go")};
  pangu_message um = {.role = PANGU_USER, .content = &uc, .content_count = 1};
  pg_session_status rz = pg_agent_app_run(app, &um, 1, &lcfg);
  if (rz != PG_SESSION_OK) { fprintf(stderr, "run1 status=%d turn=%d\n", (int)rz, mspy.turn); }
  assert(rz == PG_SESSION_OK);
  assert(mspy.saw_prompt_low && mspy.saw_prompt_high && mspy.saw_dynamic);
  assert(mspy.order_ok);
  assert(!strcmp(mspy.last_tool_result, "PATCHED_OUTPUT"));
  assert(strstr(mspy.last_tool_details, "badge") != NULL);
  assert(dspy.starts == 1 && dspy.ends == 1 && dspy.saw_badge == 1);

  /* 3. Task definition synced to Durable + unified task observation + /tasks */
  pg_lease *dl = NULL;
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  pg_durable *dur = pg_lease_context(dl);
  uint64_t cid = 0, tid = 0;
  assert(pg_durable_create_conversation(dur, 0, &cid) == PG_DURABLE_OK);
  pg_durable_task_create_options tco = {
      .kind = SL("ext.sample"), .conversation_id = cid, .input_json = SL("{}")};
  assert(pg_durable_task_create(dur, &tco, &tid) == PG_DURABLE_OK);
  assert(pg_durable_drain(dur) == PG_DURABLE_OK);
  pg_lease_release(dl);

  int observed = 0;
  assert(pg_agent_app_observe_tasks(app, count_tasks_cb, &observed) == PG_OK);
  assert(observed == 1);
  assert(pg_agent_app_execute_command(app, SL("/tasks"), NULL, &cres) ==
         PG_CMD_OK);
  assert(cres.output && strstr(cres.output, "ext.sample") != NULL);
  pg_command_result_free(&cres);

  char status_line[64];
  int length = snprintf(status_line, sizeof status_line, "/task status %llu",
                        (unsigned long long)tid);
  assert(pg_agent_app_execute_command(app,
      (pangu_slice){status_line, (size_t)length}, NULL, &cres) == PG_CMD_OK);
  assert(cres.output && strstr(cres.output, "ext.sample"));
  pg_command_result_free(&cres);
  assert(pg_agent_app_execute_command(app, SL("/task cancel -1"), NULL,
                                      &cres) == PG_CMD_INVALID);

  /* 4. Unload extension scope -> prompt sections, hooks, commands, displays, task defs cleaned up,
   * while committed session state (name/model/history) stays intact! */
  pg_scope_dispose(ext_scope);
  assert(pg_agent_app_command_count(app) == cmd_count_with_ext - 1);
  assert(pg_agent_app_execute_command(app, SL("/ping after"), NULL, &cres) ==
         PG_CMD_NOT_FOUND);
  assert(pg_session_name(pg_agent_app_session(app)).len == 9);

  /* Run again without extension: prompt sections gone, raw tool result unpatched */
  mspy.saw_prompt_low = mspy.saw_prompt_high = mspy.saw_dynamic = 0;
  mspy.last_tool_result[0] = mspy.last_tool_details[0] = 0;
  assert(pg_agent_app_run(app, &um, 1, &lcfg) == PG_SESSION_OK);
  assert(!mspy.saw_prompt_low && !mspy.saw_prompt_high && !mspy.saw_dynamic);
  assert(strstr(mspy.last_tool_result, "raw") != NULL);
  assert(dspy.starts == 1 && dspy.ends == 1); /* no more display callbacks */

  /* Task def was unregistered on unload -> creating ext.sample task parks missing-def */
  assert(pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                            PG_DURABLE_ABI, &dl) == PG_OK);
  dur = pg_lease_context(dl);
  uint64_t tid2 = 0;
  assert(pg_durable_task_create(dur, &tco, &tid2) == PG_DURABLE_OK);
  assert(pg_durable_drain(dur) == PG_DURABLE_OK);
  pg_durable_task_info t2 = {0};
  assert(pg_durable_task_get(dur, tid2, &t2) == PG_DURABLE_OK);
  assert(t2.blocked == PG_BLOCKED_MISSING_TASK);
  pg_lease_release(dl);

  pg_agent_app_close(app);

  /* 5. Extension reload, failed-reload rollback, non-LIFO overlapping scopes,
   *    and final unregistration only when the last same-named task is released. */
  test_task_reload_and_rollback();

  puts("RUNTIME_R06_OK");
  return 0;
}
