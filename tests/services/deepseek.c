#include "curl-lazy.h"
#include "../../src/services/chat-internal.h"
#ifdef PANGU_TEST_OVERFLOW
#include <pangu/core/overflow.h>
#endif
#include <pangu/core/state.h>
#include <pangu/services/model.h>
#include <pangu/services/inference.h>
#include <pangu/services/tools.h>
#include <pangu/services/schema.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
#include <uv.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "failed %d: %s\n", __LINE__, #x);                        \
      abort();                                                                 \
    }                                                                          \
  } while (0)
#define SL(s) ((pangu_slice){s, sizeof(s) - 1})
typedef struct {
  int keys, payloads, responses, chunks, text, thinking, tool, executed, cancel,
      deny, polls, replace, empty, prepares;
  char fragments[256];
  size_t fragment_len;
  int custom_chat;
  const pangu_tool *replacement;
} fixture;
static int contains(pangu_slice value,const char *part) {
  size_t n=strlen(part);
  for (size_t i=0;i+n<=value.len;++i)
    if (!memcmp(value.data+i,part,n)) return 1;
  return 0;
}
static pangu_status key(void *ctx, pangu_core *c, pangu_slice provider,
                        pangu_api_key_sink sink, void *s) {
  (void)c;
  (void)provider;
  fixture *f = ctx;
  f->keys++;
  return sink(s, getenv("PANGU_LIVE_KEY")
                     ? (pangu_slice){getenv("PANGU_LIVE_KEY"),
                                     strlen(getenv("PANGU_LIVE_KEY"))}
                     : (f->keys == 1 ? SL("fixture-one") : SL("fixture-two")));
}
static pangu_status payload_hook(void *ctx, pangu_core *c,
                                 const pangu_model_config *m, pangu_slice json,
                                 pangu_payload_sink sink, void *s) {
  (void)c;
  (void)m;
  fixture *f = ctx;
  f->payloads++;
  yyjson_doc *d = yyjson_read(json.data, json.len, 0);
  CHECK(d);
  yyjson_mut_doc *o = yyjson_doc_mut_copy(d, NULL);
  CHECK(o);
  CHECK(yyjson_mut_obj_add_bool(o, yyjson_mut_doc_get_root(o), "hooked", true));
  if (getenv("PANGU_LIVE_KEY")) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(o);
    CHECK(yyjson_mut_obj_remove_key(root, "hooked"));
    CHECK(yyjson_mut_obj_add_str(o, root, "tool_choice",
                                 f->payloads == 1 ? "required" : "none"));
    CHECK(yyjson_mut_obj_add_int(o, root, "max_tokens", 256));
  }
  size_t n;
  char *p = yyjson_mut_write(o, 0, &n);
  CHECK(p);
  pangu_status st = sink(s, (pangu_slice){p, n});
  free(p);
  yyjson_mut_doc_free(o);
  yyjson_doc_free(d);
  return st;
}
static pangu_status response(void *ctx, pangu_core *c,
                             const pangu_model_config *m,
                             const pangu_provider_response *r) {
  (void)c;
  (void)m;
  fixture *f = ctx;
  CHECK(r->status >= 200);
  CHECK(r->header_count > 0);
  f->responses++;
  return f->deny ? PANGU_CANCELLED : PANGU_OK;
}
static pangu_status chunk(void *ctx, pangu_core *c, const pangu_model_config *m,
                          pangu_slice json) {
  (void)c;
  (void)m;
  (void)json;
  ((fixture *)ctx)->chunks++;
  return PANGU_OK;
}
static void event(void *ctx, pangu_core *c, const pangu_event *e) {
  fixture *f = ctx;
  if (e->assistant_event) {
    switch (e->assistant_event->kind) {
    case PANGU_ASSISTANT_TEXT_DELTA:
      f->text++;
      if (f->cancel)
        pangu_core_cancel(c);
      break;
    case PANGU_ASSISTANT_THINKING_DELTA:
      f->thinking++;
      break;
    case PANGU_ASSISTANT_TOOL_DELTA:
      if (f->custom_chat) {
        pangu_slice delta=e->assistant_event->delta;
        CHECK(delta.len<=sizeof(f->fragments)-f->fragment_len);
        memcpy(f->fragments+f->fragment_len,delta.data,delta.len);
        f->fragment_len+=delta.len;
        const pangu_content *part=&e->message->content[e->assistant_event->content_index];
        yyjson_doc *snapshot=yyjson_read(part->data.data,part->data.len,0);
        CHECK(snapshot && yyjson_is_str(yyjson_obj_get(yyjson_doc_get_root(snapshot),"payload")));
        yyjson_doc_free(snapshot);
      }
      f->tool++;
      break;
    default:
      break;
    }
  }
}
static pangu_status execute(void *ctx, pangu_core *c, const pangu_content *call,
                            pangu_tool_sink sink, void *s) {
  (void)c;
  (void)call;
  ((fixture *)ctx)->executed++;
  pangu_content b = {.kind = PANGU_TEXT, .data = SL("pong")};
  pangu_message m = {
      .role = PANGU_TOOL_RESULT, .content = &b, .content_count = 1};
  return sink(s, &m, 1);
}
static pangu_status poll(void *ctx, pangu_core *c) {
  (void)c;
  ((fixture *)ctx)->polls++;
  const char *marker=getenv("PG_TEST_BACKOFF_CANCEL");
  if (marker) {
    FILE *f=fopen(marker,"rb");
    if (f) { fclose(f); return PANGU_CANCELLED; }
  }
  return PANGU_OK;
}
static pangu_status prepare(void *ctx, pangu_core *owner,
                            pangu_request_update_sink sink, void *sink_ctx) {
  (void)owner;
  fixture *f = ctx;
  ++f->prepares;
  pangu_request_update update = {.fields = PANGU_UPDATE_TOOLS};
  if (f->replace && f->prepares == 1) {
    update.tools = f->replacement;
    update.tool_count = 1;
  }
  return sink(sink_ctx, &update);
}
/* Capture the built-in production URL payload and stop before any I/O. */
static pangu_status direct_payload(void *ctx, pangu_core *owner,
                                   const pangu_model_config *model, pangu_slice json,
                                   pangu_payload_sink sink, void *out) {
  (void)owner; (void)model; (void)sink; (void)out;
  int *seen = ctx;
  yyjson_doc *doc = yyjson_read(json.data,json.len,0);
  yyjson_val *root = yyjson_doc_get_root(doc);
  CHECK(root);
  CHECK(!!yyjson_obj_get(root,"temperature") == (*seen == 0));
  CHECK(!!yyjson_obj_get(root,"max_output_tokens") == (*seen == 0));
  yyjson_doc_free(doc);
  ++*seen;
  return PANGU_CANCELLED;
}
static void direct_options(pg_scope *root) {
  pg_lease *service;
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&service) == PG_OK);
  int seen = 0;
  pangu_loop_config loop = {.model_config={.provider=SL("openai"),.id=SL("gpt-4o")},
      .request_events=((const pg_model_service *)pg_lease_table(service))->request_events,
      .has_request_ctx=1,.request_ctx=pg_lease_context(service),.ctx=&seen,
      .on_payload=direct_payload,.request_options_json=SL("{\"temperature\":0.5,\"maxTokens\":128}")};
  pangu_content text = {.kind=PANGU_TEXT,.data=SL("test")};
  pangu_message user = {.role=PANGU_USER,.content=&text,.content_count=1};
  for (int i = 0; i < 2; ++i) {
    pangu_core *core = NULL;
    CHECK(pangu_core_create(NULL,&core) == PANGU_OK);
    loop.api_key = i ? SL("fixture-subscription") : SL("sk-fixture");
    CHECK(pangu_core_run(core,&user,1,&loop) == PANGU_CANCELLED);
    pangu_core_destroy(core);
  }
  CHECK(seen == 2);
  pg_lease_release(service);
}
typedef struct {
  const pg_model_catalog_service *api;
  void *ctx;
  uv_barrier_t *start;
  const pg_model_entry *entry;
  const pg_inference_service *tasks;
  void *task_ctx;
  const pg_inference_entry *task;
} catalog_reader;

static void read_builtin(void *arg) {
  catalog_reader *reader = arg;
  uv_barrier_wait(reader->start);
  const pg_model_entry *m = reader->api->find(reader->ctx,SL("openai"),SL("gpt-4o"));
  CHECK(m && m->max_tokens == 16384 && m->context_window == 128000);
  CHECK(m->model.metadata_json.len && m->model.metadata_json.data[0] == '{');
  reader->entry = m;
  reader->task = reader->tasks->at(reader->task_ctx,0);
  CHECK(reader->task && reader->task->model.metadata_json.len);
}

static void builtin_catalog(void) {
  pg_host *host;
  pg_scope *defaults, *custom;
  pg_lease *lease;
  CHECK(pg_host_create(&host) == PG_OK);
  pg_scope *root = pg_host_root(host);
  CHECK(pg_plugin_install(root,&pg_model_catalog_plugin,NULL,0,&defaults) == PG_OK);
  direct_options(root);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease) == PG_OK);
  const pg_model_catalog_service *api = pg_lease_table(lease);
  void *ctx = pg_lease_context(lease);
  size_t count = api->count(ctx);
  /* Concurrent first access must publish a complete, stable borrowed entry. */
  uv_barrier_t start;
  uv_thread_t threads[4];
  catalog_reader readers[4];
  pg_lease *tasks;
  CHECK(pg_service_acquire(root,PG_NAME(PG_INFERENCE_SERVICE),1,&tasks)==PG_OK);
  const pg_inference_service *inference=pg_lease_table(tasks);
  void *task_ctx=pg_lease_context(tasks);
  CHECK(uv_barrier_init(&start,4) == 0);
  for (size_t i = 0; i < 4; ++i) {
    readers[i] = (catalog_reader){api,ctx,&start,NULL,inference,task_ctx,NULL};
    CHECK(uv_thread_create(&threads[i],read_builtin,&readers[i]) == 0);
  }
  for (size_t i = 0; i < 4; ++i) {
    CHECK(uv_thread_join(&threads[i]) == 0);
    CHECK(readers[i].entry == readers[0].entry);
    CHECK(readers[i].task == readers[0].task);
  }
  uv_barrier_destroy(&start);
  size_t n=inference->count(task_ctx);
  CHECK(n && !inference->at(task_ctx,n));
  for (size_t i=0;i<n;i++) {
    const pg_inference_entry *e=inference->at(task_ctx,i);
    CHECK(e && e->model.id.len && e->model.provider.len && e->model.api.len);
    yyjson_doc *doc=yyjson_read(e->model.metadata_json.data,e->model.metadata_json.len,0);
    CHECK(doc);
    yyjson_val *obj=yyjson_doc_get_root(doc);
    CHECK(yyjson_equals_strn(yyjson_obj_get(obj,"id"),e->model.id.data,e->model.id.len));
    CHECK(yyjson_equals_strn(yyjson_obj_get(obj,"provider"),e->model.provider.data,e->model.provider.len));
    CHECK(yyjson_equals_strn(yyjson_obj_get(obj,"api"),e->model.api.data,e->model.api.len));
    yyjson_doc_free(doc);
  }
  pg_lease_release(tasks);
  CHECK(count > 0);
  for (size_t i = 0; i < count; ++i) {
    const pg_model_entry *m = api->at(ctx,i);
    CHECK(m && m->model.provider.len && m->model.id.len && m->model.api.len);
    CHECK(api->find(ctx,m->model.provider,m->model.id) == m);
    yyjson_doc *metadata = yyjson_read(m->model.metadata_json.data,m->model.metadata_json.len,0);
    CHECK(metadata && yyjson_obj_get(yyjson_doc_get_root(metadata),"cost"));
    yyjson_doc_free(metadata);
  }
  const pg_model_entry *m = api->find(ctx,SL("openai"),SL("gpt-4o"));
  CHECK(m && m->images && m->max_tokens == 16384 && m->context_window == 128000);
  pg_lease_release(lease);
  pg_catalog_config config = {.json=SL("{\"providers\":{\"openai\":{\"apiKey\":\"fixture\","
      "\"baseUrl\":\"http://127.0.0.1:9/v1\",\"modelOverrides\":{\"gpt-4o\":{\"maxTokens\":32,"
      "\"inputLimits\":{\"images\":{\"resize\":{\"maxWidth\":128}}},\"cost\":{\"input\":4}}},"
      "\"models\":[{\"id\":\"custom\"},{\"id\":\"gpt-4\",\"name\":\"replacement\"}]}}}")};
  CHECK(pg_plugin_install(root,&pg_model_catalog_plugin,&config,sizeof(config),&custom) == PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease) == PG_OK);
  api = pg_lease_table(lease);
  ctx = pg_lease_context(lease);
  CHECK(api->count(ctx) == count+1);
  m = api->find(ctx,SL("openai"),SL("custom"));
  CHECK(m && m->max_tokens == 16384 && m->context_window == 128000 &&
        !strcmp(m->model.api.data,"openai-responses"));
  m = api->find(ctx,SL("openai"),SL("gpt-4"));
  CHECK(m && !strcmp(m->name.data,"replacement"));
  m = api->find(ctx,SL("openai"),SL("gpt-4o"));
  CHECK(m && m->max_tokens == 32 && !strstr(m->model.metadata_json.data,"fixture"));
  yyjson_doc *doc = yyjson_read(m->model.metadata_json.data,m->model.metadata_json.len,0);
  yyjson_val *meta = yyjson_doc_get_root(doc);
  yyjson_val *cost = yyjson_obj_get(meta,"cost");
  CHECK(yyjson_get_num(yyjson_obj_get(cost,"input")) == 4 &&
        yyjson_get_num(yyjson_obj_get(cost,"output")) == 10);
  yyjson_val *resize = yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(meta,"inputLimits"),"images"),"resize");
  CHECK(yyjson_get_uint(yyjson_obj_get(resize,"maxWidth")) == 128 &&
        yyjson_get_uint(yyjson_obj_get(resize,"maxHeight")) == 2000);
  yyjson_doc_free(doc);
  pg_lease_release(lease);
  pg_scope_dispose(custom);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease) == PG_OK);
  api = pg_lease_table(lease);
  ctx = pg_lease_context(lease);
  CHECK(api->count(ctx) == count && !api->find(ctx,SL("openai"),SL("custom")));
  CHECK(api->find(ctx,SL("openai"),SL("gpt-4o"))->max_tokens == 16384);
  pg_lease_release(lease);
  pg_host_destroy(host);
}
static void catalog_run(const char *json) {
  builtin_catalog();
  pg_host *host;
  pg_scope *scope;
  pg_lease *models, *service;
  CHECK(pg_host_create(&host) == PG_OK);
  pg_scope *root = pg_host_root(host);
  pg_catalog_config cfg = {.json={json,strlen(json)},.timeout_ms=3000};
  CHECK(pg_plugin_install(root,&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope) == PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&models) == PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&service) == PG_OK);
  const pg_model_catalog_service *api = pg_lease_table(models);
  void *ctx = pg_lease_context(models);
  CHECK(api->count(ctx) > 2 && !api->at(ctx,api->count(ctx)));
  CHECK(!api->find(ctx,SL("missing"),SL("shared")));
  pg_scope *bad = NULL;
  cfg.json = SL("{\"providers\":{\"bad\":{\"api\":\"openai-completions\","
                "\"baseUrl\":\"file:///tmp/\",\"models\":[{\"id\":\"a\"}]}}}");
  CHECK(pg_plugin_install(root,&pg_model_catalog_plugin,&cfg,sizeof(cfg),&bad) == PG_INVALID);
  for (int i = 0; i < 2; ++i) {
    const pg_model_entry *entry = api->find(ctx,i ? SL("local") : SL("deepseek"),SL("shared"));
    CHECK(entry && entry->images == i);
    CHECK(entry->context_window == 8192 && entry->max_tokens == 512);
    pangu_loop_config loop = {
        .model_config=entry->model,
        .request_events=((const pg_model_service *)pg_lease_table(service))->request_events,
        .has_request_ctx=1,.request_ctx=pg_lease_context(service)};
    if (i) loop.api_key = SL("override");
    pangu_content parts[] = {
      {.kind=PANGU_TEXT,.data=SL("before")},
      {.kind=PANGU_IMAGE,.mime_type=SL("image/png"),.data=SL("AQID")},
      {.kind=PANGU_TEXT,.data=SL("after")}};
    pangu_message user = {.role=PANGU_USER,.content=parts,.content_count=3};
    pangu_core *core;
    CHECK(pangu_core_create(NULL,&core) == PANGU_OK);
    CHECK(pangu_core_run(core,&user,1,&loop) == PANGU_OK);
    const pangu_message *reply = pangu_core_message_at(core,pangu_core_message_count(core)-1);
    CHECK(reply && reply->stop_reason == PANGU_STOP && reply->usage.total == 12);
    CHECK(reply->usage.input == 7 && reply->usage.cache_read == 3);
    double expected = (i ? 21.0 : 12.0) / 1e6;
    CHECK(reply->usage.total_cost > expected-1e-12 && reply->usage.total_cost < expected+1e-12);
    pangu_core_destroy(core);
  }
  pg_lease_release(service);
  pg_lease_release(models);
  pg_scope_dispose(scope);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&models) == PG_NOT_FOUND);
  pg_host_destroy(host);
  curl_global_cleanup();
}

static void copilot_urls(void) {
  pangu_slice base=SL("https://api.individual.githubcopilot.com");
  pangu_slice raw=SL("{\"enterpriseUrl\":\"https://enterprise.example/org\","
                     "\"availableModelIds\":[\"allowed\"]}");
  yyjson_doc *doc=yyjson_read(raw.data,raw.len,0);
  CHECK(doc && pg_copilot_allowed(doc,SL("allowed")) && !pg_copilot_allowed(doc,SL("other")));
  buffer url={0};
  CHECK(pg_copilot_base(&url,doc,SL("opaque"),base)==PG_OK);
  CHECK(!strcmp(url.data,"https://copilot-api.enterprise.example"));
  url.len=0;
  CHECK(pg_copilot_base(&url,doc,SL("tid=test;proxy-ep=proxy.business.githubcopilot.com;exp=0"),base)==PG_OK);
  CHECK(!strcmp(url.data,"https://api.business.githubcopilot.com"));
  url.len=0;
  CHECK(pg_copilot_base(&url,doc,SL("proxy-ep=proxy.bad.example/path"),base)==PG_INVALID);
  CHECK(!url.len);
  CHECK(pg_copilot_base(&url,NULL,SL("proxy-ep=proxy.unused.example"),base)==PG_OK);
  CHECK(!strcmp(url.data,base.data));
  free(url.data);
  yyjson_doc_free(doc);
}
static void azure_urls(void) {
  static const struct { const char *options, *expected; } cases[]={
    {"{\"azureResourceName\":\"demo\"}","https://demo.openai.azure.com/openai/v1/responses?api-version=v1"},
    {"{\"azureBaseUrl\":\"https://demo.cognitiveservices.azure.com/openai?old=1\"}",
     "https://demo.cognitiveservices.azure.com/openai/v1/responses?api-version=v1"},
    {"{\"azureBaseUrl\":\"https://a.services.ai.azure.com/openai/v1/responses/\"}",
     "https://a.services.ai.azure.com/openai/v1/responses?api-version=v1"},
    {"{\"azureBaseUrl\":\"https://proxy.example/v1?custom=true\",\"azureApiVersion\":\"preview\"}",
     "https://proxy.example/v1/responses?custom=true&api-version=preview"},
    {"{\"azureBaseUrl\":\"file:///tmp\"}",NULL},
    {"{\"azureResourceName\":\"bad/host\"}",NULL}
  };
  for (size_t i=0; i<sizeof(cases)/sizeof(*cases); ++i) {
    buffer url={0};
    pangu_slice error;
    const char *v=cases[i].options;
    pangu_status st=pg_azure_endpoint(&url,(pangu_slice){0},(pangu_slice){v,strlen(v)},1,&error);
    if (cases[i].expected) CHECK(st==PANGU_OK && !strcmp(url.data,cases[i].expected));
    else CHECK(st==PANGU_MODEL_ERROR && error.len && !url.len);
    free(url.data);
  }
}
static pangu_status cancel_ws(void *ctx,pangu_core *owner,const pangu_model_config *model,pangu_slice raw) {
  (void)ctx; (void)model; (void)raw;
  pangu_core_cancel(owner);
  return PANGU_CANCELLED;
}
static void protocol_run(const char *json, fixture *f, pangu_tool *tool, const char *mode) {
  pg_host *host;
  pg_scope *scope;
  pg_lease *lease;
  CHECK(pg_host_create(&host) == PG_OK);
  pg_catalog_config cfg = {.json={json,strlen(json)},.timeout_ms=4000};
  CHECK(pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope) == PG_OK);
  CHECK(pg_service_acquire(pg_host_root(host),PG_NAME(PG_MODEL_SERVICE),1,&lease) == PG_OK);
  pangu_loop_config loop = {
      .model_config={.provider=SL("anthropic"),.id=SL("test")},
      .request_events=((const pg_model_service *)pg_lease_table(lease))->request_events,
      .has_request_ctx=1,.request_ctx=pg_lease_context(lease),
      .tools=tool,.tool_count=1,.ctx=f,.event=event,
      .thinking_level=PANGU_THINKING_HIGH,
      .request_options_json=SL("{\"thinkingBudgetTokens\":1536,\"temperature\":0.2}")};
  if (!strcmp(mode,"copilot")) {
    copilot_urls();
    loop.model_config.provider=SL("github-copilot");
  }
  if (!strncmp(mode,"gemini",6)) loop.model_config.provider = SL("google");
  if (!strncmp(mode,"mistral",7)) {
    loop.model_config.provider = SL("mistral");
    loop.request_options_json = SL("{\"sessionId\":\"fixture-1\",\"maxTokens\":123,\"timeoutMs\":400}");
  }
  if (!strncmp(mode,"codex",5)) {
    loop.model_config.provider=SL("openai-codex");
    loop.request_options_json=SL("{\"maxTokens\":12,\"sessionId\":\"012345678901234567890123456789012345678901234567890123456789abcde\","
                                 "\"serviceTier\":\"priority\",\"toolChoice\":\"required\",\"transport\":\"sse\",\"maxRetries\":1,\"maxRetryDelayMs\":50}");
    if (!strcmp(mode,"codex-timeout")) loop.request_options_json=SL("{\"timeoutMs\":50}");
    if (!strcmp(mode,"codex-none"))
      loop.request_options_json=SL("{\"sessionId\":\"unused\",\"cacheRetention\":\"none\",\"serviceTier\":\"flex\"}");
  }
  int responses = !strncmp(mode,"responses",9);
  if (responses) {
    if (strstr(mode,"grammar")) {
      tool->sampling.kind=PANGU_SAMPLING_GRAMMAR;
      tool->sampling.openai_regex=SL("[a-z]+");
      if (!strstr(mode,"regex")) tool->sampling.openai_lark=SL("start: /[a-z]+/");
    }
    if (!strcmp(mode,"responses-grammar-chat")) {
      f->custom_chat=1;
      tool->schema_json=SL("{\"type\":\"object\",\"properties\":{\"payload\":{\"type\":\"string\"}},\"required\":[\"payload\"]}");
    }
    if (strstr(mode,"prefer")) {
      tool->sampling.kind=PANGU_SAMPLING_JSON_SCHEMA_PREFER;
      if (strstr(mode,"union"))
        tool->schema_json=SL("{\"type\":\"object\",\"properties\":{\"x\":{\"anyOf\":[{\"type\":[\"array\",\"null\"]},{\"type\":\"string\"}]}}}");
      else tool->schema_json=SL("{\"type\":\"object\",\"additionalProperties\":true}");
    }
    if (strstr(mode,"require")) tool->sampling.kind=PANGU_SAMPLING_JSON_SCHEMA_REQUIRE;
    loop.model_config.provider = SL("openai");
    loop.request_options_json = SL("{\"maxTokens\":12,\"reasoningSummary\":\"auto\"}");
  }
  if (!strncmp(mode,"azure",5)) {
    loop.model_config.provider=SL("azure");
    loop.model_config.id=SL("gpt-5");
    if (!strcmp(mode,"azure-missing")) azure_urls();
    tool->has_constrained_sampling=tool->constrained_sampling=1;
    loop.request_options_json=SL("{\"maxTokens\":12,\"azureDeploymentName\":\"explicit\","
        "\"azureApiVersion\":\"override\",\"sessionId\":\"012345678901234567890123456789012345678901234567890123456789abcde\"}");
    if (!strcmp(mode,"azure-unicode"))
      loop.request_options_json=SL("{\"maxTokens\":12,\"azureDeploymentName\":\"explicit\","
          "\"azureApiVersion\":\"override\",\"sessionId\":\"中aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa😀尾\"}");
  }
  pangu_content parts[] = {{.kind=PANGU_TEXT,.data=SL("hello")},
      {.kind=PANGU_IMAGE,.mime_type=SL("image/png"),.data=SL("AQID")}};
  pangu_message user = {.role=PANGU_USER,.content=parts,.content_count=2};
  if (!strncmp(mode,"br-",3)) {
    if (!strcmp(mode,"br-retry")) tool->has_constrained_sampling=tool->constrained_sampling=1;
    loop.model_config.provider=SL("amazon-bedrock");
    loop.model_config.id=SL("anthropic.claude-sonnet-4-6");
    loop.request_options_json=SL("{\"region\":\"eu-west-1\",\"cacheRetention\":\"long\","
                                 "\"maxTokens\":1234,\"toolChoice\":\"any\",\"headers\":{\"X-Test\":\"ok\",\"Authorization\":\"ignored\",\"x-Amz-Date\":\"ignored\"}}");
  }
  if (!strncmp(mode,"pi-",3)) {
    loop.model_config.provider=SL("radius");
    loop.model_config.id=SL("balanced");
    loop.request_options_json=SL("{\"debug\":true,\"sessionId\":\"demo\",\"toolChoice\":\"auto\",\"internal\":1}");
  }
  if (!strcmp(mode,"azure-chat")) {
    loop.model_config.id=SL("deepseek-v4-pro");
    loop.thinking_level=PANGU_THINKING_MAX;
    user.content_count=1;
  }
  pangu_core *core;
  CHECK(pangu_core_create(NULL,&core) == PANGU_OK);
  if (!strncmp(mode,"codex-ws-",9)) {
    const char *scenario=mode+9;
    const char *const *protocol=curl_version_info(CURLVERSION_NOW)->protocols;
    while (*protocol && strcmp(*protocol,"ws")) protocol++;
    if (*protocol) puts("ws");
    else puts("sse");
    loop.request_options_json=SL("{\"transport\":\"auto\",\"sessionId\":\"ws-test\",\"timeoutMs\":1500}");
    if (!strcmp(scenario,"plain"))
      loop.request_options_json=SL("{\"transport\":\"websocket\",\"sessionId\":\"ws-test\"}");
    if (!strcmp(scenario,"private"))
      loop.request_options_json=SL("{\"transport\":\"auto\",\"sessionId\":\"ws-test\",\"cacheRetention\":\"none\"}");
    user.content_count=1;
    loop.tools=NULL;
    loop.tool_count=0;
    loop.event=NULL;
    pangu_status expected=*protocol && (!strcmp(scenario,"broken") || !strcmp(scenario,"denied"))
        ? PANGU_MODEL_ERROR : PANGU_OK;
    if (*protocol && !strcmp(scenario,"cancel")) {
      loop.on_provider_event=cancel_ws;
      expected=PANGU_CANCELLED;
    }
    CHECK(pangu_core_run(core,&user,1,&loop)==expected);
    if (*protocol && (!strcmp(scenario,"broken") || !strcmp(scenario,"fallback"))) {
      pangu_slice raw=pangu_core_message_at(core,1)->diagnostics_json;
      yyjson_doc *doc=yyjson_read(raw.data,raw.len,0);
      yyjson_val *details=yyjson_obj_get(yyjson_arr_get(yyjson_doc_get_root(doc),0),"details");
      CHECK(details && yyjson_get_uint(yyjson_obj_get(details,"requestBytes")));
      CHECK(yyjson_is_true(yyjson_obj_get(details,"eventsEmitted"))==!strcmp(scenario,"broken"));
      CHECK(yyjson_equals_str(yyjson_obj_get(details,"fallbackTransport"),"sse")==!strcmp(scenario,"fallback"));
      yyjson_doc_free(doc);
    }
    if (!expected) {
      CHECK(pangu_core_message_at(core,1)->response_id.len);
      pg_lease *sessions=NULL;
      CHECK(!pg_service_acquire(pg_host_root(host),PG_NAME(PG_MODEL_SESSIONS_SERVICE),1,&sessions));
      const pg_model_sessions_service *cleanup=pg_lease_table(sessions);
      CHECK(!cleanup->close(pg_lease_context(sessions),!strcmp(scenario,"close") ? SL("ws-test") : SL("unrelated")));
      pg_lease_release(sessions);
      if (!strcmp(scenario,"changed"))
        loop.request_options_json=SL("{\"transport\":\"auto\",\"sessionId\":\"ws-test\",\"serviceTier\":\"flex\"}");
      if (!strcmp(scenario,"session"))
        loop.request_options_json=SL("{\"transport\":\"auto\",\"sessionId\":\"second\"}");
      CHECK(!pangu_core_run(core,&user,1,&loop));
      CHECK(pangu_core_message_at(core,3)->content_count==1);
    }
    pangu_core_destroy(core);
    pg_lease_release(lease);
    pg_host_destroy(host);
    return;
  }
  if (!strcmp(mode,"responses"))
    loop.request_options_json=SL("{\"maxTokens\":12,\"reasoningSummary\":\"auto\",\"maxRetries\":1}");
  if (!strcmp(mode,"gemini") || !strcmp(mode,"anthropic"))
    loop.request_options_json=SL("{\"thinkingBudgetTokens\":1536,\"temperature\":0.2,\"maxRetries\":1}");
  f->cancel = !strcmp(mode,"br-cancel") || !strcmp(mode,"pi-cancel") || !strcmp(mode,"anthropic-cancel") || !strcmp(mode,"codex-cancel");
  pangu_status status = pangu_core_run(core,&user,1,&loop);
  const pangu_message *last = pangu_core_message_at(core,pangu_core_message_count(core)-1);
  if (!strcmp(mode,"br-ok") || !strcmp(mode,"br-retry") || !strcmp(mode,"br-sign") || !strcmp(mode,"br-bulk")) {
    CHECK(status==PANGU_OK && f->executed==1 && f->tool==2 && f->thinking==1);
    CHECK(last && last->stop_reason==PANGU_STOP && last->raw_stop_reason.len==8);
    CHECK(last->usage.input==5 && last->usage.cache_write==3 && last->usage.cache_write_1h==2);
    CHECK(last->usage.total==9 && last->content_count==1 && last->content[0].data.len==5);
  } else if (!strcmp(mode,"br-length")) {
    CHECK(last && last->stop_reason==PANGU_LENGTH && last->raw_stop_reason.len==29);
  } else if (!strcmp(mode,"br-cancel")) {
    CHECK(status==PANGU_CANCELLED);
  } else if (!strncmp(mode,"br-",3)) {
    CHECK(status==PANGU_MODEL_ERROR && !f->executed);
    CHECK(last && last->diagnostics_json.len && last->error.len);
    yyjson_doc *diagnostics=yyjson_read(last->diagnostics_json.data,last->diagnostics_json.len,0);
    yyjson_val *item=yyjson_arr_get_first(yyjson_doc_get_root(diagnostics));
    yyjson_val *details=yyjson_obj_get(item,"details");
    CHECK(yyjson_get_uint(yyjson_obj_get(item,"timestamp"))>0);
    yyjson_val *code=yyjson_obj_get(details,"errorCode");
    if (!strcmp(mode,"br-secret")) {
      CHECK(yyjson_obj_size(details)==1 && !contains(last->error,"fixture"));
    } else CHECK(yyjson_equals_str(yyjson_obj_get(details,"requestId"),"req-test"));
    if (!strcmp(mode,"br-http") || !strcmp(mode,"br-retention")) {
      CHECK(yyjson_get_uint(yyjson_obj_get(details,"status"))==400 && yyjson_equals_str(code,"ValidationException"));
      CHECK(last->error.len>=18 && !memcmp(last->error.data,"Validation error: ",18));
      if (!strcmp(mode,"br-retention")) CHECK(contains(last->error,"data-retention.html"));
    } else if (!strcmp(mode,"br-modeled")) {
      CHECK(yyjson_obj_size(details)==1 && last->error.len==28 && !memcmp(last->error.data,"Throttling error: Slow down.",28));
    } else if (!strcmp(mode,"br-unmodeled")) {
      CHECK(yyjson_obj_size(details)==2 && yyjson_equals_str(code,"ModelStreamErrorException"));
      CHECK(last->error.len==32 && !memcmp(last->error.data,"Model stream error: Interrupted.",32));
    }
    yyjson_doc_free(diagnostics);
    if (!strcmp(mode,"br-stop")) CHECK(last->raw_stop_reason.len==16 &&
        last->error.len==strlen("Provider stopped with: content_filtered"));
  } else if (!strcmp(mode,"pi-ok")) {
    CHECK(status==PANGU_OK && f->executed==1 && f->tool==1 && f->thinking==1);
    CHECK(last && last->content_count==1 && last->content[0].data.len==5);
    CHECK(last->response_id.len==3 && last->response_model.len==6 && last->diagnostics_json.len);
    CHECK(last->usage.total_cost==0.75 && last->usage.input==5 && last->provider_thinking_level.len==4);
  } else if (!strcmp(mode,"pi-cancel")) {
    CHECK(status==PANGU_CANCELLED);
  } else if (!strncmp(mode,"pi-",3)) {
    CHECK(status==PANGU_MODEL_ERROR && last && last->stop_reason==PANGU_ERROR);
    if (!strcmp(mode,"pi-http")) CHECK(last->diagnostics_json.len &&
        last->error.len==strlen("HTTP 401: Token expired (unauthorized)"));
    if (!strcmp(mode,"pi-secret")) CHECK(last->diagnostics_json.len &&
        last->error.len==strlen("Chat request failed (HTTP 401)"));
    if (!strcmp(mode,"pi-error")) CHECK(last->error.len==6 && last->usage.input==5);
  } else if (!strcmp(mode,"mistral")) {
    CHECK(status==PANGU_OK && f->executed==2 && f->tool==3 && f->thinking==2);
    CHECK(last && last->stop_reason==PANGU_STOP && last->content_count==3);
    CHECK(last->content[0].kind==PANGU_TEXT && last->content[1].kind==PANGU_THINKING &&
          last->content[2].kind==PANGU_TEXT);
    CHECK(last->usage.cache_read==3 && last->usage.input==7 && last->usage.total==12);
  } else if (!strcmp(mode,"mistral-error")) {
    CHECK(status==PANGU_MODEL_ERROR && last && last->raw_stop_reason.len==5);
    CHECK(last->error.len==strlen("Provider stopped with: error (server error)"));
  } else if (!strcmp(mode,"mistral-length")) {
    CHECK(last && last->stop_reason==PANGU_LENGTH && last->raw_stop_reason.len==12);
  } else if (!strcmp(mode,"gemini")) {
    CHECK(status == PANGU_OK && f->executed == 1 && f->thinking == 1);
    CHECK(last && last->stop_reason == PANGU_STOP && last->content_count == 1);
    CHECK(last->content[0].data.len == 6 && last->content[0].signature.len == 4);
    CHECK(last->usage.input == 7 && last->usage.cache_read == 3 && last->usage.output == 5);
    CHECK(last->usage.has_reasoning && last->usage.reasoning == 2 && last->usage.total == 15);
  } else if (!strcmp(mode,"codex") || !strcmp(mode,"codex-none")) {
    CHECK(status==PANGU_OK && f->executed==2 && f->thinking==1);
    CHECK(last && last->stop_reason==PANGU_STOP && last->has_end_turn && last->end_turn);
    double expected=!strcmp(mode,"codex") ? 0.000014 : 0.0000035;
    CHECK(last->usage.input_cost>expected-1e-10 && last->usage.input_cost<expected+1e-10);
  } else if (!strcmp(mode,"azure-chat")) {
    CHECK(status==PANGU_OK && f->executed==1 && f->thinking==1);
    CHECK(last && last->stop_reason==PANGU_STOP && last->model.len==15);
  } else if (!strcmp(mode,"azure-missing")) {
    CHECK(status==PANGU_MODEL_ERROR && last && last->stop_reason==PANGU_ERROR);
    CHECK(last->error.len==strlen("Azure OpenAI base URL is required"));
  } else if (f->custom_chat) {
    CHECK(status==PANGU_OK && f->executed==1 && f->tool==3);
    yyjson_doc *args=yyjson_read(f->fragments,f->fragment_len,0);
    CHECK(args && yyjson_equals_str(yyjson_obj_get(yyjson_doc_get_root(args),"payload"),"a\"b\n文"));
    yyjson_doc_free(args);
  } else if (!strcmp(mode,"responses-require-disabled") || !strcmp(mode,"responses-grammar-conflict")) {
    CHECK(status!=PANGU_OK && !f->executed);
  } else if (!strcmp(mode,"responses") || (responses && (strstr(mode,"grammar") ||
             strstr(mode,"prefer") || strstr(mode,"require"))) || !strcmp(mode,"azure") || !strcmp(mode,"azure-compat") || !strcmp(mode,"azure-unicode")) {
    if (!strcmp(mode,"azure")) CHECK(last && last->model.len==5 && !memcmp(last->model.data,"gpt-5",5));
    CHECK(status == PANGU_OK && f->executed == 2 && f->thinking == 1);
    CHECK(f->tool==(strstr(mode,"grammar") && !strstr(mode,"disabled") ? 4 : 2));
    CHECK(last && last->stop_reason == PANGU_STOP && last->content_count == 1);
    CHECK(last->usage.input == 7 && last->usage.cache_write == 2 && last->usage.cache_read == 1);
    CHECK(last->usage.has_reasoning && last->usage.reasoning == 2 && last->usage.total == 14);
    CHECK(last->response_id.len == 6 && last->content[0].signature.len > 0);
  } else if (!strcmp(mode,"responses-length") || !strcmp(mode,"codex-length")) {
    CHECK(last && last->stop_reason == PANGU_LENGTH && f->executed == 0);
  } else if (!strcmp(mode,"anthropic") || !strcmp(mode,"copilot")) {
    CHECK(status == PANGU_OK && f->executed == 1 && f->thinking == 1 && f->tool == 2);
    CHECK(last && last->stop_reason == PANGU_STOP && last->content_count == 2);
    CHECK(last->usage.total == 20 && last->usage.has_cache_write_1h && last->usage.cache_write_1h == 3);
    CHECK(last->usage.has_reasoning && last->usage.reasoning == 1);
    CHECK(last->usage.total_cost > 0.00003099 && last->usage.total_cost < 0.00003101);
    CHECK(last->response_id.len == 4 && last->response_model.len == 6);
  } else {
    CHECK(!f->executed);
    CHECK(status == (f->cancel ? PANGU_CANCELLED : PANGU_MODEL_ERROR));
  }
  pangu_core_destroy(core);
  pg_lease_release(lease);
  pg_host_destroy(host);
  curl_global_cleanup();
}

#ifdef PANGU_TEST_IMAGES
static void image_run(const char *json, const char *dir) {
  pg_host *host;
  pg_scope *scope;
  pg_lease *files,*service;
  CHECK(pg_host_create(&host) == PG_OK);
  pg_scope *root = pg_host_root(host);
  pg_file_tools_config tools = {.environment=pg_local_file_environment(dir),
                                .validate=pg_schema_validate};
  CHECK(pg_plugin_install(root,&pg_file_tools_plugin,&tools,sizeof(tools),&scope) == PG_OK);
  pg_catalog_config cfg = {.json={json,strlen(json)},.timeout_ms=4000};
  CHECK(pg_plugin_install(root,&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope) == PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_MODEL_SERVICE),1,&service) == PG_OK);
  CHECK(pg_service_acquire(root,PG_NAME(PG_TOOLS_SERVICE),1,&files) == PG_OK);
  const pg_tools_service *api = pg_lease_table(files);
  pangu_loop_config loop = {
    .model_config={.provider=SL("deepseek"),.id=SL("deepseek-flash")},
    .request_events=((const pg_model_service *)pg_lease_table(service))->request_events,
    .has_request_ctx=1,.request_ctx=pg_lease_context(service),
    .tools=api->tools,.tool_count=api->count};
  pangu_content text = {.kind=PANGU_TEXT,.data=SL("inspect")};
  pangu_message prompt = {.role=PANGU_USER,.content=&text,.content_count=1};
  pangu_core *core;
  CHECK(pangu_core_create(NULL,&core) == PANGU_OK);
  CHECK(pangu_core_run(core,&prompt,1,&loop) == PANGU_OK);
  pangu_core_destroy(core);
  pg_lease_release(files);
  pg_lease_release(service);
  pg_host_destroy(host);
  curl_global_cleanup();
}
#endif

static void proxy_routes(void) {
  const char rules[]="{\"HTTPS_PROXY\":\"proxy.example:8080\","
    "\"NO_PROXY\":\"example.com, .wildcard.org *.star.net, ::1, [2001:db8::1]:443, 127.0.0.1:8080\"}";
  yyjson_doc *doc=yyjson_read(rules,sizeof(rules)-1,0);
  CHECK(doc);
  const char *targets[]={"https://API.example.com","https://wildcard.org","https://api.star.net",
    "https://[::1]","https://[2001:db8::1]","https://127.0.0.1:8080",
    "https://badexample.com","https://[2001:db8::1]:444","https://127.0.0.1:8081"};
  for (size_t i=0;i<sizeof(targets)/sizeof(*targets);i++) {
    buffer proxy={0};
    CHECK(pg_proxy_url(targets[i],yyjson_doc_get_root(doc),&proxy)==PANGU_OK);
    CHECK(i<6 ? !proxy.len : proxy.len && !strcmp(proxy.data,"https://proxy.example:8080"));
    free(proxy.data);
  }
  yyjson_doc_free(doc);
  const char invalid[]="{\"https_proxy\":\"socks5://proxy.example:1080\",\"NO_PROXY\":\"example.com\"}";
  doc=yyjson_read(invalid,sizeof(invalid)-1,0);
  buffer proxy={0};
  CHECK(doc && pg_proxy_url("https://example.net",yyjson_doc_get_root(doc),&proxy)==PANGU_INVALID);
  free(proxy.data);
  yyjson_doc_free(doc);
}
static void vertex_urls(void) {
  static const struct { const char *location, *expected; } cases[]={
    {NULL,"https://aiplatform.googleapis.com/v1"},
    {"global","https://aiplatform.googleapis.com/v1/projects/demo/locations/global"},
    {"eu","https://aiplatform.eu.rep.googleapis.com/v1/projects/demo/locations/eu"},
    {"us-central1","https://us-central1-aiplatform.googleapis.com/v1/projects/demo/locations/us-central1"}
  };
  for (size_t i=0; i<sizeof(cases)/sizeof(*cases); ++i) {
    buffer url={0};
    CHECK(pg_vertex_url(&url,SL("https://{location}-aiplatform.googleapis.com"),"flash",
                        cases[i].location!=NULL,"demo",cases[i].location)==PANGU_OK);
    size_t n=strlen(cases[i].expected);
    CHECK(!strncmp(url.data,cases[i].expected,n) &&
          !strcmp(url.data+n,"/publishers/google/models/flash:streamGenerateContent?alt=sse"));
    free(url.data);
  }
}

static pangu_status inference_payload(void *ctx,pangu_slice raw,pangu_slice *replacement) {
  int *phase=ctx;
  CHECK(!*phase && raw.len && strstr(raw.data,"\"state\":\"before\""));
  *phase=1;
  *replacement=SL("{\"model\":\"jev-latest\",\"state\":\"after\",\"questions\":{}}");
  return PANGU_OK;
}
static pangu_status inference_response(void *ctx,long status,pangu_slice headers) {
  int *phase=ctx;
  CHECK(*phase==1 && status==200 && headers.len && strstr(headers.data,"application/json"));
  *phase=2;
  return PANGU_OK;
}
static void inference_hooks(const char *config) {
  pg_host *host;
  pg_scope *scope;
  pg_lease *lease;
  CHECK(pg_host_create(&host)==PG_OK);
  pg_catalog_config cfg={.json={config,strlen(config)}};
  CHECK(pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope)==PG_OK);
  CHECK(pg_service_acquire(pg_host_root(host),PG_NAME(PG_INFERENCE_SERVICE),1,&lease)==PG_OK);
  const pg_inference_service *api=pg_lease_table(lease);
  void *context=pg_lease_context(lease);
  CHECK(!api->at(context,api->count(context)));
  int phase=0;
  pg_inference_request q={.kind=PG_CLASSIFIER,.provider=SL("typesafe"),.id=SL("jev-latest"),
      .api_key=SL("fixture"),.context_json=SL("{\"state\":\"before\",\"questions\":{}}"),
      .ctx=&phase,.payload=inference_payload,.response=inference_response};
  pangu_slice out;
  CHECK(api->run(context,&q,&out)==PANGU_OK && phase==2 && out.len);
  api->release(out);
  q.kind=PG_IMAGE_GENERATION;
  CHECK(api->run(context,&q,&out)==PANGU_INVALID && !out.data);
  pg_lease_release(lease);
  pg_host_destroy(host);
}

/* Exercise the compiled catalog, not a synthetic redefinition of each API. */
static void matrix(const char *json) {
  pg_host *host;
  pg_scope *scope;
  pg_lease *catalog,*service;
  CHECK(pg_host_create(&host)==PG_OK);
  pg_catalog_config cfg={.json={json,strlen(json)},.timeout_ms=3000};
  CHECK(pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope)==PG_OK);
  CHECK(pg_service_acquire(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&catalog)==PG_OK);
  CHECK(pg_service_acquire(scope,PG_NAME(PG_MODEL_SERVICE),1,&service)==PG_OK);
  const pg_model_catalog_service *api=pg_lease_table(catalog);
  yyjson_doc *doc=yyjson_read(json,strlen(json),0);
  yyjson_val *models=yyjson_obj_get(yyjson_doc_get_root(doc),"cases"),*row;
  CHECK(yyjson_arr_size(models)>0);
  size_t i,n;
  yyjson_arr_foreach(models,i,n,row) {
    const char *name=yyjson_get_str(yyjson_arr_get(row,0)), *id=yyjson_get_str(yyjson_arr_get(row,1));
    const pg_model_entry *e=api->find(pg_lease_context(catalog),(pangu_slice){name,strlen(name)},
                                     (pangu_slice){id,strlen(id)});
    CHECK(e && yyjson_equals_str(yyjson_arr_get(row,2),e->model.api.data));
    pangu_loop_config loop={.model_config=e->model,.api_key=SL("fixture"),
        .request_events=((const pg_model_service *)pg_lease_table(service))->request_events,
        .has_request_ctx=1,.request_ctx=pg_lease_context(service),
        .identity={.fields=PANGU_IDENTITY_ATTRIBUTION|PANGU_IDENTITY_USER_AGENT,
                   .user_agent=PANGU_USER_AGENT_SHORT,.attribution_enabled=1,
                   .name=SL("sample"),.url=SL("https://example.org")},
        .request_options_json=SL("{\"sessionId\":\"batch-1\",\"headers\":{\"X-Verify\":\"request\"}}")};
    pangu_core *core;
    CHECK(pangu_core_create(NULL,&core)==PANGU_OK);
    pangu_content part={.kind=PANGU_TEXT,.data=SL("hello")};
    pangu_message user={.role=PANGU_USER,.content=&part,.content_count=1};
    pangu_status st=pangu_core_run(core,&user,1,&loop);
    if (st) fprintf(stderr,"catalog route failed: %s/%s\n",name,id);
    CHECK(st==PANGU_OK);
    const pangu_message *reply=pangu_core_message_at(core,pangu_core_message_count(core)-1);
    CHECK(reply && reply->stop_reason==PANGU_STOP && reply->content_count &&
          reply->content[0].data.len==2 && !memcmp(reply->content[0].data.data,"ok",2));
    pangu_core_destroy(core);
  }
  yyjson_doc_free(doc);
  pg_lease_release(service);
  pg_lease_release(catalog);
  pg_host_destroy(host);
}

int main(int argc, char **argv) {
  if (argc==3 && !strcmp(argv[2],"inference-hooks")) { inference_hooks(argv[1]); return 0; }
  if (argc==3 && !strcmp(argv[2],"matrix")) { matrix(argv[1]); proxy_routes(); return 0; }
  vertex_urls();
  buffer url={0};
  CHECK(pg_bedrock_url(&url,SL("https://bedrock-runtime.us-east-1.amazonaws.com"),SL("abc/product:0"),
                       SL("{\"region\":\"eu-west-1\"}"),NULL)==PANGU_OK);
  CHECK(!strcmp(url.data,"https://bedrock-runtime.eu-west-1.amazonaws.com/model/abc%2Fproduct%3A0/converse-stream"));
  free(url.data);
  char region[64];
  CHECK(pg_bedrock_region(region,(pangu_slice){0},SL("{\"region\":\"eu-west-1\"}"),
                          SL("arn:aws:bedrock:us-west-2:123:application-inference-profile/demo"),NULL));
  CHECK(!strcmp(region,"us-west-2"));
  char scoped[]="{\"AWS_REGION\":\"eu-central-1\"}";
  yyjson_doc *scope_env=yyjson_read(scoped,strlen(scoped),0);
  CHECK(pg_bedrock_region(region,(pangu_slice){0},(pangu_slice){0},SL("demo"),yyjson_doc_get_root(scope_env)));
  CHECK(!strcmp(region,"eu-central-1"));
  yyjson_doc_free(scope_env);
#ifdef PANGU_TEST_IMAGES
  if (argc == 4 && !strcmp(argv[2],"images")) {
    image_run(argv[1],argv[3]);
    return 0;
  }
#endif
  CHECK(argc == 3);
  if (!strcmp(argv[2], "catalog")) { catalog_run(argv[1]); return 0; }
  CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
  fixture f = {0};
  f.cancel = !strcmp(argv[2], "cancel") || !strcmp(argv[2], "metadata-cancel");
  f.deny = !strcmp(argv[2], "deny");
  f.replace = !strcmp(argv[2], "replace");
  f.empty = !strcmp(argv[2], "empty");
  pangu_tool tool = {.name = SL("echo"),
                     .description = SL("Echo fixture"),
                     .schema_json =
                         SL("{\"type\":\"object\",\"properties\":{\"value\":{"
                            "\"type\":\"string\"}},\"required\":[\"value\"]}"),
                     .ctx = &f,
                     .validate = pg_schema_validate,
                     .execute = execute};
  if (!strncmp(argv[2],"br-",3) || !strncmp(argv[2],"pi-",3) || !strncmp(argv[2],"codex",5) || !strcmp(argv[2],"copilot") || !strncmp(argv[2],"azure",5) || !strncmp(argv[2],"mistral",7) || !strncmp(argv[2],"gemini",6) || !strncmp(argv[2],"anthropic",9) || !strncmp(argv[2],"responses",9)) {
    if (!strncmp(argv[2],"mistral",7)) {
      tool.has_constrained_sampling = tool.constrained_sampling = 1;
      tool.schema_json = SL("{\"type\":\"object\",\"properties\":{\"value\":{\"type\":\"string\"},"
                            "\"note\":{\"type\":\"string\"}},\"required\":[\"value\"]}");
    }
    if (!strncmp(argv[2],"gemini",6))
      tool.schema_json = SL("{\"type\":\"object\",\"properties\":{\"value\":{\"const\":\"ping\"},"
                            "\"const\":{\"type\":\"number\"}},\"required\":[\"value\"]}");
    protocol_run(argv[1],&f,&tool,argv[2]);
    return 0;
  }
  pangu_tool replacement = tool;
  replacement.name = SL("runtime_echo");
  f.replacement = &replacement;
  pg_deepseek_config model = {.endpoint = {argv[1], strlen(argv[1])},
                              .tools = &tool,
                              .tool_count = 1,
                              .timeout_ms =
                                  getenv("PANGU_LIVE_KEY") ? 60000 : 5000,
                              .poll = poll,
                              .poll_ctx = &f};
  pg_host *h = NULL;
  pg_scope *plugin = NULL;
  pg_lease *lease = NULL;
  CHECK(pg_host_create(&h) == PG_OK);
  CHECK(pg_plugin_install(pg_host_root(h), &pg_deepseek_plugin, &model,
                          sizeof(model), &plugin) == PG_OK);
  CHECK(pg_service_acquire(pg_host_root(h), PG_NAME(PG_MODEL_SERVICE), 1,
                           &lease) == PG_OK);
  pangu_core *c = NULL;
  CHECK(pangu_core_create(NULL, &c) == PANGU_OK);
  pangu_loop_config cfg = {
      .ctx = &f,
      .request_events =
          ((const pg_model_service *)pg_lease_table(lease))->request_events,
      .has_request_ctx = 1,
      .request_ctx = pg_lease_context(lease),
      .model_config = {.id = SL("deepseek-chat"),
                       .provider = SL("deepseek"),
                       .api = SL("openai-completions")},
      .prepare_request_update = (f.replace || f.empty) ? prepare : NULL,
      .get_api_key = key,
      .on_payload = payload_hook,
      .on_response = response,
      .on_provider_event = chunk,
      .event = event,
      .tools = &tool,
      .tool_count = 1,
      .thinking_level =
          getenv("PANGU_LIVE_KEY") ? PANGU_THINKING_OFF : PANGU_THINKING_HIGH};
  pangu_content b = {
      .kind = PANGU_TEXT,
      .data =
          SL("Call echo exactly once with value ping, then reply with pong.")};
  pangu_message prompt = {
      .role = PANGU_USER, .content = &b, .content_count = 1};
  int history=!strcmp(argv[2],"history");
  if (history) {
    pangu_content calls[]={
      {.kind=PANGU_TOOL_CALL,.name=SL("echo"),.id=SL("call|item/very-long-reference-012345678901234567890"),.data=SL("{}")},
      {.kind=PANGU_TOOL_CALL,.name=SL("echo"),.id=SL("call|item+two"),.data=SL("{}")}};
    pangu_content note={.kind=PANGU_TEXT,.data=SL("held")};
    pangu_content answer[]={{.kind=PANGU_TEXT,.data=SL("real")},
      {.kind=PANGU_IMAGE,.mime_type=SL("image/png"),.data=SL("AQID")},
      {.kind=PANGU_IMAGE,.mime_type=SL("image/png"),.data=SL("AQID")}};
    pangu_content old[]={{.kind=PANGU_THINKING,.data=SL("foreign reasoning"),.signature=SL("foreign")},
                         calls[0],calls[1]};
    pangu_message prior[]={
      {.role=PANGU_ASSISTANT,.content=old,.content_count=3,.stop_reason=PANGU_TOOL_USE,
       .provider=SL("deepseek"),.model=SL("other"),.api=SL("openai-completions")},
      {.role=PANGU_SYSTEM,.content=&note,.content_count=1},
      {.role=PANGU_TOOL_RESULT,.tool_call_id=SL("call|item+two"),.tool_name=SL("echo"),.content=answer,.content_count=3},
      {.role=PANGU_ASSISTANT,.stop_reason=PANGU_ABORTED,.content=calls,.content_count=1},
      {.role=PANGU_ASSISTANT,.stop_reason=PANGU_ERROR,.content=&note,.content_count=1}};
    for (size_t i=0;i<sizeof(prior)/sizeof(*prior);i++) CHECK(!pangu_core_append(c,&prior[i]));
  }
  int retry=!strncmp(argv[2],"retry-",6);
  if (retry) cfg.request_options_json=!strcmp(argv[2],"retry-cancel") ?
      SL("{\"maxRetries\":1,\"maxRetryDelayMs\":0}") : SL("{\"maxRetries\":1,\"maxRetryDelayMs\":100}");
  pangu_status st = pangu_core_run(c, &prompt, 1, &cfg);
  if (history) {
    CHECK(st==PANGU_OK && f.keys==1 && !f.executed && pangu_core_message_count(c)==8);
    CHECK(pangu_core_message_at(c,0)->content[0].kind==PANGU_THINKING &&
          pangu_core_message_at(c,2)->content[1].kind==PANGU_IMAGE &&
          pangu_core_message_at(c,1)->role==PANGU_SYSTEM &&
          pangu_core_message_at(c,3)->stop_reason==PANGU_ABORTED &&
          pangu_core_message_at(c,4)->stop_reason==PANGU_ERROR);
  } else if (retry) {
    int cancelled=!strcmp(argv[2],"retry-cancel");
    int failed=!strcmp(argv[2],"retry-deny") || !strcmp(argv[2],"retry-cap") ||
               !strcmp(argv[2],"retry-partial") || !strcmp(argv[2],"retry-exhaust");
    CHECK(st==(cancelled ? PANGU_CANCELLED : failed ? PANGU_MODEL_ERROR : PANGU_OK));
    CHECK(f.keys==1 && f.payloads==1 && f.responses==!cancelled && !f.executed);
    if (!strcmp(argv[2],"retry-cap")) {
      const pangu_message *last=pangu_core_message_at(c,pangu_core_message_count(c)-1);
      CHECK(last && last->error.len && contains(last->error,"99s retry delay (max: 1s)"));
    }
  } else if (!strcmp(argv[2], "live")) {
    CHECK(st == PANGU_OK);
    CHECK(f.keys == 2 && f.responses == 2 && f.executed == 1 && f.text &&
          f.tool);
    puts("live DeepSeek: 2 requests, tool roundtrip and text stream passed; "
         "content redacted");
  } else if (!strncmp(argv[2],"metadata",8)) {
    int cancelled=!strcmp(argv[2],"metadata-cancel");
    int failed=!strcmp(argv[2],"metadata-error");
    int defaults=!strcmp(argv[2],"metadata-default");
    CHECK(st==(cancelled?PANGU_CANCELLED:failed?PANGU_MODEL_ERROR:PANGU_OK));
    CHECK(f.responses==1 && f.executed==0);
    const pangu_message *last=pangu_core_message_at(c,pangu_core_message_count(c)-1);
    CHECK(last && last->role==PANGU_ASSISTANT);
    CHECK(last->model.len==sizeof("deepseek-chat")-1 && !memcmp(last->model.data,"deepseek-chat",last->model.len));
    CHECK(last->stop_reason==(cancelled?PANGU_ABORTED:failed?PANGU_ERROR:defaults?PANGU_STOP:PANGU_LENGTH));
    if(defaults) { CHECK(last->response_id.len==0 && last->response_model.len==0); }
    else {
      pangu_slice id=SL("response-首"),model=SL("served-模型");
      CHECK(last->response_id.len==id.len&&!memcmp(last->response_id.data,id.data,id.len));
      CHECK(last->response_model.len==model.len&&!memcmp(last->response_model.data,model.data,model.len));
    }
    pangu_slice native=cancelled?(pangu_slice){0}:failed?SL("content_filter"):defaults?SL("stop"):SL("length");
    CHECK(last->raw_stop_reason.len==native.len && (!native.len||!memcmp(last->raw_stop_reason.data,native.data,native.len)));
  } else if (f.replace || f.empty) {
    CHECK(st == PANGU_OK);
    CHECK(f.prepares == (f.replace ? 2 : 1));
    CHECK(f.keys == f.prepares && f.responses == f.prepares);
    CHECK(f.executed == (f.replace ? 1 : 0));
  } else if (!strcmp(argv[2], "ok")) {
    CHECK(st == PANGU_OK);
    CHECK(f.keys == 2 && f.payloads == 2 && f.responses == 2 &&
          f.executed == 1);
    CHECK(f.text && f.thinking && f.tool && f.chunks && f.polls);
    const pangu_message *last =
        pangu_core_message_at(c, pangu_core_message_count(c) - 1);
    CHECK(last->stop_reason == PANGU_STOP);
    CHECK(!last->response_id.len && !last->response_model.len);
    CHECK(last->raw_stop_reason.len==4&&!memcmp(last->raw_stop_reason.data,"stop",4));
    CHECK(last->usage.total == 12 && last->usage.input == 7 &&
          last->usage.cache_read == 3);
    CHECK(last->usage.has_reasoning && last->usage.reasoning == 0);
    CHECK(last->usage.has_total_from_provider &&
          last->usage.total_from_provider);
  } else if (!strcmp(argv[2], "too-large") || !strcmp(argv[2], "bad-request")) {
    int large = !strcmp(argv[2], "too-large");
    CHECK(st == PANGU_MODEL_ERROR);
    CHECK(!pangu_core_is_cancelled(c));
    CHECK(f.responses == 1 && f.executed == 0 && f.chunks == 0);
    const pangu_message *last = pangu_core_message_at(c,pangu_core_message_count(c)-1);
    CHECK(last && last->role == PANGU_ASSISTANT && last->stop_reason == PANGU_ERROR);
    pangu_slice expected = large ? SL("deepseek API error (413): request too large")
                                : SL("DeepSeek request failed (HTTP 400)");
    CHECK(last->error.len == expected.len && !memcmp(last->error.data,expected.data,expected.len));
#ifdef PANGU_TEST_OVERFLOW
    pangu_overflow_classifier *classifier = NULL;
    CHECK(pangu_overflow_create(NULL,&classifier) == PANGU_OK);
    int overflow = -1;
    CHECK(pangu_message_is_context_overflow(classifier,last,0,&overflow) == PANGU_OK);
    CHECK(overflow == large);
    pangu_overflow_destroy(classifier);
#endif
  } else {
    CHECK(st != PANGU_OK || pangu_core_error(c).len);
    CHECK(f.responses == 1);
    if (f.deny)
      CHECK(f.chunks == 0 && f.executed == 0);
  }
  pangu_core_destroy(c);
  pg_lease_release(lease);
  pg_host_destroy(h);
  curl_global_cleanup();
  puts("direct model fixture passed (no credentials logged)");
  return 0;
}
