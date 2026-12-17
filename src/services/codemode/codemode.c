/* Pi d5b3de22 codemode/runtime/{inline,execution}, Durable codemode and tool-search.
 * One QuickJS runtime per script, without libc, filesystem or module loaders. */
#include <pangu/services/codemode.h>
#include <pangu/services/schema.h>
#include <quickjs.h>
#include <yyjson.h>
#include <uv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
static const unsigned char runtime_js[]={
#include "runtime.inc"
};
typedef struct {
  pg_tools_service api;
  pangu_tool tools[2];
  pg_codemode_config cfg;
  char *store;
  int busy;
} plugin;
typedef struct {
  plugin *service;
  pangu_core *owner;
  uint64_t began,deadline;
  pangu_status status;
  int timeout,started;
} execution;

static int same(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static int callable(pangu_slice name) {
  return !same(name,SL("codemode")) && !same(name,SL("tool_search"));
}
static pangu_slice str(yyjson_val *v) {
  return (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)};
}
#define MODEL_PREFIX "pangu.codemode.models."
static char *model_list(const pg_codemode_models *m,int available) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  yyjson_mut_val *list=yyjson_mut_arr(doc);
  yyjson_mut_doc_set_root(doc,list);
  int ok=list!=NULL;
  size_t chat=m->chat ? m->chat->count(m->chat_ctx) : 0;
  size_t other=m->inference ? m->inference->count(m->inference_ctx) : 0;
  for (size_t i=0;ok && i<chat+other;i++) {
    const pg_model_entry *c=i<chat ? m->chat->at(m->chat_ctx,i) : NULL;
    const pg_inference_entry *e=i>=chat ? m->inference->at(m->inference_ctx,i-chat) : NULL;
    if (!c && !e) continue;
    const pangu_model_config *v=c ? &c->model : &e->model;
    if (available && (!m->available || !m->available(m->ctx,v))) continue;
    yyjson_doc *src=v->metadata_json.len ? yyjson_read(v->metadata_json.data,v->metadata_json.len,0) : NULL;
    yyjson_val *root=yyjson_doc_get_root(src);
    yyjson_mut_val *o=yyjson_is_obj(root) ? yyjson_val_mut_copy(doc,root) : yyjson_mut_obj(doc);
    if (o) {
      const char *omit[]={"headers","apiKey","provider","id","type"};
      for (size_t k=0;k<sizeof(omit)/sizeof(*omit);k++) yyjson_mut_obj_remove_key(o,omit[k]);
    }
    ok=o && (!v->metadata_json.len || src) && yyjson_mut_arr_append(list,o) &&
       yyjson_mut_obj_add_strn(doc,o,"provider",v->provider.data,v->provider.len) &&
       yyjson_mut_obj_add_strn(doc,o,"id",v->id.data,v->id.len) &&
       yyjson_mut_obj_add_str(doc,o,"type",c ? "chat" : e->kind==PG_CLASSIFIER ? "classifier" : "image");
    yyjson_doc_free(src);
  }
  char *result=ok ? yyjson_mut_write(doc,0,NULL) : NULL;
  yyjson_mut_doc_free(doc);
  return result;
}
typedef struct { const pg_codemode_models *models; pangu_core *owner; } model_run;
static pangu_status poll_model(void *ctx) {
  model_run *r=ctx;
  if (r->owner && pangu_core_is_cancelled(r->owner)) return PANGU_CANCELLED;
  return r->models->poll ? r->models->poll(r->models->ctx,r->owner) : PANGU_OK;
}
static pangu_status infer(void *ctx,pangu_core *owner,const pangu_content *call,pangu_tool_sink sink,void *out) {
  const pg_codemode_models *models=ctx;
  yyjson_doc *d=yyjson_read(call->data.data,call->data.len,0);
  if (!d) return PANGU_INVALID;
  yyjson_val *args=yyjson_doc_get_root(d),*model=yyjson_obj_get(args,"model");
  size_t len=0;
  char *json=yyjson_val_write(yyjson_obj_get(args,"context"),0,&len);
  model_run r={models,owner};
  pg_inference_request q={.kind=same(call->name,SL(MODEL_PREFIX "classify")) ? PG_CLASSIFIER : PG_IMAGE_GENERATION,
      .provider=str(yyjson_obj_get(model,"provider")),.id=str(yyjson_obj_get(model,"id")),
      .context_json={json,len},.ctx=&r,.poll=poll_model};
  pangu_slice result={0};
  pangu_status st=json ? poll_model(&r) : PANGU_NOMEM;
  if (!st) st=models->inference->run(models->inference_ctx,&q,&result);
  if (st==PANGU_OK || st==PANGU_MODEL_ERROR || st==PANGU_INVALID) {
    pangu_content text={.kind=PANGU_TEXT,.data=st ? SL("Model request failed") : SL("Model request done")};
    pangu_message msg={.role=PANGU_TOOL_RESULT,.structured_json=result,.is_error=!!st,.content=&text,.content_count=1};
    st=sink(out,&msg,1);
  }
  if (result.data) models->inference->release(result);
  free(json);
  yyjson_doc_free(d);
  return st;
}
pangu_status pg_codemode_model_tools(const pg_codemode_models *models,pangu_tool out[2]) {
  if (!models || !models->inference || !out) return PANGU_INVALID;
  for (int i=0;i<2;i++) out[i]=(pangu_tool){
      .name=i ? SL(MODEL_PREFIX "generateImages") : SL(MODEL_PREFIX "classify"),
      .description=SL("Internal Code Mode inference"),
      .schema_json=SL("{\"type\":\"object\",\"properties\":{\"model\":{\"type\":\"object\"},\"context\":{\"type\":\"object\"}},\"required\":[\"model\",\"context\"]}"),
      .execute=infer,.ctx=(void *)models,.validate=pg_schema_validate};
  return PANGU_OK;
}
static char *catalog(const pg_codemode_config *cfg) {
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return NULL;
  yyjson_mut_val *list=yyjson_mut_arr(d);
  yyjson_mut_doc_set_root(d,list);
  int ok=list!=NULL;
  for (size_t i=0;ok && i<cfg->loop->tool_count;++i) {
    const pangu_tool *t=cfg->loop->tools+i;
    if (!callable(t->name) || (t->name.len>=sizeof(MODEL_PREFIX)-1 &&
        !memcmp(t->name.data,MODEL_PREFIX,sizeof(MODEL_PREFIX)-1))) continue;
    yyjson_mut_val *o=yyjson_mut_arr_add_obj(d,list);
    ok=o && yyjson_mut_obj_add_strn(d,o,"name",t->name.data,t->name.len) &&
       yyjson_mut_obj_add_strn(d,o,"description",t->description.data ? t->description.data : "",t->description.len) &&
       yyjson_mut_obj_add_bool(d,o,"deferred",cfg->deferred && cfg->deferred(cfg->ctx,t->name));
    if (ok && t->name.len>5 && !memcmp(t->name.data,"mcp__",5)) {
      for (size_t j=5;j+1<t->name.len;++j)
        if (t->name.data[j]=='_' && t->name.data[j+1]=='_') {
          ok=yyjson_mut_obj_add_strn(d,o,"namespace",t->name.data+5,j-5);
          break;
        }
    }
    if (ok && t->schema_json.len) {
      yyjson_doc *schema=yyjson_read(t->schema_json.data,t->schema_json.len,0);
      ok=schema && yyjson_mut_obj_add_val(d,o,"parameters",yyjson_val_mut_copy(d,yyjson_doc_get_root(schema)));
      yyjson_doc_free(schema);
    }
  }
  char *json=ok ? yyjson_mut_write(d,0,NULL) : NULL;
  yyjson_mut_doc_free(d);
  return json;
}
static int interrupted(JSRuntime *rt,void *ctx) {
  (void)rt;
  execution *x=ctx;
  const pg_codemode_config *cfg=&x->service->cfg;
  if (!x->status && cfg->poll) x->status=cfg->poll(cfg->ctx,x->owner);
  if (x->owner && x->status==PANGU_CANCELLED) pangu_core_cancel(x->owner);
  if (x->owner && pangu_core_is_cancelled(x->owner)) x->status=PANGU_CANCELLED;
  if (uv_hrtime()>=x->deadline) x->timeout=1;
  return x->timeout || x->status;
}
static pangu_status collect(void *ctx,const pangu_message *m,int final) {
  char **out=ctx;
  if (!final) return PANGU_OK;
  if (!m || m->role!=PANGU_TOOL_RESULT || *out) return PANGU_INVALID;
  size_t len=0;
  for (size_t i=0;i<m->content_count;++i) {
    if (m->content[i].kind!=PANGU_TEXT) continue;
    if (m->content[i].data.len>=SIZE_MAX-len-1) return PANGU_NOMEM;
    len+=m->content[i].data.len+1;
  }
  char *text=malloc(len+1);
  if (!text) return PANGU_NOMEM;
  size_t pos=0;
  for (size_t i=0;i<m->content_count;++i) {
    const pangu_content *part=m->content+i;
    if (part->kind!=PANGU_TEXT) continue;
    if (pos) text[pos++]='\n';
    if (part->data.len) memcpy(text+pos,part->data.data,part->data.len);
    pos+=part->data.len;
  }
  text[pos]=0;
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  yyjson_mut_val *o=d ? yyjson_mut_obj(d) : NULL;
  if (o) yyjson_mut_doc_set_root(d,o);
  int ok=o && yyjson_mut_obj_add_bool(d,o,"error",m->is_error && !m->structured_json.len) &&
         yyjson_mut_obj_add_strn(d,o,"text",text,pos);
  if (ok && m->structured_json.len) {
    yyjson_doc *v=yyjson_read(m->structured_json.data,m->structured_json.len,0);
    ok=v && yyjson_mut_obj_add_val(d,o,"structured",yyjson_val_mut_copy(d,yyjson_doc_get_root(v)));
    yyjson_doc_free(v);
  }
  if (ok) *out=yyjson_mut_write(d,0,NULL);
  yyjson_mut_doc_free(d);
  free(text);
  return *out ? PANGU_OK : PANGU_NOMEM;
}
static pangu_status dispatch(execution *x,int id,pangu_slice name,pangu_slice args,char **result) {
  const pg_codemode_config *cfg=&x->service->cfg;
  if (!callable(name)) return PANGU_INVALID;
  size_t i=0;
  while (i<cfg->loop->tool_count && !same(name,cfg->loop->tools[i].name)) ++i;
  if (i==cfg->loop->tool_count) return PANGU_INVALID;
  char key[32];
  int n=snprintf(key,sizeof(key),"c%d",id);
  pangu_content call={.kind=PANGU_TOOL_CALL,.name=name,.data=args,.id={key,(size_t)n}};
  if (cfg->nested_start) {
    x->started=1;
    return cfg->nested_start(cfg->ctx,call.id,&call);
  }
  if (cfg->nested) return cfg->nested(cfg->ctx,x->owner,call.id,&call,collect,result);
  pangu_message assistant={.role=PANGU_ASSISTANT,.content=&call,.content_count=1,.stop_reason=PANGU_TOOL_USE};
  pangu_tool_outcome outcome={0};
  pangu_status st=pangu_core_call_tool(x->owner,&assistant,&call,cfg->loop,NULL,NULL,&outcome);
  if (!st) {
    st=collect(result,pangu_core_message_at(outcome.result,0),1);
    pangu_core_destroy(outcome.result);
  }
  return st;
}
static JSValue native(JSContext *js,JSValueConst self,int argc,JSValueConst *argv) {
  (void)self;
  execution *x=JS_GetContextOpaque(js);
  int32_t id;
  if (argc!=3 || JS_ToInt32(js,&id,argv[0]) || interrupted(NULL,x))
    return JS_ThrowInternalError(js,"Interrupted");
  const pg_codemode_config *callbacks=&x->service->cfg;
  if (id==-5) return JS_NewBool(js,callbacks->nested_start!=NULL);
  if (id==-6 && callbacks->nested_next) {
    pangu_slice key={0};
    const pangu_message *msg=NULL;
    pangu_status st=callbacks->nested_next(callbacks->ctx,&key,&msg);
    if (st==PANGU_BUSY) return JS_UNDEFINED;
    char *json=NULL;
    if (!st && (!key.len || !key.data)) st=PANGU_INVALID;
    if (!st) st=collect(&json,msg,1);
    if (st) {
      x->status=st;
      free(json);
      return JS_ThrowInternalError(js,"Nested completion failed");
    }
    JSValue pair=JS_NewArray(js);
    if (JS_IsException(pair) ||
        JS_SetPropertyUint32(js,pair,0,JS_NewStringLen(js,key.data,key.len))<0 ||
        JS_SetPropertyUint32(js,pair,1,JS_NewString(js,json))<0) {
      JS_FreeValue(js,pair);
      pair=JS_EXCEPTION;
    }
    free(json);
    return pair;
  }
  if (id==-4) {
    uint32_t seed;
    if (uv_random(NULL,NULL,&seed,sizeof(seed),0,NULL))
      return JS_ThrowInternalError(js,"Could not seed Code Mode");
    return JS_NewUint32(js,seed);
  }
  if (id==-3) {
    const pg_codemode_config *cfg=&x->service->cfg;
    if (!cfg->read_replay) return JS_UNDEFINED;
    if (JS_IsUndefined(argv[2])) {
      pangu_slice journal={0};
      x->status=cfg->read_replay(cfg->ctx,&journal);
      if (!x->status && journal.len && !journal.data) x->status=PANGU_INVALID;
      if (!x->status) return JS_NewStringLen(js,journal.len ? journal.data : "",journal.len);
    } else {
      size_t len=0;
      const char *json=JS_ToCStringLen(js,&len,argv[2]);
      x->status=json ? cfg->write_replay(cfg->ctx,(pangu_slice){json,len}) : PANGU_NOMEM;
      JS_FreeCString(js,json);
      if (!x->status) return JS_TRUE;
    }
    return JS_ThrowInternalError(js,"Replay journal unavailable");
  }
  if (id==-2) {
    const pg_codemode_models *models=x->service->cfg.models;
    if (!models) return JS_UNDEFINED;
    if (JS_IsUndefined(argv[2])) return JS_TRUE;
    char *list=model_list(models,JS_ToBool(js,argv[2]));
    if (!list) return JS_ThrowOutOfMemory(js);
    JSValue value=JS_NewString(js,list);
    free(list);
    return value;
  }
  if (id==-1) {
    const pg_codemode_config *cfg=&x->service->cfg;
    if (!cfg->write_output) return JS_UNDEFINED;
    size_t nl=0,len=0;
    const char *name=JS_ToCStringLen(js,&nl,argv[1]);
    if (!name) return JS_EXCEPTION;
    int text=JS_IsString(argv[2]);
    const char *bytes=text ? JS_ToCStringLen(js,&len,argv[2]) :
                           (const char *)JS_GetArrayBuffer(js,&len,argv[2]);
    pangu_slice path={0};
    if (bytes && nl && nl<64 && strspn(name,"abcdefghijklmnopqrstuvwxyz0123456789-.")==nl &&
        name[0]!='.')
      path=cfg->write_output(cfg->ctx,(pangu_slice){name,nl},(pangu_slice){bytes,len});
    JS_FreeCString(js,name);
    if (text) JS_FreeCString(js,bytes);
    if (!bytes) return JS_EXCEPTION;
    JSValue result=JS_NewStringLen(js,path.data ? path.data : "",path.data ? path.len : 0);
    if (interrupted(NULL,x)) {
      JS_FreeValue(js,result);
      return JS_ThrowInternalError(js,"Output interrupted");
    }
    return result;
  }
  if (!id) {
    int32_t ms=0;
    if (JS_ToInt32(js,&ms,argv[2])) return JS_EXCEPTION;
    uint64_t deadline=x->began+(uint64_t)ms*1000000;
    if (ms>0 && deadline<x->deadline) x->deadline=deadline;
    return JS_UNDEFINED;
  }
  size_t nl=0,al=0;
  const char *name=JS_ToCStringLen(js,&nl,argv[1]),*args=JS_ToCStringLen(js,&al,argv[2]);
  char *result=NULL;
  x->status=name && args ? dispatch(x,id,(pangu_slice){name,nl},(pangu_slice){args,al},&result) : PANGU_NOMEM;
  JS_FreeCString(js,name);
  JS_FreeCString(js,args);
  if (callbacks->nested_start && !x->status) return JS_UNDEFINED;
  if (!result && !x->status) x->status=PANGU_INVALID;
  JSValue reply=interrupted(NULL,x) ? JS_ThrowInternalError(js,"Nested call interrupted") : JS_NewString(js,result);
  free(result);
  return reply;
}
static pangu_status failure(pangu_tool_sink sink,void *out,const char *text) {
  pangu_content block={.kind=PANGU_TEXT,.data={text,strlen(text)}};
  pangu_message m={.role=PANGU_TOOL_RESULT,.content=&block,.content_count=1,.is_error=1};
  return sink(out,&m,1);
}
static pangu_status deliver(execution *x,yyjson_val *root,int search,pangu_tool_sink sink,void *out) {
  plugin *s=x->service;
  yyjson_val *content=yyjson_obj_get(root,"content"),*v,*details=yyjson_obj_get(root,"details");
  yyjson_val *nested=yyjson_obj_get(root,"nested"),*store=yyjson_obj_get(root,"store");
  size_t count=yyjson_arr_size(content),i,n,dl=0,nl=0;
  if (!count) return failure(sink,out,"Invalid Code Mode result");
  pangu_content *blocks=calloc(count,sizeof(*blocks));
  if (!blocks) return PANGU_NOMEM;
  yyjson_arr_foreach(content,i,n,v) {
    int image=yyjson_equals_str(yyjson_obj_get(v,"type"),"image");
    blocks[i].kind=image ? PANGU_IMAGE : PANGU_TEXT;
    blocks[i].data=str(yyjson_obj_get(v,image ? "data" : "text"));
    if (image) blocks[i].mime_type=str(yyjson_obj_get(v,"mimeType"));
  }
  int error=!yyjson_get_bool(yyjson_obj_get(root,"ok"));
  char *d=details ? yyjson_val_write(details,0,&dl) : NULL;
  char *nc=nested ? yyjson_val_write(nested,0,&nl) : NULL;
  char *next=store && !error ? yyjson_val_write(store,0,NULL) : NULL;
  pangu_status st=(details && !d) || (nested && !nc) || (store && !error && !next) ? PANGU_NOMEM : PANGU_OK;
  if (!st && search && !error) {
    yyjson_val *loaded=yyjson_obj_get(details,"loaded");
    size_t size=yyjson_arr_size(loaded);
    if (size) {
      pangu_slice *names=calloc(size,sizeof(*names));
      if (!names) st=PANGU_NOMEM;
      else {
        yyjson_arr_foreach(loaded,i,n,v) names[i]=str(v);
        st=s->cfg.activate(s->cfg.ctx,x->owner,names,size);
        free(names);
      }
    }
  }
  pangu_message m={.role=PANGU_TOOL_RESULT,.content=blocks,.content_count=count,
                   .details_json={d,dl},.nested_calls_json={nc,nl},.is_error=error};
  if (!st && next && s->cfg.stage_store)
    st=s->cfg.stage_store(s->cfg.ctx,(pangu_slice){next,strlen(next)});
  if (!st) st=sink(out,&m,1);
  if (!st && next && !s->cfg.stage_store) { free(s->store); s->store=next; next=NULL; }
  free(next);
  free(d);
  free(nc);
  free(blocks);
  return st;
}
static pangu_status execute(void *ctx,pangu_core *owner,const pangu_content *call,pangu_tool_sink sink,void *out) {
  plugin *s=ctx;
  if ((!owner && !s->cfg.nested && !s->cfg.nested_start) || !call || !sink) return PANGU_INVALID;
  if (s->busy) return PANGU_BUSY;
  s->busy=1;
  execution x={.service=s,.owner=owner,.began=uv_hrtime()};
  x.deadline=x.began+(s->cfg.timeout_ms ? s->cfg.timeout_ms : 30000ULL)*1000000ULL;
  int search=same(call->name,SL("tool_search"));
  pangu_status st=PANGU_NOMEM;
  pangu_slice snapshot=s->store ? (pangu_slice){s->store,strlen(s->store)} : SL("{}");
  if (!search && s->cfg.read_store) {
    pangu_status read=s->cfg.read_store(s->cfg.ctx,&snapshot);
    if (read || !snapshot.data || !snapshot.len) {
      s->busy=0;
      return read ? read : PANGU_INVALID;
    }
  }
  char *tools=catalog(&s->cfg);
  JSRuntime *rt=tools ? JS_NewRuntime() : NULL;
  if (!rt) goto done;
  JS_SetMemoryLimit(rt,s->cfg.memory_bytes ? s->cfg.memory_bytes : 64u*1024*1024);
  JS_SetMaxStackSize(rt,512*1024);
  JS_SetInterruptHandler(rt,interrupted,&x);
  JSContext *js=JS_NewContext(rt);
  if (!js) goto done;
  JS_SetContextOpaque(js,&x);
  JSValue factory=JS_Eval(js,(const char *)runtime_js,sizeof(runtime_js)-1,"pangu-codemode.js",JS_EVAL_TYPE_GLOBAL);
  JSValue step=JS_UNDEFINED,result=JS_UNDEFINED;
  if (!JS_IsException(factory)) {
    JSValue args[]={JS_NewCFunction(js,native,"dispatch",3),JS_NewStringLen(js,call->data.data,call->data.len),
                    JS_NewString(js,tools),JS_NewStringLen(js,snapshot.data,snapshot.len),JS_NewBool(js,search)};
    int valid=1;
    for (size_t i=0;i<5;++i) if (JS_IsException(args[i])) valid=0;
    if (valid) step=JS_Call(js,factory,JS_UNDEFINED,5,args);
    for (size_t i=0;i<5;++i) JS_FreeValue(js,args[i]);
  }
  if (JS_IsFunction(js,step)) {
    while (!interrupted(rt,&x)) {
      JSContext *job=NULL;
      int rc=JS_ExecutePendingJob(rt,&job);
      if (rc<0) break;
      if (rc) continue;
      result=JS_Call(js,step,JS_UNDEFINED,0,NULL);
      if (JS_IsBool(result)) continue;
      if (!JS_IsUndefined(result) || !JS_IsJobPending(rt)) break;
    }
  }
  if (x.started) {
    pangu_status released=s->cfg.nested_release(s->cfg.ctx);
    if (!x.status) x.status=released;
  }
  if (x.status) st=x.status;
  else if (x.timeout) st=failure(sink,out,"Script timed out");
  else if (JS_IsString(result)) {
    size_t len=0;
    const char *json=JS_ToCStringLen(js,&len,result);
    yyjson_doc *doc=json ? yyjson_read(json,len,0) : NULL;
    JS_FreeCString(js,json);
    if (doc) st=deliver(&x,yyjson_doc_get_root(doc),search,sink,out);
    yyjson_doc_free(doc);
  } else {
    JSValue error=JS_GetException(js);
    const char *msg=JS_ToCString(js,error);
    st=failure(sink,out,msg ? msg : "Code Mode execution failed");
    JS_FreeCString(js,msg);
    JS_FreeValue(js,error);
  }
  JS_FreeValue(js,result);
  JS_FreeValue(js,step);
  JS_FreeValue(js,factory);
  JS_FreeContext(js);
done:
  if (rt) JS_FreeRuntime(rt);
  free(tools);
  s->busy=0;
  return st;
}
static void destroy(void *ctx) {
  plugin *s=ctx;
  free(s->store);
  free(s);
}
static pg_status install(pg_scope *scope,const void *config,size_t len) {
  pg_codemode_config copy={0};
  if (!config || (len!=sizeof(copy) && len!=offsetof(pg_codemode_config,nested_start) &&
                  len!=offsetof(pg_codemode_config,read_replay) &&
                  len!=offsetof(pg_codemode_config,models) &&
                  len!=offsetof(pg_codemode_config,write_output) &&
                  len!=offsetof(pg_codemode_config,read_store)))
    return PG_INVALID;
  memcpy(&copy,config,len);
  const pg_codemode_config *cfg=&copy;
  if (!!cfg->nested_start!=!!cfg->nested_next || !!cfg->nested_start!=!!cfg->nested_release ||
      (cfg->nested && cfg->nested_start) || !!cfg->read_replay!=!!cfg->write_replay ||
      !!cfg->read_store!=!!cfg->stage_store || !cfg->loop || (!cfg->loop->tools && cfg->loop->tool_count) ||
      !!cfg->deferred!=!!cfg->activate) return PG_INVALID;
  plugin *s=calloc(1,sizeof(*s));
  if (!s) return PG_NOMEM;
  s->cfg=*cfg;
  s->tools[0]=(pangu_tool){.name=SL("codemode"),
    .description=SL("Run JavaScript. Await tools.<name>(args), use searchTools(query), describeTool(name), text(value), image(value), store(key,value) and load(key)."),
    .schema_json=SL("{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"}},\"required\":[\"code\"]}"),
    .validate=pg_schema_validate,.ctx=s,.execute=execute,.execution_mode=PANGU_TOOLS_SEQUENTIAL};
  s->tools[1]=(pangu_tool){.name=SL("tool_search"),
    .description=SL("Search deferred tool metadata with BM25 and expose matching tools for the next model call. Use tool_search for MCP tool discovery."),
    .schema_json=SL("{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"limit\":{\"type\":\"number\"}},\"required\":[\"query\"]}"),
    .validate=pg_schema_validate,.ctx=s,.execute=execute,.execution_mode=PANGU_TOOLS_SEQUENTIAL};
  s->api=(pg_tools_service){s->tools,cfg->activate ? 2 : 1};
  pg_status st=pg_scope_defer(scope,destroy,s);
  if (st) { destroy(s); return st; }
  return pg_service_register(scope,PG_NAME(PG_CODEMODE_TOOLS),1,&s->api,s);
}
const pg_plugin pg_codemode_plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.codemode",14},NULL,0,install};
