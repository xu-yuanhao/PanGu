#include <pangu/services/ui.h>
/* Exercise the actual shared library, including replacement while a session lives. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>
#include "workflow.h"
#include <pangu/services/extensions.h>
#include <pangu/services/model.h>
#include <pangu/services/tools.h>

#define SL(s) ((pangu_slice){s, sizeof(s)-1})
static int contains(pangu_slice value, const char *part) {
  size_t n = strlen(part);
  for (size_t i = 0; i + n <= value.len; i++)
    if (!memcmp(value.data + i, part, n)) return 1;
  return 0;
}
static pangu_status probe(void *ctx, pangu_core *owner, const pangu_core *req,
                          pangu_model_sink sink, void *out) {
  (void)owner;
  int *turn = ctx;
  int prompt = 0, model = 0, wrapped = 0;
  for (size_t i = 0; i < pangu_core_message_count(req); i++) {
    const pangu_message *m = pangu_core_message_at(req, i);
    if (!m->content_count) continue;
    pangu_slice text = m->content[0].data;
    if (m->role == PANGU_SYSTEM) prompt |= contains(text, "Workflow is active.");
    if (m->role == PANGU_ASSISTANT) model |= contains(text, "workflow model");
    if (m->role == PANGU_TOOL_RESULT) wrapped = contains(text, "wrapped");
  }
  assert(prompt && model);
  int first = ++*turn == 1;
  if (!first) assert(wrapped && *turn == 2);
  pangu_content part = first
      ? (pangu_content){.kind=PANGU_TOOL_CALL,.id=SL("wf1"),.name=SL("workflow"),.data=SL("{}")}
      : (pangu_content){.kind=PANGU_TEXT,.data=SL("done")};
  pangu_message msg = {.role=PANGU_ASSISTANT,.content=&part,.content_count=1,
                       .stop_reason=first ? PANGU_TOOL_USE : PANGU_STOP};
  return sink(out, &msg, 1);
}
static void check_task(pg_scope *root, int active) {
  pg_lease *lease;
  assert(pg_service_acquire(root, PG_NAME(PG_DURABLE_SERVICE), PG_DURABLE_ABI, &lease) == PG_OK);
  pg_durable *d = pg_lease_context(lease);
  uint64_t cid, tid;
  assert(pg_durable_create_conversation(d, 0, &cid) == PG_DURABLE_OK);
  pg_durable_task_create_options opts = {.kind=SL("example.workflow"),
      .conversation_id=cid,.input_json=SL("{}")};
  assert(pg_durable_task_create(d, &opts, &tid) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  pg_durable_task_info info = {0};
  assert(pg_durable_task_get(d, tid, &info) == PG_DURABLE_OK);
  assert(active ? info.status == PG_TASK_COMPLETED : info.blocked == PG_BLOCKED_MISSING_TASK);
  pg_lease_release(lease);
}
int main(int argc, char **argv) {
  assert(argc == 2);
  pg_durable_options opts = {.backend=PG_DURABLE_STORE_MEMORY,.create=1};
  pg_app_plugin durable = {pg_agent_durable_plugin(), &opts, sizeof(opts)};
  pg_session_options session = {.backend=PG_STORE_MEMORY,.create=1};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&session, &durable, 1, &app) == PG_OK);
  pg_scope *root = pg_agent_app_scope(app), *manager;
  static const example_runtime bridge = {pg_agent_register_prompt_section,
      pg_agent_register_command, pg_agent_register_tool_hook, pg_agent_register_task_def,
      pg_durable_runtime_complete};
  assert(pg_service_register(root, PG_NAME(EXAMPLE_RUNTIME), 1, &bridge, NULL) == PG_OK);
  pg_scope *ui;
  assert(pg_plugin_install(root,&pg_ui_plugin,NULL,0,&ui)==PG_OK);
  pg_extensions_config config = {.directory={argv[1],strlen(argv[1])}};
  assert(pg_plugin_install(root, &pg_extensions_plugin, &config, sizeof(config), &manager) == PG_OK);
  pg_lease *lease;
  assert(pg_service_acquire(root, PG_NAME(PG_EXTENSIONS_SERVICE), 1, &lease) == PG_OK);
  const pg_extensions_service *api = pg_lease_table(lease);
  void *ctx = pg_lease_context(lease);
  pg_name demo = PG_NAME("ui-demo");
  assert(api->change(ctx, PG_EXTENSION_INSTALL, demo) == PG_OK);
  for (int pass=0; pass<2; pass++) {
    if (pass) assert(api->change(ctx, PG_EXTENSION_RELOAD, (pg_name){0}) == PG_OK);
    size_t hits=0;
    for (size_t i=0;i<pg_agent_app_command_count(app);i++) {
      pg_user_command_info info;
      assert(pg_agent_app_command_at(app,i,&info)==PG_OK);
      if (info.name.len==7 && !memcmp(info.name.data,"ui-demo",7)) hits++;
    }
    assert(hits==1);
    pg_command_result reply={0};
    assert(pg_agent_app_execute_command(app,SL("/ui-demo"),NULL,&reply)==PG_CMD_OK);
    assert(reply.output_len==13 && !memcmp(reply.output,"UI demo ready",13));
    pg_command_result_free(&reply);
  }
  assert(api->change(ctx, PG_EXTENSION_REMOVE, demo) == PG_OK);
  pg_command_result gone={0};
  assert(pg_agent_app_execute_command(app,SL("/ui-demo"),NULL,&gone)==PG_CMD_NOT_FOUND);
  pg_command_result_free(&gone);
  pg_name name = PG_NAME("example.workflow");
  assert(api->change(ctx, PG_EXTENSION_INSTALL, name) == PG_OK);
  check_task(root, 1);
  assert(api->change(ctx, PG_EXTENSION_RELOAD, (pg_name){0}) == PG_OK);
  assert(api->change(ctx, PG_EXTENSION_INSTALL, PG_NAME("wrong")) != PG_OK);
  check_task(root, 1);
  pg_command_result result = {0};
  assert(pg_agent_app_execute_command(app, SL("/workflow"), NULL, &result) == PG_CMD_OK);
  assert(!strcmp(result.output, "{\"enabled\":true}"));
  pg_command_result_free(&result);
  pangu_content input = {.kind=PANGU_TEXT,.data=SL("go")};
  pangu_message user = {.role=PANGU_USER,.content=&input,.content_count=1};
  pangu_loop_config loop = {0};
  assert(pg_agent_app_run(app, &user, 1, &loop) == PG_SESSION_OK);
  int turn = 0;
  loop.ctx = &turn;
  loop.request = probe;
  assert(pg_agent_app_run(app, &user, 1, &loop) == PG_SESSION_OK);
  assert(turn == 2);
  assert(api->change(ctx, PG_EXTENSION_REMOVE, name) == PG_OK);
  check_task(root, 0);
  assert(pg_agent_app_execute_command(app, SL("/workflow"), NULL, &result) == PG_CMD_NOT_FOUND);
  pg_lease *absent;
  assert(pg_service_acquire(root, PG_NAME(PG_MODEL_SERVICE), 1, &absent) == PG_NOT_FOUND);
  assert(pg_service_acquire(root, PG_NAME(PG_TOOLS_SERVICE), 1, &absent) == PG_NOT_FOUND);
  pg_lease_release(lease);
  pg_scope_dispose(manager);
  pg_agent_app_close(app);
  return 0;
}
