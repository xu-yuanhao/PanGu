/* Pi d5b3de22 amazon-bedrock.ts + AWS JS defaultProvider, fromHttp,
 * fromTokenFile and AssumeRoleWithWebIdentity. Resolve anew for each model
 * request: a rotated file or expired identity is never cached between runs. */
#include "bedrock-role.h"
#ifdef PG_STS_EXPAT
#include <expat.h>
#elif defined(PG_BEDROCK_STS)
#include <libxml/parser.h>
#endif
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define ADD(b,s) pg_chat_append(b,s,strlen(s))
#define LIMIT 65536

static void wipe(buffer *b) {
  volatile char *p=b->data;
  for (size_t i=0;i<b->len;i++) p[i]=0;
  free(b->data);
  *b=(buffer){0};
}
void pg_bedrock_role_clear(pg_bedrock_role *r) {
  wipe(&r->access);
  wipe(&r->secret);
  wipe(&r->token);
  wipe(&r->proof);
}

static int present(const char *s) { return s && *s; }
static int printable(const char *s,int spaces) {
  if (!present(s) || strlen(s)>LIMIT) return 0;
  for (;*s;s++) if (*s<(spaces ? 32 : 33) || (unsigned char)*s>126) return 0;
  return 1;
}

enum destination { CONTAINER, STS, MODEL };
/* Validate with the same parser used by the transfer. Never allow userinfo,
 * non-HTTP schemes, plaintext off-host STS/model requests or redirects. */
static int allowed(const char *url,enum destination kind,const char *sts_host) {
  if (!printable(url,0) || strpbrk(url,"#\\") ||
      (strncmp(url,"http://",7) && strncmp(url,"https://",8))) return 0;
  CURLU *u=curl_url();
  char *host=NULL,*scheme=NULL,*zone=NULL;
  int ok=0;
  if (!u || curl_url_set(u,CURLUPART_URL,url,CURLU_DISALLOW_USER) ||
      curl_url_get(u,CURLUPART_HOST,&host,0) || curl_url_get(u,CURLUPART_SCHEME,&scheme,0) ||
      curl_url_get(u,CURLUPART_ZONEID,&zone,0)!=CURLUE_NO_ZONEID) goto done;
  unsigned char ipv4[4];
  int local=curl_strequal(host,"localhost") || !strcmp(host,"[::1]") ||
            (!uv_inet_pton(AF_INET,host,ipv4) && ipv4[0]==127);
  int metadata=!strcmp(host,"169.254.170.2") || !strcmp(host,"169.254.170.23") ||
               curl_strequal(host,"[fd00:ec2::23]");
  int tls=!strcmp(scheme,"https");
  ok=local || (kind==CONTAINER && metadata) ||
     (tls && (kind!=STS || curl_strequal(host,sts_host)));
done:
  curl_free(host);
  curl_free(scheme);
  curl_free(zone);
  curl_url_cleanup(u);
  return ok;
}

static int relative_ok(const char *s) {
  return printable(s,0) && *s=='/' && s[1]!='/' && !strpbrk(s,"#\\");
}
int pg_bedrock_role_configured(yyjson_val *env) {
  /* A scoped value with an embedded NUL must not look absent and select
   * a different identity or the default regional STS endpoint. JSON null
   * is the explicit profile mask for inherited settings. */
  static const char *const keys[]={
    "AWS_ACCESS_KEY_ID","AWS_SECRET_ACCESS_KEY","AWS_ROLE_ARN","AWS_ROLE_SESSION_NAME",
    "AWS_WEB_IDENTITY_TOKEN_FILE","AWS_ENDPOINT_URL_STS","AWS_CONTAINER_CREDENTIALS_FULL_URI",
    "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI","AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE",
    "AWS_CONTAINER_AUTHORIZATION_TOKEN"
  };
  for (size_t i=0;i<sizeof(keys)/sizeof(*keys);++i) {
    yyjson_val *v=yyjson_obj_get(env,keys[i]);
    if (v && !yyjson_is_null(v) &&
        (!yyjson_is_str(v) || strlen(yyjson_get_str(v))!=yyjson_get_len(v))) return 0;
  }
  if (present(pg_bedrock_env(env,"AWS_ACCESS_KEY_ID")) ||
      present(pg_bedrock_env(env,"AWS_SECRET_ACCESS_KEY"))) return 0;
  const char *file=pg_bedrock_env(env,"AWS_WEB_IDENTITY_TOKEN_FILE");
  const char *arn=pg_bedrock_env(env,"AWS_ROLE_ARN");
  if (present(file) || present(arn)) {
#ifdef PG_BEDROCK_STS
    return present(file) && printable(arn,0);
#else
    return 0; /* Never select a container role in place of an explicit web identity. */
#endif
  }
  const char *rel=pg_bedrock_env(env,"AWS_CONTAINER_CREDENTIALS_RELATIVE_URI");
  if (present(rel)) return relative_ok(rel);
  return allowed(pg_bedrock_env(env,"AWS_CONTAINER_CREDENTIALS_FULL_URI"),CONTAINER,NULL);
}

/* Bound the read and reject special files; follow projected token symlinks. */
static pangu_status read_proof(buffer *proof,const char *path) {
  uv_fs_t req;
  int flags=UV_FS_O_RDONLY;
#ifdef UV_FS_O_NONBLOCK
  flags|=UV_FS_O_NONBLOCK;
#endif
  uv_file fd=uv_fs_open(NULL,&req,path,flags,0,NULL);
  uv_fs_req_cleanup(&req);
  if (fd<0) return PANGU_MODEL_ERROR;
  int rc=uv_fs_fstat(NULL,&req,fd,NULL);
  size_t n=rc ? 0 : (size_t)req.statbuf.st_size;
  int valid=!rc && (req.statbuf.st_mode&0170000)==0100000 && n && n<=LIMIT;
  uv_fs_req_cleanup(&req);
  pangu_status st=PANGU_MODEL_ERROR;
  if (valid) {
    proof->data=malloc(n+1);
    if (!proof->data) st=PANGU_NOMEM;
    else {
      proof->capacity=n+1;
      uv_buf_t b=uv_buf_init(proof->data,(unsigned)n+1);
      int got=uv_fs_read(NULL,&req,fd,&b,1,0,NULL);
      uv_fs_req_cleanup(&req);
      if (got>0) proof->len=(size_t)got;
      if (got==(int)n && !memchr(proof->data,0,n)) {
        while (proof->len && (proof->data[proof->len-1]=='\r' || proof->data[proof->len-1]=='\n'))
          proof->len--;
        proof->data[proof->len]=0;
        st=PANGU_OK;
      }
    }
  }
  uv_fs_close(NULL,&req,fd,NULL);
  uv_fs_req_cleanup(&req);
  return st;
}

/* AWS returns RFC3339 UTC. Validate the calendar first; curl_getdate accepts
 * looser wire formats and normalizes some invalid dates. */
static int fresh(const char *s) {
  static const char *months[]={"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  static const int days[]={31,28,31,30,31,30,31,31,30,31,30,31};
  const char *mask="0000-00-00T00:00:00";
  if (!s || strlen(s)<20) return 0;
  for (int i=0;mask[i];i++)
    if (mask[i]=='0' ? s[i]<'0' || s[i]>'9' : mask[i]!=s[i]) return 0;
  int y=atoi(s),m=atoi(s+5),d=atoi(s+8);
  int leap=!(y%4) && (y%100 || !(y%400));
  if (y<1970 || m<1 || m>12 || d<1 || d>days[m-1]+(m==2 && leap) ||
      atoi(s+11)>23 || atoi(s+14)>59 || s[17]>'5') return 0;
  const char *zone=s+19;
  if (*zone=='.') {
    size_t n=strspn(++zone,"0123456789");
    if (!n) return 0;
    zone+=n;
  }
  int offset=0;
  if (strcmp(zone,"Z")) {
    if ((*zone!='+' && *zone!='-') || strlen(zone)!=6 || zone[3]!=':' ||
        strspn(zone+1,"0123456789")!=2 || strspn(zone+4,"0123456789")!=2 ||
        atoi(zone+1)>23 || atoi(zone+4)>59) return 0;
    offset=(atoi(zone+1)*60+atoi(zone+4))*(*zone=='-' ? -60 : 60);
  }
  char stamp[40];
  snprintf(stamp,sizeof(stamp),"%02d %s %.4s %.8s GMT",d,months[m-1],s,s+11);
  time_t now=time(NULL),expires=curl_getdate(stamp,NULL);
  return now!=(time_t)-1 && expires!=(time_t)-1 && difftime(expires,now)>offset;
}

static pangu_status accept_role(pg_bedrock_role *r,const char *access,const char *secret,
                                const char *token,const char *expiration) {
  if (!printable(access,0) || strpbrk(access,"/:,") || !printable(secret,0) ||
      !printable(token,0) || !fresh(expiration)) return PANGU_MODEL_ERROR;
  return ADD(&r->access,access) && ADD(&r->secret,secret) && ADD(&r->token,token) ?
         PANGU_OK : PANGU_NOMEM;
}
static const char *field(yyjson_val *obj,const char *name) {
  yyjson_val *key,*v;
  const char *found=NULL;
  size_t i,n;
  yyjson_obj_foreach(obj,i,n,key,v) {
    if (!yyjson_equals_str(key,name)) continue;
    if (found || !yyjson_is_str(v) || yyjson_get_len(v)!=strlen(yyjson_get_str(v))) return NULL;
    found=yyjson_get_str(v);
  }
  return found;
}
static pangu_status from_json(pg_bedrock_role *r,const buffer *response) {
  yyjson_doc *doc=yyjson_read(response->data,response->len,0);
  yyjson_val *obj=yyjson_doc_get_root(doc);
  pangu_status st=accept_role(r,field(obj,"AccessKeyId"),field(obj,"SecretAccessKey"),
                              field(obj,"Token"),field(obj,"Expiration"));
  yyjson_doc_free(doc);
  return st;
}

#ifdef PG_STS_EXPAT
/* Match direct children by local name, exactly once, like the DOM adapter.
 * A character reference can split one text node across several callbacks. */
typedef struct {
  unsigned depth, matched, seen, active;
  buffer fields[4];
  pangu_status error;
} sts_xml;

static void XMLCALL sts_open(void *ctx,const char *name,const char **attrs) {
  static const char *const path[]={"AssumeRoleWithWebIdentityResponse",
    "AssumeRoleWithWebIdentityResult","Credentials",
    "AccessKeyId","SecretAccessKey","SessionToken","Expiration"};
  sts_xml *x=ctx;
  (void)attrs;
  const char *local=strrchr(name,'\x1f');
  if (local) name=local+1;
  unsigned parent=x->depth++;
  if (x->error) return;
  if (x->active) { x->error=PANGU_MODEL_ERROR; return; }
  if (parent!=x->matched || parent>3) return;
  for (unsigned i=parent;i<(parent==3 ? 7 : parent+1);++i) {
    if (strcmp(name,path[i])) continue;
    if (x->seen & (1u<<i)) { x->error=PANGU_MODEL_ERROR; return; }
    x->seen|=1u<<i;
    if (i<3) x->matched++;
    else x->active=i-2;
    break;
  }
}
static void XMLCALL sts_close(void *ctx,const char *name) {
  sts_xml *x=ctx;
  (void)name;
  if (x->depth==4) x->active=0;
  if (x->depth==x->matched) x->matched--;
  x->depth--;
}
static void XMLCALL sts_text(void *ctx,const char *text,int len) {
  sts_xml *x=ctx;
  if (!x->error && x->active && !pg_chat_append(&x->fields[x->active-1],text,(size_t)len))
    x->error=PANGU_NOMEM;
}
static void XMLCALL sts_instruction(void *ctx,const char *target,const char *data) {
  sts_xml *x=ctx;
  (void)target; (void)data;
  if (x->active) x->error=PANGU_MODEL_ERROR;
}
static pangu_status from_xml(pg_bedrock_role *r,const buffer *response) {
  if (!response->data || response->len>LIMIT || memchr(response->data,0,response->len) ||
      strstr(response->data,"<!")) return PANGU_MODEL_ERROR;
  XML_Parser parser=XML_ParserCreateNS("UTF-8",'\x1f');
  if (!parser) return PANGU_NOMEM;
  sts_xml x={0};
  XML_SetUserData(parser,&x);
  XML_SetElementHandler(parser,sts_open,sts_close);
  XML_SetCharacterDataHandler(parser,sts_text);
  XML_SetProcessingInstructionHandler(parser,sts_instruction);
  if (XML_Parse(parser,response->data,(int)response->len,1)!=XML_STATUS_OK)
    x.error=XML_GetErrorCode(parser)==XML_ERROR_NO_MEMORY ? PANGU_NOMEM : PANGU_MODEL_ERROR;
  XML_ParserFree(parser);
  pangu_status status=x.error;
  if (!status) status=x.seen==127 ? accept_role(r,x.fields[0].data,x.fields[1].data,
                       x.fields[2].data,x.fields[3].data) : PANGU_MODEL_ERROR;
  for (unsigned i=0;i<4;++i) wipe(&x.fields[i]);
  return status;
}
#elif defined(PG_BEDROCK_STS)
static xmlNode *child(xmlNode *parent,const char *name) {
  xmlNode *found=NULL;
  for (xmlNode *n=parent ? parent->children : NULL;n;n=n->next) {
    if (n->type!=XML_ELEMENT_NODE || !xmlStrEqual(n->name,BAD_CAST name)) continue;
    if (found) return NULL;
    found=n;
  }
  return found;
}
static const char *value(xmlNode *parent,const char *name) {
  xmlNode *n=child(parent,name);
  if (!n || !n->children || n->children->next || n->children->type!=XML_TEXT_NODE) return NULL;
  return (const char *)n->children->content;
}
static pangu_status from_xml(pg_bedrock_role *r,const buffer *response) {
  const char *raw=response->data;
  if (!raw || memchr(raw,0,response->len) || strstr(raw,"<!")) return PANGU_MODEL_ERROR;
  xmlDoc *doc=xmlReadMemory(raw,(int)response->len,NULL,"UTF-8",
                           XML_PARSE_NONET|XML_PARSE_NOERROR|XML_PARSE_NOWARNING);
  if (!doc) return PANGU_MODEL_ERROR;
  xmlNode *root=xmlDocGetRootElement(doc);
  pangu_status st=PANGU_MODEL_ERROR;
  if (!doc->intSubset && !doc->extSubset && root &&
      xmlStrEqual(root->name,BAD_CAST "AssumeRoleWithWebIdentityResponse")) {
    xmlNode *c=child(child(root,"AssumeRoleWithWebIdentityResult"),"Credentials");
    st=accept_role(r,value(c,"AccessKeyId"),value(c,"SecretAccessKey"),
                   value(c,"SessionToken"),value(c,"Expiration"));
  }
  xmlFreeDoc(doc);
  return st;
}

#else
static pangu_status from_xml(pg_bedrock_role *r,const buffer *response) {
  (void)r; (void)response;
  return PANGU_MODEL_ERROR;
}
#endif

typedef struct { buffer body; pangu_status status; } reply;
static size_t receive(char *p,size_t size,size_t count,void *ctx) {
  reply *response=ctx;
  if (size && count>(LIMIT-response->body.len)/size) {
    response->status=PANGU_MODEL_ERROR;
    return 0;
  }
  if (!pg_chat_append(&response->body,p,size*count)) {
    response->status=PANGU_NOMEM;
    return 0;
  }
  return size*count;
}

static pangu_status prepare_sts(pg_bedrock_role *r,yyjson_val *env,const char *region,
                                CURL *curl,buffer *url,buffer *form) {
  const char *arn=pg_bedrock_env(env,"AWS_ROLE_ARN");
  const char *path=pg_bedrock_env(env,"AWS_WEB_IDENTITY_TOKEN_FILE");
  const char *session=pg_bedrock_env(env,"AWS_ROLE_SESSION_NAME");
  const char *endpoint=pg_bedrock_env(env,"AWS_ENDPOINT_URL_STS");
  if (!printable(arn,0) || !present(path)) return PANGU_MODEL_ERROR;
  char host[128],generated[64];
  snprintf(host,sizeof(host),"sts.%s.amazonaws.com%s",region,!strncmp(region,"cn-",3) ? ".cn" : "");
  if (present(endpoint)) {
    if (!allowed(endpoint,STS,host)) return PANGU_MODEL_ERROR;
    if (!ADD(url,endpoint)) return PANGU_NOMEM;
  } else if (!ADD(url,"https://") || !ADD(url,host) || !ADD(url,"/")) return PANGU_NOMEM;
  if (!present(session)) {
    uv_timeval64_t now;
    if (uv_gettimeofday(&now)) return PANGU_MODEL_ERROR;
    snprintf(generated,sizeof(generated),"pangu-session-%lld",(long long)now.tv_sec*1000+now.tv_usec/1000);
    session=generated;
  }
  if (strlen(session)<2 || strlen(session)>64 ||
      strspn(session,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+=,.@-")!=strlen(session))
    return PANGU_MODEL_ERROR;
  pangu_status st=read_proof(&r->proof,path);
  if (st) return st;
  if (!printable(r->proof.data,0)) return PANGU_MODEL_ERROR;
  char *a=curl_easy_escape(curl,arn,0),*s=curl_easy_escape(curl,session,0);
  char *t=curl_easy_escape(curl,r->proof.data,0);
  int ok=a && s && t && ADD(form,"Action=AssumeRoleWithWebIdentity&Version=2011-06-15&RoleArn=") &&
         ADD(form,a) && ADD(form,"&RoleSessionName=") && ADD(form,s) && ADD(form,"&WebIdentityToken=") && ADD(form,t);
  curl_free(a);
  curl_free(s);
  curl_free(t);
  return ok ? PANGU_OK : PANGU_NOMEM;
}
static pangu_status prepare_container(pg_bedrock_role *r,yyjson_val *env,buffer *url,
                                      struct curl_slist **headers) {
  const char *rel=pg_bedrock_env(env,"AWS_CONTAINER_CREDENTIALS_RELATIVE_URI");
  const char *full=pg_bedrock_env(env,"AWS_CONTAINER_CREDENTIALS_FULL_URI");
  const char *path=pg_bedrock_env(env,"AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE");
  const char *token=pg_bedrock_env(env,"AWS_CONTAINER_AUTHORIZATION_TOKEN");
  if (present(rel)) {
    if (!relative_ok(rel)) return PANGU_MODEL_ERROR;
    if (!ADD(url,"http://169.254.170.2") || !ADD(url,rel)) return PANGU_NOMEM;
  } else {
    if (!allowed(full,CONTAINER,NULL)) return PANGU_MODEL_ERROR;
    if (!ADD(url,full)) return PANGU_NOMEM;
  }
  if (present(path)) {
    pangu_status st=read_proof(&r->proof,path);
    if (st) return st;
  } else if (present(token)) {
    if (!printable(token,1)) return PANGU_MODEL_ERROR;
    if (!ADD(&r->proof,token)) return PANGU_NOMEM;
  } else return PANGU_OK;
  if (!printable(r->proof.data,1)) return PANGU_MODEL_ERROR;
  buffer line={0};
  if (ADD(&line,"Authorization: ") && ADD(&line,r->proof.data))
    *headers=curl_slist_append(NULL,line.data);
  wipe(&line);
  return *headers ? PANGU_OK : PANGU_NOMEM;
}

static pangu_status check_cancel(stream_state *s) {
  if (pangu_core_is_cancelled(s->owner)) return PANGU_CANCELLED;
  if (s->config->poll) {
    pangu_status st=s->config->poll(s->config->poll_ctx,s->owner);
    if (st) return st;
  }
  return pangu_core_is_cancelled(s->owner) ? PANGU_CANCELLED : PANGU_OK;
}

pangu_status pg_bedrock_role_resolve(pg_bedrock_role *r,stream_state *s,const char *region,
                                     const char *model_url,CURLcode (*perform)(CURL *,stream_state *)) {
  yyjson_val *env=s->bedrock_env;
  if (!allowed(model_url,MODEL,NULL) || !pg_bedrock_role_configured(env)) return PANGU_MODEL_ERROR;
  /* An HTTP loopback model is local only if no proxy would see the
   * signed request. Reject that combination; never override proxy policy. */
  if (!strncmp(model_url,"http://",7)) {
    buffer proxy={0};
    pangu_status rc=pg_proxy_url(model_url,env,&proxy);
    free(proxy.data);
    if (rc || proxy.len) return rc ? rc : PANGU_MODEL_ERROR;
  }
  pangu_status st=check_cancel(s);
  if (st) return st;
  int web=present(pg_bedrock_env(env,"AWS_WEB_IDENTITY_TOKEN_FILE"));
  /* A separate easy handle keeps SigV4, model headers, proxies, redirects,
   * payload observers and provider error reporting out of the exchange. */
  CURL *curl=curl_easy_init();
  if (!curl) return PANGU_NOMEM;
  struct curl_slist *headers=NULL;
  buffer url={0},form={0};
  reply response={0};
  st=web ? prepare_sts(r,env,region,curl,&url,&form) :
           prepare_container(r,env,&url,&headers);
  if (st) goto done;
  long timeout=s->config->timeout_ms>0 ? s->config->timeout_ms : 120000L;
  pangu_slice options=pangu_core_active_options(s->owner);
  if (options.len) {
    yyjson_doc *doc=yyjson_read(options.data,options.len,0);
    if (!doc) { st=PANGU_NOMEM; goto done; }
    uint64_t ms=yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(doc),"timeoutMs"));
    if (ms && ms<(uint64_t)timeout) timeout=(long)ms;
    yyjson_doc_free(doc);
  }
  if (timeout>(web ? 10000L : 1000L)) timeout=web ? 10000L : 1000L;
#define SET(k,v) do { if (curl_easy_setopt(curl,k,v)!=CURLE_OK) { st=PANGU_MODEL_ERROR; goto done; } } while (0)
  SET(CURLOPT_URL,url.data);
  SET(CURLOPT_PROTOCOLS_STR,"http,https");
  SET(CURLOPT_PROXY,"");
  SET(CURLOPT_FOLLOWLOCATION,0L);
  SET(CURLOPT_SSL_VERIFYPEER,1L);
  SET(CURLOPT_SSL_VERIFYHOST,2L);
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_TIMEOUT_MS,timeout);
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,&response);
  if (web) SET(CURLOPT_POSTFIELDS,form.data);
  else if (headers) SET(CURLOPT_HTTPHEADER,headers);
#undef SET
  st=check_cancel(s);
  if (!st) {
    CURLcode rc=perform(curl,s);
    long http=0;
    st=s->status ? s->status : check_cancel(s);
    if (!st) {
      if (response.status) st=response.status;
      else if (rc==CURLE_OUT_OF_MEMORY) st=PANGU_NOMEM;
      else if (rc || curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&http) || http!=200) st=PANGU_MODEL_ERROR;
      else st=web ? from_xml(r,&response.body) : from_json(r,&response.body);
    }
  }
done:
  curl_easy_cleanup(curl);
  curl_slist_free_all(headers);
  wipe(&response.body);
  wipe(&form);
  free(url.data);
  return st;
}
