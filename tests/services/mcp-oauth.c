#define _POSIX_C_SOURCE 200809L
#include <uv.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <pangu/services/mcp-oauth.h>
#include <pangu/services/schema.h>
#include <curl/curl.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
typedef struct {
  char *saved;
  char state[44];
  int logins,saves;
  const char *mode;
} fixture;
static pangu_status browser(void *ctx,pangu_slice url,pangu_slice *code,pangu_slice *state,pangu_slice *iss) {
  fixture *f=ctx;
  f->logins++;
  assert(!strstr(url.data,"fixture-secret"));
  assert(strstr(url.data,"code_challenge_method=S256"));
  assert(strstr(url.data,"resource=http%3A"));
  assert(strstr(url.data,f->logins==1 ? "scope=read" : "scope=read%20write"));
  const char *s=strstr(url.data,"state=");
  assert(s && strlen(s+6)>=43);
  memcpy(f->state,s+6,43);
  CURL *c=curl_easy_init();
  assert(c);
  curl_easy_setopt(c,CURLOPT_URL,url.data);
  curl_easy_setopt(c,CURLOPT_TIMEOUT,3L);
  assert(curl_easy_perform(c)==CURLE_OK);
  curl_easy_cleanup(c);
  *code=SL("demo-code");
  *state=(pangu_slice){f->state,43};
  if (!strcmp(f->mode,"state")) f->state[0]='!';
  if (!strcmp(f->mode,"iss")) *iss=SL("https://other.invalid");
  return PANGU_OK;
}
static pangu_status save(void *ctx,pangu_slice record) {
  fixture *f=ctx;
  char *s=malloc(record.len+1);
  assert(s);
  memcpy(s,record.data,record.len);
  s[record.len]=0;
  free(f->saved);
  assert(!strstr(s,"fixture-secret"));
  f->saved=s;
  f->saves++;
  return PANGU_OK;
}
static pangu_status poll_auth(void *ctx) {
  return !strcmp(((fixture *)ctx)->mode,"cancel") ? PANGU_CANCELLED : PANGU_OK;
}
static void connect_shared(void *ctx) {
  pg_mcp_oauth_config *cfg=ctx;
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  assert(!pg_host_create(&host));
  assert(!pg_plugin_install(pg_host_root(host),&pg_mcp_oauth_plugin,cfg,sizeof(*cfg),&scope));
  assert(!pg_scope_dispose(scope));
  pg_host_destroy(host);
}
static void concurrent(pg_mcp_oauth_config *cfg,fixture *f,const char *base) {
  char record[2048];
  int n=snprintf(record,sizeof(record),
      "{\"server\":\"%s/mcp\",\"issuer\":\"%s/tenant\",\"token_endpoint\":\"%s/token\","
      "\"client_id\":\"demo\",\"access_token\":\"old\",\"refresh_token\":\"rotate1\"%s}",
      base,base,base,!strcmp(f->mode,"expired") ? ",\"expires_at_ms\":1" : "");
  assert(n>0 && (size_t)n<sizeof(record));
  cfg->saved_json=(pangu_slice){record,(size_t)n};
  assert(!pg_mcp_grant_create(&cfg->group));
  uv_thread_t first,second;
  assert(!uv_thread_create(&first,connect_shared,cfg));
  assert(!uv_thread_create(&second,connect_shared,cfg));
  assert(!uv_thread_join(&first));
  assert(!uv_thread_join(&second));
  connect_shared(cfg);
  assert(!f->logins && f->saves==1 && strstr(f->saved,"rotate2") && strstr(f->saved,"expires_at_ms"));
  pg_mcp_grant_destroy(cfg->group);
}
int main(int argc,char **argv) {
  assert(argc==4);
  fixture f={.mode=argv[2]};
  pg_host *host=NULL;
  assert(!pg_host_create(&host));
  pg_scope *root=pg_host_root(host),*scope=NULL;
  pg_mcp_oauth_config cfg={
    .http={.service_name=PG_NAME("test.oauth"),.url={argv[1],strlen(argv[1])},
           .validate=pg_schema_validate,.disable_get_stream=1,.timeout_ms=4000},
    .redirect_uri=SL("http://127.0.0.1:8765/callback"),.ctx=&f,
    .browser=browser,.save=save,.poll=poll_auth};
  if (!strcmp(f.mode,"shared") || !strcmp(f.mode,"expired")) {
    concurrent(&cfg,&f,argv[3]);
    pg_host_destroy(host);
    free(f.saved);
    return 0;
  }
  int confidential=!strcmp(f.mode,"basic") || !strcmp(f.mode,"post");
  if (confidential) {
    cfg.client_id=SL("demo");
    cfg.client_secret=SL("fixture-secret");
  }
  int document=!strcmp(f.mode,"document");
  if (document) cfg.client_document_url=SL("https://client.example/demo/client.json");
  pg_status st=pg_plugin_install(root,&pg_mcp_oauth_plugin,&cfg,sizeof(cfg),&scope);
  pg_lease *lease=NULL;
  if (!strcmp(f.mode,"ok") || confidential || document) {
    assert(!st && f.logins==1 && f.saves==2);
    assert(!pg_service_acquire(root,cfg.http.service_name,1,&lease));
    const pg_tools_service *api=pg_lease_table(lease);
    assert(api->count==1);
    pangu_core *core=NULL;
    assert(!pangu_core_create(NULL,&core));
    pangu_content call={.kind=PANGU_TOOL_CALL,.name=SL("echo"),.id=SL("one"),.data=SL("{}")};
    pangu_message m={.role=PANGU_ASSISTANT,.content=&call,.content_count=1};
    pangu_loop_config loop={.tools=api->tools,.tool_count=api->count};
    pangu_tool_outcome out={0};
    assert(!pangu_core_call_tool(core,&m,&call,&loop,NULL,NULL,&out));
    assert(!pangu_core_message_at(out.result,0)->is_error && f.logins==2 && f.saves==3);
    pangu_core_destroy(out.result);
    pangu_core_destroy(core);
    pg_lease_release(lease);
    assert(!pg_scope_dispose(scope));
    cfg.saved_json=(pangu_slice){f.saved,strlen(f.saved)};
    assert(!pg_plugin_install(root,&pg_mcp_oauth_plugin,&cfg,sizeof(cfg),&scope));
    assert(f.logins==2 && f.saves==3);
    assert(!pg_scope_dispose(scope));
    cfg.http.url=(pg_name){argv[3],strlen(argv[3])};
    assert(pg_plugin_install(root,&pg_mcp_oauth_plugin,&cfg,sizeof(cfg),&scope)==PG_INVALID);
  } else {
    assert(st && !scope && !f.saves);
    if (strcmp(f.mode,"iss") && strcmp(f.mode,"state")) assert(!f.logins);
  }
  assert(pg_service_acquire(root,cfg.http.service_name,1,&lease)==PG_NOT_FOUND);
  pg_host_destroy(host);
  free(f.saved);
  return 0;
}
