/* Pi d5b3de22 virtual-models.ts and model-runtime.ts resolveModel.
 * Each scope pins its predecessor. Routing never mutates a shared catalog. */
#include <pangu/services/virtual.h>
#include "chat-internal.h"
#include "extension-internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct layer {
  const pg_lease *base;
  const pg_model_catalog_service *catalog;
  void *ctx;
  size_t index,count;
  int removed;
  pg_model_entry entry;
  pg_virtual_model definition;
} layer;
static const char *levels[]={"off","minimal","low","medium","high","xhigh","max"};
static int same(pangu_slice a,pangu_slice b) {
  return a.data && b.data && a.len==b.len && !memcmp(a.data,b.data,a.len);
}
static int logical(const pg_model_entry *e) {
  return e && same(e->model.api,(pangu_slice){PG_VIRTUAL_MODEL_API,sizeof(PG_VIRTUAL_MODEL_API)-1});
}
static size_t count(void *ctx) { return ((layer *)ctx)->count; }
static const pg_model_catalog_service overlay;
static const pg_model_entry *at(void *ctx,size_t i) {
  layer *l=ctx;
  if (i>=l->count) return NULL;
  for (;;) {
    if (l->removed) {
      if (i>=l->index) ++i;
    } else if (i==l->index) return &l->entry;
    if (l->catalog!=&overlay) return l->catalog->at(l->ctx,i);
    l=l->ctx;
  }
}
static const pg_model_entry *find(void *ctx,pangu_slice provider,pangu_slice id) {
  layer *l=ctx;
  for (;;) {
    if (same(l->entry.model.provider,provider) && same(l->entry.model.id,id))
      return l->removed ? NULL : &l->entry;
    if (l->catalog!=&overlay) return l->catalog->find(l->ctx,provider,id);
    l=l->ctx;
  }
}
static const pg_model_catalog_service overlay={count,at,find};
static const pg_model_entry *physical(layer *l,pangu_slice provider,pangu_slice id) {
  if (!provider.len || !id.len || !provider.data || !id.data) return NULL;
  const pg_model_entry *e=find(l,provider,id);
  return logical(e) ? NULL : e;
}
static pangu_status clamp(const pg_model_entry *e,pangu_thinking_level *level) {
  if ((unsigned)*level>PANGU_THINKING_MAX) return PANGU_INVALID;
  if (!e->reasoning) { *level=PANGU_THINKING_OFF; return PANGU_OK; }
  pangu_slice meta=e->model.metadata_json;
  yyjson_doc *d=meta.len ? yyjson_read(meta.data,meta.len,0) : NULL;
  if (meta.len && !d) return PANGU_MODEL_ERROR;
  yyjson_val *map=yyjson_obj_get(yyjson_doc_get_root(d),"thinkingLevelMap");
  unsigned best=0;
  for (unsigned i=0; i<=PANGU_THINKING_MAX; ++i) {
    yyjson_val *v=yyjson_obj_get(map,levels[i]);
    if (yyjson_is_null(v) || (i>PANGU_THINKING_HIGH && !v)) continue;
    best=i;
    if (i>=(unsigned)*level) break;
  }
  *level=(pangu_thinking_level)best;
  yyjson_doc_free(d);
  return PANGU_OK;
}
static pangu_status resolve(void *ctx,const pg_route_request *q,pg_route_result *out) {
  layer *top=ctx,*l=top;
  if (!q || !q->owner || !q->messages || !out) return PANGU_INVALID;
  if (pangu_core_is_cancelled(q->owner)) return PANGU_CANCELLED;
  const pg_model_entry *selected=find(top,q->selection.provider,q->selection.id);
  if (!logical(selected)) {
    if (same(q->selection.api,(pangu_slice){PG_VIRTUAL_MODEL_API,sizeof(PG_VIRTUAL_MODEL_API)-1}))
      return PANGU_MODEL_ERROR;
    return PANGU_OK;
  }
  while (selected!=&l->entry) {
    if (l->catalog!=&overlay) return PANGU_MODEL_ERROR;
    l=l->ctx;
  }
  pg_virtual_request request={.request=*q,.selected=selected,.catalog=&overlay,.catalog_ctx=top};
  request.request.selection=selected->model;
  for (size_t i=pangu_core_message_count(q->messages); i; --i) {
    const pangu_message *m=pangu_core_message_at(q->messages,i-1);
    if (m->role!=PANGU_ASSISTANT || m->stop_reason==PANGU_ERROR || m->stop_reason==PANGU_ABORTED) continue;
    request.previous=physical(top,m->provider,m->model);
    if (request.previous) request.previous_response=m;
    break;
  }
  if (q->failed) request.failed=physical(top,q->failed->provider,q->failed->model);
  if (!request.failed) request.request.failed=NULL;
  if (q->reason==PG_ROUTE_DIRECT) request.request.state_json=(pangu_slice){0};
  pg_route_result result={.thinking=q->thinking};
  const pg_virtual_model *def=&l->definition;
  pangu_status st=def->route(def->ctx,&request,&result);
  if (st) return st;
  if (pangu_core_is_cancelled(q->owner)) return PANGU_CANCELLED;
  const pg_model_entry *target=physical(top,result.model.provider,result.model.id);
  if (!target) return PANGU_MODEL_ERROR;
  if (q->reason==PG_ROUTE_DIRECT) result.state_json=(pangu_slice){0};
  if (result.state_json.len) {
    yyjson_doc *state=yyjson_read(result.state_json.data,result.state_json.len,0);
    if (!state) return PANGU_INVALID;
    yyjson_doc_free(state);
  }
  st=clamp(target,&result.thinking);
  if (st) return st;
  while (l->catalog==&overlay) l=l->ctx;
  st=def->check_auth ? def->check_auth(def->ctx,q->owner,target) : pg_catalog_auth(l->base,q->owner,target);
  if (st) return st;
  if (pangu_core_is_cancelled(q->owner)) return PANGU_CANCELLED;
  result.model=target->model;
  *out=result;
  return PANGU_OK;
}
static int valid(pangu_slice s) {
  if (!s.len || !s.data || s.len==SIZE_MAX || memchr(s.data,0,s.len)) return 0;
  for (size_t i=0; i<s.len; ++i) if (!strchr(" \r\n\t",s.data[i])) return 1;
  return 0;
}
static pangu_slice clone(pangu_slice s) {
  char *p=malloc(s.len+1);
  if (p) { memcpy(p,s.data,s.len); p[s.len]=0; }
  return (pangu_slice){p,s.len};
}
static void cleanup(void *ctx) {
  layer *l=ctx;
  free((void *)l->entry.model.provider.data);
  free((void *)l->entry.model.id.data);
  free((void *)l->entry.name.data);
  free((void *)l->entry.model.metadata_json.data);
  free(l);
}
static int metadata(layer *l,unsigned mask) {
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return 0;
  yyjson_mut_val *root=yyjson_mut_obj(d),*map=yyjson_mut_obj_add_obj(d,root,"thinkingLevelMap");
  yyjson_mut_val *cost=yyjson_mut_obj_add_obj(d,root,"cost"),*input=yyjson_mut_obj_add_arr(d,root,"input");
  yyjson_mut_doc_set_root(d,root);
  int ok=map && cost && input && yyjson_mut_arr_add_str(d,input,"text") &&
      (!l->entry.images || yyjson_mut_arr_add_str(d,input,"image")) &&
      yyjson_mut_obj_add_uint(d,root,"contextWindow",l->entry.context_window) &&
      yyjson_mut_obj_add_uint(d,root,"maxTokens",l->entry.max_tokens);
  const char *fields[]={"input","output","cacheRead","cacheWrite"};
  for (size_t i=0; ok && i<4; ++i) ok=yyjson_mut_obj_add_uint(d,cost,fields[i],0);
  for (unsigned i=0; ok && i<=PANGU_THINKING_MAX; ++i)
    ok=mask&(1u<<i) ? yyjson_mut_obj_add_str(d,map,levels[i],levels[i]) : yyjson_mut_obj_add_null(d,map,levels[i]);
  pangu_slice *json=&l->entry.model.metadata_json;
  if (ok) json->data=yyjson_mut_write(d,0,&json->len);
  yyjson_mut_doc_free(d);
  return json->data!=NULL;
}
static pg_status change(pg_scope *scope,const void *cfg,size_t len,int remove) {
  const pg_virtual_model *def=cfg;
  if (!def || len!=sizeof(*def) || (!remove && !def->route) || !valid(def->id) || !valid(def->provider) ||
      (!remove && !valid(def->name)) || def->thinking_levels>>7) return PG_INVALID;
  const pg_lease *base=pg_scope_dependency(scope,0);
  const pg_model_catalog_service *cat=pg_lease_table(base);
  void *ctx=pg_lease_context(base);
  const pg_model_entry *old=cat->find(ctx,def->provider,def->id);
  if (remove && !logical(old)) return PG_NOT_FOUND;
  if (old && !logical(old)) return PG_INVALID;
  layer *l=calloc(1,sizeof(*l));
  if (!l) return PG_NOMEM;
  l->base=base; l->catalog=cat; l->ctx=ctx;
  l->count=l->index=cat->count(ctx);
  if (old) {
    for (size_t i=0; i<l->count; ++i) if (cat->at(ctx,i)==old) { l->index=i; break; }
    if (l->index==l->count) { free(l); return PG_ABI; }
  } else ++l->count;
  l->removed=remove;
  if (remove) --l->count;
  l->definition=*def;
  unsigned mask=def->thinking_levels ? def->thinking_levels : 1;
  l->entry=(pg_model_entry){.model={.provider=clone(def->provider),.id=clone(def->id),
      .api={PG_VIRTUAL_MODEL_API,sizeof(PG_VIRTUAL_MODEL_API)-1}},.name=remove ? (pangu_slice){0} : clone(def->name),
      .images=!def->text_only,.reasoning=(mask&~1u)!=0,.max_tokens=def->max_tokens,.context_window=def->context_window};
  l->definition.provider=l->entry.model.provider;
  l->definition.id=l->entry.model.id;
  l->definition.name=l->entry.name;
  if (!l->entry.model.provider.data || !l->entry.model.id.data || (!remove && (!l->entry.name.data || !metadata(l,mask)))) {
    cleanup(l); return PG_NOMEM;
  }
  pg_status st=pg_scope_defer(scope,cleanup,l);
  if (st) { cleanup(l); return st; }
  static const pg_model_router router={sizeof(router),resolve};
  st=pg_service_register(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&overlay,l);
  return st ? st : pg_service_register(scope,PG_NAME(PG_MODEL_ROUTER_SERVICE),PG_MODEL_ROUTER_ABI,&router,l);
}
static pg_status install(pg_scope *scope,const void *cfg,size_t len) {
  return change(scope,cfg,len,0);
}
static pg_status withdraw(pg_scope *scope,const void *cfg,size_t len) {
  return change(scope,cfg,len,1);
}
static const pg_dependency needs[]={{{PG_MODEL_CATALOG_SERVICE,sizeof(PG_MODEL_CATALOG_SERVICE)-1},1}};
const pg_plugin pg_virtual_model_plugin={
    PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.model.virtual",19},needs,1,install};

static pg_status publish(pg_scope *owner,const pg_plugin *plugin,const pg_virtual_model *model) {
  pg_scope *child=NULL;
  pg_status st=pg_plugin_install(owner,plugin,model,sizeof(*model),&child);
  if (!st) pg_export_child(child);
  return st;
}
static pg_status register_model(pg_scope *owner,const pg_virtual_model *model) {
  return publish(owner,&pg_virtual_model_plugin,model);
}
static pg_status remove_model(pg_scope *owner,pangu_slice provider,pangu_slice id) {
  static const pg_plugin removal={
      PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.model.withdraw",20},needs,1,withdraw};
  if (!valid(provider) || !valid(id)) return PG_INVALID;
  /* Missing IDs must not allocate a retained child scope. Administration
   * is serialized, so the catalog cannot change between lookup and apply. */
  pg_lease *models=NULL;
  pg_status st=pg_service_acquire(owner,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&models);
  if (st) return st;
  const pg_model_catalog_service *api=pg_lease_table(models);
  int exists=logical(api->find(pg_lease_context(models),provider,id));
  pg_lease_release(models);
  if (!exists) return PG_OK;
  pg_virtual_model key={.provider=provider,.id=id};
  return publish(owner,&removal,&key);
}
pg_status pg_virtual_registry_install(pg_scope *scope) {
  static const pg_virtual_registry_service registry={register_model,remove_model};
  return pg_service_register(scope,PG_NAME(PG_VIRTUAL_REGISTRY_SERVICE),1,&registry,NULL);
}
