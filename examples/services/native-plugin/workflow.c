/* Local package entry point. Build as a standalone module without PanGu linkage. */
#include "workflow.h"
#include <pangu/services/tools.h>
#include <pangu/services/virtual.h>
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
static const pg_plugin_host_api *host;
typedef struct {
  pg_tools_service table;
  pangu_tool tool;
  const example_runtime *runtime;
  char value[];
} instance;
static void cleanup(void *ctx) {
  instance *i = ctx;
  free(i);
}
static pangu_status execute(void *ctx, pangu_core *owner, const pangu_content *call,
                            pangu_tool_sink sink, void *out) {
  (void)owner; (void)call;
  instance *i = ctx;
  pangu_content content = {.kind=PANGU_TEXT,.data={i->value,strlen(i->value)}};
  pangu_message msg = {.role=PANGU_TOOL_RESULT,.content=&content,.content_count=1};
  return sink(out, &msg, 1);
}
static pg_command_status command(void *ctx, pg_agent_app *app, pangu_slice args,
                                 char **out, size_t *size) {
  (void)app; (void)args;
  instance *i = ctx;
  *size = strlen(i->value);
  *out = malloc(*size+1);
  if (!*out) return PG_CMD_FAILED;
  memcpy(*out, i->value, *size+1);
  return PG_CMD_OK;
}
static pg_status after(void *ctx, const pangu_content *call, const pangu_message *result,
                       char **text, char **details, int *error) {
  (void)ctx; (void)details;
  if (*error || !result->content_count) return PG_OK;
  if (call->name.len == 8 && !memcmp(call->name.data, "workflow", 8)) {
    *text = malloc(sizeof("wrapped"));
    if (!*text) return PG_NOMEM;
    memcpy(*text, "wrapped", sizeof("wrapped"));
  }
  return PG_OK;
}
static pg_durable_status task(void *ctx, const pg_durable_task_info *info,
                              pg_durable_runtime *runtime) {
  (void)info;
  return ((instance *)ctx)->runtime->complete(runtime, SL("{\"done\":true}"));
}
static pangu_status validate(void *ctx, pangu_slice schema, pangu_slice args) {
  (void)ctx; (void)schema;
  return args.len == 2 && !memcmp(args.data, "{}", 2) ? PANGU_OK : PANGU_INVALID;
}
/* A deterministic local model for demonstrating provider replacement. */
static pangu_status request(void *ctx, pangu_core *owner, const pangu_core *input,
                            pangu_model_event_sink sink, void *out) {
  (void)ctx; (void)owner; (void)input;
  pangu_message message = {.role=PANGU_ASSISTANT};
  pangu_assistant_event event = {.kind=PANGU_ASSISTANT_START};
  pangu_status status = sink(out, &message, &event);
  if (status != PANGU_OK) return status;
  pangu_content answer = {.kind=PANGU_TEXT,.data=SL("workflow model")};
  message.content = &answer;
  message.content_count = 1;
  message.stop_reason = PANGU_STOP;
  event.kind = PANGU_ASSISTANT_DONE;
  event.reason = PANGU_STOP;
  return sink(out, &message, &event);
}
/* The catalog owns auth checks. Only physical IDs cross this callback. */
static pangu_status route(void *ctx,const pg_virtual_request *request,pg_route_result *out) {
  instance *i=ctx;
  (void)request;
  out->model.provider=SL("deepseek");
  out->model.id=!strcmp(i->value,"\"pro\"") ? SL("deepseek-v4-pro") : SL("deepseek-flash");
  return PANGU_OK;
}
static pg_status register_route(pg_scope *scope,instance *i) {
  pg_lease *lease=NULL;
  pg_status st=host->acquire(scope,PG_NAME(PG_VIRTUAL_REGISTRY_SERVICE),1,&lease);
  if (st==PG_NOT_FOUND) return PG_OK;
  if (st) return st;
  const pg_virtual_registry_service *registry=host->table(lease);
  pg_virtual_model model={.provider=SL("workflow"),.id=SL("auto"),.name=SL("Workflow"),
                          .ctx=i,.route=route};
  st=registry->set(scope,&model);
  host->release(lease);
  return st;
}
static pg_status apply(pg_scope *scope, const void *config, size_t n) {
  if (!config || !n || n > 4096) return PG_INVALID;
  instance *i = calloc(1, sizeof(*i)+n+1);
  if (!i) return PG_NOMEM;
  memcpy(i->value, config, n);
  pg_status st = host->defer(scope, cleanup, i);
  if (st) { free(i); return st; }
  i->tool = (pangu_tool){.name=SL("workflow"),.description=SL("Report workflow configuration"),
    .schema_json=SL("{\"type\":\"object\",\"properties\":{}}"),.validate=validate,.execute=execute,.ctx=i};
  i->table = (pg_tools_service){&i->tool, 1};
  st = host->register_service(scope, PG_NAME(PG_TOOLS_SERVICE), 1, &i->table, i);
  if (st) return st;
  pg_lease *lease = NULL;
  if ((st=register_route(scope,i))) return st;
  st = host->acquire(scope, PG_NAME(EXAMPLE_RUNTIME), 1, &lease);
  if (st == PG_NOT_FOUND) return PG_OK;
  if (st) return st;
  i->runtime = host->table(lease);
  host->release(lease);
  static const pg_model_service model = {request};
  st = host->register_service(scope, PG_NAME(PG_MODEL_SERVICE), 1, &model, i);
  if (st) return st;
  pg_prompt_section section = {.key=SL("workflow"),.content=SL("Workflow is active.")};
  pg_user_command cmd = {.name=SL("workflow"),.description=SL("Describe workflow"),.run=command,.ctx=i};
  pg_runtime_tool_hook hook = {.name=SL("workflow"),.after_tool=after};
  pg_durable_task_def def = {.name=SL("example.workflow"),.version=1,.run_phase=task,
                              .initial_checkpoint_json=SL("{}"),.ctx=i};
  if ((st = i->runtime->section(scope, &section)) ||
      (st = i->runtime->command(scope, &cmd)) ||
      (st = i->runtime->hook(scope, &hook))) return st;
  return i->runtime->task(scope, &def);
}
static const pg_plugin plugin = {PANGU_SERVICES_ABI,sizeof(pg_plugin),
  {"example.workflow",16},NULL,0,apply};
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  if (!api || api->abi != PG_DYNAMIC_ABI || api->size < sizeof(*api)) return NULL;
  host = api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
  PG_DYNAMIC_ABI, sizeof(pg_dynamic_descriptor), factory};
