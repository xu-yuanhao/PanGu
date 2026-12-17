/* Pi d5b3de22 packages/mcp/src/oauth/{discovery,flow,provider}.ts.
 * Owner-thread OAuth client with host-mediated browser and secure storage. */
#include <pangu/services/mcp-oauth.h>
#include <curl/curl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <uv.h>
struct pg_mcp_grant {
  uv_mutex_t lock;
  unsigned char original[32];
  int bound;
  uint64_t version;
  char *record;
  pangu_status failure;
};

typedef struct {
  pg_mcp_oauth_config cfg;
  char *server,*redirect,*metadata,*client,*scope,*issuer,*resource;
  char *authorize,*token,*access,*refresh,*secret,*name,*document;
  int basic,require_issuer;
  uint64_t expires,version;
  pangu_status error;
} auth;
typedef struct { char *data; size_t len; } buffer;
static void wipe(char *s) {
  if (s) { OPENSSL_cleanse(s,strlen(s)); free(s); }
}
pg_status pg_mcp_grant_create(pg_mcp_grant **out) {
  if (!out) return PG_INVALID;
  *out=calloc(1,sizeof(**out));
  if (!*out) return PG_NOMEM;
  if (uv_mutex_init(&(*out)->lock)) {
    free(*out); *out=NULL;
    return PG_FAILED;
  }
  return PG_OK;
}
void pg_mcp_grant_destroy(pg_mcp_grant *g) {
  if (!g) return;
  uv_mutex_destroy(&g->lock);
  wipe(g->record);
  OPENSSL_cleanse(g,sizeof(*g));
  free(g);
}
static uint64_t wall_ms(void) {
  uv_timeval64_t t;
  return uv_gettimeofday(&t) ? 0 : (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_usec/1000;
}
static void destroy(void *ctx) {
  auth *a=ctx;
  free(a->server); free(a->redirect); free(a->metadata); free(a->client);
  free(a->scope); free(a->issuer); free(a->resource); free(a->authorize);
  wipe(a->secret); free(a->name); free(a->document);
  free(a->token); wipe(a->access); wipe(a->refresh); free(a);
}
static pangu_slice span(const char *s) {
  return (pangu_slice){s,s ? strlen(s) : 0};
}
static int clean(pangu_slice s) {
  return s.data && s.len && s.len<=1048576 && !memchr(s.data,0,s.len) &&
      !memchr(s.data,'\r',s.len) && !memchr(s.data,'\n',s.len);
}
static char *dup_span(pangu_slice s) {
  if (!clean(s)) return NULL;
  char *p=malloc(s.len+1);
  if (p) { memcpy(p,s.data,s.len); p[s.len]=0; }
  return p;
}
static int set(char **dst,const char *s) {
  char *copy=dup_span(span(s));
  if (!copy) return 0;
  wipe(*dst); *dst=copy;
  return 1;
}
static const char *str(yyjson_val *o,const char *key) {
  yyjson_val *v=yyjson_obj_get(o,key);
  const char *s=yyjson_get_str(v);
  return s && strlen(s)==yyjson_get_len(v) && clean(span(s)) ? s : NULL;
}
static int has(yyjson_val *list,const char *name) {
  size_t i,n; yyjson_val *v;
  yyjson_arr_foreach(list,i,n,v) if (yyjson_equals_str(v,name)) return 1;
  return 0;
}
static int append(buffer *b,const char *s,size_t len) {
  if (len>1048576-b->len) return 0;
  char *p=realloc(b->data,b->len+len+1);
  if (!p) return 0;
  memcpy(p+b->len,s,len);
  b->data=p; b->len+=len; p[b->len]=0;
  return 1;
}
static size_t receive(char *s,size_t size,size_t n,void *ctx) {
  return append(ctx,s,size*n) ? size*n : 0;
}
static int poll_auth(auth *a) {
  if (!a->error && a->cfg.poll) a->error=a->cfg.poll(a->cfg.ctx);
  return a->error!=PANGU_OK;
}
static int progress(void *ctx,curl_off_t x,curl_off_t y,curl_off_t u,curl_off_t v) {
  (void)x;(void)y;(void)u;(void)v;
  return poll_auth(ctx);
}
static CURLU *url(const char *s) {
  if (!s || strchr(s,'#')) return NULL;
  CURLU *u=curl_url();
  char *scheme=NULL,*host=NULL;
  int ok=u && !curl_url_set(u,CURLUPART_URL,s,CURLU_DISALLOW_USER) &&
      !curl_url_get(u,CURLUPART_SCHEME,&scheme,0) && !curl_url_get(u,CURLUPART_HOST,&host,0) &&
      (!strcmp(scheme,"https") || (!strcmp(scheme,"http") &&
      (!strcmp(host,"localhost") || !strcmp(host,"127.0.0.1") || !strcmp(host,"[::1]"))));
  curl_free(scheme); curl_free(host);
  if (!ok) { curl_url_cleanup(u); return NULL; }
  return u;
}
static int valid(const char *s) {
  CURLU *u=url(s);
  if (!u) return 0;
  curl_url_cleanup(u); return 1;
}
static char *endpoint(const char *base,const char *prefix,int path,const char *suffix) {
  CURLU *u=url(base);
  char *old=NULL,*full=NULL;
  buffer b={0};
  if (!u || curl_url_get(u,CURLUPART_PATH,&old,0)) goto done;
  size_t n=strlen(old);
  if (n && old[n-1]=='/') --n;
  if (!append(&b,prefix,strlen(prefix)) || (path && !append(&b,old,n)) ||
      !append(&b,suffix,strlen(suffix)) || curl_url_set(u,CURLUPART_PATH,b.data,0) ||
      curl_url_set(u,CURLUPART_QUERY,NULL,0)) goto done;
  curl_url_get(u,CURLUPART_URL,&full,CURLU_NO_DEFAULT_PORT);
done:
  free(b.data); curl_free(old); curl_url_cleanup(u);
  return full;
}
static int matches(const char *server,const char *resource,int exact) {
  char *s=endpoint(server,"",1,"/"),*r=endpoint(resource,"",1,"/");
  int ok=s && r && !strncmp(s,r,strlen(r)) && (!exact || !strcmp(s,r));
  curl_free(s); curl_free(r);
  return ok;
}
static yyjson_doc *request(auth *a,const char *target,const char *body,int json,long *status) {
  *status=0;
  if (!valid(target) || poll_auth(a)) return NULL;
  CURL *c=curl_easy_init();
  if (!c) { a->error=PANGU_NOMEM; return NULL; }
  struct curl_slist *h=curl_slist_append(NULL,!body ? "MCP-Protocol-Version: 2025-11-25" :
      json ? "Content-Type: application/json" : "Content-Type: application/x-www-form-urlencoded");
  buffer b={0};
  yyjson_doc *doc=NULL;
  if (!h) { a->error=PANGU_NOMEM; goto done; }
#define OPT(k,v) if (curl_easy_setopt(c,k,v)!=CURLE_OK) goto done
  OPT(CURLOPT_URL,target);
  OPT(CURLOPT_PROTOCOLS_STR,"https,http");
  OPT(CURLOPT_TIMEOUT_MS,15000L);
  OPT(CURLOPT_NOSIGNAL,1L);
  OPT(CURLOPT_HTTPHEADER,h);
  OPT(CURLOPT_WRITEFUNCTION,receive);
  OPT(CURLOPT_WRITEDATA,&b);
  OPT(CURLOPT_XFERINFOFUNCTION,progress);
  OPT(CURLOPT_XFERINFODATA,a);
  OPT(CURLOPT_NOPROGRESS,0L);
  if (body && !json && a->basic) {
    OPT(CURLOPT_HTTPAUTH,CURLAUTH_BASIC);
    OPT(CURLOPT_USERNAME,a->client);
    OPT(CURLOPT_PASSWORD,a->secret);
  }
  if (body) { OPT(CURLOPT_POSTFIELDS,body); }
  if (!curl_easy_perform(c) && !curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,status) && b.len)
    doc=yyjson_read(b.data,b.len,0);
#undef OPT
done:
  curl_slist_free_all(h); curl_easy_cleanup(c);
  if (b.data) OPENSSL_cleanse(b.data,b.len);
  free(b.data);
  return doc;
}
static int miss(long code) { return code==404 || code==405; }
static int good(long code) { return code>=200 && code<300; }
static int scopes(auth *a,const char *input) {
  if (!input) return 1;
  buffer b={0};
  const char *parts[]={a->scope,input};
  for (int i=0;i<2;i++) {
    const char *p=parts[i];
    while (p && *p) {
      p+=strspn(p," \t");
      size_t n=strcspn(p," \t");
      if (!n) break;
      int found=0;
      for (size_t j=0;j<b.len;) {
        size_t m=strcspn(b.data+j," ");
        if (m==n && !memcmp(b.data+j,p,n)) found=1;
        j+=m+1;
      }
      if (!found && ((b.len && !append(&b," ",1)) || !append(&b,p,n))) {
        free(b.data); return 0;
      }
      p+=n;
    }
  }
  free(a->scope); a->scope=b.data;
  return 1;
}
static int client_auth(auth *a,yyjson_val *root) {
  yyjson_val *methods=yyjson_obj_get(root,"token_endpoint_auth_methods_supported");
  if (methods && !yyjson_is_arr(methods)) return 0;
  a->require_issuer=yyjson_is_true(yyjson_obj_get(root,"authorization_response_iss_parameter_supported"));
  if (a->document) {
    if (!yyjson_is_true(yyjson_obj_get(root,"client_id_metadata_document_supported")) ||
        !has(methods,"none") || (a->client && strcmp(a->client,a->document))) return 0;
    return set(&a->client,a->document);
  }
  if (!a->secret) return !yyjson_arr_size(methods) || has(methods,"none");
  if (!a->metadata) {
    char *origin=endpoint(a->server,"/",0,"");
    int trusted=origin && matches(a->token,origin,0);
    curl_free(origin);
    if (!trusted) return 0;
  }
  a->basic=!yyjson_arr_size(methods) || has(methods,"client_secret_basic");
  if (a->basic) return !strchr(a->client,':');
  return has(methods,"client_secret_post");
}
static int discover(auth *a,const char *hint) {
  long code;
  char *well=endpoint(a->server,"/.well-known/oauth-protected-resource",1,"");
  yyjson_doc *d=request(a,hint ? hint : well,NULL,0,&code);
  curl_free(well);
  if (!hint && miss(code)) {
    yyjson_doc_free(d);
    well=endpoint(a->server,"/.well-known/oauth-protected-resource",0,"");
    d=request(a,well,NULL,0,&code); curl_free(well);
  }
  yyjson_val *root=yyjson_doc_get_root(d);
  int ok=0;
  if (good(code)) {
    const char *resource=str(root,"resource");
    if (!resource || !matches(a->server,resource,0) || !set(&a->resource,resource)) goto done;
    yyjson_val *servers=yyjson_obj_get(root,"authorization_servers");
    if (yyjson_arr_size(servers)) {
      yyjson_val *v=yyjson_arr_get_first(servers);
      if (!yyjson_is_str(v) || strlen(yyjson_get_str(v))!=yyjson_get_len(v) ||
          !set(&a->issuer,yyjson_get_str(v))) goto done;
    }
    if (!a->scope) {
      size_t i,n; yyjson_val *v;
      yyjson_arr_foreach(yyjson_obj_get(root,"scopes_supported"),i,n,v)
        if (!yyjson_is_str(v) || !scopes(a,yyjson_get_str(v))) goto done;
    }
  } else if (!miss(code)) goto done;
  yyjson_doc_free(d); d=NULL;
  if (!a->issuer) {
    well=endpoint(a->server,"/",0,"");
    int copied=set(&a->issuer,well);
    curl_free(well);
    if (!copied) goto done;
  }
  if (a->metadata) d=request(a,a->metadata,NULL,0,&code);
  else {
    const char *paths[]={"/.well-known/oauth-authorization-server","/.well-known/openid-configuration",""};
    for (int i=0;i<3;i++) {
      well=endpoint(a->issuer,paths[i],1,i==2 ? "/.well-known/openid-configuration" : "");
      d=request(a,well,NULL,0,&code); curl_free(well);
      if (!miss(code)) break;
      yyjson_doc_free(d); d=NULL;
    }
  }
  root=yyjson_doc_get_root(d);
  if (miss(code) && !a->metadata) {
    char *login=endpoint(a->issuer,"/authorize",0,""),*token=endpoint(a->issuer,"/token",0,"");
    ok=set(&a->authorize,login) && set(&a->token,token) && client_auth(a,NULL);
    curl_free(login); curl_free(token);
    goto done;
  }
  const char *issuer=str(root,"issuer"),*login=str(root,"authorization_endpoint"),
             *token=str(root,"token_endpoint"),*reg=str(root,"registration_endpoint");
  yyjson_val *pkce=yyjson_obj_get(root,"code_challenge_methods_supported");
  if (!good(code) || !valid(issuer) || !valid(login) || !valid(token) ||
      !has(yyjson_obj_get(root,"response_types_supported"),"code") ||
      (pkce && !has(pkce,"S256")) || strchr(issuer,'?') ||
      (a->metadata ? !set(&a->issuer,issuer) : !matches(a->issuer,issuer,1)) ||
      !set(&a->authorize,login) || !set(&a->token,token) || !client_auth(a,root)) goto done;
  if (!a->client) {
    if (!valid(reg)) goto done;
    yyjson_mut_doc *m=yyjson_mut_doc_new(NULL);
    if (!m) goto done;
    yyjson_mut_val *obj=yyjson_mut_obj(m);
    yyjson_mut_doc_set_root(m,obj);
    yyjson_mut_val *redirects=yyjson_mut_obj_add_arr(m,obj,"redirect_uris");
    int built=redirects && yyjson_mut_arr_add_str(m,redirects,a->redirect) &&
      yyjson_mut_obj_add_str(m,obj,"client_name",a->name ? a->name : "PanGu") &&
      yyjson_mut_obj_add_str(m,obj,"token_endpoint_auth_method","none") &&
      yyjson_mut_obj_add_str(m,obj,"application_type",strncmp(a->redirect,"https:",6) ? "native" : "web") &&
      (!a->scope || yyjson_mut_obj_add_str(m,obj,"scope",a->scope));
    char *body=built ? yyjson_mut_write(m,0,NULL) : NULL;
    yyjson_mut_doc_free(m);
    if (!body) goto done;
    yyjson_doc *registration=request(a,reg,body,1,&code);
    free(body);
    ok=good(code) && set(&a->client,str(yyjson_doc_get_root(registration),"client_id"));
    yyjson_doc_free(registration);
  } else ok=1;
done:
  yyjson_doc_free(d);
  return ok && a->client && !a->error;
}

static int param(buffer *b,const char *name,const char *value) {
  if (!value) return 1;
  char *encoded=curl_easy_escape(NULL,value,0);
  int ok=encoded && (!b->len || append(b,"&",1)) && append(b,name,strlen(name)) &&
      append(b,"=",1) && append(b,encoded,strlen(encoded));
  curl_free(encoded);
  return ok;
}
static void b64(char out[45],const unsigned char bytes[32]) {
  EVP_EncodeBlock((unsigned char *)out,bytes,32);
  out[43]=0;
  for (int i=0;i<43;i++) {
    if (out[i]=='+') out[i]='-';
    if (out[i]=='/') out[i]='_';
  }
}
static int login(auth *a,buffer *post) {
  unsigned char bytes[32];
  char verifier[45],challenge[45],state[45];
  buffer q={0},link={0};
  int ok=0;
  if (!a->cfg.browser || poll_auth(a) || RAND_bytes(bytes,32)!=1) return 0;
  b64(verifier,bytes);
  if (!EVP_Digest(verifier,43,bytes,NULL,EVP_sha256(),NULL)) goto done;
  b64(challenge,bytes);
  if (RAND_bytes(bytes,32)!=1) goto done;
  b64(state,bytes);
  if (!param(&q,"response_type","code") || !param(&q,"client_id",a->client) ||
      !param(&q,"redirect_uri",a->redirect) || !param(&q,"state",state) ||
      !param(&q,"code_challenge",challenge) || !param(&q,"code_challenge_method","S256") ||
      !param(&q,"resource",a->resource) || !param(&q,"scope",a->scope) ||
      !append(&link,a->authorize,strlen(a->authorize)) ||
      !append(&link,strchr(a->authorize,'?') ? "&" : "?",1) || !append(&link,q.data,q.len)) goto done;
  pangu_slice code={0},returned={0},issuer={0};
  a->error=a->cfg.browser(a->cfg.ctx,span(link.data),&code,&returned,&issuer);
  if (a->error || !clean(code) || returned.len!=43 || !returned.data ||
      CRYPTO_memcmp(returned.data,state,43) ||
      (a->require_issuer && !issuer.len) ||
      (issuer.len && (!issuer.data || issuer.len!=strlen(a->issuer) ||
       memcmp(a->issuer,issuer.data,issuer.len)))) goto done;
  char *copy=dup_span(code);
  ok=copy && param(post,"grant_type","authorization_code") &&
     param(post,"code",copy) && param(post,"code_verifier",verifier) &&
     param(post,"redirect_uri",a->redirect);
  wipe(copy);
done:
  OPENSSL_cleanse(verifier,sizeof(verifier));
  free(q.data); free(link.data);
  return ok;
}
static int save(auth *a) {
  pg_mcp_grant *g=a->cfg.group;
  if (!a->cfg.save && !g) return 1;
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return 0;
  yyjson_mut_val *obj=yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d,obj);
  int ok=obj && yyjson_mut_obj_add_str(d,obj,"server",a->server) &&
    yyjson_mut_obj_add_str(d,obj,"issuer",a->issuer) &&
    yyjson_mut_obj_add_str(d,obj,"token_endpoint",a->token) &&
    yyjson_mut_obj_add_str(d,obj,"client_id",a->client) &&
    yyjson_mut_obj_add_str(d,obj,"access_token",a->access) &&
    (!a->expires || yyjson_mut_obj_add_uint(d,obj,"expires_at_ms",a->expires)) &&
    (!a->refresh || yyjson_mut_obj_add_str(d,obj,"refresh_token",a->refresh)) &&
    (!a->scope || yyjson_mut_obj_add_str(d,obj,"scope",a->scope));
  char *record=ok ? yyjson_mut_write(d,0,NULL) : NULL;
  yyjson_mut_doc_free(d);
  if (!record) return 0;
  if (a->cfg.save) a->error=a->cfg.save(a->cfg.ctx,span(record));
  if (!a->error && g) {
    wipe(g->record);
    g->record=record;
    a->version=++g->version;
    return 1;
  }
  wipe(record);
  return !a->error;
}
static int exchange(auth *a,int refresh) {
  buffer post={0};
  int ok=refresh ? param(&post,"grant_type","refresh_token") &&
                   param(&post,"refresh_token",a->refresh) : login(a,&post);
  if (!ok || (!a->basic && (!param(&post,"client_id",a->client) ||
      !param(&post,"client_secret",a->secret))) || !param(&post,"resource",a->resource)) {
    wipe(post.data); return 0;
  }
  long code;
  yyjson_doc *d=request(a,a->token,post.data,0,&code);
  wipe(post.data);
  yyjson_val *root=yyjson_doc_get_root(d);
  const char *access=str(root,"access_token"),*next=str(root,"refresh_token"),*scope=str(root,"scope");
  int retry=refresh && code==400 && yyjson_equals_str(yyjson_obj_get(root,"error"),"invalid_grant");
  ok=good(code) && access && !strpbrk(access," \t") &&
      (!yyjson_obj_get(root,"token_type") ||
       (str(root,"token_type") && curl_strequal(str(root,"token_type"),"Bearer"))) &&
      (!next || set(&a->refresh,next)) && (!scope || set(&a->scope,scope)) && set(&a->access,access);
  if (ok) {
    yyjson_val *life=yyjson_obj_get(root,"expires_in");
    uint64_t seconds=yyjson_get_uint(life),now=wall_ms();
    a->expires=yyjson_is_uint(life) && seconds<=(UINT64_MAX-now)/1000 ? now+seconds*1000 : 0;
  }
  if (ok && !refresh && !next) { wipe(a->refresh); a->refresh=NULL; }
  yyjson_doc_free(d);
  if (retry) {
    wipe(a->refresh); a->refresh=NULL;
    return exchange(a,0);
  }
  if (!ok) return 0;
  if (save(a)) return 1;
  if (!a->error) a->error=PANGU_NOMEM;
  if (a->cfg.group) a->cfg.group->failure=a->error;
  return 0;
}
static char *field(const char *line,const char *key) {
  if (!line || (!curl_strnequal(line,"Bearer ",7) && !curl_strnequal(line,"DPoP ",5))) return NULL;
  const char *p=strchr(line,' ');
  while (*p) {
    p+=strspn(p," \t,");
    size_t n=strcspn(p,"= \t,");
    if (!n || p[n]!='=') break;
    int found=n==strlen(key) && curl_strnequal(p,key,n);
    p+=n+1;
    int quoted=*p=='"';
    if (quoted) ++p;
    size_t len=strcspn(p,quoted ? "\"" : " \t,");
    if (found) return dup_span((pangu_slice){p,len});
    p+=len;
    if (quoted && *p) ++p;
  }
  return NULL;
}
/* Hold only the per-grant lock during an exchange. Each transport owns
 * its own token buffer, so replacing a shared record cannot invalidate IO. */
static pangu_status synchronize(auth *a) {
  pg_mcp_grant *g=a->cfg.group;
  if (g->failure) return g->failure;
  if (a->version==g->version) return PANGU_OK;
  yyjson_doc *d=yyjson_read(g->record,strlen(g->record),0);
  if (!d) return PANGU_NOMEM;
  yyjson_val *v=yyjson_doc_get_root(d);
  const char *refresh=str(v,"refresh_token"),*scope=str(v,"scope");
  int ok=yyjson_equals_str(yyjson_obj_get(v,"server"),a->server) &&
         yyjson_equals_str(yyjson_obj_get(v,"client_id"),a->client) &&
         yyjson_equals_str(yyjson_obj_get(v,"issuer"),a->issuer) &&
         yyjson_equals_str(yyjson_obj_get(v,"token_endpoint"),a->token) &&
         set(&a->access,str(v,"access_token")) && (!refresh || set(&a->refresh,refresh)) &&
         (!scope || set(&a->scope,scope));
  if (ok) {
    if (!refresh) { wipe(a->refresh); a->refresh=NULL; }
    a->expires=yyjson_get_uint(yyjson_obj_get(v,"expires_at_ms"));
    a->version=g->version;
  }
  yyjson_doc_free(d);
  return ok ? PANGU_OK : PANGU_INVALID;
}
static pangu_status update(auth *a,unsigned code,pangu_slice challenge,pangu_slice rejected) {
  pg_mcp_grant *g=a->cfg.group;
  if (a->error==PANGU_CANCELLED) a->error=PANGU_OK;
  if (poll_auth(a)) return a->error;
  if (g) {
    int rc;
    while ((rc=uv_mutex_trylock(&g->lock))==UV_EBUSY) {
      if (poll_auth(a)) return a->error;
      uv_sleep(2);
    }
    if (rc) return PANGU_TOOL_ERROR;
  }
  pangu_status st=g ? synchronize(a) : PANGU_OK;
  if (st) goto done;
  if (!code) {
    if (!a->expires || wall_ms()<a->expires || !a->refresh) goto done;
    code=401;
  } else if (a->access && (strlen(a->access)!=rejected.len ||
      (rejected.len && memcmp(a->access,rejected.data,rejected.len)))) goto done;
  char *line=dup_span(challenge),*hint=field(line,"resource_metadata"),*scope=field(line,"scope");
  free(line);
  int ok=scopes(a,scope) && (a->authorize || discover(a,hint)) &&
         exchange(a,code==401 && a->refresh);
  free(hint); free(scope);
  if (!ok) st=a->error ? a->error : PANGU_TOOL_ERROR;
done:
  if (g) uv_mutex_unlock(&g->lock);
  return st;
}
static pangu_status bearer(void *ctx,pangu_slice *token) {
  auth *a=ctx;
  pangu_status st=update(a,0,(pangu_slice){0},(pangu_slice){0});
  *token=st ? (pangu_slice){0} : span(a->access);
  return st;
}
static pangu_status authorize(void *ctx,unsigned code,pangu_slice challenge,pangu_slice rejected) {
  if (code!=401 && code!=403) return PANGU_TOOL_ERROR;
  return update(ctx,code,challenge,rejected);
}
static int restore(auth *a,pangu_slice saved) {
  if (!saved.len) return 1;
  if (!saved.data) return 0;
  yyjson_doc *d=yyjson_read(saved.data,saved.len,0);
  yyjson_val *v=yyjson_doc_get_root(d);
  const char *id=str(v,"client_id"),*refresh=str(v,"refresh_token");
  int ok=yyjson_equals_str(yyjson_obj_get(v,"server"),a->server) &&
      id && (!a->client || !strcmp(a->client,id)) && set(&a->client,id) &&
      set(&a->access,str(v,"access_token")) && (!refresh || set(&a->refresh,refresh)) &&
      scopes(a,str(v,"scope"));
  if (ok) {
    a->expires=yyjson_get_uint(yyjson_obj_get(v,"expires_at_ms"));
    /* Pin the refresh target to the originally authorized endpoint. */
    ok=discover(a,NULL) && yyjson_equals_str(yyjson_obj_get(v,"issuer"),a->issuer) &&
       yyjson_equals_str(yyjson_obj_get(v,"token_endpoint"),a->token);
  }
  yyjson_doc_free(d);
  if (ok && a->cfg.group) {
    pg_mcp_grant *g=a->cfg.group;
    unsigned char hash[32];
    if (!EVP_Digest(saved.data,saved.len,hash,NULL,EVP_sha256(),NULL)) return 0;
    uv_mutex_lock(&g->lock);
    if (!g->bound) { memcpy(g->original,hash,sizeof(hash)); g->bound=1; }
    else ok=!CRYPTO_memcmp(g->original,hash,sizeof(hash));
    uv_mutex_unlock(&g->lock);
  }
  return ok;
}
static pg_status install(pg_scope *scope,const void *config,size_t size) {
  if (!config || (size!=sizeof(pg_mcp_oauth_config) &&
      size!=offsetof(pg_mcp_oauth_config,group) &&
      size!=offsetof(pg_mcp_oauth_config,client_secret))) return PG_INVALID;
  pg_mcp_oauth_config options={0};
  memcpy(&options,config,size);
  const pg_mcp_oauth_config *cfg=&options;
  if (cfg->http.token || cfg->http.unauthorized || !cfg->browser) return PG_INVALID;
  auth *a=calloc(1,sizeof(*a));
  if (!a) return PG_NOMEM;
  if (cfg->group && !cfg->saved_json.len) { free(a); return PG_INVALID; }
  a->cfg.group=cfg->group;
  a->cfg.ctx=cfg->ctx;
  a->cfg.poll=cfg->poll;
  a->cfg.save=cfg->save;
  a->cfg.browser=cfg->browser;
  a->secret=dup_span(cfg->client_secret);
  a->name=dup_span(cfg->client_name);
  a->document=dup_span(cfg->client_document_url);
  a->server=dup_span((pangu_slice){cfg->http.url.data,cfg->http.url.size});
  a->redirect=dup_span(cfg->redirect_uri);
  a->client=dup_span(cfg->client_id);
  a->metadata=dup_span(cfg->metadata_url);
  a->scope=dup_span(cfg->scope);
  int document_ok=1;
  if (cfg->client_document_url.len) {
    CURLU *u=url(a->document);
    char *path=NULL;
    document_ok=u && !a->client && !strncmp(a->document,"https://",8) &&
        !curl_url_get(u,CURLUPART_PATH,&path,0) && strcmp(path,"/");
    curl_free(path); curl_url_cleanup(u);
  }
  if (!document_ok || (cfg->client_secret.len && (!a->secret || !a->client)) ||
      (cfg->client_name.len && !a->name) ||
      !valid(a->server) || !valid(a->redirect) ||
      (cfg->metadata_url.len && !valid(a->metadata)) ||
      (cfg->client_id.len && !a->client) || (cfg->scope.len && !a->scope) ||
      !restore(a,cfg->saved_json)) {
    destroy(a);
    return PG_INVALID;
  }
  pg_status st=pg_scope_defer(scope,destroy,a);
  if (st) { destroy(a); return st; }
  pg_mcp_http_config http=cfg->http;
  http.token=bearer; http.unauthorized=authorize; http.auth_ctx=a;
  return pg_mcp_http_plugin.apply(scope,&http,sizeof(http));
}
const pg_plugin pg_mcp_oauth_plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),
    {"pangu.mcp.oauth",15},NULL,0,install};
