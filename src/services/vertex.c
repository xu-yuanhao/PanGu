/* Pi d5b3de22 google-vertex.ts and @google/genai 2.21.0 tModel,
 * shouldPrependVertexProjectPath. ADC exchange is in vertex-identity.c. */
#include "chat-internal.h"
#include "vertex-internal.h"
#include "vertex-identity.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef PG_VERTEX_RSA
#include <openssl/evp.h>
#include <openssl/pem.h>
#endif
void pg_vertex_wipe(char *p,size_t n) {
  volatile char *q=p;
  while (n) q[--n]=0;
}
static int add(buffer *b,const char *s) { return pg_chat_append(b,s,strlen(s)); }
const char *pg_vertex_field(yyjson_val *v,const char *name) {
  yyjson_val *s=yyjson_obj_get(v,name);
  if (!yyjson_is_str(s) || !yyjson_get_len(s) || memchr(yyjson_get_str(s),0,yyjson_get_len(s))) return NULL;
  return yyjson_get_str(s);
}
static int segment(const char *s) {
  return s && *s && !strstr(s,"..") && strcmp(s,".") &&
      strspn(s,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")==strlen(s);
}
static int version(const char *s) {
  for (const char *p=strchr(s+strlen("http://"),'/'); p; p=strchr(p+1,'/')) {
    if (p[1]!='v') continue;
    const char *q=p+2;
    size_t n=strspn(q,"0123456789");
    if (!n) continue;
    q+=n;
    if (!strncmp(q,"beta",4)) { q+=4; q+=strspn(q,"0123456789"); }
    if (!*q || *q=='/') return 1;
  }
  return 0;
}
static int model_path(buffer *url,const char *id) {
  if (!id || !*id || strstr(id,"..") || strstr(id,"//") ||
      id[0]=='/' || id[strlen(id)-1]=='/' ||
      strspn(id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./@")!=strlen(id)) return 0;
  const char *slash=strchr(id,'/');
  if (!strncmp(id,"publishers/",11) || !strncmp(id,"projects/",9) || !strncmp(id,"models/",7))
    return add(url,"/") && add(url,id);
  if (!add(url,"/publishers/")) return 0;
  if (slash) {
    if (!pg_chat_append(url,id,(size_t)(slash-id))) return 0;
    id=slash+1;
  } else if (!add(url,"google")) return 0;
  return add(url,"/models/") && add(url,id);
}
pangu_status pg_vertex_url(buffer *url,pangu_slice base,const char *id,int adc,
                            const char *project,const char *location) {
  if (adc && (!segment(project) || !segment(location))) return PANGU_MODEL_ERROR;
  int custom=base.len && !strstr(base.data,"{location}");
  if (custom) {
    while (base.len && base.data[base.len-1]=='/') base.len--;
    if (!pg_chat_append(url,base.data,base.len) || (!version(base.data) && !add(url,"/v1")))
      return PANGU_NOMEM;
  } else {
    if (!adc || !strcmp(location,"global")) {
      if (!add(url,"https://aiplatform.googleapis.com/v1")) return PANGU_NOMEM;
    } else if (!strcmp(location,"eu") || !strcmp(location,"us")) {
      if (!add(url,"https://aiplatform.") || !add(url,location) || !add(url,".rep.googleapis.com/v1"))
        return PANGU_NOMEM;
    } else if (!add(url,"https://") || !add(url,location) || !add(url,"-aiplatform.googleapis.com/v1"))
      return PANGU_NOMEM;
    if (adc && strncmp(id,"projects/",9) && (!add(url,"/projects/") || !add(url,project) ||
        !add(url,"/locations/") || !add(url,location))) return PANGU_NOMEM;
  }
  if (!model_path(url,id)) return PANGU_INVALID;
  return add(url,":streamGenerateContent?alt=sse") ? PANGU_OK : PANGU_NOMEM;
}
int pg_vertex_form(CURL *curl,buffer *b,const char *name,const char *v) {
  if (!v || strlen(v)>INT_MAX) return 0;
  char *escaped=curl_easy_escape(curl,v,0);
  if (!escaped) return 0;
  int ok=add(b,name) && add(b,escaped);
  pg_vertex_wipe(escaped,strlen(escaped));
  curl_free(escaped);
  return ok;
}
#ifdef PG_VERTEX_RSA
static int encode(buffer *out,const unsigned char *data,size_t n) {
  if (n>INT_MAX/2) return 0;
  unsigned char *tmp=malloc(4*((n+2)/3)+1);
  if (!tmp) return 0;
  int len=EVP_EncodeBlock(tmp,data,(int)n);
  while (len>0 && tmp[len-1]=='=') --len;
  for (int i=0; i<len; ++i) {
    if (tmp[i]=='+') tmp[i]='-';
    else if (tmp[i]=='/') tmp[i]='_';
  }
  int ok=len>0 && pg_chat_append(out,(char *)tmp,(size_t)len);
  free(tmp);
  return ok;
}
static int no_password(char *buf,int size,int rw,void *ctx) {
  (void)buf; (void)size; (void)rw; (void)ctx;
  return 0;
}
static int assertion(CURL *curl,buffer *post,yyjson_val *v) {
  const char *pem=pg_vertex_field(v,"private_key"), *email=pg_vertex_field(v,"client_email");
  if (!pem || !email || strlen(pem)>INT_MAX) return 0;
  BIO *bio=BIO_new_mem_buf(pem,(int)strlen(pem));
  EVP_PKEY *key=bio ? PEM_read_bio_PrivateKey(bio,NULL,no_password,NULL) : NULL;
  BIO_free(bio);
  EVP_MD_CTX *md=EVP_MD_CTX_new();
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  yyjson_mut_val *root=doc ? yyjson_mut_obj(doc) : NULL;
  unsigned char *signature=NULL;
  size_t len=0, size=0;
  char *raw=NULL;
  buffer jwt={0};
  time_t now=time(NULL);
  int ok=0;
  if (!root || !md || !key || EVP_PKEY_base_id(key)!=EVP_PKEY_RSA || now==(time_t)-1) goto done;
  yyjson_mut_doc_set_root(doc,root);
  if (!yyjson_mut_obj_add_str(doc,root,"iss",email) ||
      !yyjson_mut_obj_add_str(doc,root,"scope","https://www.googleapis.com/auth/cloud-platform") ||
      !yyjson_mut_obj_add_str(doc,root,"aud",TOKEN_URL) ||
      !yyjson_mut_obj_add_uint(doc,root,"iat",(uint64_t)now) ||
      !yyjson_mut_obj_add_uint(doc,root,"exp",(uint64_t)now+3600)) goto done;
  raw=yyjson_mut_write(doc,0,&len);
  if (!raw || !add(&jwt,"eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.") ||
      !encode(&jwt,(const unsigned char *)raw,len) ||
      EVP_DigestSignInit(md,NULL,EVP_sha256(),NULL,key)!=1 ||
      EVP_DigestSignUpdate(md,jwt.data,jwt.len)!=1 ||
      EVP_DigestSignFinal(md,NULL,&size)!=1 || !(signature=malloc(size)) ||
      EVP_DigestSignFinal(md,signature,&size)!=1 || !add(&jwt,".") ||
      !encode(&jwt,signature,size)) goto done;
  ok=pg_vertex_form(curl,post,"grant_type=","urn:ietf:params:oauth:grant-type:jwt-bearer") &&
     pg_vertex_form(curl,post,"&assertion=",jwt.data);
done:
  free(signature);
  pg_vertex_wipe(jwt.data,jwt.len);
  free(jwt.data);
  free(raw);
  yyjson_mut_doc_free(doc);
  EVP_MD_CTX_free(md);
  EVP_PKEY_free(key);
  return ok;
}
#endif
pangu_status pg_vertex_legacy_form(CURL *curl,buffer *post,yyjson_val *v) {
  if (yyjson_equals_str(yyjson_obj_get(v,"type"),"authorized_user")) {
    const char *id=pg_vertex_field(v,"client_id"),*secret=pg_vertex_field(v,"client_secret"),*refresh=pg_vertex_field(v,"refresh_token");
    if (!id || !secret || !refresh) return PANGU_MODEL_ERROR;
    return pg_vertex_form(curl,post,"grant_type=","refresh_token") &&
        pg_vertex_form(curl,post,"&client_id=",id) && pg_vertex_form(curl,post,"&client_secret=",secret) &&
        pg_vertex_form(curl,post,"&refresh_token=",refresh) ? PANGU_OK : PANGU_NOMEM;
  }
#ifdef PG_VERTEX_RSA
  if (yyjson_equals_str(yyjson_obj_get(v,"type"),"service_account") && assertion(curl,post,v))
    return PANGU_OK;
#endif
  return PANGU_MODEL_ERROR;
}

pangu_status pg_vertex_prepare(pg_scope *scope,pangu_core *owner,buffer *url,pangu_slice base,
                               const char *id,pangu_slice *key,char **owned) {
  while (key->len && strchr(" \r\n\t",key->data[0])) { ++key->data; --key->len; }
  while (key->len && strchr(" \r\n\t",key->data[key->len-1])) --key->len;
  if (key->len && !(key->len==22 && !memcmp(key->data,"gcp-vertex-credentials",22)) &&
      !(key->len>=3 && key->data[0]=='<' && key->data[key->len-1]=='>' &&
        !memchr(key->data+1,'>',key->len-2)))
    return pg_vertex_url(url,base,id,0,NULL,NULL);
  pg_lease *adc=NULL,*credentials=NULL,*oauth=NULL,*exchange=NULL;
  yyjson_doc *doc=NULL,*options=NULL;
  char *project=NULL,*location=NULL;
  pangu_status status=PANGU_MODEL_ERROR;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_VERTEX_ADC),1,&adc);
  if (!st) st=pg_service_acquire(scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials);
  if (!st) st=pg_service_acquire(scope,PG_NAME(PG_OAUTH_SERVICE),1,&oauth);
  if (!st) st=pg_service_acquire(scope,PG_NAME(PG_VERTEX_TOKEN),1,&exchange);
  if (st) goto done;
  const pg_vertex_adc *reader=pg_lease_table(adc);
  const pg_vertex_token *token=pg_lease_table(exchange);
  if (reader->base!=pg_lease_table(credentials) || pg_lease_context(adc)!=pg_lease_context(credentials) ||
      token->base!=pg_lease_table(oauth) || pg_lease_context(exchange)!=pg_lease_context(oauth)) goto done;
  st=reader->read(pg_lease_context(adc),&doc,&project,&location);
  if (st) goto done;
  pangu_slice raw=pangu_core_active_options(owner);
  if (raw.len) {
    options=yyjson_read(raw.data,raw.len,0);
    if (!options) { status=PANGU_INVALID; goto done; }
  }
  const char *p=pg_vertex_field(yyjson_doc_get_root(options),"project");
  const char *l=pg_vertex_field(yyjson_doc_get_root(options),"location");
  status=pg_vertex_url(url,base,id,1,p ? p : project,l ? l : location);
  if (!status) {
    size_t n=0;
    status=token->exchange(pg_lease_context(exchange),owner,doc,owned,&n);
    if (!status) *key=(pangu_slice){*owned,n};
  }
done:
  yyjson_doc_free(doc);
  yyjson_doc_free(options);
  free(project); free(location);
  if (exchange) pg_lease_release(exchange);
  if (oauth) pg_lease_release(oauth);
  if (credentials) pg_lease_release(credentials);
  if (adc) pg_lease_release(adc);
  return st==PG_NOMEM ? PANGU_NOMEM : status;
}
