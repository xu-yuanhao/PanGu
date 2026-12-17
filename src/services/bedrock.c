/* Pi d5b3de22 bedrock-converse-stream.ts. REST JSON uses base64 strings
 * for SDK Uint8Array fields and puts modelId in the path. */
#include "chat-internal.h"
#include "bedrock-profile.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <uv.h>
#include <curl/curl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#define ADD(b,s) pg_chat_append(b,s,strlen(s))
static const char prefix[]="https://bedrock-runtime.";
static const char fips[]="https://bedrock-runtime-fips.";
static int valid_region(const char *s,size_t n) {
  if (!n || n>=64) return 0;
  for (size_t i=0;i<n;++i)
    if (!s[i] || !strchr("abcdefghijklmnopqrstuvwxyz0123456789-",s[i])) return 0;
  return 1;
}
/* An endpoint slice need not end in NUL. A signed URL includes /model/...,
 * while only a plain AWS origin is eligible for region replacement. */
static pangu_slice standard(pangu_slice base,size_t *host_len) {
  size_t n=sizeof(prefix)-1;
  if (base.len<=n || memcmp(base.data,prefix,n)) {
    n=sizeof(fips)-1;
    if (base.len<=n || memcmp(base.data,fips,n)) return (pangu_slice){0};
  }
  const char *start=base.data+n,*dot=memchr(start,'.',base.len-n);
  if (!dot || !valid_region(start,(size_t)(dot-start))) return (pangu_slice){0};
  size_t left=base.len-(size_t)(dot-base.data);
  const char *slash=memchr(dot,'/',left);
  size_t end=slash ? (size_t)(slash-dot) : left;
  if ((end==strlen(".amazonaws.com") && !memcmp(dot,".amazonaws.com",end)) ||
      (end==strlen(".amazonaws.com.cn") && !memcmp(dot,".amazonaws.com.cn",end))) {
    if (host_len) *host_len=(size_t)(dot-base.data)+end;
    return (pangu_slice){start,(size_t)(dot-start)};
  }
  return (pangu_slice){0};
}
/* Pi utils/provider-env.ts getProviderEnvValue. Never modify process env. */
const char *pg_bedrock_env(yyjson_val *env,const char *name) {
  yyjson_val *v=yyjson_obj_get(env,name);
  const char *value=yyjson_get_str(v);
  if (value && *value) return strlen(value)==yyjson_get_len(v) ? value : NULL;
  if (yyjson_is_null(v)) return NULL;
  return getenv(name);
}
/* Only consume the profile subset used by the signer and web-identity
 * provider. Never follow includes, run credential_process, or read a token
 * file during discovery. Values borrow their file until the final copy. */
typedef struct {
  const char *access,*secret,*token,*region,*arn,*session,*web;
  int unsupported;
} profile_fields;
typedef struct { char *data; size_t len; } profile_file;
static void dispose_file(profile_file f) {
  volatile char *p=f.data;
  if (p) for (size_t i=0;i<f.len;++i) p[i]=0;
  free(f.data);
}
static char *trim(char *s) {
  s+=strspn(s," \t\r");
  size_t n=strlen(s);
  while (n && strchr(" \t\r",s[n-1])) s[--n]=0;
  return s;
}
static int parse_profile(char *s,const char *name,int config,profile_fields *p) {
  int selected=0,nested=0;
  if (!strncmp(s,"\xef\xbb\xbf",3)) s+=3;
  while (*s) {
    char *line=s;
    s+=strcspn(s,"\n");
    if (*s) *s++=0;
    int indented=*line==' ' || *line=='\t';
    line=trim(line);
    for (char *q=line; *q; ++q) {
      if ((*q=='#' || *q==';') && (q==line || q[-1]==' ' || q[-1]=='\t')) {
        *q=0;
        break;
      }
    }
    line=trim(line);
    if (!*line) continue;
    if (*line=='[') {
      char *end=strrchr(line,']');
      if (!end || end[1]) return 0;
      *end=0;
      char *section=trim(line+1);
      nested=0;
      selected=0;
      if (config) {
        if (!strncmp(section,"profile",7) && (section[7]==' ' || section[7]=='\t'))
          section=trim(section+7);
        else if (strcmp(section,"default")) continue;
      }
      size_t n=strlen(section);
      if (n>=2 && (*section=='"' || *section=='\'') && section[n-1]==*section) {
        section[n-1]=0;
        section++;
      }
      selected=!strcmp(section,name);
      continue;
    }
    if (!selected || (nested && indented)) continue;
    char *eq=strchr(line,'=');
    if (!eq) return 0;
    *eq=0;
    char *key=trim(line),*v=trim(eq+1);
    if (!*key || strchr(v,'\r')) return 0;
    nested=!*v;
    if (!strcmp(key,"aws_access_key_id")) p->access=v;
    else if (!strcmp(key,"aws_secret_access_key")) p->secret=v;
    else if (!strcmp(key,"aws_session_token")) p->token=v;
    else if (!strcmp(key,"role_arn")) p->arn=v;
    else if (!strcmp(key,"role_session_name")) p->session=v;
    else if (!strcmp(key,"web_identity_token_file")) p->web=v;
    else if (!strcmp(key,"region")) {
      if (config || !p->region) p->region=v;
    } else if (!strcmp(key,"source_profile") || !strcmp(key,"credential_source"))
      p->unsupported=1;
  }
  return 1;
}
static pangu_status read_profile(const char *path,int config,const char *name,pangu_core *owner,
                                 profile_file *f,profile_fields *p) {
  if (owner && pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  if (!path || !*path) path=config ? "~/.aws/config" : "~/.aws/credentials";
  buffer full={0};
  if (path[0]=='~' && (path[1]=='/' || path[1]=='\\')) {
    char home[4096];
    size_t n=sizeof(home);
    if (uv_os_homedir(home,&n)) return PANGU_MODEL_ERROR;
    if (!pg_chat_append(&full,home,n) || !ADD(&full,path+1)) {
      free(full.data);
      return PANGU_NOMEM;
    }
    path=full.data;
  }
  uv_fs_t fs;
  int rc=uv_fs_stat(NULL,&fs,path,NULL);
  int regular=!rc && (fs.statbuf.st_mode & S_IFMT)==S_IFREG && fs.statbuf.st_size<=1024*1024;
  if (regular) f->len=(size_t)fs.statbuf.st_size;
  uv_fs_req_cleanup(&fs);
  if (!regular) {
    free(full.data);
    return rc==UV_ENOENT ? PANGU_OK : PANGU_MODEL_ERROR;
  }
  int flags=O_RDONLY;
#ifdef O_NONBLOCK
  flags|=O_NONBLOCK;
#endif
  int fd=uv_fs_open(NULL,&fs,path,flags,0,NULL);
  free(full.data);
  uv_fs_req_cleanup(&fs);
  if (fd<0) return PANGU_MODEL_ERROR;
  f->data=malloc(f->len+1);
  pangu_status st=f->data ? PANGU_OK : PANGU_NOMEM;
  for (size_t off=0; !st && off<f->len;) {
    if (owner && pangu_core_is_cancelled(owner)) { st=PANGU_CANCELLED; break; }
    uv_buf_t dst=uv_buf_init(f->data+off,(unsigned)(f->len-off));
    rc=uv_fs_read(NULL,&fs,fd,&dst,1,(int64_t)off,NULL);
    uv_fs_req_cleanup(&fs);
    if (rc<=0) st=PANGU_MODEL_ERROR;
    else off+=(size_t)rc;
  }
  uv_fs_close(NULL,&fs,fd,NULL);
  uv_fs_req_cleanup(&fs);
  if (st) return st;
  f->data[f->len]=0;
  return !memchr(f->data,0,f->len) && parse_profile(f->data,name,config,p) ?
      PANGU_OK : PANGU_MODEL_ERROR;
}
static pg_status stored_profile(pg_scope *scope,yyjson_doc **out) {
  pg_lease *base=NULL,*extra=NULL;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&base);
  if (!st) st=pg_service_acquire(scope,PG_NAME(PG_BEDROCK_STORE),1,&extra);
  if (!st) {
    const pg_bedrock_store *api=pg_lease_table(extra);
    if (api->base==pg_lease_table(base) && pg_lease_context(extra)==pg_lease_context(base))
      st=api->read(pg_lease_context(extra),out);
    else st=PG_NOT_FOUND;
  }
  pg_lease_release(extra);
  pg_lease_release(base);
  return st;
}
static int set_field(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *name,const char *value) {
  yyjson_mut_val *v=value && *value ? yyjson_mut_str(d,value) : yyjson_mut_null(d);
  return v && yyjson_mut_obj_put(obj,yyjson_mut_str(d,name),v);
}
static const char *local_field(yyjson_val *env,const char *key) {
  const char *s=yyjson_get_str(yyjson_obj_get(env,key));
  return s && *s ? s : NULL;
}
static const char *selected(yyjson_val *env,yyjson_val *saved,const char *key) {
  const char *s=local_field(env,key);
  return s ? s : pg_bedrock_env(saved,key);
}
pangu_status pg_bedrock_profile(pg_scope *scope,yyjson_val *env,pangu_slice options,int bearer,
                                pangu_core *owner,yyjson_doc **out,pg_auth_source *source) {
  *out=NULL;
  yyjson_doc *saved=NULL,*opts=NULL;
  yyjson_mut_doc *merged=NULL;
  profile_file config={0},credentials={0};
  profile_fields p={0};
  pangu_status st=PANGU_OK;
  const char *skip=pg_bedrock_env(env,"AWS_BEDROCK_SKIP_AUTH");
  int sign=!bearer && (!skip || strcmp(skip,"1"));
  if (scope) {
    pg_status rc=stored_profile(scope,&saved);
    if (rc==PG_NOMEM) return PANGU_NOMEM;
    if (sign && rc && rc!=PG_NOT_FOUND) return PANGU_MODEL_ERROR;
  }
  yyjson_val *stored=yyjson_doc_get_root(saved);
  if (options.len) {
    opts=yyjson_read(options.data,options.len,0);
    if (!opts) { st=PANGU_INVALID; goto done; }
  }
  yyjson_val *o=yyjson_doc_get_root(opts);
  yyjson_val *choice=yyjson_obj_get(o,"profile");
  if (!choice) choice=yyjson_obj_get(env,"AWS_PROFILE");
  if (sign && choice && (!yyjson_is_str(choice) ||
      yyjson_get_len(choice)!=strlen(yyjson_get_str(choice)) || strpbrk(yyjson_get_str(choice),"\r\n"))) {
    st=PANGU_MODEL_ERROR;
    goto done;
  }
  const char *name=local_field(o,"profile");
  if (!name) name=local_field(env,"AWS_PROFILE");
  int from_store=!name && local_field(stored,"AWS_PROFILE");
  if (from_store) name=local_field(stored,"AWS_PROFILE");
  int explicit_profile=name!=NULL;
  if (!name) name=getenv("AWS_PROFILE");
  int named_profile=name && *name;
  if (!named_profile) name="default";
  const char *region=selected(env,stored,"AWS_REGION");
  if (!region || !*region) region=selected(env,stored,"AWS_DEFAULT_REGION");
  const char *access=pg_bedrock_env(env,"AWS_ACCESS_KEY_ID");
  const char *secret=pg_bedrock_env(env,"AWS_SECRET_ACCESS_KEY");
  int use_env=!explicit_profile && access && *access && secret && *secret;
  int need_profile=sign && !use_env;
  if (need_profile || ((!region || !*region) && !local_field(o,"region"))) {
    st=read_profile(selected(env,stored,"AWS_CONFIG_FILE"),1,name,owner,&config,&p);
    if (!st) st=read_profile(selected(env,stored,"AWS_SHARED_CREDENTIALS_FILE"),0,name,owner,&credentials,&p);
    if (st==PANGU_MODEL_ERROR && !need_profile) { st=PANGU_OK; p.region=NULL; }
    if (st) goto done;
    if (!region || !*region) region=p.region;
  }
  merged=yyjson_mut_doc_new(NULL);
  if (!merged) { st=PANGU_NOMEM; goto done; }
  yyjson_mut_val *obj=env ? yyjson_val_mut_copy(merged,env) : yyjson_mut_obj(merged);
  if (!obj) { st=PANGU_NOMEM; goto done; }
  yyjson_mut_doc_set_root(merged,obj);
  if (region && *region && !set_field(merged,obj,"AWS_REGION",region)) { st=PANGU_NOMEM; goto done; }
  if (need_profile) {
    int pair=p.access && *p.access && p.secret && *p.secret;
    int role=p.web && *p.web && p.arn && *p.arn;
    if (p.unsupported || (!pair && !role && (named_profile || p.access || p.secret || p.web || p.arn))) {
      st=PANGU_MODEL_ERROR;
      goto done;
    }
    /* A null entry masks inherited keys, including a stale session token.
     * Never let a named role silently use an unrelated process identity. */
    if (pair || role) {
      if (!set_field(merged,obj,"AWS_ACCESS_KEY_ID",pair ? p.access : NULL) ||
          !set_field(merged,obj,"AWS_SECRET_ACCESS_KEY",pair ? p.secret : NULL) ||
          !set_field(merged,obj,"AWS_SESSION_TOKEN",pair ? p.token : NULL) ||
          (!pair && (!set_field(merged,obj,"AWS_ROLE_ARN",p.arn) ||
                     !set_field(merged,obj,"AWS_ROLE_SESSION_NAME",p.session) ||
                     !set_field(merged,obj,"AWS_WEB_IDENTITY_TOKEN_FILE",p.web)))) {
        st=PANGU_NOMEM;
        goto done;
      }
      if (source && pair) *source=from_store ? PG_AUTH_STORED : PG_AUTH_AMBIENT;
    }
  } else if (source && use_env) *source=PG_AUTH_AMBIENT;
  *out=yyjson_mut_doc_imut_copy(merged,NULL);
  if (!*out) st=PANGU_NOMEM;
done:
  yyjson_mut_doc_free(merged);
  dispose_file(credentials);
  dispose_file(config);
  yyjson_doc_free(opts);
  yyjson_doc_free(saved);
  return st;
}
int pg_bedrock_region(char out[64],pangu_slice base,pangu_slice options,pangu_slice id,yyjson_val *env) {
  if (id.len>8 && !memcmp(id.data,"arn:aws",7) && (id.data[7]==':' || id.data[7]=='-')) {
    const char *end=id.data+id.len,*service=memchr(id.data+7,':',id.len-7);
    if (service && end-service>9 && !memcmp(service,":bedrock:",9)) {
      const char *start=service+9,*colon=memchr(start,':',(size_t)(end-start));
      if (!colon || colon==start || colon-start>=64) return 0;
      size_t n=(size_t)(colon-start);
      memcpy(out,start,n);
      out[n]=0;
      return valid_region(out,n);
    }
  }
  yyjson_doc *doc=options.len ? yyjson_read(options.data,options.len,0) : NULL;
  yyjson_val *value=yyjson_obj_get(yyjson_doc_get_root(doc),"region");
  const char *region=yyjson_get_str(value);
  if (region && strlen(region)!=yyjson_get_len(value)) { yyjson_doc_free(doc); return 0; }
  if (!region || !*region) region=pg_bedrock_env(env,"AWS_REGION");
  if (!region || !*region) region=pg_bedrock_env(env,"AWS_DEFAULT_REGION");
  size_t n;
  pangu_slice endpoint=standard(base,NULL);
  if ((!region || !*region) && endpoint.len) {
    region=endpoint.data;
    n=endpoint.len;
  } else {
    if (!region || !*region) region="us-east-1";
    n=strlen(region);
  }
  int ok=valid_region(region,n);
  if (ok) { memcpy(out,region,n); out[n]=0; }
  yyjson_doc_free(doc);
  return ok;
}
pangu_status pg_bedrock_url(buffer *url,pangu_slice base,pangu_slice id,pangu_slice options,yyjson_val *env) {
  char region[64];
  if (!pg_bedrock_region(region,base,options,id,env) || !id.len || id.len>INT_MAX ||
      (id.len==1 && *id.data=='.') || (id.len==2 && !memcmp(id.data,"..",2))) return PANGU_INVALID;
  while (base.len && base.data[base.len-1]=='/') --base.len;
  size_t host_len=0;
  pangu_slice endpoint=standard(base,&host_len);
  int ok;
  if (endpoint.len && host_len==base.len)
    ok=pg_chat_append(url,base.data,(size_t)(endpoint.data-base.data)) && ADD(url,region) &&
       ADD(url,(!strncmp(region,"cn-",3) ? ".amazonaws.com.cn" : ".amazonaws.com"));
  else ok=pg_chat_append(url,base.data,base.len);
  char *encoded=curl_easy_escape(NULL,id.data,(int)id.len);
  ok=ok && encoded && ADD(url,"/model/") && ADD(url,encoded) && ADD(url,"/converse-stream");
  curl_free(encoded);
  return ok ? PANGU_OK : PANGU_NOMEM;
}
typedef yyjson_mut_doc doc;
typedef yyjson_mut_val val;
static int field(doc *d,val *o,const char *name,pangu_slice v) {
  return yyjson_mut_obj_add_strncpy(d,o,name,v.data ? v.data : "",v.len);
}
static int same(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static int document(doc *d,val *o,const char *key,pangu_slice data) {
  yyjson_doc *raw=yyjson_read(data.data,data.len,0);
  yyjson_val *v=yyjson_doc_get_root(raw);
  int ok=yyjson_is_obj(v) && yyjson_mut_obj_add_val(d,o,key,yyjson_val_mut_copy(d,v));
  yyjson_doc_free(raw);
  return ok;
}
static int tool_id(doc *d,val *o,pangu_slice id) {
  char buf[64];
  size_t n=id.len<sizeof(buf) ? id.len : sizeof(buf);
  for (size_t i=0; i<n; ++i) {
    char c=id.data[i];
    buf[i]=((c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9') || c=='-') ? c : '_';
  }
  return yyjson_mut_obj_add_strncpy(d,o,"toolUseId",buf,n);
}
static int image(doc *d,val *part,const pangu_content *b) {
  const char *formats[]={"jpeg","jpg","png","gif","webp"};
  for (size_t i=0; i<5; ++i) {
    if (b->mime_type.len!=6+strlen(formats[i]) || memcmp(b->mime_type.data,"image/",6) ||
        memcmp(b->mime_type.data+6,formats[i],b->mime_type.len-6)) continue;
    val *img=yyjson_mut_obj_add_obj(d,part,"image");
    return img && yyjson_mut_obj_add_str(d,img,"format",i==1 ? "jpeg" : formats[i]) &&
           field(d,yyjson_mut_obj_add_obj(d,img,"source"),"bytes",b->data);
  }
  return 0;
}
static int parts(doc *d,val *list,const pangu_message *m,const pg_model_entry *entry,int claude,val *extra) {
  int replay=same(m->model,entry->model.id) && same(m->provider,entry->model.provider) &&
             same(m->api,entry->model.api);
  size_t before=yyjson_mut_arr_size(list);
  for (size_t i=0; i<m->content_count; ++i) {
    const pangu_content *b=m->content+i;
    if (b->redacted && (!replay || !b->signature.len)) continue;
    if (!b->redacted && (b->kind==PANGU_TEXT || b->kind==PANGU_THINKING)) {
      size_t j=0;
      while (j<b->data.len && strchr(" \t\r\n",b->data.data[j])) ++j;
      if (j==b->data.len) continue;
    }
    if (b->kind==PANGU_IMAGE && !entry->images) continue;
    val *p=yyjson_mut_arr_add_obj(d,b->kind==PANGU_IMAGE && extra ? extra : list);
    if (!p) return 0;
    if (b->kind==PANGU_IMAGE) {
      if (!image(d,p,b)) return 0;
    } else if (b->kind==PANGU_TOOL_CALL) {
      val *t=yyjson_mut_obj_add_obj(d,p,"toolUse");
      if (!t || !tool_id(d,t,b->id) || !field(d,t,"name",b->name) || !document(d,t,"input",b->data)) return 0;
    } else if (b->kind==PANGU_THINKING && replay && (b->signature.len || !claude)) {
      val *r=yyjson_mut_obj_add_obj(d,p,"reasoningContent");
      if (!r) return 0;
      if (b->redacted) {
        if (!field(d,r,"redactedContent",b->signature)) return 0;
      } else {
        val *t=yyjson_mut_obj_add_obj(d,r,"reasoningText");
        if (!t || !field(d,t,"text",b->data) || (claude && !field(d,t,"signature",b->signature))) return 0;
      }
    } else if (!field(d,p,"text",b->data)) return 0;
  }
  return yyjson_mut_arr_size(list)>before || m->role==PANGU_SYSTEM ||
         yyjson_mut_obj_add_str(d,yyjson_mut_arr_add_obj(d,list),"text","<empty>");
}
static int cache_point(doc *d,val *arr,int hour) {
  val *c=yyjson_mut_obj_add_obj(d,yyjson_mut_arr_add_obj(d,arr),"cachePoint");
  return c && yyjson_mut_obj_add_str(d,c,"type","default") &&
         (!hour || yyjson_mut_obj_add_str(d,c,"ttl","1h"));
}
static int transcript(doc *d,val *root,const pangu_core *request,const pg_model_entry *entry,
                      int claude,int cache,int hour) {
  val *messages=yyjson_mut_obj_add_arr(d,root,"messages"),*last=NULL;
  if (!messages) return 0;
  for (size_t i=0; i<pangu_core_message_count(request); ++i) {
    const pangu_message *m=pangu_core_message_at(request,i);
    if (m->role==PANGU_CUSTOM) continue;
    if (!i && m->role==PANGU_SYSTEM) {
      val *sys=yyjson_mut_arr(d);
      if (!sys || !parts(d,sys,m,entry,claude,NULL)) return 0;
      if (yyjson_mut_arr_size(sys) && (!yyjson_mut_obj_add_val(d,root,"system",sys) ||
          (cache && !cache_point(d,sys,hour)))) return 0;
      continue;
    }
    val *msg=yyjson_mut_arr_add_obj(d,messages),*list=yyjson_mut_obj_add_arr(d,msg,"content");
    if (!list || !yyjson_mut_obj_add_str(d,msg,"role",m->role==PANGU_ASSISTANT ? "assistant" : "user")) return 0;
    last=m->role==PANGU_ASSISTANT ? NULL : list;
    if (m->role!=PANGU_TOOL_RESULT) {
      if (!parts(d,list,m,entry,claude,NULL)) return 0;
      continue;
    }
    val *extra=yyjson_mut_arr(d);
    if (!extra) return 0;
    do {
      val *r=yyjson_mut_obj_add_obj(d,yyjson_mut_arr_add_obj(d,list),"toolResult");
      val *items=yyjson_mut_obj_add_arr(d,r,"content");
      if (!items || !tool_id(d,r,m->tool_call_id) ||
          !yyjson_mut_obj_add_str(d,r,"status",m->is_error ? "error" : "success") ||
          !parts(d,items,m,entry,claude,claude && m->is_error ? extra : NULL)) return 0;
      m=pangu_core_message_at(request,i+1);
      if (m && m->role==PANGU_TOOL_RESULT) ++i;
      else break;
    } while (1);
    while (yyjson_mut_arr_size(extra))
      if (!yyjson_mut_arr_append(list,yyjson_mut_arr_remove_first(extra))) return 0;
  }
  return !cache || !last || cache_point(d,last,hour);
}

static int tools(doc *d,val *root,pangu_core *owner,yyjson_val *o,yyjson_val *meta) {
  yyjson_val *choice=yyjson_obj_get(o,"toolChoice");
  size_t n=pangu_core_active_tool_count(owner);
  if (!n || yyjson_equals_str(choice,"none")) return 1;
  val *cfg=yyjson_mut_obj_add_obj(d,root,"toolConfig"),*items=yyjson_mut_obj_add_arr(d,cfg,"tools");
  if (!items) return 0;
  int supports=yyjson_is_true(yyjson_obj_get(yyjson_obj_get(meta,"compat"),"supportsStrictMode"));
  for (size_t i=0; i<n; ++i) {
    const pangu_tool *t=pangu_core_active_tool_at(owner,i);
    val *spec=yyjson_mut_obj_add_obj(d,yyjson_mut_arr_add_obj(d,items),"toolSpec");
    val *schema=yyjson_mut_obj_add_obj(d,spec,"inputSchema");
    if (!schema || !field(d,spec,"name",t->name) || !field(d,spec,"description",t->description) ||
        !document(d,schema,"json",t->schema_json)) return 0;
    if (supports && t->has_constrained_sampling && t->constrained_sampling) {
      val *v=yyjson_mut_obj_remove_key(schema,"json");
      if (!pg_chat_schema(d,spec,v,1) ||
          !yyjson_mut_obj_add_val(d,schema,"json",yyjson_mut_obj_remove_key(spec,"parameters"))) return 0;
    }
  }
  if (yyjson_equals_str(choice,"any") || yyjson_equals_str(choice,"auto"))
    return yyjson_mut_obj_add_obj(d,yyjson_mut_obj_add_obj(d,cfg,"toolChoice"),
        yyjson_equals_str(choice,"any") ? "any" : "auto")!=NULL;
  if (yyjson_equals_str(yyjson_obj_get(choice,"type"),"tool")) {
    val *tool=yyjson_mut_obj_add_obj(d,yyjson_mut_obj_add_obj(d,cfg,"toolChoice"),"tool");
    yyjson_val *name=yyjson_obj_get(choice,"name");
    return tool && yyjson_is_str(name) && yyjson_mut_obj_add_strcpy(d,tool,"name",yyjson_get_str(name));
  }
  return 1;
}
static int thinking(doc *d,val *root,unsigned level,const char *id,int claude,int gov,
                    yyjson_val *opts,yyjson_val *meta) {
  const char *levels[]={"off","minimal","low","medium","high","xhigh","max"};
  const char *requested=yyjson_get_str(yyjson_obj_get(opts,"reasoning"));
  if (requested) for (unsigned i=0; i<7; ++i) if (!strcmp(requested,levels[i])) level=i;
  if (!level || level>=7 || (!claude && !strstr(id,"gpt-"))) return 1;
  val *fields=yyjson_mut_obj_add_obj(d,root,"additionalModelRequestFields");
  if (!fields) return 0;
  const char *effort=levels[level<2 ? 2 : level];
  const char *mapped=yyjson_get_str(yyjson_obj_get(yyjson_obj_get(meta,"thinkingLevelMap"),levels[level]));
  if (!claude) {
    if (strstr(id,"gpt-oss")) return yyjson_mut_obj_add_str(d,fields,"reasoning_effort",level>4 ? "high" : effort);
    return yyjson_mut_obj_add_strcpy(d,yyjson_mut_obj_add_obj(d,fields,"reasoning"),"effort",mapped ? mapped : effort);
  }
  int native=strstr(id,"opus-4-7") || strstr(id,"opus-4-8") || strstr(id,"opus-5") ||
             strstr(id,"sonnet-5") || strstr(id,"haiku-5") || strstr(id,"fable-5");
  int adaptive=native || strstr(id,"opus-4-6") || strstr(id,"sonnet-4-6");
  val *t=yyjson_mut_obj_add_obj(d,fields,"thinking");
  if (!t || !yyjson_mut_obj_add_str(d,t,"type",adaptive ? "adaptive" : "enabled")) return 0;
  const char *display=yyjson_get_str(yyjson_obj_get(opts,"thinkingDisplay"));
  if (!gov && !yyjson_mut_obj_add_strcpy(d,t,"display",display ? display : "summarized")) return 0;
  const char *beta=NULL;
  if (adaptive) {
    if (!(native && level==5)) effort=mapped ? mapped : level>4 ? "high" : effort;
    if (!yyjson_mut_obj_add_strcpy(d,yyjson_mut_obj_add_obj(d,fields,"output_config"),"effort",effort)) return 0;
    if (!gov && native) {
      if (!yyjson_mut_obj_add_str(d,yyjson_mut_obj_add_obj(d,t,"block_binding"),
                                   "prefix_mismatch_behavior","drop_block")) return 0;
      beta="thinking-binding-controls-2026-08-01";
    }
  } else {
    const unsigned budgets[]={0,1024,2048,8192,16384};
    if (level>4) level=4;
    yyjson_val *budget=yyjson_obj_get(yyjson_obj_get(opts,"thinkingBudgets"),levels[level]);
    if (!yyjson_mut_obj_add_uint(d,t,"budget_tokens",yyjson_is_uint(budget) ?
        yyjson_get_uint(budget) : budgets[level])) return 0;
    if (!yyjson_is_false(yyjson_obj_get(opts,"interleavedThinking"))) beta="interleaved-thinking-2025-05-14";
  }
  return !beta || yyjson_mut_arr_add_str(d,yyjson_mut_obj_add_arr(d,fields,"anthropic_beta"),beta);
}
int pg_bedrock_payload(doc *d,pangu_core *owner,const pangu_core *request,const pg_model_entry *entry,yyjson_val *env) {
  pangu_slice raw=pangu_core_active_options(owner),metadata=entry->model.metadata_json;
  yyjson_doc *opts=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_doc *model=yyjson_read(metadata.data,metadata.len,0);
  yyjson_val *o=yyjson_doc_get_root(opts),*meta=yyjson_doc_get_root(model);
  val *root=yyjson_mut_doc_get_root(d),*cfg=yyjson_mut_obj_add_obj(d,root,"inferenceConfig");
  const char *id=entry->model.id.data;
  if (!strstr(id,"claude") && entry->name.data && strstr(entry->name.data,"Claude")) id=entry->name.data;
  int claude=strstr(id,"claude") || strstr(id,"Claude");
  const char *retention=yyjson_get_str(yyjson_obj_get(o,"cacheRetention"));
  if (!retention) retention=getenv("PI_CACHE_RETENTION");
  int hour=retention && !strcmp(retention,"long");
  const char *force=pg_bedrock_env(env,"AWS_BEDROCK_FORCE_CACHE");
  int cache=(!retention || strcmp(retention,"none")) && (claude ?
      (strstr(id,"-4-") || strstr(id,"-5") || strstr(id,"3-7-sonnet") || strstr(id,"3-5-haiku")) :
      (force && !strcmp(force,"1")));
  yyjson_val *max=yyjson_obj_get(o,"maxTokens"),*temp=yyjson_obj_get(o,"temperature");
  yyjson_val *tags=yyjson_obj_get(o,"requestMetadata");
  char region[64];
  int ok=cfg && model && (!raw.len || yyjson_is_obj(o)) &&
      pg_bedrock_region(region,(pangu_slice){0},raw,entry->model.id,env) &&
      ((!max && !claude) || yyjson_mut_obj_add_uint(d,cfg,"maxTokens",max ? yyjson_get_uint(max) : entry->max_tokens)) &&
      (!temp || yyjson_mut_obj_add_real(d,cfg,"temperature",yyjson_get_num(temp))) &&
      (!tags || yyjson_mut_obj_add_val(d,root,"requestMetadata",yyjson_val_mut_copy(d,tags))) &&
      transcript(d,root,request,entry,claude,cache,hour) && tools(d,root,owner,o,meta) &&
      (!entry->reasoning || thinking(d,root,pangu_core_active_thinking(owner),id,claude,
                                      !strncmp(region,"us-gov-",7),o,meta));
  yyjson_doc_free(model);
  yyjson_doc_free(opts);
  return ok;
}

pangu_status pg_bedrock_headers(struct curl_slist **headers,pangu_slice raw) {
  if (!raw.len) return PANGU_OK;
  yyjson_doc *options=yyjson_read(raw.data,raw.len,0);
  yyjson_val *values=yyjson_obj_get(yyjson_doc_get_root(options),"headers"),*k,*v;
  size_t i,n;
  pangu_status st=PANGU_OK;
  yyjson_obj_foreach(values,i,n,k,v) {
    const char *key=yyjson_get_str(k),*value=yyjson_get_str(v);
    if (!*key || !value || strspn(key,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.")!=yyjson_get_len(k) ||
        strlen(value)!=yyjson_get_len(v) || strpbrk(value,"\r\n")) { st=PANGU_INVALID; break; }
    if (curl_strnequal(key,"x-amz-",6) || curl_strequal(key,"host") || curl_strequal(key,"authorization") ||
        curl_strequal(key,"content-length") || curl_strequal(key,"transfer-encoding")) continue;
    buffer line={0};
    struct curl_slist *next=ADD(&line,key) && ADD(&line,": ") && ADD(&line,value) ?
        curl_slist_append(*headers,line.data) : NULL;
    free(line.data);
    if (!next) { st=PANGU_NOMEM; break; }
    *headers=next;
  }
  yyjson_doc_free(options);
  return st;
}
