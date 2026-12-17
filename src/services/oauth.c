/* Pi d5b3de22 auth/oauth/{xai,kimi-coding,anthropic,meta,openai-chatgpt}.ts.
 * Only public client identifiers are compiled in. */
#include "chat-internal.h"
#include "login-transport.h"
#include "codex-claim.h"
#include "copilot-internal.h"
#include "vertex-internal.h"
#include <pangu/services/oauth.h>
#include <curl/curl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

typedef struct {
  const char *name, *url, *client;
  int json, skew, retry;
} flow;
static const flow flows[] = {
  {"openai-codex","https://auth.openai.com/oauth/token","app_EMoamEEZ73f0CkXaXp7hrann",0,0,0},
  {"openai","https://auth.openai.com/api/accounts/oauth/token",NULL,0,180,0},
  {"meta","https://api.meta.ai/muse-code/key",NULL,1,0,0},
  {"xai","https://auth.x.ai/oauth2/token","b1a00492-073a-47ea-816f-4c329264a828",0,300,0},
  {"kimi-coding","https://auth.kimi.com/api/oauth/token","17e5f671-d194-4dfb-9706-5516cb48c098",0,0,3},
  {"anthropic","https://platform.claude.com/v1/oauth/token","9d1c250a-e61b-44d9-88ed-5944d1962f5e",1,300,0}
};
static int equals(pangu_slice v, const char *s) {
  return v.data && v.len == strlen(s) && !memcmp(v.data,s,v.len);
}
static void wipe(void *ptr, size_t len) {
  volatile unsigned char *p = ptr;
  while (len--) *p++ = 0;
}
static size_t receive(char *ptr, size_t size, size_t n, void *ctx) {
  buffer *b = ctx;
  if (!size || n > (1024*1024-b->len)/size) return 0;
  return pg_chat_append(b,ptr,size*n) ? size*n : 0;
}
static pangu_slice token(yyjson_val *v) {
  const char *s = yyjson_get_str(v);
  size_t n = yyjson_get_len(v);
  if (!s || !n || memchr(s,0,n) || strpbrk(s,"\r\n")) return (pangu_slice){0};
  return (pangu_slice){s,n};
}
static pg_status parse(const flow *f, yyjson_val *root, pangu_slice old, pg_oauth_result *out) {
  pangu_slice access = token(yyjson_obj_get(root,"access_token"));
  yyjson_val *rotation = yyjson_obj_get(root,"refresh_token");
  pangu_slice refresh = token(rotation);
  yyjson_val *duration = yyjson_obj_get(root,"expires_in");
  uint64_t seconds = yyjson_get_uint(duration);
  if (!strcmp(f->name,"xai")) {
    if (!rotation) refresh = old;
    if (!duration) seconds = 3600;
  }
  pangu_slice scopes = {0};
  if (!strcmp(f->name,"meta")) {
    access = token(yyjson_obj_get(root,"api_key"));
    refresh = old;
    seconds = 86400;
  } else if (!strcmp(f->name,"openai-codex")) {
    pangu_slice account;
    yyjson_doc *claim=pg_codex_claim(access,&account);
    if (!claim) return PG_FAILED;
    yyjson_doc_free(claim);
  } else if (!strcmp(f->name,"openai")) {
    scopes = token(yyjson_obj_get(root,"scope"));
    static const char required[] = "chatgpt.tokens.use.direct";
    int granted = 0;
    for (size_t i = 0; i < scopes.len;) {
      size_t end = i;
      while (end < scopes.len && scopes.data[end] != ' ' && scopes.data[end] != '\t') end++;
      if (end-i == sizeof(required)-1 && !memcmp(scopes.data+i,required,end-i)) granted = 1;
      i = end+1;
    }
    if (!granted) return PG_FAILED;
  }
  uv_timeval64_t now;
  if (!access.len || !refresh.len || !seconds || seconds > INT64_MAX/1000 ||
      uv_gettimeofday(&now)) return PG_FAILED;
  char *a = malloc(access.len+1), *r = malloc(refresh.len+1);
  char *permissions = scopes.len ? malloc(scopes.len+1) : NULL;
  if (!a || !r || (scopes.len && !permissions)) {
    free(a); free(r); free(permissions);
    return PG_NOMEM;
  }
  if (permissions) memcpy(permissions,scopes.data,scopes.len+1);
  memcpy(a,access.data,access.len);
  memcpy(r,refresh.data,refresh.len);
  a[access.len] = r[refresh.len] = 0;
  *out = (pg_oauth_result){a,r,access.len,refresh.len,
      (uint64_t)now.tv_sec*1000 + now.tv_usec/1000 + seconds*1000 - f->skew*1000,
      permissions,scopes.len};
  return PG_OK;
}
static int body(CURL *http, const flow *f, pangu_slice old, pangu_slice client, buffer *data) {
  if (!strcmp(f->name,"meta")) return pg_chat_append(data,"{}",2);
  if (f->json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 0;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,root);
    if (root && yyjson_mut_obj_add_str(doc,root,"grant_type","refresh_token") &&
        yyjson_mut_obj_add_str(doc,root,"client_id",f->client) &&
        yyjson_mut_obj_add_strn(doc,root,"refresh_token",old.data,old.len))
      data->data = yyjson_mut_write(doc,0,&data->len);
    yyjson_mut_doc_free(doc);
    return data->data != NULL;
  }
  char *encoded = curl_easy_escape(http,old.data,(int)old.len);
  if (!encoded) return 0;
  char *issued = NULL;
  if (!f->client) {
    issued = curl_easy_escape(http,client.data,(int)client.len);
    if (!issued) { wipe(encoded,strlen(encoded)); curl_free(encoded); return 0; }
  }
  const char *identifier = issued ? issued : f->client;
  static const char start[] = "grant_type=refresh_token&client_id=";
  static const char middle[] = "&refresh_token=";
  int ok = pg_chat_append(data,start,sizeof(start)-1) &&
           pg_chat_append(data,identifier,strlen(identifier)) &&
           pg_chat_append(data,middle,sizeof(middle)-1) &&
           pg_chat_append(data,encoded,strlen(encoded));
  if (issued) {
    static const char resource[] = "&resource=https%3A%2F%2Fapi.openai.com%2Fv1";
    ok = ok && pg_chat_append(data,resource,sizeof(resource)-1);
    curl_free(issued);
  }
  wipe(encoded,strlen(encoded));
  curl_free(encoded);
  return ok;
}
static pg_status exchange(pg_login_wait *wait,void *ctx, pangu_slice provider, pangu_slice old,
                         pangu_slice client, pg_oauth_result *out) {
  const pg_oauth_config *config = ctx;
  if (!out || !old.data || !old.len || old.len > INT_MAX || memchr(old.data,0,old.len)) return PG_INVALID;
  const flow *f = NULL;
  for (size_t i = 0; i < sizeof(flows)/sizeof(*flows); i++)
    if (equals(provider,flows[i].name)) f = &flows[i];
  if (!f) return PG_ABI;
  if (memchr(old.data,'\n',old.len) || memchr(old.data,'\r',old.len)) return PG_INVALID;
  if (!strcmp(f->name,"openai") && (!client.data || !client.len || client.len > INT_MAX ||
      memchr(client.data,0,client.len))) return PG_INVALID;
  const char *url = f->url;
  buffer override = {0}, payload = {0}, response = {0}, auth = {0};
  if (config && equals(config->provider,f->name)) {
    if (!pg_chat_append(&override,config->endpoint.data,config->endpoint.len)) return PG_NOMEM;
    url = override.data;
  }
  CURL *http = curl_easy_init();
  struct curl_slist *headers = curl_slist_append(NULL,"Accept: application/json");
  pg_status st = PG_NOMEM;
  if (!http || !headers || !body(http,f,old,client,&payload)) goto done;
  struct curl_slist *next = curl_slist_append(headers,f->json ? "Content-Type: application/json" :
                                              "Content-Type: application/x-www-form-urlencoded");
  if (!next) goto done;
  headers = next;
  if (!strcmp(f->name,"meta")) {
    if (!pg_chat_append(&auth,"Authorization: Bearer ",22) ||
        !pg_chat_append(&auth,old.data,old.len)) goto done;
    next = curl_slist_append(headers,auth.data);
    if (!next) goto done;
    headers = next;
    next = curl_slist_append(headers,"x-api-version: 1.0.0");
    if (!next) goto done;
    headers = next;
  }
  st = PG_FAILED;
#define SET(option, value) do { if (curl_easy_setopt(http,option,value) != CURLE_OK) goto done; } while (0)
  if (wait) {
    SET(CURLOPT_XFERINFOFUNCTION,pg_login_progress);
    SET(CURLOPT_XFERINFODATA,wait);
    SET(CURLOPT_NOPROGRESS,0L);
  }
  SET(CURLOPT_URL,url);
  SET(CURLOPT_PROTOCOLS_STR,"https,http");
  SET(CURLOPT_FOLLOWLOCATION,0L);
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_HTTPHEADER,headers);
  SET(CURLOPT_POSTFIELDS,payload.data);
  SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)payload.len);
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,&response);
  uint64_t start = uv_hrtime();
  for (int i = 0; i <= f->retry; i++) {
    long left = 15000 - (long)((uv_hrtime()-start)/1000000);
    long delay = i ? 1000L << (i-1) : 0;
    if (left <= delay) break;
    if (delay) uv_sleep((unsigned)delay);
    SET(CURLOPT_TIMEOUT_MS,left-delay);
    wipe(response.data,response.len);
    response.len = 0;
    CURLcode rc = curl_easy_perform(http);
    if (rc != CURLE_OK) {
      if (rc == CURLE_WRITE_ERROR || rc == CURLE_OPERATION_TIMEDOUT) break;
      continue;
    }
    long status = 0;
    if (curl_easy_getinfo(http,CURLINFO_RESPONSE_CODE,&status) != CURLE_OK) break;
    yyjson_doc *doc = response.len ? yyjson_read(response.data,response.len,0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    int retry = (status == 429 || status >= 500) &&
                !yyjson_equals_str(yyjson_obj_get(root,"error"),"invalid_grant");
    if (status >= 200 && status < 300 && root && !yyjson_obj_get(root,"error"))
      st = parse(f,root,old,out);
    yyjson_doc_free(doc);
    if (!retry) break;
  }
#undef SET
done:
  curl_easy_cleanup(http);
  curl_slist_free_all(headers);
  wipe(response.data,response.len);
  wipe(payload.data,payload.len);
  free(response.data);
  free(payload.data);
  free(override.data);
  wipe(auth.data,auth.len);
  free(auth.data);
  return st;
}
static pg_status refresh(void *ctx,pangu_slice provider,pangu_slice old,pangu_slice client,pg_oauth_result *out) {
  return exchange(NULL,ctx,provider,old,client,out);
}
int pg_login_progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a; (void)b; (void)c; (void)d;
  pg_login_wait *wait=ctx;
  const pg_device_login_request *q=wait->request;
  if (!wait->status && q->poll) wait->status=q->poll(q->ctx);
  return wait->status!=PANGU_OK;
}
const char *pg_oauth_client(pangu_slice provider) {
  for (size_t i=0; i<sizeof(flows)/sizeof(*flows); ++i)
    if (equals(provider,flows[i].name)) return flows[i].client;
  return NULL;
}
pg_status pg_device_finish(pg_login_wait *wait,const pg_oauth_config *cfg,pangu_slice provider,yyjson_val *root,
                           pg_oauth_result *out,yyjson_mut_doc **models) {
  pangu_slice access=token(yyjson_obj_get(root,"access_token"));
  if (equals(provider,"openrouter")) {
    pangu_slice key=token(yyjson_obj_get(root,"key"));
    if (!key.len) return PG_FAILED;
    out->access=malloc(key.len+1);
    out->refresh=calloc(1,1);
    if (!out->access || !out->refresh) return PG_NOMEM;
    memcpy(out->access,key.data,key.len+1);
    out->access_len=key.len;
    out->expires=9007199254740991ULL;
    return PG_OK;
  }
  if (!access.len) return PG_FAILED;
  if (equals(provider,"meta"))
    return exchange(wait,(void *)cfg,provider,access,(pangu_slice){0},out);
  if (equals(provider,"github-copilot"))
    return pg_copilot_login(cfg,access,wait->enterprise,out,models,wait);
  for (size_t i=0; i<sizeof(flows)/sizeof(*flows); ++i)
    if (equals(provider,flows[i].name)) return parse(&flows[i],root,(pangu_slice){0},out);
  return PG_INVALID;
}
static pangu_status poll_wait(void *ctx, pangu_core *owner) {
  const pg_oauth_config *c = ctx;
  return c && c->poll ? c->poll(c->poll_ctx,owner) : PANGU_OK;
}
static pg_status install(pg_scope *scope, const void *cfg, size_t size) {
  const pg_oauth_config *c = cfg;
  if ((cfg || size) && (!c || size != sizeof(*c))) return PG_INVALID;
  if (c && (c->provider.len || c->endpoint.len)) {
    if (!c->provider.data || !c->provider.len ||
        !c->endpoint.data || !c->endpoint.len || memchr(c->endpoint.data,0,c->endpoint.len))
      return PG_INVALID;
    buffer url = {0};
    if (!pg_chat_append(&url,c->endpoint.data,c->endpoint.len)) return PG_NOMEM;
    int valid = !strpbrk(url.data,"@#\\ \r\n\t") &&
        (!strncmp(url.data,"https://",8) || !strncmp(url.data,"http://127.0.0.1:",17));
    free(url.data);
    if (!valid) return PG_INVALID;
  }
  if (pg_chat_init() != PG_OK) return PG_FAILED;
  static const pg_oauth_service api = {poll_wait,refresh};
  static const pg_copilot_refresh copilot={&api,pg_copilot_exchange};
  pg_status st=pg_service_register(scope,PG_NAME(PG_OAUTH_SERVICE),1,&api,(void *)cfg);
  if (!st) st=pg_service_register(scope,PG_NAME(PG_COPILOT_REFRESH),1,&copilot,(void *)cfg);
  static const pg_vertex_token vertex={&api,pg_vertex_exchange};
  return st ? st : pg_service_register(scope,PG_NAME(PG_VERTEX_TOKEN),1,&vertex,(void *)cfg);
}
const pg_plugin pg_oauth_plugin = {
    PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.oauth",11},NULL,0,install};
