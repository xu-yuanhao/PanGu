/* Pi d5b3de22 auth/oauth/{callback-server,pkce,anthropic,openai-codex,openrouter}.
 * Private loop per login. The caller owns the service lease until all handles close. */
#include "chat-internal.h"
#include "login-transport.h"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

typedef enum { CLAUDE, CODEX, DIRECT, ROUTER } kind;
typedef struct {
  const char *name,*authorize,*origin,*token,*scope,*path;
  int port;
} flow;
static const flow flows[]={
  {"anthropic","https://claude.ai/oauth/authorize","https://platform.claude.com","/v1/oauth/token",
   "org:create_api_key user:profile user:inference user:sessions:claude_code user:mcp_servers user:file_upload",
   "/callback",53692},
  {"openai-codex","https://auth.openai.com/oauth/authorize","https://auth.openai.com","/oauth/token",
   "openid profile email offline_access","/auth/callback",1455},
  {"openai","https://auth.openai.com/api/accounts/authorize","https://auth.openai.com",
   "/api/accounts/oauth/token","openid profile email offline_access resource.invoke chatgpt.tokens.use.direct",
   "/auth/callback",1455},
  {"openrouter","https://openrouter.ai/auth","https://openrouter.ai","/api/v1/auth/keys",
   NULL,"/oauth/callback/",0}
};
typedef struct {
  uv_loop_t loop;
  uv_tcp_t server;
  pg_device_login_request request;
  pg_lease *store;
  const char *origin,*client;
  char device[37],nonce[48],verifier[48],challenge[48],state[48],path[96],redirect[144];
  kind id;
  int done,peers;
  pangu_status status;
} session;
typedef struct {
  uv_tcp_t socket;
  size_t used;
  char raw[16385];
} peer;

static void base64url(char *out,const unsigned char *bytes) {
  EVP_EncodeBlock((unsigned char *)out,bytes,32);
  out[43]=0;
  for (;*out;++out) {
    if (*out=='+') *out='-';
    else if (*out=='/') *out='_';
  }
}
static int generate(session *s) {
  unsigned char bytes[32];
  if (RAND_bytes(bytes,32)!=1) return 0;
  base64url(s->verifier,bytes);
  OPENSSL_cleanse(bytes,sizeof(bytes));
  if (!EVP_Digest(s->verifier,43,bytes,NULL,EVP_sha256(),NULL)) return 0;
  base64url(s->challenge,bytes);
  if (RAND_bytes(bytes,32)!=1) return 0;
  base64url(s->state,bytes);
  if (s->id==DIRECT) {
    if (RAND_bytes(bytes,32)!=1) return 0;
    base64url(s->nonce,bytes);
  }
  if (s->id==CLAUDE) strcpy(s->state,s->verifier);
  snprintf(s->path,sizeof(s->path),"%s%s",flows[s->id].path,s->id==ROUTER ? s->state : "");
  return 1;
}
static pangu_status announce(session *s,const pg_browser_login_request *q) {
  const flow *f=flows+s->id;
  char *redirect=curl_easy_escape(NULL,s->redirect,0);
  char *scope=curl_easy_escape(NULL,f->scope ? f->scope : "",0);
  char url[2048];
  pangu_status st=PANGU_NOMEM;
  if (redirect && scope) {
    int n;
    if (s->id==ROUTER)
      n=snprintf(url,sizeof(url),"%s?callback_url=%s&code_challenge=%s&code_challenge_method=S256",
                 f->authorize,redirect,s->challenge);
    else if (s->id==DIRECT)
      n=snprintf(url,sizeof(url),"%s?client_id=dynamic_agent_client&agent_name_hint=PanGu"
                 "&ext_agent_host_id=urn%%3Auuid%%3A%s&response_type=code&redirect_uri=%s"
                 "&resource=https%%3A%%2F%%2Fapi.openai.com%%2Fv1&scope=%s&state=%s"
                 "&code_challenge=%s&code_challenge_method=S256&nonce=%s",
                 f->authorize,s->device,redirect,scope,s->state,s->challenge,s->nonce);
    else
      n=snprintf(url,sizeof(url),"%s?response_type=code&client_id=%s&redirect_uri=%s&scope=%s"
                 "&code_challenge=%s&code_challenge_method=S256&state=%s&%s",
                 f->authorize,s->client,redirect,scope,s->challenge,s->state,s->id==CLAUDE ? "code=true" :
                 "id_token_add_organizations=true&codex_cli_simplified_flow=true&originator=pangu");
    if (n>0 && (size_t)n<sizeof(url)) st=q->notify(q->ctx,(pangu_slice){url,(size_t)n});
  }
  OPENSSL_cleanse(url,sizeof(url));
  curl_free(redirect);
  curl_free(scope);
  return st;
}
static pangu_status exchange(session *s,const char *code,const char *issued) {
  const pg_login_field standard[]={{"grant_type","authorization_code"},{"client_id",issued ? issued : s->client},
    {"code",code},{"code_verifier",s->verifier},{"redirect_uri",s->redirect},
    {issued ? "resource" : s->id==CLAUDE ? "state" : NULL,issued ? "https://api.openai.com/v1" : s->state},{0}};
  const pg_login_field key[]={{"code",code},{"code_verifier",s->verifier},{"code_challenge_method","S256"},{0}};
  yyjson_doc *doc=NULL;
  pangu_status st=pg_login_post(&s->request,s->origin,flows[s->id].token,s->id==CLAUDE || s->id==ROUTER,
                                 s->id==ROUTER ? key : standard,&doc,NULL);
  if (!st && issued) {
    yyjson_val *id=yyjson_obj_get(yyjson_doc_get_root(doc),"id_token");
    const char *v=yyjson_get_str(id);
    if (!v || strlen(v)!=yyjson_get_len(id) || !v[strspn(v," \r\n\t")]) st=PANGU_MODEL_ERROR;
  }
  if (!st) {
    pg_oauth_result result={0};
    pg_login_wait wait={.request=&s->request};
    pg_status rc=pg_device_finish(&wait,NULL,s->request.provider,yyjson_doc_get_root(doc),&result,NULL);
    const pg_login_store *writer=pg_lease_table(s->store);
    st=rc ? (rc==PG_NOMEM ? PANGU_NOMEM : PANGU_MODEL_ERROR) :
       writer->commit(pg_lease_context(s->store),&s->request,&result,NULL,issued);
    if (result.access) OPENSSL_cleanse(result.access,result.access_len);
    if (result.refresh) OPENSSL_cleanse(result.refresh,result.refresh_len);
    free(result.access);
    free(result.refresh);
    free(result.scopes);
  }
  yyjson_doc_free(doc);
  return st;
}
static int decode(char *value) {
  for (char *p=value;*p;++p) if (*p=='+') *p=' ';
  int n=0;
  char *raw=curl_easy_unescape(NULL,value,0,&n);
  if (!raw) return 0;
  int ok=n>0 && (size_t)n==strlen(raw) && !strpbrk(raw,"\r\n");
  if (ok) memcpy(value,raw,(size_t)n+1);
  curl_free(raw);
  return ok;
}
static int submit(session *s,char *input,int manual) {
  if (s->done) return 409;
  char *query=strchr(input,'?'),*state=NULL,*code=NULL,*issued=NULL;
  if (query) *query++=0;
  if (!manual && (!query || strcmp(input,s->path))) return 404;
  if (manual && s->id==DIRECT && (!query || strcmp(input,s->redirect))) return 400;
  int denied=0;
  if (!query && strstr(input,"code=")) query=input;
  if (query) {
    query[strcspn(query,"#")]=0;
    while (*query) {
      char *next=strchr(query,'&');
      if (next) *next++=0;
      if (!strncmp(query,"code=",5)) {
        if (code || !decode(query+5)) return 400;
        code=query+5;
      } else if (!strncmp(query,"state=",6)) {
        if (state || !decode(query+6)) return 400;
        state=query+6;
      } else if (s->id==DIRECT && !strncmp(query,"client_id=",10)) {
        if (issued || !decode(query+10)) return 400;
        issued=query+10;
        issued+=strspn(issued," \t");
        size_t len=strlen(issued);
        while (len && strchr(" \t",issued[len-1])) issued[--len]=0;
        if (!len) return 400;
      } else if (!strncmp(query,"error=",6)) denied=1;
      if (!next) break;
      query=next;
    }
  } else {
    if (strstr(input,"://")) return 400;
    code=input;
    state=strchr(input,'#');
    if (state) *state++=0;
  }
  if (s->id!=ROUTER && (state ? strcmp(state,s->state)!=0 : (!manual || s->id==DIRECT))) return 400;
  if (!denied && (!code || !*code || strpbrk(code,"\r\n"))) return 400;
  if (!denied && s->id==DIRECT && !issued) return 400;
  s->done=1;
  s->status=denied ? PANGU_MODEL_ERROR : exchange(s,code,issued);
  return s->status ? 400 : 200;
}
static void release_peer(uv_handle_t *h) {
  session *s=h->data;
  --s->peers;
  OPENSSL_cleanse(h,sizeof(peer));
  free(h);
}
static void allocate(uv_handle_t *h,size_t suggested,uv_buf_t *buf) {
  (void)suggested;
  peer *p=(peer *)h;
  *buf=uv_buf_init(p->raw+p->used,(unsigned)(sizeof(p->raw)-1-p->used));
}
static void read_peer(uv_stream_t *stream,ssize_t n,const uv_buf_t *buf) {
  (void)buf;
  peer *p=(peer *)stream;
  if (n>=0) {
    p->used+=(size_t)n;
    p->raw[p->used]=0;
    if (!strstr(p->raw,"\r\n\r\n") && p->used<sizeof(p->raw)-1) return;
    int status=400;
    if (!strncmp(p->raw,"GET ",4) && strlen(p->raw)==p->used && strstr(p->raw,"\r\n\r\n")) {
      char *end=strchr(p->raw+4,' ');
      if (end && !strncmp(end," HTTP/1.",8)) {
        *end=0;
        status=submit(stream->data,p->raw+4,0);
      }
    }
    char response[256];
    int len=snprintf(response,sizeof(response),"HTTP/1.1 %d %s\r\nConnection: close\r\n"
        "Cache-Control: no-store\r\nContent-Type: text/plain\r\n\r\n%s",status,status==200 ? "OK" : "Error",
        status==200 ? "Signed in to PanGu. You may close this page." : "Sign-in failed. Check PanGu.");
    uv_buf_t reply=uv_buf_init(response,(unsigned)len);
    (void)uv_try_write(stream,&reply,1);
  }
  uv_close((uv_handle_t *)stream,release_peer);
}
static void incoming(uv_stream_t *stream,int status) {
  session *s=stream->data;
  if (status<0) { s->status=PANGU_MODEL_ERROR; return; }
  peer *p=calloc(1,sizeof(*p));
  if (!p || uv_tcp_init(&s->loop,&p->socket)) { free(p); s->status=PANGU_NOMEM; return; }
  p->socket.data=s;
  ++s->peers;
  uv_stream_t *client=(uv_stream_t *)&p->socket;
  if (uv_accept(stream,client) || s->peers>16 || uv_read_start(client,allocate,read_peer))
    uv_close((uv_handle_t *)client,release_peer);
}
static void close_handle(uv_handle_t *h,void *ctx) {
  session *s=ctx;
  if (!uv_is_closing(h)) uv_close(h,h==(uv_handle_t *)&s->server ? NULL : release_peer);
}
static int listen_local(session *s,int port) {
  struct sockaddr_in addr;
  int len=sizeof(addr);
  if (uv_tcp_init(&s->loop,&s->server)) return -1;
  s->server.data=s;
  if (uv_ip4_addr("127.0.0.1",port,&addr) ||
      uv_tcp_bind(&s->server,(struct sockaddr *)&addr,0) ||
      uv_listen((uv_stream_t *)&s->server,16,incoming) ||
      uv_tcp_getsockname(&s->server,(struct sockaddr *)&addr,&len)) {
    uv_close((uv_handle_t *)&s->server,NULL);
    uv_run(&s->loop,UV_RUN_DEFAULT);
    return -1;
  }
  return ntohs(addr.sin_port);
}
static pangu_status interact(session *s,const pg_browser_login_request *q) {
  if (q->copy_code) strcpy(s->redirect,"https://platform.claude.com/oauth/code/callback");
  else {
    int port=listen_local(s,flows[s->id].port);
    if (port<0 && s->id==CLAUDE) port=listen_local(s,0);
    if (port<0) {
      if (!q->input || s->id==ROUTER || s->id==DIRECT) return PANGU_MODEL_ERROR;
      port=flows[s->id].port;
    }
    snprintf(s->redirect,sizeof(s->redirect),"http://%s:%d%s",
             (s->id==ROUTER || s->id==DIRECT) ? "127.0.0.1" : "localhost",port,s->path);
  }
  uint64_t deadline=uv_hrtime()+300000000000ULL;
  s->status=announce(s,q);
  while (!s->done && !s->status) {
    if (q->poll && (s->status=q->poll(q->ctx))) break;
    if (uv_hrtime()>=deadline) return PANGU_MODEL_ERROR;
    uv_run(&s->loop,UV_RUN_NOWAIT);
    if (s->done || s->status) break;
    if (q->input) {
      char input[16385];
      size_t len=0;
      s->status=q->input(q->ctx,input,sizeof(input)-1,&len);
      if (!s->status && len) {
        if (len>=sizeof(input) || memchr(input,0,len)) s->status=PANGU_INVALID;
        else {
          while (len && strchr(" \t\r\n",input[len-1])) --len;
          input[len]=0;
          if (submit(s,input+strspn(input," \t\r\n"),1)!=200 && !s->done) s->status=PANGU_MODEL_ERROR;
        }
      }
      OPENSSL_cleanse(input,sizeof(input));
    }
    if (!s->done && !s->status) uv_sleep(20);
  }
  return s->status;
}
pangu_status pg_browser_login(void *ctx,const pg_browser_login_request *q) {
  pg_login_host *host=ctx;
  if (!q || !q->notify || !q->provider.data) return PANGU_INVALID;
  size_t i=0;
  while (i<sizeof(flows)/sizeof(*flows) && (q->provider.len!=strlen(flows[i].name) ||
         memcmp(q->provider.data,flows[i].name,q->provider.len))) ++i;
  if (i==sizeof(flows)/sizeof(*flows) || (q->copy_code && (i!=CLAUDE || !q->input))) return PANGU_INVALID;
  session s={.request={q->provider,q->ctx,NULL,q->poll},.id=(kind)i,
             .origin=*host->origin ? host->origin : flows[i].origin,.client=pg_oauth_client(q->provider)};
  pg_lease *credentials=NULL;
  pangu_status st=PANGU_INVALID;
  if (i==DIRECT) {
    if (!q->device_id.data || q->device_id.len!=36) return PANGU_INVALID;
    for (size_t k=0;k<36;++k) {
      char c=q->device_id.data[k];
      int dash=k==8 || k==13 || k==18 || k==23;
      if (!c || (dash ? c!='-' : !strchr("0123456789abcdefABCDEF",c))) return PANGU_INVALID;
      s.device[k]=c>='A' && c<='F' ? (char)(c-'A'+'a') : c;
    }
  }
  if ((i!=ROUTER && i!=DIRECT && !s.client) || pg_service_acquire(host->scope,PG_NAME(PG_LOGIN_STORE),2,&s.store) ||
      pg_service_acquire(host->scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials)) goto done;
  const pg_login_store *writer=pg_lease_table(s.store);
  if (writer->base!=pg_lease_table(credentials) || pg_lease_context(s.store)!=pg_lease_context(credentials)) goto done;
  if (q->poll && (st=q->poll(q->ctx))) goto done;
  st=PANGU_MODEL_ERROR;
  if (!generate(&s) || uv_loop_init(&s.loop)) goto done;
  st=interact(&s,q);
  uv_walk(&s.loop,close_handle,&s);
  uv_run(&s.loop,UV_RUN_DEFAULT);
  uv_loop_close(&s.loop);
done:
  if (credentials) pg_lease_release(credentials);
  if (s.store) pg_lease_release(s.store);
  OPENSSL_cleanse(&s,sizeof(s));
  return st;
}
