/* Pi d5b3de22 providers/faux.ts. Core snapshots own queued and replay data. */
#include <pangu/services/faux.h>
#include <pangu/core/proxy.h>
#include "chat-internal.h"
#include "../core/sampling.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#define S(x) ((pangu_slice){x,sizeof(x)-1})

typedef struct step {
  struct step *next;
  pangu_core *answer, *input;
  pg_faux_factory factory;
  void *ctx;
  const pg_model_entry *entry;
  char id[64];
  char *options;
  unsigned pending;
  int cancelled, resolved;
} step;
typedef struct cache {
  struct cache *next;
  buffer session, prompt;
} cache;
typedef struct {
  pg_faux_config config;
  pg_model_entry fallback;
  char api[64];
  uv_mutex_t lock;
  int active;
  pg_faux_state state;
  step *head, *tail, *jobs;
  cache *sessions;
} faux;

static int eq(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static pangu_slice str(const char *s) { return (pangu_slice){s,strlen(s)}; }
static pangu_slice js(yyjson_val *v) {
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)} : S("");
}
static void drop(step *s) {
  while (s) {
    step *next=s->next;
    if (s->answer) pangu_core_destroy(s->answer);
    if (s->input) pangu_core_destroy(s->input);
    free(s->options);
    free(s);
    s=next;
  }
}
static void dispose(void *ctx) {
  faux *f=ctx;
  drop(f->head);
  drop(f->jobs);
  while (f->sessions) {
    cache *c=f->sessions;
    f->sessions=c->next;
    free(c->session.data);
    free(c->prompt.data);
    free(c);
  }
  uv_mutex_destroy(&f->lock);
  free(f);
}
static pangu_status copy_answer(step *s,const pangu_message *m) {
  if (!m || m->role!=PANGU_ASSISTANT || (m->content_count && !m->content)) return PANGU_INVALID;
  for (size_t i=0;i<m->content_count;i++) {
    pangu_content_kind k=m->content[i].kind;
    if (k!=PANGU_TEXT && k!=PANGU_THINKING && k!=PANGU_TOOL_CALL) return PANGU_INVALID;
  }
  pangu_core *snapshot=NULL;
  pangu_status st=pangu_core_create(NULL,&snapshot);
  if (st) return st;
  st=pangu_core_append(snapshot,m);
  if (st) pangu_core_destroy(snapshot);
  else s->answer=snapshot;
  return st;
}
static pangu_status queue(void *ctx,const pg_faux_step *items,size_t n,int replace) {
  faux *f=ctx;
  if (n && !items) return PANGU_INVALID;
  step *head=NULL,*tail=NULL;
  for (size_t i=0;i<n;i++) {
    if (!!items[i].factory==!!items[i].message) { drop(head); return PANGU_INVALID; }
    step *s=calloc(1,sizeof(*s));
    if (!s) { drop(head); return PANGU_NOMEM; }
    if (tail) tail->next=s;
    else head=s;
    tail=s;
    s->factory=items[i].factory;
    s->ctx=items[i].ctx;
    if (!s->factory) {
      pangu_status st=copy_answer(s,items[i].message);
      if (st) { drop(head); return st; }
    }
  }
  uv_mutex_lock(&f->lock);
  step *old=replace ? f->head : NULL;
  if (replace || !f->tail) f->head=head;
  else f->tail->next=head;
  if (tail || replace) f->tail=tail;
  f->state.queued=replace ? n : f->state.queued+n;
  uv_mutex_unlock(&f->lock);
  drop(old);
  return PANGU_OK;
}
static pg_faux_state state(void *ctx) {
  faux *f=ctx;
  uv_mutex_lock(&f->lock);
  pg_faux_state value=f->state;
  uv_mutex_unlock(&f->lock);
  return value;
}
static step *job(faux *f,pangu_slice id) {
  for (step *s=f->jobs;s;s=s->next) if (eq(str(s->id),id)) return s;
  return NULL;
}
static pangu_status cancel(void *ctx,pangu_slice id) {
  if (!id.data || !id.len) return PANGU_INVALID;
  faux *f=ctx;
  uv_mutex_lock(&f->lock);
  f->state.cancellations++;
  step *s=job(f,id);
  if (s) s->cancelled=1;
  uv_mutex_unlock(&f->lock);
  return PANGU_OK;
}
static size_t count(void *ctx) { return ((faux *)ctx)->config.count; }
static const pg_model_entry *at(void *ctx,size_t i) {
  return i<count(ctx) ? &((faux *)ctx)->config.models[i] : NULL;
}
static const pg_model_entry *find(void *ctx,pangu_slice provider,pangu_slice id) {
  for (size_t i=0;i<count(ctx);i++) {
    const pg_model_entry *e=at(ctx,i);
    if (eq(e->model.provider,provider) && eq(e->model.id,id)) return e;
  }
  return NULL;
}

static int put(buffer *b,pangu_slice s) { return pg_chat_append(b,s.data,s.len); }
static int sampling_field(buffer *b, const pangu_tool_declaration *t) {
  if (t->sampling.kind == PANGU_SAMPLING_NONE)
    return !t->has_constrained_sampling || put(b, t->constrained_sampling ?
        S(",\"constrainedSampling\":true") : S(",\"constrainedSampling\":false"));
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc) return 0;
  yyjson_mut_val *root = pangu_sampling_json(doc, t->sampling);
  if (root) yyjson_mut_doc_set_root(doc, root);
  size_t len = 0;
  char *json = root ? yyjson_mut_write(doc, 0, &len) : NULL;
  int ok = json && put(b, S(",\"constrainedSampling\":")) &&
           put(b, (pangu_slice){json,len});
  free(json); yyjson_mut_doc_free(doc);
  return ok;
}
static int blocks(buffer *b,const pangu_message *m) {
  for (size_t i=0;i<m->content_count;i++) {
    const pangu_content *v=&m->content[i];
    if (i && !put(b,S("\n"))) return 0;
    if (v->kind==PANGU_IMAGE) {
      char suffix[32];
      snprintf(suffix,sizeof(suffix),":%zu]",v->data.len);
      if (!put(b,S("[image:")) || !put(b,v->mime_type) || !put(b,str(suffix))) return 0;
    } else if (v->kind==PANGU_TOOL_CALL) {
      if (!put(b,v->name) || !put(b,S(":")) || !put(b,v->data)) return 0;
    } else if (!put(b,v->data)) return 0;
  }
  return 1;
}
static int json_field(buffer *b,pangu_slice value) {
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return 0;
  yyjson_mut_val *v=yyjson_mut_strn(d,value.data ? value.data : "",value.len);
  char *s=v ? yyjson_mut_val_write(v,0,NULL) : NULL;
  int ok=s && put(b,str(s));
  free(s);
  yyjson_mut_doc_free(d);
  return ok;
}
static int prompt_text(buffer *b,const pangu_core *input) {
  for (size_t i=0;i<pangu_core_message_count(input);i++) {
    const pangu_message *m=pangu_core_message_at(input,i);
    static const char *roles[]={"system:","user:","assistant:","toolResult:","custom:"};
    if ((i && !put(b,S("\n\n"))) || !put(b,str(roles[m->role]))) return 0;
    size_t start=b->len;
    if (m->role==PANGU_TOOL_RESULT && (!put(b,m->tool_name) ||
        (m->content_count && !put(b,S("\n"))))) return 0;
    if (!blocks(b,m)) return 0;
    for (size_t j=0;j<m->section_count;j++) {
      pangu_system_section sec=m->sections[j];
      if (!sec.removed && sec.value.len && ((b->len>start && !put(b,S("\n\n"))) ||
          !put(b,sec.value))) return 0;
    }
    for (size_t j=0;j<m->tools_removed_count;j++)
      if ((b->len>start && !put(b,S("\n"))) || !put(b,S("tool-:")) ||
          !json_field(b,m->tools_removed[j])) return 0;
    for (size_t j=0;j<m->tools_added_count;j++) {
      const pangu_tool_declaration *t=&m->tools_added[j];
      if ((b->len>start && !put(b,S("\n"))) || !put(b,S("tool+:{\"name\":")) ||
          !json_field(b,t->name) || !put(b,S(",\"description\":")) || !json_field(b,t->description) ||
          !put(b,S(",\"parameters\":")) || !put(b,t->schema_json) ||
          !sampling_field(b,t) ||
          !put(b,S("}"))) return 0;
    }
  }
  return 1;
}
/* JS counts UTF-16 units. Keep UTF-8 scalars intact at chunk boundaries. */
static size_t units(const char *s,size_t n) {
  size_t u=0;
  for (size_t i=0;i<n;i++) {
    unsigned char c=(unsigned char)s[i];
    if ((c&192)!=128) u+=1+(c>=240);
  }
  return u;
}
static uint64_t tokens(buffer b) { return (units(b.data,b.len)+3)/4; }
static pangu_status estimate(faux *f,const pangu_core *input,yyjson_val *opts,pangu_message *m) {
  buffer prompt={0},output={0};
  if (!prompt_text(&prompt,input) || !blocks(&output,m)) goto fail;
  uint64_t n=tokens(prompt),out=tokens(output);
  m->usage=(pangu_usage){.input=n,.output=out,.total=n+out};
  pangu_slice session=js(yyjson_obj_get(opts,"sessionId"));
  if (session.len && !eq(js(yyjson_obj_get(opts,"cacheRetention")),S("none"))) {
    cache *c=f->sessions;
    while (c && !eq(session,(pangu_slice){c->session.data,c->session.len})) c=c->next;
    if (!c) {
      c=calloc(1,sizeof(*c));
      if (!c || !put(&c->session,session)) { free(c); goto fail; }
      c->next=f->sessions;
      f->sessions=c;
    }
    size_t i=0;
    while (i<prompt.len && i<c->prompt.len && prompt.data[i]==c->prompt.data[i]) i++;
    while (i && i<prompt.len && (prompt.data[i]&192)==128) i--;
    m->usage.input=0;
    m->usage.cache_read=(units(prompt.data,i)+3)/4;
    m->usage.cache_write=n-m->usage.cache_read;
    free(c->prompt.data);
    c->prompt=prompt;
    prompt.data=NULL;
  }
  free(prompt.data);
  free(output.data);
  return PANGU_OK;
fail:
  free(prompt.data);
  free(output.data);
  return PANGU_NOMEM;
}

typedef struct {
  pangu_model_event_sink sink;
  void *ctx;
  pangu_message message;
} stream;
static pangu_status partial(void *ctx,const pangu_message *m,const pangu_assistant_event *e) {
  stream *out=ctx;
  pangu_message copy=out->message;
  copy.content=m->content;
  copy.content_count=m->content_count;
  copy.stop_reason=m->stop_reason;
  copy.error=m->error;
  return out->sink(out->ctx,&copy,e);
}
static pangu_status terminal(stream *out) {
  pangu_stop_reason reason=out->message.stop_reason;
  pangu_assistant_event event={.reason=reason,.kind=reason==PANGU_ERROR || reason==PANGU_ABORTED ?
    PANGU_ASSISTANT_ERROR : PANGU_ASSISTANT_DONE};
  return out->sink(out->ctx,&out->message,&event);
}
static pangu_status emit(faux *f,pangu_core *owner,stream *out) {
  pangu_proxy *proxy=NULL;
  pangu_status st=pangu_proxy_create_events(owner,partial,out,&proxy);
  if (st) return st;
  st=pangu_proxy_push(proxy,&(pangu_proxy_event){.kind=PANGU_PROXY_START});
  unsigned lo=f->config.min_tokens,hi=f->config.max_tokens,rate=f->config.tokens_per_second;
  uint64_t random=uv_hrtime()|1;
  for (size_t i=0;!st && i<out->message.content_count;i++) {
    const pangu_content *b=&out->message.content[i];
    pangu_proxy_kind start=b->kind==PANGU_TOOL_CALL ? PANGU_PROXY_TOOL_START :
        b->kind==PANGU_THINKING ? PANGU_PROXY_THINKING_START : PANGU_PROXY_TEXT_START;
    st=pangu_proxy_push(proxy,&(pangu_proxy_event){.kind=start,.content_index=i,.id=b->id,.name=b->name});
    for (size_t pos=0;!st && pos<b->data.len;) {
      random^=random<<13;
      random^=random>>7;
      random^=random<<17;
      uint64_t limit=(lo+random%(hi-lo+1))*4;
      size_t begin=pos;
      uint64_t used=0;
      while (pos<b->data.len && used<limit) {
        unsigned char c=(unsigned char)b->data.data[pos++];
        used+=1+(c>=240);
        while (pos<b->data.len && (b->data.data[pos]&192)==128) pos++;
      }
      uint64_t ms=rate ? ((used+3)/4)*1000/rate : 0;
      while (ms && !pangu_core_is_cancelled(owner)) {
        unsigned delay=ms>10 ? 10 : (unsigned)ms;
        uv_sleep(delay);
        ms-=delay;
      }
      st=pangu_proxy_push(proxy,&(pangu_proxy_event){.kind=start+1,.content_index=i,
          .delta={b->data.data+begin,pos-begin}});
    }
    if (!st) st=pangu_proxy_push(proxy,&(pangu_proxy_event){.kind=start+2,.content_index=i,
        .signature=b->signature,.tool_call=b->kind==PANGU_TOOL_CALL ? b : NULL});
  }
  pangu_proxy_destroy(proxy);
  if (st) return st;
  if (out->message.stop_reason==PANGU_PENDING) {
    out->message.stop_reason=PANGU_ERROR;
    out->message.error=S("Faux response ended without a stop reason");
  }
  return terminal(out);
}

static pangu_status pending(faux *f,step *s,pangu_core *owner,stream *out) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return PANGU_NOMEM;
  yyjson_mut_val *v=yyjson_mut_obj(doc);
  pangu_model_config model=s->entry->model;
  char *json=NULL;
  if (v && yyjson_mut_obj_add_str(doc,v,"id",s->id) &&
      yyjson_mut_obj_add_strn(doc,v,"provider",model.provider.data,model.provider.len) &&
      yyjson_mut_obj_add_strn(doc,v,"api",model.api.data,model.api.len) &&
      yyjson_mut_obj_add_strn(doc,v,"modelId",model.id.data,model.id.len) &&
      (!f->config.poll_after_ms || yyjson_mut_obj_add_uint(doc,v,"pollAfterMs",f->config.poll_after_ms)))
    json=yyjson_mut_val_write(v,0,NULL);
  yyjson_mut_doc_free(doc);
  if (!json) return PANGU_NOMEM;
  out->message.stop_reason=PANGU_DEFERRED;
  out->message.deferred_json=str(json);
  pangu_status st=emit(f,owner,out);
  free(json);
  return st;
}
static pangu_status save(faux *f,step *s,const pangu_core *input,yyjson_doc *doc) {
  pangu_status st=pangu_core_create(NULL,&s->input);
  for (size_t i=0;!st && i<pangu_core_message_count(input);i++)
    st=pangu_core_append(s->input,pangu_core_message_at(input,i));
  if (st) return st;
  yyjson_mut_doc *copy=yyjson_doc_mut_copy(doc,NULL);
  if (!copy) return PANGU_NOMEM;
  yyjson_mut_obj_remove_key(yyjson_mut_doc_get_root(copy),"deferred");
  s->options=yyjson_mut_write(copy,0,NULL);
  yyjson_mut_doc_free(copy);
  if (!s->options) return PANGU_NOMEM;
  s->pending=f->config.pending_fetches;
  snprintf(s->id,sizeof(s->id),"deferred:%llu:%llu",(unsigned long long)uv_hrtime(),
      (unsigned long long)f->state.calls);
  uv_mutex_lock(&f->lock);
  s->next=f->jobs;
  f->jobs=s;
  uv_mutex_unlock(&f->lock);
  return PANGU_OK;
}
static pangu_status resolve(faux *f,step *s,pangu_core *owner,const pangu_core *input,
                            pangu_slice options,yyjson_val *opts,stream *out) {
  if (s->resolved) {
    out->message=*pangu_core_message_at(s->answer,0);
    return emit(f,owner,out);
  }
  if (s->factory) {
    pangu_message result={0};
    pangu_status st=s->factory(s->ctx,owner,input,s->entry,options,state(f),&result);
    if (st==PANGU_NOMEM) return st;
    if (!st) st=copy_answer(s,&result);
    if (st==PANGU_NOMEM) return st;
    if (st) {
      out->message.stop_reason=st==PANGU_CANCELLED ? PANGU_ABORTED : PANGU_ERROR;
      out->message.error=S("Faux response factory failed");
    }
    if (!st) s->factory=NULL;
  }
  const pangu_message *answer=s->answer ? pangu_core_message_at(s->answer,0) : NULL;
  if (answer) {
    pangu_message m=*answer;
    m.api=out->message.api;
    m.provider=out->message.provider;
    m.model=out->message.model;
    if (!m.timestamp_ms) m.timestamp_ms=out->message.timestamp_ms;
    out->message=m;
    pangu_status st=estimate(f,input,opts,&out->message);
    if (st) return st;
  }
  if (s->input) {
    step saved={0};
    pangu_status st=copy_answer(&saved,&out->message);
    if (st) return st;
    if (s->answer) pangu_core_destroy(s->answer);
    s->answer=saved.answer;
    s->resolved=1;
    out->message=*pangu_core_message_at(s->answer,0);
    pangu_core_destroy(s->input);
    s->input=NULL;
    free(s->options);
    s->options=NULL;
    return emit(f,owner,out);
  }
  return answer ? emit(f,owner,out) : terminal(out);
}
static pangu_status request(void *ctx,pangu_core *owner,const pangu_core *input,
                            pangu_model_event_sink sink,void *sink_ctx) {
  faux *f=ctx;
  const pangu_model_config *model=pangu_core_active_model(owner);
  const pg_model_entry *e=model ? find(f,model->provider,model->id) : NULL;
  if (!e || !sink) return PANGU_INVALID;
  pangu_slice options=pangu_core_active_options(owner);
  yyjson_doc *doc=options.len ? yyjson_read(options.data,options.len,0) : NULL;
  yyjson_val *opts=yyjson_doc_get_root(doc);
  pangu_slice id=js(yyjson_obj_get(opts,"fetchDeferred"));
  int deferred=yyjson_is_true(yyjson_obj_get(opts,"deferred"));
  if ((options.len && !yyjson_is_obj(opts)) ||
      (yyjson_obj_get(opts,"deferred") && !yyjson_is_bool(yyjson_obj_get(opts,"deferred"))) ||
      (yyjson_obj_get(opts,"sessionId") && !yyjson_is_str(yyjson_obj_get(opts,"sessionId"))) || (yyjson_obj_get(opts,"fetchDeferred") &&
      (!id.len || deferred))) { yyjson_doc_free(doc); return PANGU_INVALID; }
  uv_mutex_lock(&f->lock);
  if (f->active) { uv_mutex_unlock(&f->lock); yyjson_doc_free(doc); return PANGU_BUSY; }
  f->active=1;
  step *s=NULL,*owned=NULL;
  int cancelled=0;
  if (id.len) {
    f->state.fetches++;
    s=job(f,id);
    if (s && s->entry!=e) s=NULL;
    if (s) cancelled=s->cancelled;
  } else {
    f->state.calls++;
    owned=s=f->head;
    if (s) {
      f->head=s->next;
      if (!f->head) f->tail=NULL;
      s->next=NULL;
      s->entry=e;
      f->state.queued--;
    }
  }
  uv_mutex_unlock(&f->lock);
  stream out={sink,sink_ctx,{.role=PANGU_ASSISTANT,.model=e->model.id,.provider=e->model.provider,
      .api=e->model.api}};
  uv_timeval64_t now;
  if (!uv_gettimeofday(&now)) out.message.timestamp_ms=now.tv_sec*1000+now.tv_usec/1000;
  pangu_status st=pangu_core_observe_response(owner,&(pangu_provider_response){.status=200});
  if (st) goto done;
  if (!s || cancelled) {
    out.message.stop_reason=PANGU_ERROR;
    out.message.error=cancelled ? S("Faux deferred response was cancelled") :
        id.len ? S("Unknown faux deferred response") : S("No more faux responses queued");
    if (!id.len) st=estimate(f,input,opts,&out.message);
    if (!st) st=terminal(&out);
  } else if (deferred) {
    st=save(f,s,input,doc);
    if (!st) { owned=NULL; st=pending(f,s,owner,&out); }
  } else if (s->pending) {
    s->pending--;
    st=pending(f,s,owner,&out);
  } else {
    if (s->input) {
      input=s->input;
      options=str(s->options);
      yyjson_doc_free(doc);
      doc=yyjson_read(options.data,options.len,0);
      if (!doc) { st=PANGU_NOMEM; goto done; }
      opts=yyjson_doc_get_root(doc);
    }
    st=resolve(f,s,owner,input,options,opts,&out);
  }
done:
  drop(owned);
  yyjson_doc_free(doc);
  uv_mutex_lock(&f->lock);
  f->active=0;
  uv_mutex_unlock(&f->lock);
  return st;
}
static pg_status install(pg_scope *scope,const void *config,size_t size) {
  if ((config && size!=sizeof(pg_faux_config)) || (!config && size)) return PG_INVALID;
  faux *f=calloc(1,sizeof(*f));
  if (!f) return PG_NOMEM;
  if (config) f->config=*(const pg_faux_config *)config;
  if (!f->config.count) {
    snprintf(f->api,sizeof(f->api),"faux:%llu",(unsigned long long)uv_hrtime());
    f->fallback=(pg_model_entry){.model={S("faux-1"),S("faux"),str(f->api),S("{}")},
        .name=S("Faux Model"),.context_window=128000,.max_tokens=16384,.images=1};
    f->config.models=&f->fallback;
    f->config.count=1;
  }
  if (!f->config.models) { free(f); return PG_INVALID; }
  for (size_t i=0;i<count(f);i++) {
    const pg_model_entry *e=at(f,i);
    pangu_model_config m=e->model;
    if (!m.provider.data || !m.provider.len || !m.id.data || !m.id.len || !m.api.data || !m.api.len ||
        find(f,m.provider,m.id)!=e) { free(f); return PG_INVALID; }
  }
  if (!f->config.max_tokens) f->config.max_tokens=5;
  if (!f->config.min_tokens) f->config.min_tokens=3;
  if (f->config.min_tokens>f->config.max_tokens) f->config.min_tokens=f->config.max_tokens;
  if (uv_mutex_init(&f->lock)) { free(f); return PG_FAILED; }
  pg_status st=pg_scope_defer(scope,dispose,f);
  if (st) { dispose(f); return st; }
  static const pg_model_service model={request};
  static const pg_model_catalog_service catalog={count,at,find};
  static const pg_faux_service control={queue,state,cancel};
  st=pg_service_register(scope,PG_NAME(PG_FAUX_SERVICE),1,&control,f);
  if (!st) st=pg_service_register(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&catalog,f);
  return st ? st : pg_service_register(scope,PG_NAME(PG_MODEL_SERVICE),1,&model,f);
}
const pg_plugin pg_faux_plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.faux",10},NULL,0,install};
