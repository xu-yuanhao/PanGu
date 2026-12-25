/* Pi d5b3de22 openai-codex-responses.ts acquireWebSocket,
 * buildCachedWebSocketRequestBody and processWebSocketStream. */
#include "chat-internal.h"
#include "curl-lazy.h"
#include <uv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if LIBCURL_VERSION_NUM >= 0x075600
#define TTL_NS UINT64_C(300000000000)
typedef struct connection {
  struct connection *next;
  CURL *easy;
  uint64_t expires,created;
  char *url,*account,*session;
  int busy,disabled,retired;
  char *params,*response;
  yyjson_mut_doc *baseline;
} connection;
struct pg_ws_pool {
  uv_mutex_t lock;
  uv_cond_t wake;
  uv_thread_t thread;
  int running,stop;
  connection *head;
};
static void reset(connection *c) {
  if (c->easy) curl_easy_cleanup(c->easy);
  c->easy=NULL;
  c->created=0;
  yyjson_mut_doc_free(c->baseline);
  c->baseline=NULL;
  free(c->params);
  free(c->response);
  c->params=c->response=NULL;
}
static void dispose(connection *c) {
  reset(c);
  free(c->url);
  free(c->account);
  free(c->session);
  free(c);
}
static void reap(void *ctx) {
  pg_ws_pool *p=ctx;
  uv_mutex_lock(&p->lock);
  while (!p->stop) {
    uint64_t now=uv_hrtime(),delay=TTL_NS;
    connection **link=&p->head;
    while (*link) {
      connection *c=*link;
      if (!c->busy && c->expires<=now) {
        *link=c->next;
        dispose(c);
      } else {
        if (!c->busy && c->expires-now<delay) delay=c->expires-now;
        link=&c->next;
      }
    }
    uv_cond_timedwait(&p->wake,&p->lock,delay);
  }
  uv_mutex_unlock(&p->lock);
}
pg_status pg_ws_create(pg_ws_pool **out) {
  *out=NULL;
  const curl_version_info_data *v=curl_version_info(CURLVERSION_NOW);
  const char *const *proto=v->protocols;
  while (*proto && strcmp(*proto,"ws")) proto++;
  if (!*proto) return PG_OK;
  pg_ws_pool *p=calloc(1,sizeof(*p));
  if (!p) return PG_NOMEM;
  if (uv_mutex_init(&p->lock)) { free(p); return PG_FAILED; }
  if (uv_cond_init(&p->wake)) { uv_mutex_destroy(&p->lock); free(p); return PG_FAILED; }
  *out=p;
  return PG_OK;
}
void pg_ws_destroy(pg_ws_pool *p) {
  if (!p) return;
  if (p->running) {
    uv_mutex_lock(&p->lock);
    p->stop=1;
    uv_cond_signal(&p->wake);
    uv_mutex_unlock(&p->lock);
    uv_thread_join(&p->thread);
  }
  while (p->head) {
    connection *c=p->head;
    p->head=c->next;
    dispose(c);
  }
  uv_cond_destroy(&p->wake);
  uv_mutex_destroy(&p->lock);
  free(p);
}
static char *dupstr(const char *s) {
  size_t n=strlen(s)+1;
  char *copy=malloc(n);
  if (copy) memcpy(copy,s,n);
  return copy;
}
/* An overlapping request uses a private socket. Only the owner can advance
 * the stored continuation. No lock is held while running host callbacks. */
static connection *acquire(pg_ws_pool *p,const char *session,const char *account,
                           const char *url,connection *local) {
  if (!session || !*session) return local;
  uv_mutex_lock(&p->lock);
  connection *c=p->head;
  while (c && (c->retired || strcmp(c->session,session) || strcmp(c->account,account) || strcmp(c->url,url))) c=c->next;
  if (c) {
    if (c->busy) c=local;
    else if (c->expires<=uv_hrtime()) { reset(c); c->disabled=0; }
  } else {
    c=calloc(1,sizeof(*c));
    if (c) {
      c->session=dupstr(session);
      c->account=dupstr(account);
      c->url=dupstr(url);
      if (!c->session || !c->account || !c->url) { dispose(c); c=NULL; }
      else { c->next=p->head; p->head=c; }
    }
  }
  if (c) c->busy=1;
  uv_mutex_unlock(&p->lock);
  return c;
}
pg_status pg_ws_close(void *ctx,pangu_slice id) {
  if (id.len && !id.data) return PG_INVALID;
  pg_ws_pool *p=ctx;
  if (!p) return PG_OK;
  uv_mutex_lock(&p->lock);
  connection **link=&p->head;
  while (*link) {
    connection *c=*link;
    if (id.len && (strlen(c->session)!=id.len || memcmp(c->session,id.data,id.len))) {
      link=&c->next;
      continue;
    }
    if (c->busy) {
      c->retired=1;
      link=&c->next;
    } else {
      *link=c->next;
      dispose(c);
    }
  }
  uv_mutex_unlock(&p->lock);
  return PG_OK;
}
static void release(pg_ws_pool *p,connection *c,connection *local) {
  if (c==local) { reset(c); return; }
  uv_mutex_lock(&p->lock);
  if (c->retired) {
    connection **link=&p->head;
    while (*link!=c) link=&(*link)->next;
    *link=c->next;
    uv_mutex_unlock(&p->lock);
    dispose(c);
    return;
  }
  c->busy=0;
  c->expires=uv_hrtime()+TTL_NS;
  /* Pi retires sessions after 55 minutes even with continuous traffic. */
  if (c->created && c->expires>c->created+11*TTL_NS) c->expires=c->created+11*TTL_NS;
  if (!p->running) {
    if (!uv_thread_create(&p->thread,reap,p)) p->running=1;
    else reset(c);
  }
  uv_cond_signal(&p->wake);
  uv_mutex_unlock(&p->lock);
}
static int poll_owner(stream_state *s) {
  if (!s->status && pangu_core_is_cancelled(s->owner)) s->status=PANGU_CANCELLED;
  if (!s->status && s->config->poll)
    s->status=s->config->poll(s->config->poll_ctx,s->owner);
  return s->status!=PANGU_OK;
}
static int progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a; (void)b; (void)c; (void)d;
  return poll_owner(ctx);
}
static int add(struct curl_slist **list,const char *line) {
  struct curl_slist *next=curl_slist_append(*list,line);
  if (!next) return 0;
  *list=next;
  return 1;
}
static size_t discard(char *ptr,size_t size,size_t n,void *ctx) {
  (void)ptr; (void)ctx;
  return size*n;
}
static int connect_ws(connection *c,stream_state *s,const char *url,
                      const struct curl_slist *headers,yyjson_val *env,long timeout) {
  struct curl_slist *h=NULL;
  buffer ws={0},proxy={0};
  int ok=0,session=0;
  for (;headers;headers=headers->next) {
    const char *v=headers->data;
    if (!strncmp(v,"Content-Type:",13) || !strncmp(v,"Accept:",7) || !strncmp(v,"OpenAI-Beta:",12)) continue;
    if (!strncmp(v,"session-id:",11)) session=1;
    if (!add(&h,v)) goto oom;
  }
  if (!session) {
    char first[96],second[96];
    unsigned long long id=(unsigned long long)uv_hrtime();
    snprintf(first,sizeof(first),"session-id: pangu-%llu",id);
    snprintf(second,sizeof(second),"x-client-request-id: pangu-%llu",id);
    if (!add(&h,first) || !add(&h,second)) goto oom;
  }
  if (!add(&h,"OpenAI-Beta: responses_websockets=2026-02-06") || !add(&h,"Accept:") ||
      !pg_chat_append(&ws,"ws",2) || !pg_chat_append(&ws,url+4,strlen(url+4))) goto oom;
  s->status=pg_proxy_url(url,env,&proxy);
  if (s->status) goto done;
  c->easy=curl_easy_init();
  if (!c->easy) goto oom;
#define SET(k,v) if (curl_easy_setopt(c->easy,k,v)!=CURLE_OK) goto done
  SET(CURLOPT_URL,ws.data);
  SET(CURLOPT_PROTOCOLS_STR,"ws,wss");
  SET(CURLOPT_HTTPHEADER,h);
  SET(CURLOPT_PROXY,proxy.len ? proxy.data : "");
  SET(CURLOPT_NOPROXY,"");
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_CONNECT_ONLY,2L);
  SET(CURLOPT_WRITEFUNCTION,discard);
  SET(CURLOPT_TIMEOUT_MS,timeout);
  SET(CURLOPT_XFERINFOFUNCTION,progress);
  SET(CURLOPT_XFERINFODATA,s);
  SET(CURLOPT_NOPROGRESS,0L);
  ok=curl_easy_perform(c->easy)==CURLE_OK;
  if (ok) c->created=uv_hrtime();
  curl_easy_setopt(c->easy,CURLOPT_NOPROGRESS,1L);
  curl_easy_setopt(c->easy,CURLOPT_XFERINFODATA,NULL);
  curl_easy_setopt(c->easy,CURLOPT_HTTPHEADER,NULL);
#undef SET
  goto done;
oom:
  s->status=PANGU_NOMEM;
done:
  curl_slist_free_all(h);
  free(proxy.data);
  free(ws.data);
  return ok;
}

/* Compare the serialized non-input parameters separately from the converted
 * assistant history. A cache miss must send the entire original request. */
static char *frame(connection *c,yyjson_doc *body,int cached,char **params) {
  yyjson_mut_doc *d=yyjson_doc_mut_copy(body,NULL);
  if (!d) return NULL;
  yyjson_mut_val *root=yyjson_mut_doc_get_root(d);
  yyjson_mut_val *input=yyjson_mut_obj_remove_key(root,"input");
  yyjson_mut_obj_remove_key(root,"previous_response_id");
  char *wire=NULL;
  *params=yyjson_mut_write(d,0,NULL);
  if (!*params || !yyjson_mut_is_arr(input)) goto done;
  if (cached && c->baseline && !strcmp(*params,c->params)) {
    yyjson_mut_val *base=yyjson_mut_doc_get_root(c->baseline);
    size_t n=yyjson_mut_arr_size(base);
    int match=yyjson_mut_arr_size(input)>=n;
    yyjson_mut_arr_iter a=yyjson_mut_arr_iter_with(base),b=yyjson_mut_arr_iter_with(input);
    while (match && yyjson_mut_arr_iter_has_next(&a))
      match=yyjson_mut_equals(yyjson_mut_arr_iter_next(&a),yyjson_mut_arr_iter_next(&b));
    if (match && (!yyjson_mut_obj_add_str(d,root,"previous_response_id",c->response) ||
                  (n && !yyjson_mut_arr_remove_range(input,0,n)))) goto done;
  }
  if (!yyjson_mut_obj_add_val(d,root,"input",input) ||
      !yyjson_mut_obj_add_str(d,root,"type","response.create")) goto done;
  wire=yyjson_mut_write(d,0,NULL);
done:
  yyjson_mut_doc_free(d);
  return wire;
}
static void remember(connection *c,stream_state *s,yyjson_doc *body,char **params) {
  yyjson_mut_doc_free(c->baseline);
  c->baseline=NULL;
  free(c->response);
  free(c->params);
  c->response=c->params=NULL;
  if (!s->response_id.len || s->message.stop_reason==PANGU_ERROR ||
      memchr(s->response_id.data,0,s->response_id.len)) return;
  pg_chat_snapshot(s);
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return;
  yyjson_mut_val *input=yyjson_val_mut_copy(d,yyjson_obj_get(yyjson_doc_get_root(body),"input"));
  if (!input || !pg_responses_replay(s,d,input,&s->message,pangu_core_message_count(s->owner)) ||
      !(c->response=dupstr(s->response_id.data))) { yyjson_mut_doc_free(d); return; }
  yyjson_mut_doc_set_root(d,input);
  c->baseline=d;
  c->params=*params;
  *params=NULL;
}

typedef enum { SUCCESS, TRANSPORT, FATAL, MISSING, LIMIT } outcome;
static outcome consume(stream_state *s,buffer *message,int *started) {
  yyjson_doc *d=yyjson_read(message->data,message->len,0);
  if (!d) return TRANSPORT;
  yyjson_val *v=yyjson_doc_get_root(d),*type=yyjson_obj_get(v,"type");
  outcome result=SUCCESS;
  s->status=pangu_core_observe_provider_event(s->owner,(pangu_slice){message->data,message->len});
  if (s->status) result=FATAL;
  else if (yyjson_equals_str(type,"error") || yyjson_equals_str(type,"response.failed")) {
    yyjson_val *err=yyjson_obj_get(v,"error");
    if (!err) err=yyjson_obj_get(yyjson_obj_get(v,"response"),"error");
    yyjson_val *code=yyjson_obj_get(err,"code");
    if (!code) code=yyjson_obj_get(v,"code");
    if (yyjson_equals_str(code,"previous_response_not_found")) result=MISSING;
    else if (yyjson_equals_str(code,"websocket_connection_limit_reached")) result=LIMIT;
    else result=FATAL;
  } else if (yyjson_is_str(type)) {
    if (!*started) {
      *started=1;
      pg_chat_emit(s,PANGU_ASSISTANT_START,0,(pangu_slice){0});
    }
    if (!s->status) s->status=pg_responses_chunk(s,v);
    if (s->status) result=FATAL;
  }
  yyjson_doc_free(d);
  return result;
}
static outcome transfer(connection *c,stream_state *s,const char *wire,uint64_t timeout,int *started) {
  uint64_t last=uv_hrtime();
  size_t len=strlen(wire),offset=0;
  buffer message={0};
  outcome result=TRANSPORT;
  while (!poll_owner(s) && uv_hrtime()-last<timeout) {
    size_t n=0;
    if (offset<len) {
      CURLcode rc=curl_ws_send(c->easy,wire+offset,len-offset,&n,0,CURLWS_TEXT);
      if (rc!=CURLE_OK && rc!=CURLE_AGAIN) break;
      offset+=n;
      if (!n) uv_sleep(5);
      else last=uv_hrtime();
      continue;
    }
    char bytes[16384];
    const struct curl_ws_frame *meta=NULL;
    CURLcode rc=curl_ws_recv(c->easy,bytes,sizeof(bytes),&n,&meta);
    if (rc==CURLE_AGAIN) { uv_sleep(5); continue; }
    if (rc!=CURLE_OK || !meta || (meta->flags&CURLWS_CLOSE)) break;
    if (meta->flags&(CURLWS_PING|CURLWS_PONG)) continue;
    if (!pg_chat_append(&message,bytes,n)) { s->status=PANGU_NOMEM; break; }
    if (meta->bytesleft || (meta->flags&CURLWS_CONT)) continue;
    last=uv_hrtime();
    outcome event=consume(s,&message,started);
    if (event!=SUCCESS || s->finished) { result=event; break; }
    message.len=0;
  }
  free(message.data);
  return s->status ? FATAL : result;
}
static void diagnostic(stream_state *s,yyjson_val *transport,int started,size_t bytes) {
  uv_timeval64_t tv={0};
  uv_gettimeofday(&tv);
  const char *mode=yyjson_equals_str(transport,"websocket") ? "websocket" :
    yyjson_equals_str(transport,"websocket-cached") ? "websocket-cached" : "auto";
  int n=snprintf(s->ws_diagnostic,sizeof(s->ws_diagnostic),
    "[{\"type\":\"provider_transport_failure\",\"timestamp\":%lld,"
    "\"error\":{\"message\":\"Codex WebSocket transport failed\"},"
    "\"details\":{\"configuredTransport\":\"%s\",%s\"eventsEmitted\":%s,"
    "\"phase\":\"%s_message_stream_start\",\"requestBytes\":%zu}}]",
    (long long)tv.tv_sec*1000+tv.tv_usec/1000,mode,
    started ? "" : "\"fallbackTransport\":\"sse\",",started ? "true" : "false",
    started ? "after" : "before",bytes);
  if (n>0 && (size_t)n<sizeof(s->ws_diagnostic))
    s->message.diagnostics_json=(pangu_slice){s->ws_diagnostic,(size_t)n};
}
static long milliseconds(yyjson_val *opts,const char *name,long fallback) {
  uint64_t value=yyjson_get_uint(yyjson_obj_get(opts,name));
  return value && value<=2147483647 ? (long)value : fallback;
}
pangu_status pg_codex_ws(stream_state *s,const pg_provider_headers *defaults,const char *url,
                         const struct curl_slist *headers,const char *data,size_t len,int *handled) {
  if (strncmp(url,"https://",8) && strncmp(url,"http://",7)) return PANGU_OK;
  pangu_slice raw=pangu_core_active_options(s->owner);
  yyjson_doc *options=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *opts=yyjson_doc_get_root(options),*transport=yyjson_obj_get(opts,"transport");
  if (yyjson_equals_str(transport,"sse")) { yyjson_doc_free(options); return PANGU_OK; }
  int cached=!transport || yyjson_equals_str(transport,"auto") || yyjson_equals_str(transport,"websocket-cached");
  const char *account="";
  for (const struct curl_slist *h=headers;h;h=h->next)
    if (!strncmp(h->data,"chatgpt-account-id: ",20)) account=h->data+20;
  const char *session=yyjson_get_str(yyjson_obj_get(opts,"sessionId"));
  if (yyjson_equals_str(yyjson_obj_get(opts,"cacheRetention"),"none") ||
      (session && strlen(session)!=yyjson_get_len(yyjson_obj_get(opts,"sessionId")))) session=NULL;
  long connect_ms=milliseconds(opts,"websocketConnectTimeoutMs",15000);
  long idle=milliseconds(opts,"timeoutMs",s->config->timeout_ms ? s->config->timeout_ms : 120000);
  connection local={0},*c=acquire(defaults->ws,session,account,url,&local);
  yyjson_doc *body=yyjson_read(data,len,0);
  pangu_status status=PANGU_OK;
  if (!c || !body) { status=PANGU_NOMEM; goto done; }
  if (!yyjson_is_arr(yyjson_obj_get(yyjson_doc_get_root(body),"input"))) goto done;
  int started=0,missing=0,limit=0;
  while (!c->disabled) {
    if (poll_owner(s)) { status=s->status; reset(c); break; }
    outcome result=TRANSPORT;
    char *params=NULL;
    if (c->easy || connect_ws(c,s,url,headers,defaults->env,connect_ms)) {
      char *wire=frame(c,body,cached,&params);
      if (!wire) { s->status=PANGU_NOMEM; result=FATAL; }
      else result=transfer(c,s,wire,(uint64_t)idle*1000000,&started);
      free(wire);
    }
    if (result==SUCCESS && !poll_owner(s)) {
      if (cached && c!=&local) remember(c,s,body,&params);
      free(params);
      *handled=1;
      break;
    }
    free(params);
    reset(c);
    if (s->status) { status=s->status; break; }
    if (!started && result==MISSING && !missing++) continue;
    if (!started && result==LIMIT && !limit++) continue;
    if (result==FATAL || result==MISSING) { status=PANGU_MODEL_ERROR; break; }
    diagnostic(s,transport,started,len);
    c->disabled=1;
    if (started) status=PANGU_MODEL_ERROR;
    break;
  }
done:
  if (c) release(defaults->ws,c,&local);
  yyjson_doc_free(options);
  yyjson_doc_free(body);
  return status;
}
#else
/* libcurl 7.85 provides the HTTP adapter but has no WebSocket API. */
pg_status pg_ws_create(pg_ws_pool **out) { *out=NULL; return PG_OK; }
void pg_ws_destroy(pg_ws_pool *p) { (void)p; }
pg_status pg_ws_close(void *ctx,pangu_slice id) {
  (void)ctx;
  return id.len && !id.data ? PG_INVALID : PG_OK;
}
pangu_status pg_codex_ws(stream_state *s,const pg_provider_headers *defaults,const char *url,
                         const struct curl_slist *headers,const char *data,size_t len,int *handled) {
  (void)s; (void)defaults; (void)url; (void)headers; (void)data; (void)len; (void)handled;
  return PANGU_OK;
}
#endif
