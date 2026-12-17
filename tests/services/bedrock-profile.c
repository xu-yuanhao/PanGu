/* A real resource plugin + model catalog + Core request per instance. */
#include "../../src/services/chat-internal.h"
#include "../../src/services/bedrock-profile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"profile check at %d\n",__LINE__); exit(1); } } while (0)
#define SL(x) ((pangu_slice){x,sizeof(x)-1})
static pangu_slice text(const char *s) { return (pangu_slice){s,strlen(s)}; }

static pangu_status cancel(void *ctx,pangu_core *owner,const pangu_model_config *model,
                           pangu_slice json,pangu_payload_sink emit,void *sink) {
  (void)ctx; (void)model; (void)json; (void)emit; (void)sink;
  pangu_core_cancel(owner);
  return PANGU_CANCELLED;
}
typedef struct {
  const char *dir,*mode,*catalog,*options,*id;
} test;
static void run(void *arg) {
  test *t=arg;
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  REQUIRE(!pg_host_create(&host));
  pg_scope *root=pg_host_root(host);
  pg_resources_config resources={.user_directory=t->dir,.cwd=t->dir};
  pg_catalog_config cfg={.json=text(t->catalog),.timeout_ms=3000};
  REQUIRE(!pg_plugin_install(root,&pg_resources_plugin,&resources,sizeof(resources),&scope));
  REQUIRE(!pg_plugin_install(root,&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope));
  REQUIRE(!pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&lease));
  pangu_loop_config loop={
    .model_config={.provider=SL("amazon-bedrock"),.id=text(t->id)},
    .request_events=((const pg_model_service *)pg_lease_table(lease))->request_events,
    .has_request_ctx=1,.request_ctx=pg_lease_context(lease),
    .request_options_json=text(t->options)};
  if (!strcmp(t->mode,"cancel")) loop.on_payload=cancel;
  pangu_core *core=NULL;
  REQUIRE(!pangu_core_create(NULL,&core));
  pangu_content block={.kind=PANGU_TEXT,.data=SL("hello")};
  pangu_message user={.role=PANGU_USER,.content=&block,.content_count=1};
  pangu_status st=pangu_core_run(core,&user,1,&loop);
  if (!strcmp(t->mode,"cancel")) REQUIRE(st==PANGU_CANCELLED);
  else if (!strcmp(t->mode,"error")) {
    REQUIRE(st==PANGU_MODEL_ERROR);
    const pangu_message *last=pangu_core_message_at(core,pangu_core_message_count(core)-1);
    REQUIRE(last && last->error.len && strstr(last->error.data,"AWS profile"));
  } else {
    REQUIRE(st==PANGU_OK);
    const pangu_message *last=pangu_core_message_at(core,pangu_core_message_count(core)-1);
    REQUIRE(last && last->stop_reason==PANGU_STOP && last->content_count==1);
  }
  pangu_core_destroy(core);
  pg_lease_release(lease);
  pg_host_destroy(host);
}
static void local(void) {
  yyjson_doc *d=NULL;
  pg_auth_source source=PG_AUTH_NONE;
  REQUIRE(!pg_bedrock_profile(NULL,NULL,SL("{\"profile\":\"web\"}"),0,NULL,&d,&source));
  yyjson_val *env=yyjson_doc_get_root(d);
  REQUIRE(!pg_bedrock_env(env,"AWS_ACCESS_KEY_ID") && !pg_bedrock_env(env,"AWS_SESSION_TOKEN"));
  REQUIRE(yyjson_equals_str(yyjson_obj_get(env,"AWS_ROLE_SESSION_NAME"),"session"));
  REQUIRE(yyjson_equals_str(yyjson_obj_get(env,"AWS_ROLE_ARN"),"arn:aws:iam::123456789012:role/testing"));
  REQUIRE(yyjson_is_str(yyjson_obj_get(env,"AWS_WEB_IDENTITY_TOKEN_FILE")));
  yyjson_doc_free(d);
  d=NULL;
  REQUIRE(!pg_bedrock_profile(NULL,NULL,SL("{\"profile\":\"blue\"}"),0,NULL,&d,&source));
  buffer url={0};
  REQUIRE(!pg_bedrock_url(&url,SL("https://bedrock-runtime.us-east-1.amazonaws.com"),
      SL("demo"),(pangu_slice){0},yyjson_doc_get_root(d)));
  REQUIRE(!strcmp(url.data,"https://bedrock-runtime.eu-central-1.amazonaws.com/model/demo/converse-stream"));
  free(url.data);
  url=(buffer){0};
  REQUIRE(!pg_bedrock_url(&url,SL("https://bedrock-runtime-fips.us-east-1.amazonaws.com/"),
      SL("demo"),SL("{\"region\":\"us-gov-west-1\"}"),yyjson_doc_get_root(d)));
  REQUIRE(!strcmp(url.data,"https://bedrock-runtime-fips.us-gov-west-1.amazonaws.com/model/demo/converse-stream"));
  free(url.data);
  url=(buffer){0};
  REQUIRE(!pg_bedrock_url(&url,SL("https://bedrock-runtime.us-east-1.amazonaws.com/proxy"),
      SL("demo"),(pangu_slice){0},yyjson_doc_get_root(d)));
  REQUIRE(!strcmp(url.data,"https://bedrock-runtime.us-east-1.amazonaws.com/proxy/model/demo/converse-stream"));
  free(url.data);
  yyjson_doc_free(d);
}
int main(int argc,char **argv) {
  REQUIRE(argc==6 || argc==7);
  test first={argv[1],argv[2],argv[3],argv[4],argv[5]};
  if (!strcmp(first.mode,"local")) local();
  else if (argc==7) {
    test second=first;
    second.catalog=argv[6];
    uv_thread_t a,b;
    REQUIRE(!uv_thread_create(&a,run,&first));
    REQUIRE(!uv_thread_create(&b,run,&second));
    REQUIRE(!uv_thread_join(&a));
    REQUIRE(!uv_thread_join(&b));
  } else run(&first);
  return 0;
}
