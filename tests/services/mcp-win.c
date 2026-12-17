#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <pangu/services/mcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s (%lu)\n",__LINE__,#x,GetLastError()); exit(1); } } while (0)
#define SL(s) ((pangu_slice){s,sizeof(s)-1})

static int peer(void) {
  CHECK(!wcscmp(_wgetenv(L"PANGU_CHECK"), L"\u4e2d\u6587"));
  char line[4096];
  while (fgets(line,sizeof(line),stdin)) {
    yyjson_doc *doc=yyjson_read(line,strlen(line),0);
    CHECK(doc);
    yyjson_val *root=yyjson_doc_get_root(doc);
    const char *method=yyjson_get_str(yyjson_obj_get(root,"method"));
    unsigned id=(unsigned)yyjson_get_uint(yyjson_obj_get(root,"id"));
    CHECK(method);
    if (!strcmp(method,"initialize"))
      printf("{\"jsonrpc\":\"2.0\",\"id\":%u,\"result\":{\"protocolVersion\":\"2025-11-25\","
             "\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"peer\",\"version\":\"1\"}}}\n",id);
    if (!strcmp(method,"tools/list"))
      printf("{\"jsonrpc\":\"2.0\",\"id\":%u,\"result\":{\"tools\":[{\"name\":\"tree\","
             "\"inputSchema\":{\"type\":\"object\"}}]}}\n",id);
    if (!strcmp(method,"tools/call")) {
      for (int i=0;i<8192;i++) fputs("discarded diagnostics\n",stderr);
      STARTUPINFOW si={0};
      PROCESS_INFORMATION pi={0};
      si.cb=sizeof(si);
      wchar_t command[]=L"cmd.exe /d /c ping -n 20 127.0.0.1 >NUL";
      CHECK(CreateProcessW(NULL,command,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi));
      printf("{\"jsonrpc\":\"2.0\",\"id\":%u,\"result\":{\"content\":[{\"type\":\"text\","
             "\"text\":\"%lu\"}]}}\n",id,pi.dwProcessId);
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    }
    fflush(stdout);
    yyjson_doc_free(doc);
  }
  Sleep(10000);
  return 0;
}
static pangu_status validate(void *ctx,pangu_slice schema,pangu_slice args) {
  (void)ctx;(void)schema;(void)args;
  return PANGU_OK;
}
static pangu_status capture(void *ctx,const pangu_message *msg,int final) {
  CHECK(final && !msg->is_error && msg->content_count==1);
  pangu_slice text=msg->content[0].data;
  char pid[32]={0};
  CHECK(text.len && text.len<sizeof(pid));
  memcpy(pid,text.data,text.len);
  *(DWORD *)ctx=strtoul(pid,NULL,10);
  return PANGU_OK;
}
int main(int argc,char **argv) {
  if (argc>1) {
    CHECK(argc==3 && !strcmp(argv[1],"peer") && !strcmp(argv[2],"quoted \"arg\"\\"));
    return peer();
  }
  wchar_t module[32768];
  char path[131072];
  CHECK(GetModuleFileNameW(NULL,module,32768));
  CHECK(WideCharToMultiByte(CP_UTF8,0,module,-1,path,sizeof(path),NULL,NULL));
  const char *args[]={path,"peer","quoted \"arg\"\\",NULL};
  CHECK(SetEnvironmentVariableW(L"PANGU_CHECK",L"\u4e2d\u6587"));
  pg_mcp_stdio_config cfg={.service_name=PG_NAME("mcp.windows"),.argv=args,
    .validate=validate,.timeout_ms=5000,.close_timeout_ms=100};
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  CHECK(!pg_host_create(&host));
  CHECK(!pg_plugin_install(pg_host_root(host),&pg_mcp_stdio_plugin,&cfg,sizeof(cfg),&scope));
  CHECK(!pg_service_acquire(pg_host_root(host),cfg.service_name,1,&lease));
  const pg_tools_service *tools=pg_lease_table(lease);
  CHECK(tools->count==1);
  pangu_content call={.kind=PANGU_TOOL_CALL,.name=SL("tree"),.id=SL("one"),.data=SL("{}")};
  DWORD pid=0;
  CHECK(!tools->tools[0].execute(tools->tools[0].ctx,NULL,&call,capture,&pid));
  CHECK(pid);
  HANDLE descendant=OpenProcess(SYNCHRONIZE,FALSE,pid);
  CHECK(descendant && WaitForSingleObject(descendant,0)==WAIT_TIMEOUT);
  pg_lease_release(lease);
  CHECK(!pg_scope_dispose(scope));
  CHECK(WaitForSingleObject(descendant,2000)==WAIT_OBJECT_0);
  CloseHandle(descendant);
  pg_host_destroy(host);
  puts("Windows MCP stdio: discovery, call, stderr and job cleanup passed");
  return 0;
}
