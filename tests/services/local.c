/* Exercise the actual offline file provider without a network or C++ validator. */
#include <pangu/services/tools.h>
#include "tool-path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "local tools line %d\n", __LINE__); return 1; } } while (0)
#define S(text) ((pangu_slice){text, sizeof(text)-1})
#ifdef _WIN32
#define BASE "C:/"
#define URL "file:///C:/"
#else
#define BASE "/"
#define URL "file:///"
#endif

static pangu_status reject(void *ctx, pangu_slice schema, pangu_slice args) {
  if (schema.len && args.len) ++*(int *)ctx;
  return PANGU_INVALID;
}
int main(void) {
  char *path = NULL;
  CHECK(pg_tool_path(BASE, S(URL "folder/a%20b%23c?ignored"), 0, &path)==PANGU_OK);
  CHECK(path && !strcmp(path, BASE "folder/a b#c"));
  free(path);
  pangu_slice invalid[] = {S(URL "%E0%A4%A"), S(URL "%FF"), S(URL "%00"),
                           S(URL "a%2Fb"), S("file://remote/test"), S(URL "%")};
  for (size_t i=0; i<sizeof(invalid)/sizeof(*invalid); ++i)
    CHECK(pg_tool_path(BASE, invalid[i], 0, &path)==PANGU_TOOL_ERROR && !path);
  pg_host *h=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  CHECK(pg_host_create(&h)==PG_OK);
  int calls=0;
  pg_file_tools_config cfg = {.environment=pg_local_file_environment(BASE),
                              .validator_ctx=&calls};
  CHECK(pg_plugin_install(pg_host_root(h),&pg_file_tools_plugin,&cfg,sizeof(cfg),&scope)==PG_INVALID);
  cfg.validate=reject;
  CHECK(pg_plugin_install(pg_host_root(h),&pg_file_tools_plugin,&cfg,sizeof(cfg),&scope)==PG_OK);
  CHECK(pg_service_acquire(scope,PG_NAME(PG_TOOLS_SERVICE),1,&lease)==PG_OK);
  const pg_tools_service *service=pg_lease_table(lease);
  CHECK(service && service->count==3);
  const pangu_tool *read=&service->tools[0];
  CHECK(read->validate && read->validate(read->ctx, read->schema_json, S("{}"))==PANGU_INVALID);
  CHECK(calls==1);
  pg_lease_release(lease);
  pg_host_destroy(h);
  return 0;
}
