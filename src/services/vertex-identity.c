/* google-auth-library 10.6.2 googleauth, identitypoolclient, baseexternalclient,
 * computeclient; gcp-metadata 8.1.2. One client per stream, no shared tokens. */
#include "vertex-identity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define SCOPE "https://www.googleapis.com/auth/cloud-platform"
#define STS_URL "https://sts.googleapis.com/v1/token"
#define IAM_PREFIX "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
#define IAM_SUFFIX ":generateAccessToken"
#define MAX_BODY 1048576u

typedef struct {
  const pg_oauth_config *cfg;
  pangu_core *owner;
  CURL *curl;
  uint64_t start;
  pangu_status status;
  int flavor;
  buffer reply;
} exchange;

static void clear(buffer *b) {
  pg_vertex_wipe(b->data,b->len);
  free(b->data);
  *b=(buffer){0};
}
static int add(buffer *b,const char *s) {
  return pg_chat_append(b,s,strlen(s));
}
static int interrupted(exchange *e) {
  if (!e->status && e->cfg && e->cfg->poll)
    e->status=e->cfg->poll(e->cfg->poll_ctx,e->owner);
  if (pangu_core_is_cancelled(e->owner)) e->status=PANGU_CANCELLED;
  if (!e->status && uv_hrtime()-e->start>=UINT64_C(15000000000)) e->status=PANGU_MODEL_ERROR;
  return e->status!=PANGU_OK;
}
static int progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a;(void)b;(void)c;(void)d;
  return interrupted(ctx);
}
static size_t receive(char *data,size_t size,size_t count,void *ctx) {
  exchange *e=ctx;
  if (!size || count>(MAX_BODY-e->reply.len)/size) return 0;
  if (!pg_chat_append(&e->reply,data,size*count)) {
    e->status=PANGU_NOMEM;
    return 0;
  }
  return size*count;
}
static size_t flavor(char *data,size_t size,size_t count,void *ctx) {
  exchange *e=ctx;
  size_t n=size*count;
  const char name[]="Metadata-Flavor:";
  if (n>=5 && !memcmp(data,"HTTP/",5)) e->flavor=0;
  if (n>=sizeof(name)-1 && curl_strnequal(data,name,sizeof(name)-1)) {
    size_t a=sizeof(name)-1,b=n;
    while (a<b && (data[a]==' ' || data[a]=='\t')) a++;
    while (b>a && strchr("\r\n\t ",data[b-1])) b--;
    e->flavor=b-a==6 && !memcmp(data+a,"Google",6);
  }
  return n;
}
/* Each step gets only its own headers. No redirects, cloud proxy discovery
 * for link-local requests, model callbacks, or raw error-body diagnostics. */
static pangu_status request(exchange *e,const char *url,const char *body,
                            struct curl_slist *headers,yyjson_val *basic,int compute) {
  clear(&e->reply);
  if (interrupted(e)) return e->status;
  long left=15000L-(long)((uv_hrtime()-e->start)/1000000);
  if (left<=0) return PANGU_MODEL_ERROR;
  CURL *curl=e->curl;
  curl_easy_reset(curl);
  e->flavor=0;
#define SET(k,x) do { if (curl_easy_setopt(curl,k,x)!=CURLE_OK) return PANGU_MODEL_ERROR; } while (0)
  SET(CURLOPT_URL,url);
  SET(CURLOPT_PROTOCOLS_STR,"https,http");
  SET(CURLOPT_FOLLOWLOCATION,0L);
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_TIMEOUT_MS,compute && left>3000 ? 3000L : left);
  SET(CURLOPT_HTTPHEADER,headers);
  if (body) SET(CURLOPT_POSTFIELDS,body);
  if (basic) {
    const char *secret=pg_vertex_field(basic,"client_secret");
    SET(CURLOPT_HTTPAUTH,(long)CURLAUTH_BASIC);
    SET(CURLOPT_USERNAME,pg_vertex_field(basic,"client_id"));
    SET(CURLOPT_PASSWORD,secret ? secret : "");
  }
  if (!strncmp(url,"http://",7)) SET(CURLOPT_PROXY,"");
  if (compute) {
    SET(CURLOPT_HEADERFUNCTION,flavor);
    SET(CURLOPT_HEADERDATA,e);
  }
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,e);
  SET(CURLOPT_XFERINFOFUNCTION,progress);
  SET(CURLOPT_XFERINFODATA,e);
  SET(CURLOPT_NOPROGRESS,0L);
#undef SET
  long code=0;
  CURLcode rc=curl_easy_perform(curl);
  if (interrupted(e)) return e->status;
  if (rc==CURLE_OUT_OF_MEMORY) return PANGU_NOMEM;
  if (rc || curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&code) ||
      code<200 || code>=300 || (compute && !e->flavor)) return PANGU_MODEL_ERROR;
  return PANGU_OK;
}
static int safe_value(const char *s) {
  if (!s || !*s) return 0;
  for (;*s;s++) if ((unsigned char)*s<32 || *s==127) return 0;
  return 1;
}
static pangu_status header(struct curl_slist **list,const char *key,const char *value) {
  buffer b={0};
  if (!safe_value(value)) return PANGU_MODEL_ERROR;
  struct curl_slist *node=NULL;
  if (add(&b,key) && add(&b,": ") && add(&b,value)) node=curl_slist_append(*list,b.data);
  clear(&b);
  if (!node) return PANGU_NOMEM;
  *list=node;
  return PANGU_OK;
}
static void free_headers(struct curl_slist *list) {
  for (struct curl_slist *p=list;p;p=p->next) pg_vertex_wipe(p->data,strlen(p->data));
  curl_slist_free_all(list);
}
/* IAM Credentials emits RFC3339 UTC, optionally with fractional seconds.
 * Compare at second resolution; never use the platform's local time zone. */
static int future(const char *s) {
  if (!s || strlen(s)<20 || strspn(s,"0123456789-T:")!=19) return 0;
  for (int i=0;i<19;i++) {
    char c="0000-00-00T00:00:00"[i];
    if (c=='0' ? (s[i]<'0' || s[i]>'9') : s[i]!=c) return 0;
  }
  const char *suffix=s+19;
  if (*suffix=='.') {
    size_t n=strspn(++suffix,"0123456789");
    if (!n || n>9) return 0;
    suffix+=n;
  }
  int y,m,d,h,min,sec;
  if (strcmp(suffix,"Z") || sscanf(s,"%4d-%2d-%2dT%2d:%2d:%2d",&y,&m,&d,&h,&min,&sec)!=6)
    return 0;
  static const int days[]={0,31,28,31,30,31,30,31,31,30,31,30,31};
  int leap=y%4==0 && (y%100!=0 || y%400==0);
  if (m<1 || m>12 || d<1 || d>days[m]+(m==2 && leap) || h>23 || min>59 || sec>59) return 0;
  time_t now=time(NULL);
  struct tm utc;
#ifdef _WIN32
  if (gmtime_s(&utc,&now)) return 0;
#else
  if (!gmtime_r(&now,&utc)) return 0;
#endif
  char stamp[24];
  return strftime(stamp,sizeof(stamp),"%Y-%m-%dT%H:%M:%S",&utc)==19 && strncmp(s,stamp,19)>0;
}
static pangu_status read_token(exchange *e,int iam,buffer *token) {
  yyjson_doc *json=yyjson_read(e->reply.data,e->reply.len,0);
  yyjson_val *root=yyjson_doc_get_root(json);
  const char *value=pg_vertex_field(root,iam ? "accessToken" : "access_token");
  yyjson_val *ttl=yyjson_obj_get(root,"expires_in");
  int valid=iam ? future(pg_vertex_field(root,"expireTime")) :
      (!ttl || (yyjson_is_uint(ttl) && yyjson_get_uint(ttl)>0));
  pangu_status st=PANGU_MODEL_ERROR;
  if (safe_value(value) && !strchr(value,' ') && valid)
    st=add(token,value) ? PANGU_OK : PANGU_NOMEM;
  yyjson_doc_free(json);
  clear(&e->reply);
  return st;
}
static int loopback(const char *host) {
  if (strncmp(host,"127.0.0.1:",10)) return 0;
  const char *s=host+10;
  return *s && strlen(s)<=5 && strspn(s,"0123456789")==strlen(s) && atoi(s)>0 && atoi(s)<=65535;
}
static pangu_status compute_token(exchange *e,buffer *token) {
  const char *mode=getenv("METADATA_SERVER_DETECTION");
  if (mode && *mode && !curl_strequal(mode,"assume-present") && !curl_strequal(mode,"ping-only"))
    return PANGU_MODEL_ERROR;
  const char *host=getenv("GCE_METADATA_IP");
  if (!host || !*host) host=getenv("GCE_METADATA_HOST");
  if (!host || !*host) host="169.254.169.254";
  if (!strncmp(host,"http://",7)) host+=7;
  if (strcmp(host,"169.254.169.254") && strcmp(host,"metadata.google.internal") &&
      strcmp(host,"metadata.google.internal.") && !loopback(host)) return PANGU_MODEL_ERROR;
  buffer url={0};
  struct curl_slist *headers=NULL;
  pangu_status st=header(&headers,"Metadata-Flavor","Google");
  if (!st && (!add(&url,"http://") || !add(&url,host) ||
      !add(&url,"/computeMetadata/v1/instance/service-accounts/default/token"
                "?scopes=https%3A%2F%2Fwww.googleapis.com%2Fauth%2Fcloud-platform"))) st=PANGU_NOMEM;
  /* The token GET itself also verifies residency (response flavor). */
  if (!st) st=request(e,url.data,NULL,headers,NULL,1);
  if (!st) st=read_token(e,0,token);
  free_headers(headers);
  clear(&url);
  return st;
}
/* ADC files are owner-supplied. Limit URL subject sources to HTTPS,
 * loopback and the documented Azure managed identity endpoint. */
static int source_url(const char *url) {
  if (!safe_value(url) || strpbrk(url,"@#\\ ")) return 0;
  if (!strncmp(url,"https://",8) && url[8] && url[8]!='/') return 1;
  const char azure[]="http://169.254.169.254/metadata/identity/oauth2/token?";
  if (!strncmp(url,azure,sizeof(azure)-1)) return 1;
  if (strncmp(url,"http://",7)) return 0;
  size_t n=strcspn(url+7,"/?");
  if (n>=16) return 0;
  char host[16]={0};
  memcpy(host,url+7,n);
  return loopback(host);
}
static pangu_status url_subject(exchange *e,const char *url,yyjson_val *headers) {
  if (!source_url(url) || (headers && !yyjson_is_obj(headers))) return PANGU_MODEL_ERROR;
  size_t i,n;
  yyjson_val *key,*value;
  struct curl_slist *list=NULL;
  pangu_status st=PANGU_OK;
  yyjson_obj_foreach(headers,i,n,key,value) {
    const char *name=yyjson_get_str(key);
    const char *v=yyjson_get_str(value);
    if (!*name || strspn(name,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
        !=yyjson_get_len(key) || !v || strlen(v)!=yyjson_get_len(value) ||
        curl_strequal(name,"Host") || curl_strequal(name,"Content-Length") ||
        curl_strequal(name,"Transfer-Encoding") || curl_strequal(name,"Proxy-Authorization")) {
      st=PANGU_MODEL_ERROR;
      break;
    }
    st=header(&list,name,v);
    if (st) break;
  }
  if (!st) st=request(e,url,NULL,list,NULL,0);
  free_headers(list);
  return st;
}
static pangu_status file_subject(exchange *e,const char *path) {
  uv_fs_t req;
  int rc=uv_fs_stat(NULL,&req,path,NULL);
  int valid=!rc && (req.statbuf.st_mode&S_IFMT)==S_IFREG && req.statbuf.st_size<=MAX_BODY;
  uv_fs_req_cleanup(&req);
  if (!valid) return PANGU_MODEL_ERROR;
  int fd=uv_fs_open(NULL,&req,path,O_RDONLY,0,NULL);
  uv_fs_req_cleanup(&req);
  if (fd<0) return PANGU_MODEL_ERROR;
  char data[4096];
  pangu_status st=PANGU_OK;
  for (;;) {
    if (interrupted(e)) { st=e->status; break; }
    uv_buf_t buf=uv_buf_init(data,sizeof(data));
    int n=uv_fs_read(NULL,&req,fd,&buf,1,-1,NULL);
    uv_fs_req_cleanup(&req);
    if (n<0 || (size_t)n>MAX_BODY-e->reply.len) { st=PANGU_MODEL_ERROR; break; }
    if (!n) break;
    if (!pg_chat_append(&e->reply,data,(size_t)n)) { st=PANGU_NOMEM; break; }
  }
  pg_vertex_wipe(data,sizeof(data));
  rc=uv_fs_close(NULL,&req,fd,NULL);
  uv_fs_req_cleanup(&req);
  return !st && rc ? PANGU_MODEL_ERROR : st;
}
static pangu_status subject(exchange *e,yyjson_val *src,buffer *post) {
  const char *path=pg_vertex_field(src,"file"), *url=pg_vertex_field(src,"url");
  yyjson_val *fmt=yyjson_obj_get(src,"format");
  const char *name=pg_vertex_field(fmt,"subject_token_field_name");
  int json=yyjson_equals_str(yyjson_obj_get(fmt,"type"),"json");
  if ((!path && !url) || (yyjson_obj_get(src,"file") && yyjson_obj_get(src,"url")) ||
      yyjson_obj_get(src,"environment_id") || yyjson_obj_get(src,"executable") ||
      yyjson_obj_get(src,"certificate") || (json && !name) || (fmt && (!yyjson_is_obj(fmt) ||
      (!json && yyjson_obj_get(fmt,"type") && !yyjson_equals_str(yyjson_obj_get(fmt,"type"),"text")))))
    return PANGU_MODEL_ERROR;
  pangu_status st=path ? file_subject(e,path) : url_subject(e,url,yyjson_obj_get(src,"headers"));
  if (st) return st;
  buffer *b=&e->reply;
  yyjson_doc *doc=json ? yyjson_read(b->data,b->len,0) : NULL;
  if (!json) {
    while (b->len && (b->data[b->len-1]=='\r' || b->data[b->len-1]=='\n')) b->data[--b->len]=0;
  }
  const char *value=json ? pg_vertex_field(yyjson_doc_get_root(doc),name) : b->data;
  if (!value || !*value || (!json && memchr(value,0,b->len))) st=PANGU_MODEL_ERROR;
  else if (!pg_vertex_form(e->curl,post,"&subject_token=",value)) st=PANGU_NOMEM;
  yyjson_doc_free(doc);
  clear(b);
  return st;
}
/* Match the entire IAM endpoint including the operation. Never accept
 * caller-selected hosts for the federated access token or STS subject. */
static int iam_endpoint(const char *url) {
  if (!url || strncmp(url,IAM_PREFIX,sizeof(IAM_PREFIX)-1)) return 0;
  const char *account=url+sizeof(IAM_PREFIX)-1;
  size_t n=strspn(account,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._@");
  return n && !strstr(account,"..") && !strcmp(account+n,IAM_SUFFIX);
}
static pangu_status impersonate(exchange *e,const char *iam,int lifetime,buffer *federated,
                                buffer *token) {
  struct curl_slist *headers=NULL;
  buffer auth={0};
  char json[160];
  int n=snprintf(json,sizeof(json),"{\"scope\":[\"" SCOPE "\"],\"lifetime\":\"%ds\"}",lifetime);
  if (n<0 || (size_t)n>=sizeof(json)) return PANGU_MODEL_ERROR;
  pangu_status st=PANGU_NOMEM;
  if (add(&auth,"Bearer ") && add(&auth,federated->data)) st=header(&headers,"Authorization",auth.data);
  if (!st) st=header(&headers,"Content-Type","application/json");
  if (!st) st=request(e,iam,json,headers,NULL,0);
  if (!st) st=read_token(e,1,token);
  free_headers(headers);
  clear(&auth);
  return st;
}
static pangu_status external(exchange *e,yyjson_val *v,const char *override,buffer *token) {
  const char *aud=pg_vertex_field(v,"audience"),*type=pg_vertex_field(v,"subject_token_type");
  const char *sts=pg_vertex_field(v,"token_url");
  const char *iam=pg_vertex_field(v,"service_account_impersonation_url");
  const char *project=pg_vertex_field(v,"workforce_pool_user_project");
  const char *client=pg_vertex_field(v,"client_id");
  yyjson_val *opts=yyjson_obj_get(v,"service_account_impersonation");
  yyjson_val *ttl=yyjson_obj_get(opts,"token_lifetime_seconds");
  if (!safe_value(aud) || !safe_value(type) ||
      (yyjson_obj_get(v,"universe_domain") &&
       !yyjson_equals_str(yyjson_obj_get(v,"universe_domain"),"googleapis.com")) ||
      (yyjson_obj_get(v,"token_url") && (!sts || strcmp(sts,STS_URL))) ||
      (yyjson_obj_get(v,"service_account_impersonation_url") && !iam_endpoint(iam)) ||
      (opts && !yyjson_is_obj(opts)) || (ttl && (!yyjson_is_uint(ttl) ||
       yyjson_get_uint(ttl)<600 || yyjson_get_uint(ttl)>43200)) ||
      (yyjson_obj_get(v,"client_id") && (!safe_value(client) || strchr(client,':'))) ||
      (yyjson_obj_get(v,"client_secret") && (!client || !pg_vertex_field(v,"client_secret"))) ||
      (yyjson_obj_get(v,"workforce_pool_user_project") && (!project ||
       strspn(project,"0123456789")!=strlen(project) ||
       strncmp(aud,"//iam.googleapis.com/locations/",31) || !strstr(aud,"/workforcePools/") ||
       !strstr(aud,"/providers/")))) return PANGU_MODEL_ERROR;

  buffer post={0},options={0},federated={0},proxy_iam={0};
  pangu_status st=PANGU_NOMEM;
  CURL *curl=e->curl;
  if (!pg_vertex_form(curl,&post,"grant_type=","urn:ietf:params:oauth:grant-type:token-exchange") ||
      !pg_vertex_form(curl,&post,"&requested_token_type=","urn:ietf:params:oauth:token-type:access_token") ||
      !pg_vertex_form(curl,&post,"&audience=",aud) || !pg_vertex_form(curl,&post,"&scope=",SCOPE) ||
      !pg_vertex_form(curl,&post,"&subject_token_type=",type)) goto done;
  if (project && !client && (!add(&options,"{\"userProject\":\"") || !add(&options,project) ||
      !add(&options,"\"}") || !pg_vertex_form(curl,&post,"&options=",options.data))) goto done;
  if (iam && override) {
    /* A trusted host can proxy the token POST. Keep IAM on that same
     * trusted origin, not on an endpoint supplied by model options. */
    const char *authority=strstr(override,"://");
    if (!authority || !authority[3]) { st=PANGU_MODEL_ERROR; goto done; }
    const char *path=strpbrk(authority+3,"/?");
    if (!pg_chat_append(&proxy_iam,override,path ? (size_t)(path-override) : strlen(override)) ||
        !add(&proxy_iam,iam+strlen("https://iamcredentials.googleapis.com"))) goto done;
    iam=proxy_iam.data;
  }
  st=subject(e,yyjson_obj_get(v,"credential_source"),&post);
  if (!st) st=request(e,override ? override : STS_URL,post.data,NULL,client ? v : NULL,0);
  if (!st) st=read_token(e,0,iam ? &federated : token);
  if (!st && iam) st=impersonate(e,iam,ttl ? (int)yyjson_get_uint(ttl) : 3600,&federated,token);
done:
  clear(&proxy_iam);
  clear(&federated);
  clear(&options);
  clear(&post);
  return st;
}
pangu_status pg_vertex_exchange(void *ctx,pangu_core *owner,yyjson_doc *doc,char **out,size_t *len) {
  const pg_oauth_config *cfg=ctx;
  exchange e={.cfg=cfg,.owner=owner,.start=uv_hrtime()};
  if (interrupted(&e)) return e.status;
  e.curl=curl_easy_init();
  if (!e.curl) return PANGU_NOMEM;
  pangu_status st=PANGU_NOMEM;
  buffer override={0},post={0},token={0};
  yyjson_val *v=yyjson_doc_get_root(doc);
  if (cfg && cfg->provider.len==13 && !memcmp(cfg->provider.data,"google-vertex",13) &&
      !pg_chat_append(&override,cfg->endpoint.data,cfg->endpoint.len)) goto done;
  if (!doc) st=compute_token(&e,&token);
  else if (yyjson_equals_str(yyjson_obj_get(v,"type"),"external_account"))
    st=external(&e,v,override.data,&token);
  else {
    st=pg_vertex_legacy_form(e.curl,&post,v);
    if (!st) st=request(&e,override.data ? override.data : TOKEN_URL,post.data,NULL,NULL,0);
    if (!st) st=read_token(&e,0,&token);
  }
  if (!st) {
    *out=token.data;
    *len=token.len;
    token=(buffer){0};
  }
done:
  curl_easy_cleanup(e.curl);
  clear(&token);
  clear(&e.reply);
  clear(&post);
  clear(&override);
  return st;
}
