#include <pangu/services/dynamic.h>
#include <pangu/services/tools.h>
#include <string.h>
#ifdef TEST_DURABLE
#include <stdio.h>
#include <stdlib.h>
#endif
#ifdef TEST_CODEMODE
#include <pangu/services/codemode.h>
#endif
static const pg_plugin_host_api *host;
static pangu_status validate(void *ctx,pangu_slice schema,pangu_slice args) {
  (void)ctx; (void)schema;
  const char expected[]="{\"text\":\"SDK\"}";
  return args.len==sizeof(expected)-1 && !memcmp(args.data,expected,args.len)
      ? PANGU_OK : PANGU_INVALID;
}
static pangu_status execute(void *ctx,pangu_core *owner,const pangu_content *call,
                            pangu_tool_sink sink,void *target) {
  (void)ctx; (void)owner; (void)call;
#ifdef TEST_DURABLE
  const char *path = getenv("PANGU_TEST_EFFECT");
  FILE *file = path ? fopen(path, "ab") : NULL;
  if (!file) return PANGU_TOOL_ERROR;
  int written = fputc('X', file);
  if (fclose(file) || written == EOF) return PANGU_TOOL_ERROR;
#endif
  pangu_content text={.kind=PANGU_TEXT,.data={"external tool",13}};
  pangu_message message={.role=PANGU_TOOL_RESULT,.content=&text,.content_count=1};
  return sink(target,&message,1);
}
static pg_status install(pg_scope *scope,const void *config,size_t size) {
#ifdef TEST_CODEMODE
  const pg_codemode_config *cfg = config;
  if (!cfg || size != sizeof(*cfg) || !cfg->loop || !cfg->poll || !cfg->activate)
    return PG_INVALID;
  static const pangu_tool pair[] = {
      {.name={"codemode",8},.schema_json={"{}",2},.validate=validate,.execute=execute},
      {.name={"tool_search",11},.schema_json={"{}",2},.validate=validate,.execute=execute}};
  static const pg_tools_service tools={pair,2};
  return host->register_service(scope,PG_NAME(PG_CODEMODE_TOOLS),1,&tools,NULL);
#else
  (void)config; (void)size;
  static const pangu_tool echo={.name={"mcp__sdk__echo",14},.schema_json={"{}",2},
                               .validate=validate,.execute=execute};
  static const pg_tools_service tools={&echo,1};
  return host->register_service(scope,PG_NAME(PG_TOOLS_SERVICE),1,&tools,NULL);
#endif
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),
      {"test.tools",10},NULL,0,install};
  host=api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1={
    PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
