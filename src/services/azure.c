/* Pi d5b3de22 azure-openai-config.ts, providers/azure.ts.
 * Resolve per request; the immutable catalog and stored message keep the model ID. */
#include "chat-internal.h"
#include "curl-lazy.h"
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})

static const char *option(yyjson_val *options, const char *key, const char *env) {
  yyjson_val *v=yyjson_obj_get(options,key);
  if (yyjson_is_str(v) && yyjson_get_len(v)) return yyjson_get_str(v);
  return getenv(env);
}
static pangu_slice trim(pangu_slice value) {
  while (value.len && strchr(" \t\r\n",value.data[0])) { ++value.data; --value.len; }
  while (value.len && strchr(" \t\r\n",value.data[value.len-1])) --value.len;
  return value;
}
static pangu_slice deployment(yyjson_val *options, pangu_slice id) {
  yyjson_val *explicit_name=yyjson_obj_get(options,"azureDeploymentName");
  if (yyjson_is_str(explicit_name) && yyjson_get_len(explicit_name))
    return (pangu_slice){yyjson_get_str(explicit_name),yyjson_get_len(explicit_name)};
  pangu_slice result=id;
  const char *map=getenv("AZURE_OPENAI_DEPLOYMENT_NAME_MAP");
  while (map && *map) {
    size_t n=strcspn(map,",");
    const char *eq=memchr(map,'=',n);
    if (eq) {
      pangu_slice key=trim((pangu_slice){map,(size_t)(eq-map)});
      if (key.len==id.len && !memcmp(key.data,id.data,id.len)) {
        pangu_slice name=trim((pangu_slice){eq+1,strcspn(eq+1,"=,")});
        if (name.len) result=name;
      }
    }
    map += n;
    if (*map) ++map;
  }
  return result;
}
static int suffix(const char *host, const char *ending) {
  size_t n=strlen(host), m=strlen(ending);
  return n>m && curl_strequal(host+n-m,ending);
}
static int append(buffer *b, const char *s) { return pg_chat_append(b,s,strlen(s)); }

pangu_status pg_azure_endpoint(buffer *out, pangu_slice base, pangu_slice raw,
                               int responses, pangu_slice *error) {
  *error=SL("Invalid Azure OpenAI base URL");
  yyjson_doc *doc=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *opts=yyjson_doc_get_root(doc);
  CURLU *url=curl_url();
  char *host=NULL, *path=NULL, *full=NULL, *version=NULL;
  buffer source={0}, target={0}, query={0};
  pangu_status status=PANGU_MODEL_ERROR;
  if (!url) { status=PANGU_NOMEM; goto done; }
  if (raw.len && !yyjson_is_obj(opts)) { status=PANGU_INVALID; goto done; }
  const char *keys[]={"azureBaseUrl","azureApiVersion","azureResourceName","azureDeploymentName"};
  for (size_t i=0; i<sizeof(keys)/sizeof(*keys); ++i) {
    yyjson_val *v=yyjson_obj_get(opts,keys[i]);
    if (v && (!yyjson_is_str(v) || memchr(yyjson_get_str(v),0,yyjson_get_len(v)))) goto done;
  }
  const char *s=option(opts,"azureBaseUrl","AZURE_OPENAI_BASE_URL");
  pangu_slice endpoint=s ? trim((pangu_slice){s,strlen(s)}) : (pangu_slice){0};
  if (!endpoint.len) {
    s=getenv("AZURE_OPENAI_BASE_URL");
    if (s) endpoint=trim((pangu_slice){s,strlen(s)});
  }
  const char *resource=option(opts,"azureResourceName","AZURE_OPENAI_RESOURCE_NAME");
  if (!endpoint.len && resource && *resource) {
    if (strlen(resource)>63 || strspn(resource,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")!=strlen(resource))
      goto done;
    if (!append(&source,"https://") || !append(&source,resource) ||
        !append(&source,".openai.azure.com/openai/v1")) { status=PANGU_NOMEM; goto done; }
  } else {
    if (!endpoint.len) endpoint=base;
    if (!endpoint.len) { *error=SL("Azure OpenAI base URL is required"); goto done; }
    if (!pg_chat_append(&source,endpoint.data,endpoint.len)) { status=PANGU_NOMEM; goto done; }
  }
  if ((strncmp(source.data,"https://",8) && strncmp(source.data,"http://",7)) ||
      strpbrk(source.data,"#\r\n\t\\") || curl_url_set(url,CURLUPART_URL,source.data,CURLU_DISALLOW_USER) ||
      curl_url_get(url,CURLUPART_HOST,&host,0) || curl_url_get(url,CURLUPART_PATH,&path,0)) goto done;
  size_t n=strlen(path);
  while (n && path[n-1]=='/') path[--n]=0;
  int normalize=(suffix(host,".openai.azure.com") || suffix(host,".cognitiveservices.azure.com") ||
                 suffix(host,".ai.azure.com")) &&
                (!n || !strcmp(path,"/openai") || !strcmp(path,"/openai/v1/responses"));
  if (normalize && curl_url_set(url,CURLUPART_QUERY,NULL,0)) goto done;
  if (!append(&target,normalize ? "/openai/v1" : path) ||
      !append(&target,responses ? "/responses" : "/chat/completions")) { status=PANGU_NOMEM; goto done; }
  if (curl_url_set(url,CURLUPART_PATH,target.data,0)) goto done;
  if (responses) {
    const char *api=option(opts,"azureApiVersion","AZURE_OPENAI_API_VERSION");
    version=curl_easy_escape(NULL,api && *api ? api : "v1",0);
    if (!version || !append(&query,"api-version=") || !append(&query,version)) { status=PANGU_NOMEM; goto done; }
    if (curl_url_set(url,CURLUPART_QUERY,query.data,CURLU_APPENDQUERY)) goto done;
  }
  if (curl_url_get(url,CURLUPART_URL,&full,0)) goto done;
  status=append(out,full) ? PANGU_OK : PANGU_NOMEM;
done:
  curl_free(host); curl_free(path); curl_free(version); curl_free(full);
  curl_url_cleanup(url);
  free(source.data); free(target.data); free(query.data);
  yyjson_doc_free(doc);
  return status;
}

int pg_azure_fields(yyjson_mut_doc *d, yyjson_mut_val *root, pangu_core *owner,
                    const pg_model_entry *entry, int responses) {
  pangu_slice raw=pangu_core_active_options(owner);
  yyjson_doc *doc=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *opts=yyjson_doc_get_root(doc);
  pangu_slice name=deployment(opts,entry->model.id);
  int ok=(!raw.len || yyjson_is_obj(opts)) && !memchr(name.data,0,name.len) &&
         yyjson_mut_obj_add_strncpy(d,root,"model",name.data,name.len);
  yyjson_val *session=yyjson_obj_get(opts,"sessionId");
  if (responses && yyjson_is_str(session)) {
    const char *key=yyjson_get_str(session);
    size_t n=0, chars=0;
    while (n<yyjson_get_len(session)) {
      if (((unsigned char)key[n]&0xc0)!=0x80 && ++chars>64) break;
      ++n;
    }
    ok=ok && yyjson_mut_obj_add_strncpy(d,root,"prompt_cache_key",key,n);
  }
  if (!responses) {
    pangu_thinking_level level=pangu_core_active_thinking(owner);
    if (level && entry->reasoning) {
      const char *effort=level<=PANGU_THINKING_LOW ? "low" : level==PANGU_THINKING_MEDIUM ? "medium" : "high";
      ok=ok && yyjson_mut_obj_add_str(d,root,"reasoning_effort",effort);
    }
    yyjson_val *limit=yyjson_obj_get(opts,"maxTokens"), *choice=yyjson_obj_get(opts,"toolChoice");
    if (limit && !yyjson_obj_get(opts,"max_tokens"))
      ok=ok && yyjson_mut_obj_add_val(d,root,"max_tokens",yyjson_val_mut_copy(d,limit));
    if (choice && !yyjson_obj_get(opts,"tool_choice"))
      ok=ok && yyjson_mut_obj_add_val(d,root,"tool_choice",yyjson_val_mut_copy(d,choice));
  }
  yyjson_doc_free(doc);
  return ok;
}
