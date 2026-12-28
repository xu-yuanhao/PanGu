/* Pi d5b3de22 auth/oauth/github-copilot.ts and api/github-copilot-headers.ts */
#include "chat-internal.h"
#include "login-transport.h"
#include "copilot-internal.h"
#include "curl-lazy.h"
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include "../byte-search.h"
#include <uv.h>
#define INDIVIDUAL "https://api.individual.githubcopilot.com"

static int append(buffer *b,const char *s) { return pg_chat_append(b,s,strlen(s)); }
static int host_ok(const char *host) {
  return host && *host && strlen(host)<=253 && !strstr(host,"..") &&
      strspn(host,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.")==strlen(host);
}
static pg_status endpoint(buffer *url, pangu_slice access, pangu_slice enterprise, int exchange) {
  if (!exchange && access.len) {
    size_t i=pg_find_bytes(access.data,access.len,"proxy-ep=",9);
    if (i!=SIZE_MAX && i+9<access.len && access.data[i+9]!=';') {
      size_t start=i+9, end=start;
      while (end<access.len && access.data[end]!=';') ++end;
      if (end-start>253) return PG_INVALID;
      char host[254];
      memcpy(host,access.data+start,end-start);
      host[end-start]=0;
      if (!host_ok(host) || memchr(host,0,end-start)) return PG_INVALID;
      int proxy=!strncmp(host,"proxy.",6);
      return append(url,proxy ? "https://api." : "https://") &&
             append(url,host+(proxy ? 6 : 0)) ? PG_OK : PG_NOMEM;
    }
  }
  if (!enterprise.len) return append(url,exchange ? "https://api.github.com/copilot_internal/v2/token" :
                                     INDIVIDUAL) ? PG_OK : PG_NOMEM;
  char domain[254];
  pg_status st=pg_copilot_domain(enterprise,domain);
  if (st || !*domain) return st ? st : PG_INVALID;
  return append(url,exchange ? "https://api." : "https://copilot-api.") && append(url,domain) &&
         (!exchange || append(url,"/copilot_internal/v2/token")) ? PG_OK : PG_NOMEM;
}
pg_status pg_copilot_domain(pangu_slice enterprise,char domain[254]) {
  domain[0]=0;
  if (enterprise.len && !enterprise.data) return PG_INVALID;
  while (enterprise.len && isspace((unsigned char)*enterprise.data)) {
    enterprise.data++;
    enterprise.len--;
  }
  while (enterprise.len && isspace((unsigned char)enterprise.data[enterprise.len-1])) enterprise.len--;
  if (!enterprise.len) return PG_OK;
  buffer src={0};
  if (!pg_chat_append(&src,enterprise.data,enterprise.len)) return PG_NOMEM;
  CURLU *u=curl_url();
  char *host=NULL;
  pg_status st=u ? PG_INVALID : PG_NOMEM;
  if (u && !memchr(src.data,0,src.len) &&
      !curl_url_set(u,CURLUPART_URL,src.data,CURLU_DEFAULT_SCHEME|CURLU_DISALLOW_USER) &&
      !curl_url_get(u,CURLUPART_HOST,&host,0) && host_ok(host)) {
    for (size_t i=0;i<=strlen(host);i++) domain[i]=(char)tolower((unsigned char)host[i]);
    st=PG_OK;
  }
  curl_free(host);
  curl_url_cleanup(u);
  free(src.data);
  return st;
}
static int header(struct curl_slist **headers,const char *line) {
  struct curl_slist *next=curl_slist_append(*headers,line);
  if (!next) return 0;
  *headers=next;
  return 1;
}
int pg_copilot_headers(struct curl_slist **headers,const pangu_core *request,int anthropic) {
  if (!header(headers,"User-Agent: GitHubCopilotChat/0.35.0") ||
      !header(headers,"Editor-Version: vscode/1.107.0") ||
      !header(headers,"Editor-Plugin-Version: copilot-chat/0.35.0") ||
      !header(headers,"Copilot-Integration-Id: vscode-chat")) return 0;
  if (!request) return header(headers,"Accept: application/json");
  size_t count=pangu_core_message_count(request);
  int agent=count && pangu_core_message_at(request,count-1)->role!=PANGU_USER;
  if (!header(headers,agent ? "X-Initiator: agent" : "X-Initiator: user") ||
      !header(headers,"Openai-Intent: conversation-edits") ||
      (anthropic && (!header(headers,"Accept: application/json") ||
                     !header(headers,"anthropic-dangerous-direct-browser-access: true")))) return 0;
  for (size_t i=0; i<count; ++i) {
    const pangu_message *m=pangu_core_message_at(request,i);
    if (m->role!=PANGU_USER && m->role!=PANGU_TOOL_RESULT) continue;
    for (size_t j=0; j<m->content_count; ++j)
      if (m->content[j].kind==PANGU_IMAGE) return header(headers,"Copilot-Vision-Request: true");
  }
  return 1;
}
static void discard(buffer *data) {
  volatile char *ptr=data->data;
  for (size_t i=0; i<data->len; ++i) ptr[i]=0;
  free(data->data);
}
static size_t receive(char *data,size_t size,size_t n,void *ctx) {
  buffer *b=ctx;
  if (!size || n>(4*1024*1024-b->len)/size) return 0;
  return pg_chat_append(b,data,size*n) ? size*n : 0;
}
/* A policy POST has no JSON result. Stop the batch on exhausted 429. */
static pg_status copilot_request(const char *url,pangu_slice key,int models,uint64_t start,yyjson_doc **doc,pg_login_wait *wait,int *limited) {
  if (!key.len || !key.data || memchr(key.data,0,key.len) || memchr(key.data,'\r',key.len) ||
      memchr(key.data,'\n',key.len)) return PG_INVALID;
  CURL *curl=curl_easy_init();
  struct curl_slist *headers=NULL;
  buffer auth={0}, reply={0};
  pg_status st=PG_NOMEM;
  if (!curl || !pg_copilot_headers(&headers,NULL,0) || !append(&auth,"Authorization: Bearer ") ||
      !pg_chat_append(&auth,key.data,key.len) || !header(&headers,auth.data) ||
      (models && !header(&headers,"X-GitHub-Api-Version: 2026-06-01"))) goto done;
  if (limited && (!header(&headers,"Content-Type: application/json") ||
      !header(&headers,"openai-intent: chat-policy") ||
      !header(&headers,"x-interaction-type: chat-policy") ||
      curl_easy_setopt(curl,CURLOPT_POSTFIELDS,"{\"state\":\"enabled\"}"))) goto done;
  st=PG_FAILED;
  uint64_t elapsed=(uv_hrtime()-start)/1000000;
  long status=0;
  if (wait && (curl_easy_setopt(curl,CURLOPT_XFERINFOFUNCTION,pg_login_progress) ||
      curl_easy_setopt(curl,CURLOPT_XFERINFODATA,wait) || curl_easy_setopt(curl,CURLOPT_NOPROGRESS,0L))) goto done;
  if (elapsed>=15000 || curl_easy_setopt(curl,CURLOPT_URL,url) ||
      curl_easy_setopt(curl,CURLOPT_PROTOCOLS_STR,"https,http") ||
      curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers) ||
      curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,15000L-(long)elapsed) ||
      curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L) ||
      curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,receive) ||
      curl_easy_setopt(curl,CURLOPT_WRITEDATA,&reply)) goto done;
  int retryable=limited || (wait && models);
  for (unsigned retry=0;;retry++) {
    if (retryable) {
      uint64_t used=(uv_hrtime()-start)/1000000;
      if (used>=5000 || curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,5000L-(long)used)) goto done;
    }
    if (curl_easy_perform(curl) || curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status)) goto done;
    if (limited) *limited=status==429;
    if (status!=429 || !retryable || retry==2) break;
    double ms=500u<<retry;
    struct curl_header *h=NULL;
    if (curl_easy_header(curl,"Retry-After",0,CURLH_HEADER,-1,&h)==CURLHE_OK) {
      char *end=NULL;
      ms=strtod(h->value,&end)*1000;
      if (end==h->value) {
        time_t date=curl_getdate(h->value,NULL);
        if (date==(time_t)-1) goto done;
        ms=difftime(date,time(NULL))*1000;
      }
    }
    if (!isfinite(ms) || ms>=5000 || ms+(uv_hrtime()-start)/1000000.0>=5000) goto done;
    uint64_t until=uv_hrtime()+(uint64_t)(ms>0 ? ms*1000000 : 0);
    while (uv_hrtime()<until) {
      if (pg_login_progress(wait,0,0,0,0)) goto done;
      uv_sleep(10);
    }
    discard(&reply);
    reply=(buffer){0};
  }
  if (status<200 || status>=300) goto done;
  if (limited) { st=PG_OK; goto done; }
  *doc=yyjson_read(reply.data,reply.len,0);
  if (*doc) st=PG_OK;
done:
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  discard(&auth);
  discard(&reply);
  return st;
}
static int contains_id(yyjson_mut_val *ids,yyjson_val *id) {
  size_t i,n;
  yyjson_mut_val *item;
  yyjson_mut_arr_foreach(ids,i,n,item)
    if (yyjson_mut_equals_strn(item,yyjson_get_str(id),yyjson_get_len(id))) return 1;
  return 0;
}
static pg_status available(yyjson_val *root,int individual,yyjson_mut_doc **out,
                           pg_login_wait *wait,const char *url,pangu_slice key) {
  yyjson_val *data=yyjson_obj_get(root,"data");
  if (!yyjson_is_arr(data)) return PG_INVALID;
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return PG_NOMEM;
  yyjson_mut_val *ids=yyjson_mut_arr(doc);
  if (!ids) { yyjson_mut_doc_free(doc); return PG_NOMEM; }
  yyjson_mut_doc_set_root(doc,ids);
  int fallback=0;
  for (int pass=0; pass<=(individual ? 1 : 0) && !yyjson_mut_arr_size(ids); ++pass) {
    fallback=pass;
    size_t i,n;
    yyjson_val *m;
    yyjson_arr_foreach(data,i,n,m) {
      yyjson_val *id=yyjson_obj_get(m,"id");
      yyjson_val *supports=yyjson_obj_get(yyjson_obj_get(m,"capabilities"),"supports");
      yyjson_val *policy=yyjson_obj_get(yyjson_obj_get(m,"policy"),"state");
      if (!yyjson_is_str(id) || yyjson_is_false(yyjson_obj_get(supports,"tool_calls"))) continue;
      if (pass ? !yyjson_equals_str(policy,"enabled") :
          (!yyjson_is_true(yyjson_obj_get(m,"model_picker_enabled")) || yyjson_equals_str(policy,"disabled"))) continue;
      if (wait && contains_id(ids,id)) continue;
      if (!yyjson_mut_arr_append(ids,yyjson_val_mut_copy(doc,id))) { yyjson_mut_doc_free(doc); return PG_NOMEM; }
    }
  }
  if (wait && wait->enable_policy) {
    size_t i,n;
    yyjson_val *m;
    yyjson_arr_foreach(data,i,n,m) {
      yyjson_val *id=yyjson_obj_get(m,"id");
      yyjson_val *supports=yyjson_obj_get(yyjson_obj_get(m,"capabilities"),"supports");
      if (!yyjson_is_str(id) || yyjson_is_false(yyjson_obj_get(supports,"tool_calls")) ||
          !yyjson_equals_str(yyjson_obj_get(yyjson_obj_get(m,"policy"),"state"),"unconfigured") ||
          (!fallback && !yyjson_is_true(yyjson_obj_get(m,"model_picker_enabled"))) ||
          !pg_copilot_builtin((pangu_slice){yyjson_get_str(id),yyjson_get_len(id)})) continue;
      if (fallback && contains_id(ids,id)) continue;
      if (pg_login_progress(wait,0,0,0,0)) break;
      buffer path={0};
      int limited=0;
      pg_status st=PG_NOMEM;
      if (append(&path,url) && append(&path,"/") && append(&path,yyjson_get_str(id)) &&
          append(&path,"/policy"))
        st=copilot_request(path.data,key,0,uv_hrtime(),NULL,wait,&limited);
      free(path.data);
      if (limited || wait->status) break;
      if (st==PG_NOMEM || (!st && fallback && !yyjson_mut_arr_append(ids,yyjson_val_mut_copy(doc,id)))) {
        yyjson_mut_doc_free(doc);
        return PG_NOMEM;
      }
    }
  }
  *out=doc;
  return PG_OK;
}
pg_status pg_copilot_exchange(void *ctx,pangu_slice old,pangu_slice enterprise,
                               pg_oauth_result *out,yyjson_mut_doc **ids) {
  return pg_copilot_login(ctx,old,enterprise,out,ids,NULL);
}
pg_status pg_copilot_login(const pg_oauth_config *cfg,pangu_slice old,pangu_slice enterprise,
                           pg_oauth_result *out,yyjson_mut_doc **ids,pg_login_wait *wait) {
  int override=cfg && cfg->provider.len==14 && !memcmp(cfg->provider.data,"github-copilot",14);
  buffer url={0}, base={0}, access={0}, refresh={0};
  yyjson_doc *token=NULL,*models=NULL;
  uint64_t start=uv_hrtime();
  pg_status st=endpoint(&url,(pangu_slice){0},enterprise,1);
  if (st) goto done;
  if (override) {
    url.len=0;
    if (!pg_chat_append(&url,cfg->endpoint.data,cfg->endpoint.len)) { st=PG_NOMEM; goto done; }
  }
  st=copilot_request(url.data,old,0,start,&token,wait,NULL);
  if (st) goto done;
  yyjson_val *root=yyjson_doc_get_root(token), *v=yyjson_obj_get(root,"token");
  uint64_t expires=yyjson_get_uint(yyjson_obj_get(root,"expires_at"));
  if (!yyjson_is_str(v) || !yyjson_get_len(v) || expires<=300 || expires>UINT64_MAX/1000) {
    st=PG_INVALID; goto done;
  }
  if (!pg_chat_append(&access,yyjson_get_str(v),yyjson_get_len(v)) ||
      !pg_chat_append(&refresh,old.data,old.len)) { st=PG_NOMEM; goto done; }
  st=endpoint(&base,(pangu_slice){access.data,access.len},enterprise,0);
  if (st) goto done;
  int individual=!strcmp(base.data,INDIVIDUAL);
  if (override) {
    base.len=0;
    if (!pg_chat_append(&base,cfg->endpoint.data,cfg->endpoint.len)) { st=PG_NOMEM; goto done; }
  }
  if (!append(&base,"/models")) { st=PG_NOMEM; goto done; }
  st=copilot_request(base.data,(pangu_slice){access.data,access.len},1,wait ? uv_hrtime() : start,&models,wait,NULL);
  if (!st) st=available(yyjson_doc_get_root(models),individual,ids,wait,base.data,(pangu_slice){access.data,access.len});
  if (!st) {
    *out=(pg_oauth_result){.access=access.data,.access_len=access.len,.refresh=refresh.data,
        .refresh_len=refresh.len,.expires=expires*1000-300000};
    access=refresh=(buffer){0};
  }
done:
  yyjson_doc_free(token);
  yyjson_doc_free(models);
  discard(&access); discard(&refresh);
  free(url.data); free(base.data);
  return st;
}

pg_status pg_copilot_snapshot(pg_scope *scope,pangu_slice key,yyjson_doc **doc) {
  *doc=NULL;
  pg_lease *extra=NULL,*credentials=NULL;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_COPILOT_ACCOUNT),1,&extra);
  if (st==PG_NOT_FOUND) return PG_OK;
  if (st) return st;
  const pg_copilot_account *api=pg_lease_table(extra);
  st=pg_service_acquire(scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials);
  if (!st && api->base==pg_lease_table(credentials) &&
      pg_lease_context(extra)==pg_lease_context(credentials))
    st=api->read(pg_lease_context(extra),key,doc);
  if (credentials) pg_lease_release(credentials);
  pg_lease_release(extra);
  return st==PG_NOT_FOUND ? PG_OK : st;
}
int pg_copilot_allowed(yyjson_doc *doc,pangu_slice id) {
  yyjson_val *ids=yyjson_obj_get(yyjson_doc_get_root(doc),"availableModelIds"), *v;
  if (!yyjson_is_arr(ids)) return 1;
  size_t i,n;
  yyjson_arr_foreach(ids,i,n,v)
    if (!yyjson_is_str(v) || yyjson_equals_strn(v,id.data,id.len)) return 1;
  return 0;
}
pg_status pg_copilot_base(buffer *url,yyjson_doc *doc,pangu_slice key,pangu_slice configured) {
  if (!doc || configured.len!=sizeof(INDIVIDUAL)-1 || memcmp(configured.data,INDIVIDUAL,configured.len))
    return pg_chat_append(url,configured.data,configured.len) ? PG_OK : PG_NOMEM;
  yyjson_val *domain=yyjson_obj_get(yyjson_doc_get_root(doc),"enterpriseUrl");
  pangu_slice enterprise={0};
  if (yyjson_is_str(domain)) enterprise=(pangu_slice){yyjson_get_str(domain),yyjson_get_len(domain)};
  return endpoint(url,key,enterprise,0);
}
