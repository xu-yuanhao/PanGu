/* Pi d5b3de22 auth/oauth/device-code.ts and provider device grants.
 * Never publish the device secret or token response to the host UI. */
#include "chat-internal.h"
#include "login-transport.h"
#include "curl-lazy.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

typedef enum { CODEX, KIMI, META, XAI, COPILOT } provider_id;
typedef struct {
  const char *name,*origin,*start,*poll,*finish,*client;
} grant;
static const grant grants[]={
  {"openai-codex","https://auth.openai.com","/api/accounts/deviceauth/usercode",
   "/api/accounts/deviceauth/token","/oauth/token",NULL},
  {"kimi-coding","https://auth.kimi.com","/api/oauth/device_authorization","/api/oauth/token",NULL,NULL},
  {"meta","https://auth.meta.com","/oidc/device/authorization/","/oidc/device/token/",
   "/muse-code/key","1031625952748946"},
  {"xai","https://auth.x.ai","/oauth2/device/code","/oauth2/token",NULL,NULL},
  {"github-copilot","https://github.com","/login/device/code","/login/oauth/access_token",
   "/copilot_internal/v2/token","Iv1.b507a08c87ecfe98"}
};
typedef pg_login_host service;
typedef struct {
  const pg_device_login_request *request;
  const char *origin,*client,*beta;
  provider_id id;
  uint64_t deadline;
  pangu_status status;
} login;
static void discard(char *p,size_t n) {
  volatile char *q=p;
  while (n) q[--n]=0;
  free(p);
}
static uint64_t now(void) { return uv_hrtime()/1000000; }
static pangu_status check(login *l) {
  if (!l->status && l->request->poll) l->status=l->request->poll(l->request->ctx);
  if (!l->status && l->deadline && now()>=l->deadline) l->status=PANGU_MODEL_ERROR;
  return l->status;
}
static int progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a; (void)b; (void)c; (void)d;
  return check(ctx)!=PANGU_OK;
}
static size_t receive(char *p,size_t size,size_t n,void *ctx) {
  buffer *b=ctx;
  if (!size || n>(1048576-b->len)/size) return 0;
  return pg_chat_append(b,p,size*n) ? size*n : 0;
}
static const char *field(yyjson_val *o,const char *key) {
  yyjson_val *v=yyjson_obj_get(o,key);
  const char *s=yyjson_get_str(v);
  if (!s || !*s || strlen(s)!=yyjson_get_len(v)) return NULL;
  for (const unsigned char *p=(const unsigned char *)s; *p; ++p)
    if (*p<32 || *p==127) return NULL;
  return s;
}
static int trusted(const char *uri) {
  if (!uri || (strncmp(uri,"https://",8) && strncmp(uri,"http://",7))) return 0;
  CURLU *u=curl_url();
  int ok=u && !curl_url_set(u,CURLUPART_URL,uri,CURLU_DISALLOW_USER);
  curl_url_cleanup(u);
  return ok;
}
typedef pg_login_field pair;
static int encode(buffer *body,const pair *fields,int json) {
  if (json) {
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    if (!doc) return 0;
    yyjson_mut_val *o=yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,o);
    int ok=o!=NULL;
    for (size_t i=0; ok && fields[i].key; ++i)
      ok=yyjson_mut_obj_add_str(doc,o,fields[i].key,fields[i].value);
    if (ok) body->data=yyjson_mut_write(doc,0,&body->len);
    yyjson_mut_doc_free(doc);
    return body->data!=NULL;
  }
  for (size_t i=0; fields[i].key; ++i) {
    char *value=curl_easy_escape(NULL,fields[i].value,0);
    if (!value) return 0;
    int ok=(!i || pg_chat_append(body,"&",1)) && pg_chat_append(body,fields[i].key,strlen(fields[i].key)) &&
        pg_chat_append(body,"=",1) && pg_chat_append(body,value,strlen(value));
    curl_free(value);
    if (!ok) return 0;
  }
  return 1;
}
static pangu_status post(login *l,const char *path,int json,const pair *fields,long *code,yyjson_doc **out) {
  if (check(l)) return l->status;
  buffer url={0},body={0},reply={0};
  CURL *http=curl_easy_init();
  pangu_status st=PANGU_NOMEM;
  struct curl_slist *headers=curl_slist_append(NULL,"Accept: application/json");
  if (!http || !headers || !pg_chat_append(&url,l->origin,strlen(l->origin)) ||
      !pg_chat_append(&url,path,strlen(path)) || !encode(&body,fields,json)) goto done;
  struct curl_slist *next=curl_slist_append(headers,json ? "Content-Type: application/json" :
                                           "Content-Type: application/x-www-form-urlencoded");
  if (!next) goto done;
  headers=next;
  if (l->beta) {
    next=curl_slist_append(headers,l->beta);
    if (!next) goto done;
    headers=next;
  }
  st=PANGU_MODEL_ERROR;
#define SET(k,v) do { if (curl_easy_setopt(http,k,v)!=CURLE_OK) goto done; } while (0)
  SET(CURLOPT_URL,url.data);
  SET(CURLOPT_PROTOCOLS_STR,"https,http");
  SET(CURLOPT_HTTPHEADER,headers);
  SET(CURLOPT_USERAGENT,l->id==COPILOT ? "GitHubCopilotChat/0.35.0" : "PanGu/0.1");
  SET(CURLOPT_TIMEOUT_MS,30000L);
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_XFERINFOFUNCTION,progress);
  SET(CURLOPT_XFERINFODATA,l);
  SET(CURLOPT_NOPROGRESS,0L);
  SET(CURLOPT_POSTFIELDS,body.data);
  SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)body.len);
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,&reply);
#undef SET
  if (!curl_easy_perform(http) && !curl_easy_getinfo(http,CURLINFO_RESPONSE_CODE,code)) {
    *out=yyjson_read(reply.data,reply.len,0);
    st=PANGU_OK;
  }
done:
  if (http) curl_easy_cleanup(http);
  curl_slist_free_all(headers);
  free(url.data);
  discard(body.data,body.len);
  discard(reply.data,reply.len);
  return l->status ? l->status : st;
}
static uint64_t millis(yyjson_val *v,uint64_t fallback,int codex) {
  double seconds=yyjson_get_num(v);
  if (codex && yyjson_is_str(v)) {
    char *end=NULL;
    const char *value=yyjson_get_str(v);
    seconds=strtod(value,&end);
    if (end==value || *end) return 0;
  } else if (!yyjson_is_num(v)) return fallback;
  if (!isfinite(seconds) || seconds<0 || seconds>UINT_MAX) return fallback;
  if (!seconds && !codex) return fallback;
  return codex && seconds<1 ? 1000 : (uint64_t)(seconds*1000);
}
static int success(long status) { return status>=200 && status<300; }
pangu_status pg_login_post(const pg_device_login_request *q,const char *origin,const char *path,
                           int json,const pair *fields,yyjson_doc **doc,const char *beta) {
  login l={.request=q,.origin=origin,.beta=beta};
  long code=0;
  pangu_status st=post(&l,path,json,fields,&code,doc);
  return st ? st : success(code) ? PANGU_OK : PANGU_MODEL_ERROR;
}
static pangu_status authorize(login *l,yyjson_val *device,yyjson_doc **result) {
  const grant *g=grants+l->id;
  int codex=l->id==CODEX;
  const char *id=field(device,codex ? "device_auth_id" : "device_code");
  const char *user=field(device,"user_code"),*uri=field(device,"verification_uri");
  const char *full=field(device,"verification_uri_complete");
  if (codex) uri="https://auth.openai.com/codex/device";
  if (l->id==KIMI) {
    if (!trusted(uri)) return PANGU_MODEL_ERROR;
    uri=full;
  }
  if (l->id==META && trusted(full)) uri=full;
  yyjson_val *interval=yyjson_obj_get(device,"interval");
  uint64_t delay=millis(interval,codex ? 0 : 5000,codex);
  uint64_t ttl=codex ? 900000 : millis(yyjson_obj_get(device,"expires_in"),l->id==KIMI ? 900000 : 0,0);
  if (!id || !user || !trusted(uri) || !delay || (l->id==COPILOT && (!ttl || (interval && !yyjson_is_num(interval)))))
    return PANGU_MODEL_ERROR;
  if (l->id==XAI) {
    if (!ttl || strncmp(uri,"https://",8)) return PANGU_MODEL_ERROR;
    if (full) {
      if (!trusted(full) || strncmp(full,"https://",8)) return PANGU_MODEL_ERROR;
      uri=full;
    }
  }
  if (delay<1000) delay=1000;
  pangu_status st=l->request->notify(l->request->ctx,(pangu_slice){uri,strlen(uri)},
      (pangu_slice){user,strlen(user)},delay,ttl);
  if (st) return st;
  l->deadline=ttl ? now()+ttl : 0;
  const pair standard[]={{"client_id",l->client},{"device_code",id},
      {"grant_type","urn:ietf:params:oauth:grant-type:device_code"},{0}};
  const pair openai[]={{"device_auth_id",id},{"user_code",user},{0}};
  int wait=!codex;
  while (!check(l)) {
    uint64_t next=now()+delay;
    while (wait && !check(l)) {
      uint64_t t=now();
      if (t>=next) break;
      uv_sleep(next-t>25 ? 25 : (unsigned)(next-t));
    }
    wait=1;
    yyjson_doc *doc=NULL;
    long code=0;
    st=post(l,g->poll,codex,codex ? openai : standard,&code,&doc);
    if (st) { yyjson_doc_free(doc); return st; }
    yyjson_val *root=yyjson_doc_get_root(doc);
    if (success(code) && (codex || field(root,"access_token"))) {
      if (!codex) { *result=doc; return PANGU_OK; }
      const char *auth=field(root,"authorization_code"),*verifier=field(root,"code_verifier");
      if (!auth || !verifier) { yyjson_doc_free(doc); return PANGU_MODEL_ERROR; }
      const pair exchange[]={{"grant_type","authorization_code"},{"client_id",l->client},{"code",auth},
          {"code_verifier",verifier},{"redirect_uri","https://auth.openai.com/deviceauth/callback"},{0}};
      st=post(l,g->finish,0,exchange,&code,result);
      yyjson_doc_free(doc);
      return st ? st : success(code) ? PANGU_OK : PANGU_MODEL_ERROR;
    }
    yyjson_val *error=yyjson_obj_get(root,"error");
    if (codex && yyjson_is_obj(error)) error=yyjson_obj_get(error,"code");
    int pending=codex ? (code==403 || code==404 || yyjson_equals_str(error,"deviceauth_authorization_pending")) :
                        yyjson_equals_str(error,"authorization_pending");
    if (!pending && yyjson_equals_str(error,"slow_down")) {
      delay=codex ? delay+5000 : millis(yyjson_obj_get(root,"interval"),delay+5000,0);
      if (delay<1000) delay=1000;
      pending=1;
    }
    yyjson_doc_free(doc);
    if (!pending || (l->id==KIMI && code>=500)) return PANGU_MODEL_ERROR;
  }
  return l->status;
}
static pangu_status run_device(void *ctx,const pg_device_login_request *q,
                               const char *domain,int enable_policy) {
  service *s=ctx;
  if (!q || !q->provider.data || !q->notify) return PANGU_INVALID;
  size_t i=0;
  while (i<sizeof(grants)/sizeof(*grants) && (q->provider.len!=strlen(grants[i].name) ||
         memcmp(q->provider.data,grants[i].name,q->provider.len))) ++i;
  if (i==sizeof(grants)/sizeof(*grants)) return PANGU_INVALID;
  const grant *g=grants+i;
  login l={.request=q,.id=(provider_id)i,.origin=s->origin[0] ? s->origin : g->origin,
           .client=g->client ? g->client : pg_oauth_client(q->provider)};
  char origin[264];
  if (*domain && !*s->origin) {
    snprintf(origin,sizeof(origin),"https://%s",domain);
    l.origin=origin;
  }
  pg_lease *store=NULL,*credentials=NULL;
  yyjson_doc *device=NULL,*token=NULL;
  yyjson_mut_doc *models=NULL;
  pg_oauth_result result={0};
  pangu_status st=PANGU_INVALID;
  if (!l.client || pg_service_acquire(s->scope,PG_NAME(PG_LOGIN_STORE),2,&store) ||
      pg_service_acquire(s->scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials)) goto done;
  const pg_login_store *writer=pg_lease_table(store);
  if (writer->base!=pg_lease_table(credentials) || pg_lease_context(store)!=pg_lease_context(credentials)) goto done;
  pair fields[4]={{"client_id",l.client}};
  if (l.id==XAI) {
    fields[1]=(pair){"scope","openid profile email offline_access grok-cli:access api:access"};
    fields[2]=(pair){"referrer","pangu"};
  }
  if (l.id==COPILOT) fields[1]=(pair){"scope","read:user"};
  long code=0;
  st=post(&l,g->start,l.id==CODEX,fields,&code,&device);
  if (st) goto done;
  if (!success(code)) { st=PANGU_MODEL_ERROR; goto done; }
  st=authorize(&l,yyjson_doc_get_root(device),&token);
  if (st) goto done;
  l.deadline=0;
  if ((st=check(&l))) goto done;
  char endpoint[112];
  pg_oauth_config cfg={0};
  if (*s->origin && (l.id==META || l.id==COPILOT)) {
    int n=snprintf(endpoint,sizeof(endpoint),"%s%s",s->origin,g->finish);
    if (n<=0 || (size_t)n>=sizeof(endpoint)) { st=PANGU_INVALID; goto done; }
    cfg.provider=q->provider;
    cfg.endpoint=(pangu_slice){endpoint,(size_t)n};
  }
  pg_login_wait wait={.request=q,.enterprise={domain,strlen(domain)},.enable_policy=enable_policy};
  pg_status finished=pg_device_finish(&wait,&cfg,q->provider,yyjson_doc_get_root(token),&result,&models);
  if (wait.status) { st=wait.status; goto done; }
  if (finished) { st=finished==PG_NOMEM ? PANGU_NOMEM : PANGU_MODEL_ERROR; goto done; }
  if (!(st=check(&l))) st=writer->commit(pg_lease_context(store),q,&result,models,*domain ? domain : NULL);
done:
  discard(result.access,result.access_len);
  discard(result.refresh,result.refresh_len);
  discard(result.scopes,result.scopes_len);
  yyjson_mut_doc_free(models);
  yyjson_doc_free(device);
  yyjson_doc_free(token);
  if (credentials) pg_lease_release(credentials);
  if (store) pg_lease_release(store);
  return st;
}
static pangu_status run(void *ctx,const pg_device_login_request *q) {
  return run_device(ctx,q,"",0);
}
static pangu_status copilot(void *ctx,const pg_device_login_request *q,pangu_slice input,int policy) {
  if (!q || !q->provider.data || q->provider.len!=14 ||
      memcmp(q->provider.data,"github-copilot",14)) return PANGU_INVALID;
  char domain[254];
  pg_status st=pg_copilot_domain(input,domain);
  if (st) return st==PG_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
  return run_device(ctx,q,domain,policy);
}
static pg_status install(pg_scope *scope,const void *config,size_t len) {
  service *s=calloc(1,sizeof(*s));
  if (!s) return PG_NOMEM;
  s->scope=scope;
  if (config || len) {
    static const char prefix[]="http://127.0.0.1:";
    if (!config || len<sizeof(prefix) || len>sizeof(prefix)+4 ||
        memcmp(config,prefix,sizeof(prefix)-1)) { free(s); return PG_INVALID; }
    memcpy(s->origin,config,len);
    const char *port=s->origin+sizeof(prefix)-1;
    if (strspn(port,"0123456789")!=len-sizeof(prefix)+1 || !atoi(port) || atoi(port)>65535) {
      free(s); return PG_INVALID;
    }
  }
  pg_status st=pg_chat_init();
  if (!st) st=pg_scope_defer(scope,free,s);
  if (st) { free(s); return st; }
  static const pg_device_login_service api={run};
  static const pg_copilot_device_service enterprise={copilot};
  st=pg_service_register(scope,PG_NAME(PG_COPILOT_DEVICE_SERVICE),1,&enterprise,s);
  if (st) return st;
#ifdef PG_BROWSER_PKCE
  static const pg_browser_login_service browser={pg_browser_login};
  st=pg_service_register(scope,PG_NAME(PG_BROWSER_LOGIN_SERVICE),1,&browser,s);
  if (st) return st;
#endif
  return pg_service_register(scope,PG_NAME(PG_DEVICE_LOGIN_SERVICE),1,&api,s);
}
const pg_plugin pg_device_login_plugin={
  PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.oauth.device",18},NULL,0,install};
