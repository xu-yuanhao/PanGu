/* Pi utils/headers.ts and utils/identity.ts. Private model headers never
 * enter the public model metadata or the saved conversation. */
#include "chat-internal.h"
#include "curl-lazy.h"
#include <uv.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
static int add(struct curl_slist **list,const char *line) {
  struct curl_slist *next=curl_slist_append(*list,line);
  if (!next) return 0;
  *list=next;
  return 1;
}
static yyjson_val *last_header(yyjson_val *headers,const char *key) {
  yyjson_val *k,*v,*last=NULL;
  size_t i,n;
  yyjson_obj_foreach(headers,i,n,k,v)
    if (curl_strequal(key,yyjson_get_str(k))) last=v;
  return last;
}
static pangu_status header_layer(struct curl_slist **list,yyjson_val *headers,yyjson_val **layers,size_t index) {
  if (headers && !yyjson_is_obj(headers)) return PANGU_INVALID;
  size_t i,n;
  yyjson_val *k,*v;
  yyjson_obj_foreach(headers,i,n,k,v) {
    const char *key=yyjson_get_str(k),*value=yyjson_get_str(v);
    if (!*key || strspn(key,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")!=yyjson_get_len(k) ||
        (!yyjson_is_null(v) && (!value || strlen(value)!=yyjson_get_len(v) || strpbrk(value,"\r\n")))) return PANGU_INVALID;
    if (last_header(headers,key)!=v || curl_strequal(key,"host") || curl_strequal(key,"content-length") ||
        curl_strequal(key,"transfer-encoding")) continue;
    int overridden=0;
    for (size_t j=index+1;j<4;j++) if (last_header(layers[j],key)) overridden=1;
    if (overridden) continue;
    buffer line={0};
    int ok=pg_chat_append(&line,key,strlen(key)) &&
        (value && *value ? pg_chat_append(&line,": ",2) && pg_chat_append(&line,value,strlen(value)) :
         pg_chat_append(&line,value ? ";" : ":",1)) && add(list,line.data);
    free(line.data);
    if (!ok) return PANGU_NOMEM;
  }
  return PANGU_OK;
}
static int overridden(yyjson_val **layers,const char *name) {
  for (size_t i=0;i<4;i++) if (last_header(layers[i],name)) return 1;
  return 0;
}
int pg_header_auth(const pg_provider_headers *defaults,pangu_slice raw) {
  yyjson_doc *doc=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  if (raw.len && !doc) return -1;
  yyjson_val *layers[]={defaults->provider,defaults->model,defaults->override,
                       yyjson_obj_get(yyjson_doc_get_root(doc),"headers")};
  const char *names[]={"authorization","x-api-key","cf-aig-authorization"};
  int found=0;
  for (size_t i=0;i<3 && !found;i++) {
    for (size_t j=4;j>0;j--) {
      yyjson_val *v=last_header(layers[j-1],names[i]);
      if (!v) continue;
      found=yyjson_is_str(v) && yyjson_get_len(v);
      break;
    }
  }
  yyjson_doc_free(doc);
  return found;
}
static int safe_text(yyjson_val *v) {
  const char *s=yyjson_get_str(v);
  return s && *s && strlen(s)==yyjson_get_len(v) && !strpbrk(s,"\r\n");
}
static pangu_status identity_field(struct curl_slist **list,yyjson_val **layers,
                                   const char *name,const char *value) {
  if (overridden(layers,name)) return PANGU_OK;
  buffer line={0};
  int ok=pg_chat_append(&line,name,strlen(name)) && pg_chat_append(&line,": ",2) &&
         pg_chat_append(&line,value,strlen(value)) && add(list,line.data);
  free(line.data);
  return ok ? PANGU_OK : PANGU_NOMEM;
}
static int provider_is(pangu_slice p,const char *name) {
  return p.len==strlen(name) && !memcmp(p.data,name,p.len);
}
/* Pi utils/identity.ts. The host opts in to attribution, never infer an
 * application URL from the provider URL or the local project. */
static pangu_status identity_headers(struct curl_slist **list,yyjson_val **layers,yyjson_val *identity,
                                     pangu_slice provider,const char *url) {
  if (identity && !yyjson_is_obj(identity)) return PANGU_INVALID;
  yyjson_val *ua=yyjson_obj_get(identity,"userAgent"),*version=yyjson_obj_get(identity,"version");
  yyjson_val *custom=yyjson_obj_get(ua,"custom");
  const char *agent="PanGu";
  buffer detailed={0};
  if (safe_text(custom)) agent=yyjson_get_str(custom);
  else if (!ua || yyjson_equals_str(ua,"detailed")) {
    if (version && !safe_text(version)) return PANGU_INVALID;
    const char *v=version ? yyjson_get_str(version) : "0.1.0";
    uv_utsname_t os;
    if (uv_os_uname(&os)) return PANGU_MODEL_ERROR;
    if (!pg_chat_append(&detailed,"PanGu/",6) || !pg_chat_append(&detailed,v,strlen(v)) ||
        !pg_chat_append(&detailed," (",2) || !pg_chat_append(&detailed,os.sysname,strlen(os.sysname)) ||
        !pg_chat_append(&detailed,"; C17; ",7) || !pg_chat_append(&detailed,os.machine,strlen(os.machine)) ||
        !pg_chat_append(&detailed,")",1)) { free(detailed.data); return PANGU_NOMEM; }
    agent=detailed.data;
  } else if (!yyjson_equals_str(ua,"short")) return PANGU_INVALID;
  pangu_status st=identity_field(list,layers,"User-Agent",agent);
  free(detailed.data);
  yyjson_val *attr=yyjson_obj_get(identity,"attribution");
  if (st || !attr || yyjson_is_null(attr)) return st;
  yyjson_val *name=yyjson_obj_get(attr,"name"),*site=yyjson_obj_get(attr,"url");
  if (!safe_text(name) || (site && !safe_text(site))) return PANGU_INVALID;
  const char *title=yyjson_get_str(name);
  if (provider_is(provider,"openrouter") || strstr(url,"openrouter.ai")) {
    if (site) st=identity_field(list,layers,"HTTP-Referer",yyjson_get_str(site));
    if (!st) st=identity_field(list,layers,"X-OpenRouter-Title",title);
    yyjson_val *categories=yyjson_obj_get(attr,"categories"),*item;
    if (categories && !yyjson_is_arr(categories)) return PANGU_INVALID;
    size_t i,n;
    buffer joined={0};
    yyjson_arr_foreach(categories,i,n,item) {
      if (st) break;
      if (!safe_text(item)) st=PANGU_INVALID;
      else if ((i && !pg_chat_append(&joined,",",1)) ||
               !pg_chat_append(&joined,yyjson_get_str(item),yyjson_get_len(item))) st=PANGU_NOMEM;
    }
    if (!st && joined.len) st=identity_field(list,layers,"X-OpenRouter-Categories",joined.data);
    free(joined.data);
    return st;
  }
  CURLU *parsed=curl_url();
  char *host=NULL;
  if (!parsed) return PANGU_NOMEM;
  if (!curl_url_set(parsed,CURLUPART_URL,url,0)) curl_url_get(parsed,CURLUPART_HOST,&host,0);
  if (provider_is(provider,"nvidia") || (host && curl_strequal(host,"integrate.api.nvidia.com"))) {
    buffer origin={0};
    if (!pg_chat_append(&origin,title,strlen(title))) st=PANGU_NOMEM;
    else {
      origin.data[0]=(char)toupper((unsigned char)origin.data[0]);
      st=identity_field(list,layers,"X-BILLING-INVOKE-ORIGIN",origin.data);
    }
    free(origin.data);
  } else if (provider_is(provider,"opencode") || provider_is(provider,"opencode-go") ||
             (host && curl_strequal(host,"opencode.ai"))) {
    st=identity_field(list,layers,"x-opencode-client",title);
  }
  curl_free(host);
  curl_url_cleanup(parsed);
  return st;
}
pangu_status pg_request_headers(struct curl_slist **list,const pg_provider_headers *defaults,
                                   yyjson_val *opts,int opt_in,const char *auth,const char *auth_name,pangu_slice provider,const char *url,int identity_json) {
  yyjson_val *layers[]={defaults->provider,defaults->model,defaults->override,yyjson_obj_get(opts,"headers")};
  for (size_t i=0;i<4;i++) {
    pangu_status st=header_layer(list,layers[i],layers,i);
    if (st) return st;
  }
  if (identity_json) {
    pangu_status st=identity_headers(list,layers,yyjson_obj_get(opts,"identity"),provider,url);
    if (st) return st;
  }
  if ((auth && !overridden(layers,auth_name) && !add(list,auth)) ||
      (!overridden(layers,"content-type") && !add(list,"Content-Type: application/json")) ||
      (opt_in && !overridden(layers,"TypeSafe-Danger-Zone-Images") && !add(list,"TypeSafe-Danger-Zone-Images: true")))
    return PANGU_NOMEM;
  return PANGU_OK;
}

/* Adapt the Core identity without assuming its byte spans are terminated. */
static yyjson_doc *core_identity(const pangu_client_identity *id) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  yyjson_doc *result=NULL;
  yyjson_mut_val *root=yyjson_mut_obj(doc);
  if (!root) goto done;
  yyjson_mut_doc_set_root(doc,root);
  if (id->user_agent==PANGU_USER_AGENT_CUSTOM) {
    yyjson_mut_val *ua=yyjson_mut_obj_add_obj(doc,root,"userAgent");
    if (!ua || !yyjson_mut_obj_add_strn(doc,ua,"custom",id->custom_user_agent.data,id->custom_user_agent.len)) goto done;
  } else if (id->user_agent==PANGU_USER_AGENT_SHORT && !yyjson_mut_obj_add_str(doc,root,"userAgent","short")) goto done;
  if (id->version.len && !yyjson_mut_obj_add_strn(doc,root,"version",id->version.data,id->version.len)) goto done;
  if (id->attribution_enabled && id->name.len) {
    yyjson_mut_val *attr=yyjson_mut_obj_add_obj(doc,root,"attribution");
    if (!attr || !yyjson_mut_obj_add_strn(doc,attr,"name",id->name.data,id->name.len) ||
        (id->url.len && !yyjson_mut_obj_add_strn(doc,attr,"url",id->url.data,id->url.len))) goto done;
    yyjson_mut_val *categories=yyjson_mut_obj_add_arr(doc,attr,"categories");
    if (!categories) goto done;
    for (size_t i=0;i<id->category_count;i++)
      if (!yyjson_mut_arr_add_strn(doc,categories,id->categories[i].data,id->categories[i].len)) goto done;
  }
  result=yyjson_mut_doc_imut_copy(doc,NULL);
done:
  yyjson_mut_doc_free(doc);
  return result;
}

pangu_status pg_chat_identity(struct curl_slist **list,const pg_provider_headers *defaults,yyjson_val *opts,
                              const pangu_client_identity *id,const pangu_model_config *model,const char *url) {
  yyjson_val *layers[]={defaults->provider,defaults->model,defaults->override,yyjson_obj_get(opts,"headers")};
  yyjson_doc *doc=core_identity(id ? id : pangu_core_default_identity());
  if (!doc) return PANGU_NOMEM;
  pangu_status st=identity_headers(list,layers,yyjson_doc_get_root(doc),model->provider,url);
  yyjson_doc_free(doc);
  yyjson_val *session=yyjson_obj_get(opts,"sessionId");
  if (st || !yyjson_get_len(session) || yyjson_equals_str(yyjson_obj_get(opts,"cacheRetention"),"none")) return st;
  int chat=provider_is(model->api,"openai-completions");
  int router=provider_is(model->provider,"openrouter") || strstr(url,"openrouter.ai");
  yyjson_val *send=yyjson_obj_get(defaults->compat,"sendSessionAffinityHeaders");
  int anthropic=provider_is(model->api,"anthropic-messages");
  if ((chat || anthropic) ? !(send ? yyjson_is_true(send) : router) : !provider_is(model->api,"openai-responses")) return st;
  if (!safe_text(session)) return PANGU_INVALID;
  const char *value=yyjson_get_str(session);
  yyjson_val *format=yyjson_obj_get(defaults->compat,"sessionAffinityFormat");
  if (format ? yyjson_equals_str(format,"openrouter") : router)
    return identity_field(list,layers,"x-session-id",value);
  if (anthropic) return identity_field(list,layers,"x-session-affinity",value);
  if (!format || yyjson_equals_str(format,"openai")) st=identity_field(list,layers,"session_id",value);
  if (!st) st=identity_field(list,layers,"x-client-request-id",value);
  if (!st && chat) st=identity_field(list,layers,"x-session-affinity",value);
  return st;
}
