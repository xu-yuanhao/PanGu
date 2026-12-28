/* Pi d5b3de22 provider-composer.ts, model-registry.ts and models.ts.
 * One immutable catalog per scope. All unmodified entries are shared across
 * hosts. Authentication and URLs stay outside public model metadata. */
#include "chat-internal.h"
#include "anthropic-federation.h"
#include "login-transport.h"
#include "radius-internal.h"
#include <stdatomic.h>
#include <stdio.h>
#include <uv.h>
#include "inference-internal.h"
#include "classifier-key.h"
#include "bedrock-profile.h"
#ifdef PG_BEDROCK_ROLE
#include "bedrock-role.h"
#endif
#include <pangu/services/availability.h>
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  pg_model_entry entry;
  pangu_slice base, key;
} route;
typedef struct {
  uint32_t id,name,metadata,window,limit;
  unsigned char images,reasoning;
} packed_route;
#define REF(i) offsetof(struct model_strings,s##i)
#include "builtin-models.inc"
_Static_assert(sizeof(strings) <= UINT32_MAX, "catalog offset overflow");
#define BUILTIN_COUNT (sizeof(packed)/sizeof(*packed))

static pangu_slice field(uint32_t offset) {
  const char *s=(const char *)&strings+offset;
  return (pangu_slice){s,strlen(s)};
}

/* Stable borrowed addresses across hosts. Only materialize entries that
 * escape the index. No allocation or external call under the publication lock. */
static const route *builtin_at(size_t i) {
  static route entries[BUILTIN_COUNT];
  static atomic_flag lock=ATOMIC_FLAG_INIT;
  static atomic_bool ready[BUILTIN_COUNT];
  if (!atomic_load_explicit(&ready[i],memory_order_acquire)) {
    const packed_route *p=&packed[i];
    size_t k=endpoint_index[i];
    route value={{{field(p->id),field(endpoints[k].provider),field(endpoints[k].api),field(p->metadata)},
                  field(p->name),p->window,p->limit,p->images,p->reasoning},
                 field(endpoints[k].base),field(endpoints[k].key)};
    while (atomic_flag_test_and_set_explicit(&lock,memory_order_acquire)) {}
    if (!atomic_load_explicit(&ready[i],memory_order_relaxed)) {
      entries[i]=value;
      atomic_store_explicit(&ready[i],1,memory_order_release);
    }
    atomic_flag_clear_explicit(&lock,memory_order_release);
  }
  return &entries[i];
}

typedef struct { const route *custom; size_t index; } route_ref;
static const route *resolve(route_ref ref) {
  return ref.custom ? ref.custom : builtin_at(ref.index);
}
static pangu_slice id_of(route_ref ref) {
  return ref.custom ? ref.custom->entry.model.id : field(packed[ref.index].id);
}
static pangu_slice provider_of(route_ref ref) {
  return ref.custom ? ref.custom->entry.model.provider : field(endpoints[endpoint_index[ref.index]].provider);
}
typedef struct {
  pg_inference_entry entry;
  pangu_slice base,key;
  yyjson_val *definition;
} inference_route;
typedef struct {
  pg_inference_kind kind;
  uint32_t provider,id,api,base,key,metadata;
} packed_task;
static const packed_task inference[]={
#include "builtin-inference.inc"
};
#undef REF
#define TASK_COUNT (sizeof(inference)/sizeof(*inference))

/* A public entry is borrowed. Publish immutable storage once, even if
 * several hosts enumerate their catalogs concurrently. */
static const inference_route *builtin_task(size_t i) {
  static inference_route entries[TASK_COUNT];
  static atomic_bool ready[TASK_COUNT];
  static atomic_flag lock=ATOMIC_FLAG_INIT;
  if (!atomic_load_explicit(&ready[i],memory_order_acquire)) {
    const packed_task *p=&inference[i];
    inference_route value={{p->kind,{field(p->id),field(p->provider),field(p->api),
                                     field(p->metadata)}},field(p->base),field(p->key),NULL};
    while (atomic_flag_test_and_set_explicit(&lock,memory_order_acquire)) {}
    if (!atomic_load_explicit(&ready[i],memory_order_relaxed)) {
      entries[i]=value;
      atomic_store_explicit(&ready[i],1,memory_order_release);
    }
    atomic_flag_clear_explicit(&lock,memory_order_release);
  }
  return &entries[i];
}

typedef struct {
  yyjson_doc *doc;
  route_ref *items;
  route *owned,*dynamic;
  inference_route *configured_tasks;
  size_t task_count,visible_count;
  const pg_inference_entry **visible;
  yyjson_doc *radius;
  char radius_id[97];
  size_t dynamic_count;
  size_t count, used;
  pg_deepseek_config transport;
  pg_ws_pool *ws;
  pg_oauth_config oauth;
  pg_federation federation;
  int legacy;
  pg_scope *scope;
} catalog;

/* NULL denotes the unmodified builtin order. Allocate an index only before
 * configuration, account filtering or discovery changes that order. */
static route_ref item_at(const catalog *c, size_t i) {
  return c->items ? c->items[i] : (route_ref){NULL,i};
}
static pg_status writable_items(catalog *c, size_t capacity) {
  if (c->items) return PG_OK;
  c->items=calloc(capacity,sizeof(*c->items));
  if (!c->items) return PG_NOMEM;
  for (size_t i=0;i<c->count;i++) c->items[i].index=i;
  return PG_OK;
}

static const inference_route *task_at(const catalog *c,size_t i) {
  return c->configured_tasks && c->configured_tasks[i].definition
      ? &c->configured_tasks[i] : builtin_task(i);
}

static pangu_slice task_provider(const catalog *c,size_t i) {
  return c->configured_tasks && c->configured_tasks[i].definition
      ? c->configured_tasks[i].entry.model.provider : field(inference[i].provider);
}

static size_t inference_count(void *ctx) {
  return ((catalog *)ctx)->visible_count;
}
static const pg_inference_entry *inference_at(void *ctx,size_t i) {
  catalog *c=ctx;
  if (i>=c->visible_count) return NULL;
  return c->visible ? c->visible[i] : &task_at(c,i)->entry;
}
static pangu_slice string_value(yyjson_val *value) {
  const char *p = yyjson_get_str(value);
  size_t n = yyjson_get_len(value);
  if (!p || !n || memchr(p,0,n)) return (pangu_slice){0};
  return (pangu_slice){p,n};
}
static int equal(pangu_slice a, pangu_slice b) {
  return a.data && b.data && a.len == b.len && !memcmp(a.data,b.data,a.len);
}
static void dispose(void *ctx) {
  catalog *c = ctx;
  for (size_t i = 0; i < c->used; i++)
    free((void *)c->owned[i].entry.model.metadata_json.data);
  for (size_t i=0;i<c->dynamic_count;++i)
    free((void *)c->dynamic[i].entry.model.metadata_json.data);
  for (size_t i=0;i<c->task_count;i++)
    if (c->configured_tasks && c->configured_tasks[i].definition)
      free((void *)c->configured_tasks[i].entry.model.metadata_json.data);
  pg_ws_destroy(c->ws);
  pg_federation_dispose(&c->federation);
  free(c->visible);
  free(c->configured_tasks);
  free(c->dynamic);
  yyjson_doc_free(c->radius);
  free(c->owned);
  free(c->items);
  yyjson_doc_free(c->doc);
  free(c);
}
static size_t count(void *ctx) { return ((catalog *)ctx)->count; }
static const pg_model_entry *at(void *ctx, size_t i) {
  catalog *c = ctx;
  return i < c->count ? &resolve(item_at(c,i))->entry : NULL;
}
int pg_copilot_builtin(pangu_slice id) {
  const pangu_slice provider={"github-copilot",14};
  for (size_t i=0;i<BUILTIN_COUNT;i++)
    if (equal(field(endpoints[endpoint_index[i]].provider),provider) && equal(field(packed[i].id),id))
      return 1;
  return 0;
}
static size_t lookup(const catalog *c, pangu_slice provider, pangu_slice id) {
  if (!c->items) {
    const size_t n=sizeof(endpoints)/sizeof(*endpoints);
    for (size_t k=0;k<n;k++) {
      if (!equal(field(endpoints[k].provider),provider)) continue;
      size_t end=k+1<n ? endpoints[k+1].first : BUILTIN_COUNT;
      for (size_t j=endpoints[k].first;j<end;j++)
        if (equal(field(packed[j].id),id)) return j;
    }
    return c->count;
  }
  for (size_t i = 0; i < c->count; i++) {
    if (!equal(provider_of(item_at(c,i)),provider)) continue;
    if (equal(id_of(c->items[i]),id)) return i;
  }
  return c->count;
}
static const pg_model_entry *find(void *ctx, pangu_slice provider, pangu_slice id) {
  return at(ctx,lookup(ctx,provider,id));
}
static const pg_model_catalog_service registry = {count,at,find};
static pangu_slice anthropic_env(const pg_model_entry *e,int *bearer) {
  if (!equal(e->model.provider,(pangu_slice){"anthropic",9}) ||
      !equal(e->model.api,(pangu_slice){"anthropic-messages",18})) return (pangu_slice){0};
  const char *token=getenv("ANTHROPIC_AUTH_TOKEN");
  if (token && *token) *bearer=1;
  else token=getenv("ANTHROPIC_OAUTH_TOKEN");
  return (pangu_slice){token,token ? strlen(token) : 0};
}
static int valid_rates(yyjson_val *v) {
  if (!yyjson_is_obj(v)) return 0;
  const char *keys[] = {"input","output","cacheRead","cacheWrite"};
  for (size_t i = 0; i < 4; i++) {
    yyjson_val *rate = yyjson_obj_get(v,keys[i]);
    if (rate && (!yyjson_is_num(rate) || !isfinite(yyjson_get_num(rate)) ||
                 yyjson_get_num(rate) < 0)) return 0;
  }
  return 1;
}
static int valid_cost(yyjson_val *cost) {
  if (!cost) return 1;
  yyjson_val *tiers = yyjson_obj_get(cost,"tiers"), *tier;
  if (!valid_rates(cost) || (tiers && !yyjson_is_arr(tiers))) return 0;
  size_t i,n;
  yyjson_arr_foreach(tiers,i,n,tier) {
    if (!valid_rates(tier) || !yyjson_is_uint(yyjson_obj_get(tier,"inputTokensAbove")))
      return 0;
  }
  return 1;
}
static const inference_route *inference_lookup(catalog *c,pangu_slice provider,const pg_inference_request *q) {
  for (size_t i=0; i<c->task_count; ++i) {
    if (!equal(provider,task_provider(c,i))) continue;
    const inference_route *r=task_at(c,i);
    if (!q || (q->kind==r->entry.kind && equal(q->id,r->entry.model.id))) return r;
  }
  return NULL;
}
static int valid_base(pangu_slice base) {
  return base.data && ((!strncmp(base.data,"https://",8) && base.len > 8 && base.data[8] != '/') ||
         (!strncmp(base.data,"http://",7) && base.len > 7 && base.data[7] != '/')) &&
         !strpbrk(base.data,"?#\r\n\t @");
}
static int valid_api(pangu_slice api) {
  return api.data && (!strcmp(api.data,"openai-completions") ||
         !strcmp(api.data,"bedrock-converse-stream") || !strcmp(api.data,"pi-messages") || !strcmp(api.data,"openai-codex-responses") || !strcmp(api.data,"azure-openai-responses") || !strcmp(api.data,"mistral-conversations") || !strcmp(api.data,"google-vertex") || !strcmp(api.data,"google-generative-ai") || !strcmp(api.data,"openai-responses") || !strcmp(api.data,"anthropic-messages"));
}
static pangu_slice setting(yyjson_val *o, const char *name, pangu_slice fallback) {
  yyjson_val *v = yyjson_obj_get(o,name);
  return v ? string_value(v) : fallback;
}
/* Pi models.ts checkProviderAuth/getAllAvailable. Never fetch a token to
 * answer an availability query. Host credential replacements opt in by
 * publishing their own probe with the same base and context. */
static int named(pangu_slice p,const char *id) {
  return p.len==strlen(id) && !memcmp(p.data,id,p.len);
}
static int configured(const char *name) {
  const char *v=getenv(name);
  return v && *v;
}
static int supports_oauth(pangu_slice p) {
  static const char *const ids[]={"anthropic","github-copilot","kimi-coding","meta","openai",
                                  "openai-codex","openrouter","radius","xai"};
  for (size_t i=0;i<sizeof(ids)/sizeof(*ids);i++)
    if (named(p,ids[i])) return 1;
  return p.len>7 && !memcmp(p.data,"radius-",7);
}
static pg_status probe(catalog *c,pangu_slice provider,pg_auth_source *source) {
  pg_lease *credentials=NULL,*extra=NULL;
  pg_status st=pg_service_acquire(c->scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials);
  if (st) return st;
  st=pg_service_acquire(c->scope,PG_NAME(PG_CREDENTIAL_PROBE_SERVICE),1,&extra);
  if (!st) {
    const pg_credential_probe_service *api=pg_lease_table(extra);
    if (api->base==pg_lease_table(credentials) && pg_lease_context(extra)==pg_lease_context(credentials))
      st=api->check(pg_lease_context(extra),provider,source);
    else st=PG_NOT_FOUND;
    pg_lease_release(extra);
  }
  pg_lease_release(credentials);
  return st;
}
static yyjson_val *provider_env(catalog *c,pangu_slice provider) {
  yyjson_val *all=yyjson_obj_get(yyjson_doc_get_root(c->doc),"providers");
  return yyjson_obj_get(yyjson_obj_getn(all,provider.data,provider.len),"env");
}
static pg_status auth_source(catalog *c,pangu_slice provider,pangu_slice key,pg_auth_source *source) {
  *source=PG_AUTH_NONE;
  pg_status st=probe(c,provider,source);
  if (st && st!=PG_NOT_FOUND) return st;
  if (*source==PG_AUTH_OAUTH) {
    if (!supports_oauth(provider)) *source=PG_AUTH_NONE;
    return PG_OK;
  }
  if (*source!=PG_AUTH_NONE) return PG_OK;
  if (named(provider,"amazon-bedrock")) {
    yyjson_val *env=provider_env(c,provider);
    const char *token=pg_bedrock_env(env,"AWS_BEARER_TOKEN_BEDROCK");
    if (token && *token) *source=PG_AUTH_AMBIENT;
    else if (!key.len || (key.data[0]=='$' && !configured(key.data+1))) {
      yyjson_doc *profile=NULL;
      pangu_status rc=pg_bedrock_profile(c->scope,env,(pangu_slice){0},0,NULL,&profile,source);
#ifdef PG_BEDROCK_ROLE
      if (!rc && *source==PG_AUTH_NONE && pg_bedrock_role_configured(yyjson_doc_get_root(profile)))
        *source=PG_AUTH_AMBIENT;
#endif
      yyjson_doc_free(profile);
      /* A missing/malformed profile must not hide unrelated providers. */
      return rc==PANGU_NOMEM ? PG_NOMEM : PG_OK;
    }
  }
  int workers=named(provider,"cloudflare-workers-ai"),gateway=named(provider,"cloudflare-ai-gateway");
  if ((workers || gateway) && (!configured("CLOUDFLARE_ACCOUNT_ID") ||
      (gateway && !configured("CLOUDFLARE_GATEWAY_ID")))) return PG_OK;
  if (key.len && key.data[0]!='$') *source=PG_AUTH_CONFIG;
  else if ((key.len>1 && configured(key.data+1)) ||
      (named(provider,"anthropic") && (configured("ANTHROPIC_AUTH_TOKEN") ||
       configured("ANTHROPIC_OAUTH_TOKEN")))) *source=PG_AUTH_ENVIRONMENT;
  else if (named(provider,"anthropic") && pg_federation_configured()) *source=PG_AUTH_AMBIENT;
  return PG_OK;
}
static pg_status check_auth(void *ctx,pangu_slice provider,pg_auth_source *out) {
  if (!out || !provider.len || !provider.data || memchr(provider.data,0,provider.len)) return PG_INVALID;
  catalog *c=ctx;
  *out=PG_AUTH_NONE;
  for (size_t i=0;i<c->count;i++) {
    if (!equal(provider_of(item_at(c,i)),provider)) continue;
    const route *r=resolve(item_at(c,i));
    return auth_source(c,provider,r->key,out);
  }
  for (size_t i=0;i<c->task_count;i++) {
    if (!equal(provider,task_provider(c,i))) continue;
    const inference_route *r=task_at(c,i);
    yyjson_val *providers=yyjson_obj_get(yyjson_doc_get_root(c->doc),"providers");
    yyjson_val *p=yyjson_obj_getn(providers,provider.data,provider.len);
    return auth_source(c,provider,setting(p,"apiKey",r->key),out);
  }
  return PG_NOT_FOUND;
}
typedef struct { pangu_slice provider; pg_auth_source source; } auth_entry;
static pangu_status visit_available(void *ctx,pangu_slice filter,pangu_core *owner,
                                    pg_available_visitor visitor,void *user) {
  catalog *c=ctx;
  if (!visitor || (filter.len && (!filter.data || memchr(filter.data,0,filter.len)))) return PANGU_INVALID;
  auth_entry *checks=NULL;
  yyjson_doc *account=NULL;
  size_t used=0;
  pangu_status status=PANGU_OK;
  for (size_t i=0;i<c->count+c->task_count;i++) {
    if (owner && pangu_core_is_cancelled(owner)) { status=PANGU_CANCELLED; break; }
    pangu_slice p=i<c->count ? provider_of(item_at(c,i)) : task_provider(c,i-c->count);
    if (filter.len && !equal(filter,p)) continue;
    size_t k=0;
    while (k<used && !equal(checks[k].provider,p)) k++;
    if (k==used) {
      auth_entry *next=realloc(checks,(used+1)*sizeof(*checks));
      if (!next) { status=PANGU_NOMEM; break; }
      checks=next;
      checks[k].provider=p;
      pg_status st=check_auth(c,p,&checks[k].source);
      if (!st && named(p,"github-copilot") && checks[k].source==PG_AUTH_OAUTH) {
        st=pg_copilot_snapshot(c->scope,(pangu_slice){0},&account);
        if (st==PG_NOT_FOUND) { st=PG_OK; checks[k].source=PG_AUTH_NONE; }
      }
      if (st || (unsigned)checks[k].source>PG_AUTH_AMBIENT) {
        status=st==PG_NOMEM ? PANGU_NOMEM : PANGU_MODEL_ERROR;
        break;
      }
      used++;
    }
    if (checks[k].source==PG_AUTH_NONE) continue;
    const pg_inference_entry *task=i<c->count ? NULL : &task_at(c,i-c->count)->entry;
    if (checks[k].source==PG_AUTH_OAUTH && task && task->kind==PG_CLASSIFIER && named(p,"openai")) continue;
    const pangu_model_config *model=task ? &task->model : &resolve(item_at(c,i))->entry.model;
    if (account && named(p,"github-copilot") && !pg_copilot_allowed(account,model->id)) continue;
    pg_available_kind kind=!task ? PG_AVAILABLE_CHAT :
        task->kind==PG_CLASSIFIER ? PG_AVAILABLE_CLASSIFIER : PG_AVAILABLE_IMAGE;
    status=visitor(user,kind,model,checks[k].source);
    if (status) break;
  }
  yyjson_doc_free(account);
  free(checks);
  return status;
}
pangu_status pg_catalog_auth(const pg_lease *lease,pangu_core *owner,const pg_model_entry *e) {
  if (pg_lease_table(lease)!=&registry) return PANGU_MODEL_ERROR;
  if (owner && pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  pg_auth_source source=PG_AUTH_NONE;
  pg_status st=check_auth(pg_lease_context(lease),e->model.provider,&source);
  if (st==PG_NOMEM) return PANGU_NOMEM;
  return !st && source!=PG_AUTH_NONE ? PANGU_OK : PANGU_MODEL_ERROR;
}
static int merge(yyjson_mut_doc *d, yyjson_mut_val *root, yyjson_val *value,
                 const char *key, size_t len, unsigned depth) {
  yyjson_mut_val *old = yyjson_mut_obj_getn(root,key,len);
  if (depth && yyjson_mut_is_obj(old) && yyjson_is_obj(value)) {
    size_t i,n;
    yyjson_val *k,*v;
    yyjson_obj_foreach(value,i,n,k,v)
      if (!merge(d,old,v,yyjson_get_str(k),yyjson_get_len(k),depth-1)) return 0;
    return 1;
  }
  yyjson_mut_val *copy = yyjson_val_mut_copy(d,value);
  return copy && yyjson_mut_obj_put(root,yyjson_mut_strncpy(d,key,len),copy);
}
/* Only capability fields are copied into the public metadata. */
static pg_status metadata(pg_model_entry *e, yyjson_val *provider, yyjson_val *definition,
                          yyjson_val *override, pangu_slice original) {
  yyjson_doc *src = original.len ? yyjson_read(original.data,original.len,0) : NULL;
  if (original.len && !src) return PG_NOMEM;
  yyjson_mut_doc *doc = src ? yyjson_doc_mut_copy(src,NULL) : yyjson_mut_doc_new(NULL);
  yyjson_doc_free(src);
  if (!doc) return PG_NOMEM;
  yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
  if (!root) {
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,root);
  }
  pg_status st = root ? PG_OK : PG_NOMEM;
  const char *keys[] = {"compat","cost","thinkingLevelMap","inputLimits","promptCache",
                        "samplingParams","samplingParamsByThinkingLevel"};
  yyjson_val *layers[] = {provider,definition,override};
  for (size_t i = 0; !st && i < 3; i++) {
    for (size_t j = 0; j < (i ? sizeof(keys)/sizeof(*keys) : 1); j++) {
      yyjson_val *v = yyjson_obj_get(layers[i],keys[j]);
      if (!v) continue;
      if (!yyjson_is_obj(v) || (j == 1 && !valid_cost(v))) { st = PG_INVALID; break; }
      if (!merge(doc,root,v,keys[j],strlen(keys[j]),3)) { st = PG_NOMEM; break; }
    }
  }
  yyjson_val *type=yyjson_obj_get(definition,"type");
  if (!st && (yyjson_equals_str(type,"image") || yyjson_equals_str(type,"classifier"))) {
    const char *names[]={"type","provider","id","api"};
    const char *values[]={yyjson_get_str(type),e->model.provider.data,e->model.id.data,e->model.api.data};
    for (size_t i=0;i<4;i++)
      if (!yyjson_mut_obj_put(root,yyjson_mut_str(doc,names[i]),yyjson_mut_str(doc,values[i]))) st=PG_NOMEM;
    const char *fields[]={"input","output","name"};
    for (size_t i=0;!st && i<3;i++) {
      yyjson_val *v=yyjson_obj_get(override,fields[i]);
      if (!v) v=yyjson_obj_get(definition,fields[i]);
      if (!v) continue;
      if (i==2 ? !string_value(v).len : !yyjson_is_arr(v)) { st=PG_INVALID; break; }
      size_t j,n;
      yyjson_val *item;
      yyjson_arr_foreach(v,j,n,item)
        if (!yyjson_equals_str(item,"text") && !yyjson_equals_str(item,"image")) st=PG_INVALID;
      if (!merge(doc,root,v,fields[i],strlen(fields[i]),0)) st=PG_NOMEM;
    }
  }
  if (!st) {
    e->model.metadata_json.data = yyjson_mut_write(doc,0,&e->model.metadata_json.len);
    if (!e->model.metadata_json.data) st = PG_NOMEM;
  }
  yyjson_mut_doc_free(doc);
  return st;
}
static int fields(pg_model_entry *e, yyjson_val *o) {
  if (!o) return 1;
  if (!yyjson_is_obj(o)) return 0;
  e->name = setting(o,"name",e->name);
  yyjson_val *window = yyjson_obj_get(o,"contextWindow"), *max = yyjson_obj_get(o,"maxTokens");
  if (window) e->context_window = yyjson_get_uint(window);
  if (max) e->max_tokens = yyjson_get_uint(max);
  yyjson_val *reasoning = yyjson_obj_get(o,"reasoning"), *input = yyjson_obj_get(o,"input");
  if (reasoning) {
    if (!yyjson_is_bool(reasoning)) return 0;
    e->reasoning = yyjson_get_bool(reasoning);
  }
  if (input) {
    if (!yyjson_arr_size(input)) return 0;
    size_t i,n;
    yyjson_val *kind;
    e->images = 0;
    yyjson_arr_foreach(input,i,n,kind) {
      if (yyjson_equals_str(kind,"image")) e->images = 1;
      else if (!yyjson_equals_str(kind,"text")) return 0;
    }
  }
  return e->name.len && e->context_window && e->max_tokens;
}
static int task_api(pangu_slice api,pg_inference_kind kind) {
  if (!api.len) return 0;
  if (kind==PG_IMAGE_GENERATION) return !strcmp(api.data,"openrouter-images");
  return !strcmp(api.data,"openai-decisions") || !strcmp(api.data,"typesafe-system-one") ||
         !strcmp(api.data,"cloudflare-workers-ai-system-one");
}
static pg_status configure_task(catalog *c,pangu_slice provider,yyjson_val *p,yyjson_val *m,
                                pangu_slice id,pg_inference_kind kind) {
  const inference_route *defaults=NULL;
  size_t index=c->task_count;
  for (size_t i=0;i<c->task_count;i++) {
    if (!equal(provider,task_provider(c,i))) continue;
    const inference_route *r=task_at(c,i);
    if (r->entry.kind!=kind) continue;
    if (i<TASK_COUNT && !defaults) defaults=builtin_task(i);
    if (!equal(id,r->entry.model.id)) continue;
    if (r->definition)
      return PG_INVALID;
    defaults=builtin_task(i);
    index=i;
    break;
  }
  pangu_slice api=setting(m,"api",setting(p,"api",defaults ? defaults->entry.model.api : (pangu_slice){0}));
  pangu_slice base=setting(m,"baseUrl",setting(p,"baseUrl",defaults ? defaults->base : (pangu_slice){0}));
  if (!task_api(api,kind) || !valid_base(base)) return PG_INVALID;
  yyjson_val *override=yyjson_obj_getn(yyjson_obj_get(p,"modelOverrides"),id.data,id.len);
  if (override && !yyjson_is_obj(override)) return PG_INVALID;
  pg_model_entry e={.model={.id=id,.provider=provider,.api=api}};
  pangu_slice original=index<c->task_count ? defaults->entry.model.metadata_json : (pangu_slice){0};
  pg_status st=metadata(&e,p,m,override,original);
  if (st) return st;
  pangu_slice meta=e.model.metadata_json;
  c->configured_tasks[index]=(inference_route){.entry={kind,{id,provider,api,meta}},.base=base,
      .key=defaults ? defaults->key : (pangu_slice){0},.definition=m};
  if (index==c->task_count) c->task_count++;
  return PG_OK;
}
static pg_status configure(catalog *c, pangu_slice provider, yyjson_val *p) {
  yyjson_val *models = yyjson_obj_get(p,"models"), *overrides = yyjson_obj_get(p,"modelOverrides");
  yyjson_val *key = yyjson_obj_get(p,"apiKey");
  pangu_slice credential = string_value(key);
  pangu_slice api=string_value(yyjson_obj_get(p,"api"));
  if (!provider.len || !yyjson_is_obj(p) || (models && !yyjson_is_arr(models)) ||
      (overrides && !yyjson_is_obj(overrides)) ||
      (key && (!credential.len || *credential.data == '!' ||
       (*credential.data == '$' && credential.len == 1))) ||
      (yyjson_obj_get(p,"baseUrl") && !valid_base(string_value(yyjson_obj_get(p,"baseUrl")))) ||
      (yyjson_obj_get(p,"api") && !valid_api(api) && !(yyjson_arr_size(models) &&
       (task_api(api,PG_CLASSIFIER) || task_api(api,PG_IMAGE_GENERATION))))) return PG_INVALID;
  const route *fallback = NULL;
  size_t original = c->count;
  for (size_t i = 0; i < original; i++) {
    if (!equal(provider_of(item_at(c,i)),provider)) continue;
    fallback = resolve(item_at(c,i));
    break;
  }
  if (!fallback && !yyjson_arr_size(models) && inference_lookup(c,provider,NULL) &&
      (key || yyjson_obj_get(p,"baseUrl"))) return PG_OK;
  if (!yyjson_arr_size(models) && (!fallback || (!key && !yyjson_obj_get(p,"baseUrl") &&
      !yyjson_obj_get(p,"compat") && !yyjson_obj_size(overrides)))) return PG_INVALID;
  size_t i,n;
  yyjson_val *model;
  yyjson_arr_foreach(models,i,n,model) {
    pangu_slice id = string_value(yyjson_obj_get(model,"id"));
    if (!id.len) return PG_INVALID;
    yyjson_val *type=yyjson_obj_get(model,"type");
    if (type && !yyjson_equals_str(type,"chat")) {
      int image=yyjson_equals_str(type,"image");
      if (!image && !yyjson_equals_str(type,"classifier")) return PG_INVALID;
      pg_status st=configure_task(c,provider,p,model,id,image ? PG_IMAGE_GENERATION : PG_CLASSIFIER);
      if (st) return st;
      continue;
    }
    size_t index = lookup(c,provider,id);
    if (index != c->count && (index >= BUILTIN_COUNT || c->items[index].custom))
      return PG_INVALID;
    const route *defaults = index < original ? resolve(item_at(c,index)) : fallback;
    route *r = &c->owned[c->used++];
    r->entry = (pg_model_entry){.name=id,.context_window=128000,.max_tokens=16384};
    r->entry.model.provider = provider;
    r->entry.model.id = id;
    r->entry.model.api = setting(model,"api",setting(p,"api",defaults ?
                           defaults->entry.model.api : (pangu_slice){0}));
    r->base = setting(model,"baseUrl",setting(p,"baseUrl",defaults ? defaults->base : (pangu_slice){0}));
    r->key = key ? credential : defaults ? defaults->key : (pangu_slice){0};
    yyjson_val *override = yyjson_obj_getn(overrides,id.data,id.len);
    if (!valid_api(r->entry.model.api) || (!valid_base(r->base) &&
        (r->base.len || !equal(provider,(pangu_slice){"azure",5}) || yyjson_obj_get(model,"baseUrl"))) ||
        !fields(&r->entry,model) || !fields(&r->entry,override)) return PG_INVALID;
    pg_status st = metadata(&r->entry,p,model,override,(pangu_slice){0});
    if (st) return st;
    c->items[index] = (route_ref){r,0};
    if (index == c->count) c->count++;
  }
  for (i = 0; i < BUILTIN_COUNT; i++) {
    if (c->items[i].custom || !equal(provider_of(item_at(c,i)),provider)) continue;
    pangu_slice id = id_of(c->items[i]);
    yyjson_val *override = yyjson_obj_getn(overrides,id.data,id.len);
    if (!override && !key && !yyjson_obj_get(p,"baseUrl") && !yyjson_obj_get(p,"compat")) continue;
    const route *base = builtin_at(i);
    route *r = &c->owned[c->used++];
    *r = *base;
    r->entry.model.metadata_json = (pangu_slice){0};
    r->base = setting(p,"baseUrl",base->base);
    if (key) r->key = credential;
    if (!fields(&r->entry,override)) return PG_INVALID;
    pg_status st = metadata(&r->entry,p,NULL,override,base->entry.model.metadata_json);
    if (st) return st;
    c->items[i] = (route_ref){r,0};
  }
  return PG_OK;
}
static pg_status parse(catalog *c, const pg_catalog_config *cfg) {
  size_t total = BUILTIN_COUNT,i,n;
  yyjson_val *name,*provider,*providers = NULL;
  if (cfg->json.len) {
    c->doc = yyjson_read(cfg->json.data,cfg->json.len,0);
    if (!c->doc) return PG_INVALID;
    yyjson_val *root = yyjson_doc_get_root(c->doc);
    providers = yyjson_obj_get(root,"providers");
    if (!yyjson_is_obj(root) || (providers && !yyjson_is_obj(providers))) return PG_INVALID;
  }
  size_t changes = 0,task_capacity=0;
  yyjson_obj_foreach(providers,i,n,name,provider) {
    if (yyjson_obj_getn(providers,yyjson_get_str(name),yyjson_get_len(name)) != provider)
      return PG_INVALID;
    size_t len = yyjson_arr_size(yyjson_obj_get(provider,"models"));
    if (len > SIZE_MAX / sizeof(route) - total) return PG_INVALID;
    size_t k,count;
    yyjson_val *m;
    yyjson_arr_foreach(yyjson_obj_get(provider,"models"),k,count,m) {
      yyjson_val *type=yyjson_obj_get(m,"type");
      if (type && !yyjson_equals_str(type,"chat")) {
        if (!yyjson_equals_str(type,"image") && !yyjson_equals_str(type,"classifier")) return PG_INVALID;
        if (task_capacity>=SIZE_MAX/sizeof(inference_route)-TASK_COUNT) return PG_INVALID;
        task_capacity++;
      } else {
        total++;
        changes++;
      }
    }
    for (size_t j = 0; j < BUILTIN_COUNT; j++)
      if (equal(field(endpoints[endpoint_index[j]].provider),string_value(name))) changes++;
  }
  if (task_capacity) {
    c->configured_tasks=calloc(TASK_COUNT+task_capacity,sizeof(*c->configured_tasks));
    if (!c->configured_tasks) return PG_NOMEM;
  }
  c->task_count=TASK_COUNT;
  c->count=BUILTIN_COUNT;
  if (!yyjson_obj_size(providers)) return PG_OK;
  if (writable_items(c,total)) return PG_NOMEM;
  if (changes) {
    c->owned = calloc(changes,sizeof(route));
    if (!c->owned) return PG_NOMEM;
  }
  yyjson_obj_foreach(providers,i,n,name,provider) {
    pg_status st = configure(c,string_value(name),provider);
    if (st) return st;
  }
  /* The application uses entry zero in the absence of a session or settings
   * selection. Keep explicit providers in JSON order, ahead of the fallback
   * catalog. Each overridden builtin already occupies one owned slot. */
  if (c->used) {
    size_t pos = c->count;
    for (i = BUILTIN_COUNT; i > 0; i--)
      if (!c->items[i-1].custom) c->items[--pos] = (route_ref){NULL,i-1};
    if (pos != c->used) return PG_FAILED;
    for (i = 0; i < pos; i++) c->items[i] = (route_ref){&c->owned[i],0};
  }
  return PG_OK;
}
typedef struct {
  pangu_model_event_sink sink;
  void *ctx;
  yyjson_val *rates;
  double multiplier;
} billing;
void pg_usage_cost(pangu_usage *u,yyjson_val *cost,double multiplier) {
  uint64_t tokens = u->input + u->cache_read + u->cache_write;
  yyjson_val *rates = cost, *tier, *tiers = yyjson_obj_get(rates,"tiers");
  uint64_t threshold = 0;
  size_t i,n;
  yyjson_arr_foreach(tiers,i,n,tier) {
    uint64_t t = yyjson_get_uint(yyjson_obj_get(tier,"inputTokensAbove"));
    if (tokens > t && (rates == cost || t > threshold)) {
      rates = tier;
      threshold = t;
    }
  }
  double input = yyjson_get_num(yyjson_obj_get(rates,"input"));
  uint64_t hour = u->has_cache_write_1h && u->cache_write_1h <= u->cache_write
                      ? u->cache_write_1h : 0;
  u->input_cost = input * u->input / 1e6;
  u->output_cost = yyjson_get_num(yyjson_obj_get(rates,"output")) * u->output / 1e6;
  u->cache_read_cost = yyjson_get_num(yyjson_obj_get(rates,"cacheRead")) * u->cache_read / 1e6;
  u->cache_write_cost = (yyjson_get_num(yyjson_obj_get(rates,"cacheWrite")) *
                         (u->cache_write - hour) + 2 * input * hour) / 1e6;
  u->input_cost *= multiplier;
  u->output_cost *= multiplier;
  u->cache_read_cost *= multiplier;
  u->cache_write_cost *= multiplier;
  u->total_cost = u->input_cost + u->output_cost + u->cache_read_cost + u->cache_write_cost;
}
static pangu_status forward_charge(billing *b, const pangu_message *msg,
                                   const pangu_assistant_event *event, int append) {
  pangu_message copy;
  if (b->rates) {
    copy = *msg;
    pg_usage_cost(&copy.usage,b->rates,b->multiplier);
    msg = &copy;
  }
  return append ? pangu_model_emit_append(b->sink,b->ctx,msg,event)
                : b->sink(b->ctx,msg,event);
}
static pangu_status charge(void *ctx, const pangu_message *msg,
                           const pangu_assistant_event *event) {
  return forward_charge(ctx,msg,event,0);
}
pangu_status pg_chat_forward_append(pangu_model_event_sink sink, void *ctx,
                                    const pangu_message *msg, const pangu_assistant_event *event) {
  /* Pricing changes usage only. Propagate the producer's explicit guarantee
   * through our own wrapper, never infer it from a third-party event tag. */
  if (sink == charge) return forward_charge(ctx,msg,event,1);
  return pangu_model_emit_append(sink,ctx,msg,event);
}
/* Pi cloudflare-stream.ts resolveCloudflareModel. Bind IDs only to path
 * components; a stored credential must not be able to change the origin. */
static int valid_id(const char *id) {
  return id && *id && strcmp(id,".") && strcmp(id,"..") &&
      strspn(id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")==strlen(id);
}
static pangu_status cloudflare_base(pg_scope *scope, buffer *url, pangu_slice base,
                                    pangu_slice provider, pangu_slice key, int gateway) {
  if (!key.len) return PANGU_MODEL_ERROR;
  pg_lease *extra=NULL, *credentials=NULL;
  char *account=NULL, *gateway_id=NULL;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_CLOUDFLARE_IDS_SERVICE),1,&extra);
  int matched=0;
  if (!st) {
    const pg_cloudflare_ids_service *ids=pg_lease_table(extra);
    st=pg_service_acquire(scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&credentials);
    if (!st && ids->base==pg_lease_table(credentials) &&
        pg_lease_context(extra)==pg_lease_context(credentials) && ids->resolve) {
      matched=1;
      st=ids->resolve(pg_lease_context(extra),provider,key,&account,&gateway_id);
    }
    if (credentials) pg_lease_release(credentials);
    pg_lease_release(extra);
  }
  if (st && (matched || st!=PG_NOT_FOUND)) return st==PG_NOMEM ? PANGU_NOMEM : PANGU_MODEL_ERROR;
  const char *values[]={matched ? account : getenv("CLOUDFLARE_ACCOUNT_ID"),
                        matched ? gateway_id : getenv("CLOUDFLARE_GATEWAY_ID")};
  const char *tokens[]={"{CLOUDFLARE_ACCOUNT_ID}","{CLOUDFLARE_GATEWAY_ID}"};
  pangu_status result=PANGU_MODEL_ERROR;
  if (!valid_id(values[0]) || (gateway && !valid_id(values[1]))) goto done;
  const char *path=strchr(base.data+(!strncmp(base.data,"https://",8) ? 8 : 7),'/');
  size_t pos=0;
  while (pos<base.len) {
    const char *start=base.data+pos;
    const char *next=memchr(start,'{',base.len-pos);
    size_t n=next ? (size_t)(next-start) : base.len-pos;
    if (!pg_chat_append(url,start,n)) { result=PANGU_NOMEM; goto done; }
    if (!next) break;
    if (!path || next<path) goto done;
    size_t which=!strncmp(next,tokens[0],strlen(tokens[0])) ? 0 : 1;
    if (which && (!gateway || strncmp(next,tokens[1],strlen(tokens[1])))) goto done;
    if (!pg_chat_append(url,values[which],strlen(values[which]))) { result=PANGU_NOMEM; goto done; }
    pos+=n+strlen(tokens[which]);
  }
  result=PANGU_OK;
done:
  free(account);
  free(gateway_id);
  return result;
}
/* Pi providers/openai.ts filterAllModels. Bind the policy to the same
 * credential implementation and scope as the key read. */
static pg_status classifier_key(pg_scope *scope,const pg_lease *lease,char **out,size_t *len) {
  const pg_credentials_service *api=pg_lease_table(lease);
  void *ctx=pg_lease_context(lease);
  pg_lease *extra=NULL;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_CLASSIFIER_KEY),1,&extra);
  if (!st) {
    const pg_classifier_key *key=pg_lease_table(extra);
    int matched=key->base==api && pg_lease_context(extra)==ctx;
    if (matched) st=key->openai(ctx,out,len);
    else st=PG_NOT_FOUND;
    pg_lease_release(extra);
    if (matched) return st;
  }
  if (st!=PG_NOT_FOUND) return st;
  return out ? api->get_api_key(ctx,(pangu_slice){"openai",6},out,len) : PG_OK;
}
static pg_status filter_tasks(catalog *c) {
  c->visible_count=c->task_count;
  pg_lease *lease=NULL;
  pg_status st=pg_service_acquire(c->scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&lease);
  if (st) return st==PG_NOT_FOUND ? PG_OK : st;
  st=classifier_key(c->scope,lease,NULL,NULL);
  pg_lease_release(lease);
  if (st!=PG_CLOSED) return st==PG_NOMEM ? st : PG_OK;
  c->visible=calloc(c->task_count,sizeof(*c->visible));
  if (!c->visible) return PG_NOMEM;
  c->visible_count=0;
  for (size_t i=0;i<c->task_count;i++) {
    const pg_inference_entry *e=&task_at(c,i)->entry;
    if (e->kind==PG_CLASSIFIER && equal(e->model.provider,(pangu_slice){"openai",6})) continue;
    c->visible[c->visible_count++]=e;
  }
  return PG_OK;
}
static pangu_status inference_run(void *ctx,const pg_inference_request *q,pangu_slice *out) {
  if (!out) return PANGU_INVALID;
  *out=(pangu_slice){0};
  if (!q || !q->context_json.data || !q->context_json.len ||
      (q->api_key.len && !q->api_key.data) || (q->options_json.len && !q->options_json.data)) return PANGU_INVALID;
  const inference_route *r=inference_lookup(ctx,q->provider,q);
  if (!r) return PANGU_INVALID;
  catalog *c=ctx;
  yyjson_val *providers=yyjson_obj_get(yyjson_doc_get_root(c->doc),"providers");
  yyjson_val *provider=yyjson_obj_getn(providers,q->provider.data,q->provider.len);
  pangu_slice base=r->definition ? r->base : setting(provider,"baseUrl",r->base),key=q->api_key;
  char *owned=NULL;
  pg_lease *lease=NULL;
  pg_status acquired=key.len ? PG_NOT_FOUND : pg_service_acquire(c->scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&lease);
  if (acquired==PG_NOMEM) return PANGU_NOMEM;
  if (acquired && acquired!=PG_NOT_FOUND) return PANGU_MODEL_ERROR;
  if (lease) {
    const pg_credentials_service *api=pg_lease_table(lease);
    size_t len=0;
    pg_status st=q->kind==PG_CLASSIFIER && equal(q->provider,(pangu_slice){"openai",6})
        ? classifier_key(c->scope,lease,&owned,&len)
        : api->get_api_key(pg_lease_context(lease),q->provider,&owned,&len);
    pg_lease_release(lease);
    if (st && st!=PG_NOT_FOUND) { free(owned); return st==PG_NOMEM ? PANGU_NOMEM : PANGU_MODEL_ERROR; }
    if (!st) key=(pangu_slice){owned,len};
  }
  if (!key.len) {
    key=setting(provider,"apiKey",r->key);
    if (key.len && key.data[0]=='$') {
      const char *env=getenv(key.data+1);
      key=(pangu_slice){env,env ? strlen(env) : 0};
    }
  }
  buffer url={0};
  while (base.len && base.data[base.len-1]=='/') --base.len;
  pangu_status st=PANGU_OK;
  if (strstr(base.data,"{CLOUDFLARE_ACCOUNT_ID}"))
    st=cloudflare_base(c->scope,&url,base,q->provider,key,0);
  else if (!pg_chat_append(&url,base.data,base.len)) st=PANGU_NOMEM;
  yyjson_val *override=yyjson_obj_getn(yyjson_obj_get(provider,"modelOverrides"),q->id.data,q->id.len);
  pg_provider_headers headers={yyjson_obj_get(provider,"headers"),
      yyjson_obj_get(r->definition,"headers"),yyjson_obj_get(override,"headers"),NULL,NULL,0,NULL};
  if (!st) st=pg_inference_execute(&r->entry,q,&url,key,&headers,c->transport.timeout_ms,out);
  free(url.data);
  free(owned);
  return st;
}
static void inference_release(pangu_slice v) { free((void *)v.data); }
static pangu_status endpoint_error(const pg_model_entry *entry, pangu_slice error,
                                   pangu_model_event_sink sink, void *out) {
  pangu_message failure={.role=PANGU_ASSISTANT,.model=entry->model.id,.provider=entry->model.provider,
      .api=entry->model.api,.stop_reason=PANGU_ERROR,.error=error};
  pangu_assistant_event event={.kind=PANGU_ASSISTANT_ERROR,.reason=PANGU_ERROR};
  pangu_status sent=sink(out,&failure,&event);
  return sent ? sent : PANGU_MODEL_ERROR;
}
static pangu_status request(void *ctx, pangu_core *owner, const pangu_core *input,
                            pangu_model_event_sink sink, void *out) {
  catalog *c = ctx;
  const pangu_model_config *model = pangu_core_active_model(owner);
  if (!model) return PANGU_INVALID;
  pangu_slice key = pangu_core_active_api_key(owner);
  int deepseek = equal(model->provider,(pangu_slice){"deepseek",8});
  size_t index = lookup(c,model->provider,model->id);
  if (index == c->count) {
    if (c->legacy && (deepseek || !model->provider.len))
      return pg_chat_completions(&c->transport,1,NULL,key,owner,input,sink,out,NULL,0,NULL);
    return PANGU_INVALID;
  }
  const route *r = resolve(item_at(c,index));
  if (model->api.len && !equal(model->api,r->entry.model.api)) return PANGU_INVALID;
  int bearer=0;
  if (!key.len && (!r->key.len || equal(r->key,(pangu_slice){"$ANTHROPIC_API_KEY",18})))
    key=anthropic_env(&r->entry,&bearer);
  if (!key.len && r->key.len) {
    key = r->key;
    if (*key.data == '$') {
      const char *env = getenv(key.data+1);
      key = (pangu_slice){env,env ? strlen(env) : 0};
    }
  }
  pg_deepseek_config transport = c->transport;
  buffer url = {0};
  int azure_responses = !strcmp(r->entry.model.api.data,"azure-openai-responses");
  char *vertex_token=NULL;
  yyjson_doc *bedrock_profile=NULL;
  if (!strcmp(r->entry.model.api.data,"bedrock-converse-stream")) {
    yyjson_val *env=provider_env(c,model->provider);
    if (!pangu_core_active_api_key(owner).len &&
        (!r->key.len || equal(r->key,(pangu_slice){"$AWS_BEARER_TOKEN_BEDROCK",25}))) {
      const char *token=pg_bedrock_env(env,"AWS_BEARER_TOKEN_BEDROCK");
      key=(pangu_slice){token,token ? strlen(token) : 0};
    }
    pangu_slice options=pangu_core_active_options(owner);
    pg_scope *scope=named(model->provider,"amazon-bedrock") ? c->scope : NULL;
    pangu_status st=pg_bedrock_profile(scope,env,options,key.len!=0,owner,&bedrock_profile,NULL);
    if (!st) st=pg_bedrock_url(&url,r->base,r->entry.model.id,options,yyjson_doc_get_root(bedrock_profile));
    if (st) {
      yyjson_doc_free(bedrock_profile);
      free(url.data);
      if (st!=PANGU_MODEL_ERROR) return st;
      const char *message="Bedrock AWS profile is missing, invalid or unsupported";
      return endpoint_error(&r->entry,(pangu_slice){message,strlen(message)},sink,out);
    }
    transport.endpoint=(pangu_slice){url.data,url.len};
  } else if (!strcmp(r->entry.model.api.data,"google-vertex")) {
    pangu_status st=pg_vertex_prepare(c->scope,owner,&url,r->base,r->entry.model.id.data,&key,&vertex_token);
    if (st) {
      free(url.data);
      free(vertex_token);
      if (st!=PANGU_MODEL_ERROR) return st;
      const char *message="Vertex requires an API key or valid ADC, project and location";
      return endpoint_error(&r->entry,(pangu_slice){message,strlen(message)},sink,out);
    }
    transport.endpoint=(pangu_slice){url.data,url.len};
  } else if (azure_responses || (equal(model->provider,(pangu_slice){"azure",5}) &&
                          !strcmp(r->entry.model.api.data,"openai-completions"))) {
    pangu_slice error={0};
    pangu_status st=pg_azure_endpoint(&url,r->base,pangu_core_active_options(owner),azure_responses,&error);
    if (st) {
      free(url.data);
      if (st!=PANGU_MODEL_ERROR) return st;
      return endpoint_error(&r->entry,error,sink,out);
    }
    transport.endpoint=(pangu_slice){url.data,url.len};
  } else if (!c->legacy || !deepseek || !transport.endpoint.len) {
    pangu_slice base = r->base;
    while (base.len && base.data[base.len-1] == '/') base.len--;
    const char *api = r->entry.model.api.data;
    const char *path = !strcmp(api,"openai-responses") ? "/responses" : "/chat/completions";
    if (!strcmp(api,"openai-codex-responses")) {
      const char *domain=strstr(base.data,"://");
      const char *pathname=domain ? strchr(domain+3,'/') : NULL;
      size_t n=pathname && pathname<base.data+base.len ? (size_t)(base.data+base.len-pathname) : 0;
      path=n>=16 && !memcmp(pathname+n-16,"/codex/responses",16) ? "" :
           n>=6 && !memcmp(pathname+n-6,"/codex",6) ? "/responses" : "/codex/responses";
    }
    if (!strcmp(api,"pi-messages")) {
      pangu_slice opts=pangu_core_active_options(owner);
      yyjson_doc *options=opts.len ? yyjson_read(opts.data,opts.len,0) : NULL;
      path=yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(options),"debug")) ?
           "/messages?debug=1" : "/messages";
      yyjson_doc_free(options);
    }
    if (!strcmp(api,"mistral-conversations")) path = "/v1/chat/completions";
    if (!strcmp(api,"anthropic-messages"))
      path = base.len >= 3 && !memcmp(base.data+base.len-3,"/v1",3) ? "/messages" : "/v1/messages";
    int gemini = !strcmp(api,"google-generative-ai");
    pangu_slice id = r->entry.model.id;
    if (gemini) {
      if (!id.len || strspn(id.data,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != id.len ||
          !strcmp(id.data,".") || !strcmp(id.data,"..")) return PANGU_INVALID;
      path = ":streamGenerateContent?alt=sse";
    }
    int gateway=equal(model->provider,(pangu_slice){"cloudflare-ai-gateway",21});
    int cloudflare=gateway || equal(model->provider,(pangu_slice){"cloudflare-workers-ai",21});
    if (cloudflare) {
      if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
      pangu_status st=cloudflare_base(c->scope,&url,base,model->provider,key,gateway);
      if (st) {
        free(url.data);
        if (st!=PANGU_MODEL_ERROR) return st;
        const char *message=gateway ? "Cloudflare AI Gateway requires a matching key, account ID and gateway ID" :
                                      "Cloudflare Workers AI requires a matching key and account ID";
        return endpoint_error(&r->entry,(pangu_slice){message,strlen(message)},sink,out);
      }
    }
    int copilot=equal(model->provider,(pangu_slice){"github-copilot",14});
    if (copilot) {
      yyjson_doc *account=NULL;
      pg_status st=pg_copilot_snapshot(c->scope,key,&account);
      if (!st && (!key.len || !pg_copilot_allowed(account,id))) st=PG_INVALID;
      if (!st) st=pg_copilot_base(&url,account,key,base);
      yyjson_doc_free(account);
      if (st) {
        free(url.data);
        if (st==PG_NOMEM) return PANGU_NOMEM;
        const char *message="GitHub Copilot credential or model unavailable";
        return endpoint_error(&r->entry,(pangu_slice){message,strlen(message)},sink,out);
      }
    }
    if ((!cloudflare && !copilot && !pg_chat_append(&url,base.data,base.len)) ||
        (gemini && (!pg_chat_append(&url,"/models/",8) || !pg_chat_append(&url,id.data,id.len))) ||
        !pg_chat_append(&url,path,strlen(path))) {
      free(url.data);
      return PANGU_NOMEM;
    }
    transport.endpoint = (pangu_slice){url.data,url.len};
  }
  pangu_slice metadata = r->entry.model.metadata_json;
  yyjson_doc *doc = yyjson_read(metadata.data,metadata.len,0);
  billing b = {sink,out,yyjson_obj_get(yyjson_doc_get_root(doc),"cost"),1.0};
  if (!strcmp(r->entry.model.api.data,"pi-messages")) b.rates=NULL;
  pg_provider_headers headers={.bearer=bearer,.ws=c->ws};
  headers.compat=yyjson_obj_get(yyjson_doc_get_root(doc),"compat");
  if (c->doc) {
    yyjson_val *providers=yyjson_obj_get(yyjson_doc_get_root(c->doc),"providers");
    yyjson_val *provider=yyjson_obj_getn(providers,model->provider.data,model->provider.len);
    yyjson_val *override=yyjson_obj_getn(yyjson_obj_get(provider,"modelOverrides"),model->id.data,model->id.len);
    headers.provider=yyjson_obj_get(provider,"headers");
    headers.env=yyjson_obj_get(provider,"env");
    headers.override=yyjson_obj_get(override,"headers");
    size_t i,n;
    yyjson_val *definition;
    yyjson_arr_foreach(yyjson_obj_get(provider,"models"),i,n,definition) {
      yyjson_val *type=yyjson_obj_get(definition,"type");
      if ((!type || yyjson_equals_str(type,"chat")) &&
          equal(string_value(yyjson_obj_get(definition,"id")),model->id)) {
        headers.model=yyjson_obj_get(definition,"headers");
        break;
      }
    }
  }
  if (bedrock_profile) headers.env=yyjson_doc_get_root(bedrock_profile);
  buffer federated={0};
  pangu_status status=doc ? PANGU_OK : PANGU_NOMEM;
  if (!status && !key.len && !strcmp(r->entry.model.api.data,"anthropic-messages") &&
      equal(model->provider,(pangu_slice){"anthropic",9})) {
    int header=pg_header_auth(&headers,pangu_core_active_options(owner));
    if (header<0) status=PANGU_INVALID;
    else if (!header && pg_federation_configured()) {
      status=pg_federation_token(&c->federation,&transport,owner,r->base,&federated);
      if (!status) {
        key=(pangu_slice){federated.data,federated.len};
        headers.bearer=1;
      }
    }
  }
  if (!status) status=pg_chat_completions(&transport,deepseek,&r->entry,key,owner,input,
                                         charge,&b,&b.multiplier,vertex_token!=NULL,&headers);
  yyjson_doc_free(bedrock_profile);
  if (federated.data) {
    volatile char *bytes=federated.data;
    for (size_t i=0;i<federated.len;i++) bytes[i]=0;
    free(federated.data);
  }
  if (vertex_token) {
    volatile char *bytes=vertex_token;
    for (size_t i=0; i<key.len; ++i) bytes[i]=0;
    free(vertex_token);
  }
  yyjson_doc_free(doc);
  free(url.data);
  return status;
}
/* Radius snapshots replace the built-in set. Keep explicit user models and
 * apply provider overrides to the account entries, without accepting routing
 * fields from individual remote models. */
static const char radius_default[]="https://radius.pi.dev";
static int radius_valid(yyjson_val *v) {
  pg_model_entry e={0};
  return string_value(yyjson_obj_get(v,"id")).len && string_value(yyjson_obj_get(v,"name")).len &&
      yyjson_is_bool(yyjson_obj_get(v,"reasoning")) && yyjson_is_arr(yyjson_obj_get(v,"input")) &&
      yyjson_is_obj(yyjson_obj_get(v,"cost")) && valid_cost(yyjson_obj_get(v,"cost")) && fields(&e,v);
}
static pg_status radius_snapshot(const char *gateway,yyjson_doc **source,uint64_t started) {
  yyjson_val *root=yyjson_doc_get_root(*source);
  if (!valid_base(string_value(yyjson_obj_get(root,"baseUrl"))) ||
      !yyjson_is_arr(yyjson_obj_get(root,"models"))) return PG_INVALID;
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return PG_NOMEM;
  yyjson_mut_val *obj=yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc,obj);
  yyjson_mut_val *list=obj ? yyjson_mut_obj_add_arr(doc,obj,"models") : NULL;
  uv_timeval64_t now;
  int ok=list && !uv_gettimeofday(&now) &&
      yyjson_mut_obj_add_uint(doc,obj,"startedAtUs",started) &&
      yyjson_mut_obj_add_uint(doc,obj,"checkedAt",(uint64_t)now.tv_sec*1000+now.tv_usec/1000) &&
      yyjson_mut_obj_add_str(doc,obj,"gateway",gateway) &&
      yyjson_mut_obj_add_str(doc,obj,"baseUrl",yyjson_get_str(yyjson_obj_get(root,"baseUrl")));
  size_t i,n;
  yyjson_val *model;
  yyjson_arr_foreach(yyjson_obj_get(root,"models"),i,n,model) {
    if (!ok || !radius_valid(model)) continue;
    yyjson_mut_val *copy=yyjson_mut_arr_add_obj(doc,list);
    const char *keys[]={"id","name","reasoning","input","cost","contextWindow","maxTokens","thinkingLevelMap"};
    ok=copy!=NULL;
    for (size_t k=0;ok && k<sizeof(keys)/sizeof(*keys);++k) {
      yyjson_val *v=yyjson_obj_get(model,keys[k]);
      if (v) ok=yyjson_mut_obj_add_val(doc,copy,keys[k],yyjson_val_mut_copy(doc,v));
    }
  }
  yyjson_doc *clean=ok ? yyjson_mut_doc_imut_copy(doc,NULL) : NULL;
  yyjson_mut_doc_free(doc);
  if (!clean) return PG_NOMEM;
  yyjson_doc_free(*source);
  *source=clean;
  return PG_OK;
}
static pg_status radius_save(pg_lease *lease,pangu_slice id,yyjson_doc *doc,uint64_t started) {
  size_t len=0;
  char *raw=yyjson_write(doc,0,&len);
  if (!raw) return PG_NOMEM;
  const pg_radius_store *store=pg_lease_table(lease);
  pg_status st=store->write(pg_lease_context(lease),id,(pangu_slice){raw,len},started);
  free(raw);
  return st;
}
static int radius_explicit(yyjson_val *p,pangu_slice id) {
  size_t i,n;
  yyjson_val *v;
  yyjson_arr_foreach(yyjson_obj_get(p,"models"),i,n,v)
    if (yyjson_equals_strn(yyjson_obj_get(v,"id"),id.data,id.len)) return 1;
  return 0;
}
static pg_status radius_replace(catalog *c,pangu_slice provider,yyjson_val *root) {
  yyjson_val *providers=yyjson_obj_get(yyjson_doc_get_root(c->doc),"providers");
  yyjson_val *p=yyjson_obj_getn(providers,provider.data,provider.len);
  yyjson_val *models=yyjson_obj_get(root,"models");
  pangu_slice base=string_value(yyjson_obj_get(root,"baseUrl"));
  if (root && (!valid_base(base) || !yyjson_is_arr(models))) return PG_INVALID;
  size_t count=yyjson_arr_size(models);
  if (count) {
    c->dynamic=calloc(count,sizeof(route));
    if (!c->dynamic) return PG_NOMEM;
    route_ref *items=realloc(c->items,(c->count+count)*sizeof(*items));
    if (!items) return PG_NOMEM;
    c->items=items;
  }
  size_t used=0;
  for (size_t j=0;j<c->count;++j) {
    if (!equal(provider,provider_of(c->items[j])) || radius_explicit(p,id_of(c->items[j]))) c->items[used++]=c->items[j];
  }
  c->count=used;
  size_t i,n;
  yyjson_val *v;
  yyjson_arr_foreach(models,i,n,v) {
    if (!radius_valid(v)) continue;
    pangu_slice id=string_value(yyjson_obj_get(v,"id"));
    if (lookup(c,provider,id)!=c->count) continue;
    yyjson_val *over=yyjson_obj_getn(yyjson_obj_get(p,"modelOverrides"),id.data,id.len);
    route *r=&c->dynamic[c->dynamic_count++];
    r->entry.model.id=id;
    r->entry.model.provider=provider;
    r->entry.model.api=(pangu_slice){"pi-messages",11};
    r->base=setting(p,"baseUrl",base);
    r->key=setting(p,"apiKey",(pangu_slice){"$RADIUS_API_KEY",15});
    if (!fields(&r->entry,v) || !fields(&r->entry,over)) return PG_INVALID;
    pg_status st=metadata(&r->entry,p,v,over,(pangu_slice){0});
    if (st) return st;
    c->items[c->count++]=(route_ref){r,0};
  }
  return PG_OK;
}
static pg_status radius_alias(catalog *c,pangu_slice id) {
  size_t n=0;
  for (size_t i=0;i<BUILTIN_COUNT;++i)
    if (equal(field(endpoints[endpoint_index[i]].provider),(pangu_slice){"radius",6})) ++n;
  c->dynamic=calloc(n,sizeof(route));
  if (!c->dynamic) return PG_NOMEM;
  route_ref *items=realloc(c->items,(c->count+n)*sizeof(*items));
  if (!items) return PG_NOMEM;
  c->items=items;
  for (size_t i=0;i<BUILTIN_COUNT;++i) {
    if (!equal(field(endpoints[endpoint_index[i]].provider),(pangu_slice){"radius",6})) continue;
    const route *r=builtin_at(i);
    if (lookup(c,id,r->entry.model.id)!=c->count) continue;
    route *copy=&c->dynamic[n-1];
    *copy=*r;
    copy->entry.model.provider=id;
    c->items[c->count++]=(route_ref){copy,0};
    --n;
  }
  /* Alias metadata is borrowed from the static catalog. */
  return PG_OK;
}
static pg_status radius_load(catalog *c,const pg_radius_config *cfg) {
  pangu_slice id=cfg->provider;
  if (!id.len) id=(pangu_slice){"radius",6};
  if (!id.data || id.len>96 || (id.len==6 ? memcmp(id.data,"radius",6)!=0 :
      id.len<8 || memcmp(id.data,"radius-",7))) return PG_INVALID;
  memcpy(c->radius_id,id.data,id.len);
  if (strspn(c->radius_id,"abcdefghijklmnopqrstuvwxyz0123456789-")!=id.len) return PG_INVALID;
  id.data=c->radius_id;
  pangu_slice input=cfg->gateway;
  if (!input.len) input=(pangu_slice){radius_default,sizeof(radius_default)-1};
  if (!input.data || input.len>2048 || memchr(input.data,0,input.len)) return PG_INVALID;
  while (input.len && input.data[input.len-1]=='/') --input.len;
  char gateway[2060];
  int scheme=(input.len>=8 && !memcmp(input.data,"https://",8)) ||
             (input.len>=7 && !memcmp(input.data,"http://",7));
  int n=snprintf(gateway,sizeof(gateway),"%s%.*s",scheme ? "" : "https://",(int)input.len,input.data);
  if (n<=0 || !valid_base((pangu_slice){gateway,(size_t)n})) return PG_INVALID;
  int custom=strcmp(gateway,radius_default)!=0;
  pg_lease *lease=NULL;
  pg_status st=pg_service_acquire(c->scope,PG_NAME(PG_RADIUS_STORE),1,&lease);
  if (st && st!=PG_NOT_FOUND) return st;
  uv_timeval64_t now;
  if (uv_gettimeofday(&now)) { st=PG_FAILED; goto done; }
  uint64_t started=(uint64_t)now.tv_sec*1000000+now.tv_usec;
  int legacy=0,remote=0;
  if (lease) {
    const pg_radius_store *store=pg_lease_table(lease);
    st=store->read(pg_lease_context(lease),id,&c->radius,&legacy);
    if (st==PG_NOMEM) goto done;
    if (st || (!legacy && !yyjson_equals_str(yyjson_obj_get(yyjson_doc_get_root(c->radius),"gateway"),gateway))) {
      yyjson_doc_free(c->radius);
      c->radius=NULL;
    }
  }
  if (cfg->allow_network) {
    yyjson_doc *fresh=NULL;
    st=pg_radius_fetch(c->scope,cfg,id,gateway,&fresh);
    if (!st) {
      yyjson_doc_free(c->radius);
      c->radius=fresh;
      remote=1;
      legacy=0;
    } else if (st!=PG_NOT_FOUND) goto done;
  }
  if (c->radius && (legacy || remote)) {
    st=radius_snapshot(gateway,&c->radius,started);
    if (st && (remote || st==PG_NOMEM)) goto done;
    if (st || (legacy && !yyjson_arr_size(yyjson_obj_get(yyjson_doc_get_root(c->radius),"models")))) {
      yyjson_doc_free(c->radius);
      c->radius=NULL;
    }
  }
  yyjson_val *root=yyjson_doc_get_root(c->radius);
  st=PG_OK;
  if ((root || custom || id.len!=6) && writable_items(c,c->count)) {
    st=PG_NOMEM;
    goto done;
  }
  if (root || custom) st=radius_replace(c,id,root);
  else if (id.len!=6) st=radius_alias(c,id);
  if (!st && cfg->cancel && cfg->cancel(cfg->ctx)) st=PG_CLOSED;
  if (!st && lease && root && (legacy || remote)) st=radius_save(lease,id,c->radius,started);
done:
  if (lease) pg_lease_release(lease);
  return st;
}
static pg_status install_catalog(pg_scope *scope, const pg_catalog_config *cfg,
                              const pg_deepseek_config *legacy,const pg_radius_config *radius) {
  if (!cfg || (!cfg->json.data && cfg->json.len) || cfg->timeout_ms < 0) return PG_INVALID;
  catalog *c = calloc(1,sizeof(*c));
  if (!c) return PG_NOMEM;
  if (uv_mutex_init(&c->federation.mutex)) { free(c); return PG_FAILED; }
  c->scope = scope;
  c->legacy = legacy != NULL;
  c->transport = legacy ? *legacy : (pg_deepseek_config){.timeout_ms=cfg->timeout_ms,
                                      .poll=cfg->poll,.poll_ctx=cfg->poll_ctx};
  pg_status st = parse(c,cfg);
  /* Account filtering affects enumeration and find, not just dispatch.
   * Do not make an unrelated provider dependent on the user's auth file. */
  if (!st) {
    yyjson_doc *account=NULL;
    pg_status read=pg_copilot_snapshot(scope,(pangu_slice){0},&account);
    if (read==PG_NOMEM) st=read;
    if (account && writable_items(c,c->count)) {
      yyjson_doc_free(account);
      st=PG_NOMEM;
    } else if (account) {
      size_t used=0;
      for (size_t i=0; i<c->count; ++i) {
        if (!equal(provider_of(item_at(c,i)),(pangu_slice){"github-copilot",14}) ||
            pg_copilot_allowed(account,id_of(c->items[i])))
          c->items[used++]=c->items[i];
      }
      c->count=used;
      yyjson_doc_free(account);
    }
  }
  if (!st) st=filter_tasks(c);
  if (!st) st = pg_chat_init();
  if (!st) st=pg_ws_create(&c->ws);
  if (!st) st=radius_load(c,radius);
  if (!st) st = pg_scope_defer(scope,dispose,c);
  if (st) { dispose(c); return st; }
  c->oauth.poll = c->transport.poll;
  c->oauth.poll_ctx = c->transport.poll_ctx;
  st = pg_oauth_plugin.apply(scope,&c->oauth,sizeof(c->oauth));
  if (!st) st=pg_device_login_plugin.apply(scope,NULL,0);
  if (!st) st=pg_virtual_registry_install(scope);
  if (st) return st;
  static const pg_available_models_service available={check_auth,visit_available};
  st=pg_service_register(scope,PG_NAME(PG_AVAILABLE_MODELS_SERVICE),1,&available,c);
  if (st) return st;
  static const pg_model_sessions_service sessions={pg_ws_close};
  st=pg_service_register(scope,PG_NAME(PG_MODEL_SESSIONS_SERVICE),1,&sessions,c->ws);
  if (st) return st;
  static const pg_model_service model = {request};
  static const pg_inference_service tasks={inference_count,inference_at,inference_run,inference_release};
  st=pg_service_register(scope,PG_NAME(PG_INFERENCE_SERVICE),1,&tasks,c);
  if (st) return st;
  st = pg_service_register(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&registry,c);
  return st ? st : pg_service_register(scope,PG_NAME(PG_MODEL_SERVICE),1,&model,c);
}
pg_status pg_catalog_install(pg_scope *scope,const pg_catalog_config *cfg,const pg_deepseek_config *legacy) {
  return install_catalog(scope,cfg,legacy,&(pg_radius_config){0});
}
static pg_status install_radius(pg_scope *scope,const void *config,size_t size) {
  const pg_radius_config *cfg=config;
  if (!cfg || size!=sizeof(*cfg)) return PG_INVALID;
  return install_catalog(scope,&cfg->catalog,NULL,cfg);
}
const pg_plugin pg_radius_catalog_plugin={
    PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.model.radius",18},NULL,0,install_radius};
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  if (!config && !size) return pg_catalog_install(scope,&(pg_catalog_config){0},NULL);
  if (size != sizeof(pg_catalog_config)) return PG_INVALID;
  return pg_catalog_install(scope,config,NULL);
}
const pg_plugin pg_model_catalog_plugin = {
    PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.model.catalog",19},NULL,0,install};
