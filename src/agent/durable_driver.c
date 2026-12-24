/* Pi d5b3de22 harness/{submissions,generation,tool}.ts. Each branch turn
 * gets a conversation seeded from the selected committed projection. */
#include "durable_internal.h"
#include <pangu/agent/plugin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pangu_status mapped(pg_durable_status z) {
  if (z == PG_DURABLE_OK) return PANGU_OK;
  if (z == PG_DURABLE_NOMEM) return PANGU_NOMEM;
  if (z == PG_DURABLE_BUSY) return PANGU_BUSY;
  if (z == PG_DURABLE_CANCELLED) return PANGU_CANCELLED;
  return PANGU_MODEL_ERROR;
}
static void cancel(void *ctx, pangu_core *draft) {
  pg_durable *d = ctx;
  pangu_core_cancel(draft);
  if (d->active_model && d->active_model->running)
    pangu_core_cancel(d->active_model->running);
  if (d->active_tool && d->active_tool->running)
    pangu_core_cancel(d->active_tool->running);
}

static pangu_status same(const pangu_message *a, const pangu_message *b) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc) return PANGU_NOMEM;
  yyjson_mut_val *x = pg_encode_message(doc,a), *y = pg_encode_message(doc,b);
  pangu_status z = !x || !y ? PANGU_NOMEM :
      yyjson_mut_equals(x,y) ? PANGU_OK : PANGU_INVALID;
  yyjson_mut_doc_free(doc);
  return z;
}
static pangu_status run_turn(pg_durable *d, pangu_session *s, pangu_core *draft,
                              const pangu_message *m, size_t n, char *key, pangu_queue_kind kind,
                              size_t offset, size_t queued) {
  size_t base = pangu_core_message_count(draft);
  size_t len = strlen(key);
  uint64_t cid = 0, sid = 0;
  for (size_t i = 0; i < d->sub_count; ++i) {
    pg_d_sub *sub = &d->subs[i];
    if (sub->request_id_len == len && !memcmp(sub->request_id,key,len)) {
      cid = sub->conversation_id;
      sid = sub->id;
      break;
    }
  }
  if (!sid) {
    int continuing = !n;
    if (!n) {
      if (!base || pangu_core_message_at(draft,base-1)->role != PANGU_USER)
        return PANGU_INVALID;
      m = pangu_core_message_at(draft,base-1);
      n = 1;
    }
    pg_durable_status z = pg_durable_create_conversation(d,0,&cid);
    if (z) return mapped(z);
    pg_d_conv *c = pg_d_find_conv(d,cid);
    size_t prior = base - continuing;
    for (size_t i=0;i<prior;++i) {
      pangu_status rc = pangu_core_append(c->messages,pangu_core_message_at(draft,i));
      if (rc) return rc;
    }
    for (size_t i=0;i<n-1;++i) {
      pangu_status rc = pangu_core_append(c->messages,m+i);
      if (rc) return rc;
    }
    pg_durable_submission_draft sub = {.message=m+n-1,.request_id={key,len}};
    z = pg_durable_submit(d,cid,&sub,&sid);
    if (z) return mapped(z);
  } else {
    pg_d_sub *sub = pg_d_find_sub(d,sid);
    const pangu_core *saved = pg_durable_messages(d,cid);
    if (sub->entry_id < base || (n && n != sub->entry_id-base) ||
        sub->entry_id > pangu_core_message_count(saved)) return PANGU_INVALID;
    for (size_t i=0;i<base+n;++i) {
      pangu_status rc = same(i<base ? pangu_core_message_at(draft,i) : m+i-base,
                             pangu_core_message_at(saved,i));
      if (rc) return rc;
    }
  }
  pg_d_conv *conv=pg_d_find_conv(d,cid);
  if (!conv) return PANGU_MODEL_ERROR;
  d->driver_session=s;
  d->driver_initial_steering=kind==PANGU_STEERING ? queued : 0;
  for (size_t j=0;j<conv->steering_count;++j) {
    const pangu_message *head=pangu_core_queue_at(s->accepted,PANGU_STEERING,
                                                   d->driver_initial_steering+j);
    if (!head || conv->steered[j]<pg_d_find_sub(d,sid)->entry_id) return PANGU_INVALID;
    pangu_status rc=same(head,pangu_core_message_at(conv->messages,conv->steered[j]));
    if (rc) return rc;
  }
  d->driver_conversation = cid;
  int stopping = 0;
  for (;;) {
    pg_d_sub *sub = pg_d_find_sub(d,sid);
    if (!sub) return PANGU_MODEL_ERROR;
    if (s->cancel_requested && !stopping) {
      if (sub->status == PG_SUBMISSION_PLACED) {
        pg_durable_status z = pg_durable_cancel_task(d,sub->generation_task_id,
                                                     (pangu_slice){"cancelled",9});
        if (z) return mapped(z);
      }
      stopping = 1;
      /* Persistence can rebuild submission storage. Resolve by id again. */
      continue;
    }
    if (sub->status != PG_SUBMISSION_PLACED) {
      pg_durable_submission_status status = sub->status;
      const pangu_core *saved = pg_durable_messages(d,cid);
      if (pangu_core_message_count(saved) > base) {
        conv = pg_d_find_conv(d,cid);
        if (!conv) return PANGU_MODEL_ERROR;
        pangu_status rc = pg_driver_publish(s,saved,base,kind,offset,queued,
                                           conv->steered,conv->steering_count);
        if (rc) return rc;
      }
      if (stopping) return PANGU_CANCELLED;
      return status == PG_SUBMISSION_DONE ? PANGU_OK : PANGU_MODEL_ERROR;
    }
    int progress = 0;
    pg_durable_status z = pg_durable_step(d,&progress);
    if (z) return mapped(z);
    if (!progress) return PANGU_BUSY;
  }
}
static int field(const char **cursor, char delimiter, size_t *out) {
  const char *p=*cursor;
  size_t value=0;
  if (*p<'0' || *p>'9') return 0;
  while (*p>='0' && *p<='9') {
    unsigned digit=(unsigned)(*p++-'0');
    if (value>(SIZE_MAX-digit)/10) return 0;
    value=value*10+digit;
  }
  if (*p!=delimiter) return 0;
  *out=value;
  *cursor=p+1;
  return 1;
}

/* Bind the selected prefix to its submission, so a crash followed by a
 * re-open never absorbs newer messages into an already journalled ALL batch.
 * Legacy non-queue request ids remain byte-for-byte compatible. */
static pangu_status batch(pg_durable *d, pangu_session *s,
                          const pangu_message *m, size_t n, char *key, size_t len) {
  size_t base = pangu_core_message_count(s->committed);
  size_t offset = n, queued = 0;
  pangu_queue_kind kind = PANGU_STEERING;
  size_t prefix = (size_t)snprintf(key,len+192,"mail:%zu:%zu:%llu:%s:",len,
      s->tree.count,(unsigned long long)s->tree.leaf,s->path);
  for (size_t i=0;i<d->sub_count;++i) {
    pg_d_sub *sub = &d->subs[i];
    if (sub->request_id_len <= prefix || memcmp(sub->request_id,key,prefix)) continue;
    size_t tail = sub->request_id_len-prefix;
    if (tail >= len+192-prefix) return PANGU_INVALID;
    memcpy(key+prefix,sub->request_id+prefix,tail);
    key[prefix+tail]=0;
    size_t k;
    const char *cursor=key+prefix;
    if (!field(&cursor,':',&k) || !field(&cursor,':',&offset) ||
        !field(&cursor,0,&queued) || cursor!=key+prefix+tail+1 ||
        k>PANGU_FOLLOW_UP || !queued ||
        (n && n!=offset)) return PANGU_INVALID;
    kind=(pangu_queue_kind)k;
    const pangu_core *saved=pg_durable_messages(d,sub->conversation_id);
    size_t total=pangu_core_message_count(saved);
    if (base>total || offset>total-base || queued>total-base-offset ||
        sub->entry_id != base+offset+queued ||
        queued>pangu_core_queue_count(s->accepted,kind)) return PANGU_INVALID;
    for (size_t j=0;j<offset+queued;++j) {
      if (j<offset && !n) continue;
      const pangu_message *input=j<offset ? m+j :
          pangu_core_queue_at(s->accepted,kind,j-offset);
      pangu_status rc=same(input,pangu_core_message_at(saved,base+j));
      if (rc) return rc;
    }
    return run_turn(d,s,s->committed,NULL,0,key,kind,offset,queued);
  }
  char *legacy=malloc(len+96);
  if (!legacy) return PANGU_NOMEM;
  size_t bytes=(size_t)snprintf(legacy,len+96,"session:%zu:%llu:%s",
      s->tree.count,(unsigned long long)s->tree.leaf,s->path);
  int resume=0;
  for (size_t i=0;i<d->sub_count;++i)
    if (d->subs[i].request_id_len==bytes && !memcmp(d->subs[i].request_id,legacy,bytes))
      resume=1;
  if (!n && !pangu_core_queue_count(s->accepted,kind) &&
      (!base || pangu_core_message_at(s->committed,base-1)->role!=PANGU_USER))
    kind=PANGU_FOLLOW_UP;
  queued=pangu_core_queue_count(s->accepted,kind);
  if (resume || !queued) {
    pangu_status rc=run_turn(d,s,s->committed,m,n,legacy,kind,0,0);
    free(legacy);
    return rc;
  }
  free(legacy);
  pangu_queue_mode mode=PANGU_QUEUE_ONE;
  pangu_core_get_queue_mode(s->accepted,kind,&mode);
  if (mode==PANGU_QUEUE_ONE) queued=1;
  if (n>SIZE_MAX-queued) return PANGU_NOMEM;
  pangu_message *inputs=calloc(n+queued,sizeof(*inputs));
  if (!inputs) return PANGU_NOMEM;
  if (n) memcpy(inputs,m,n*sizeof(*m));
  for (size_t i=0;i<queued;++i)
    inputs[n+i]=*pangu_core_queue_at(s->accepted,kind,i);
  snprintf(key+prefix,len+192-prefix,"%u:%zu:%zu",(unsigned)kind,n,queued);
  pangu_status rc=run_turn(d,s,s->committed,inputs,n+queued,key,kind,offset,queued);
  free(inputs);
  return rc;
}

static pangu_status run(void *ctx, pangu_core *draft, const pangu_message *m,
                         size_t n, const pangu_loop_config *cfg) {
  pg_durable *d = ctx;
  pangu_session *s = pg_driver_session(draft);
  if (!s || !cfg || (n && !m) || (cfg->tool_count && !cfg->tools))
    return PANGU_INVALID;
  if (d->driver_conversation || d->has_loop_cfg) return PANGU_BUSY;
  if (!s->path || !*s->path) {
    s->run_error = PG_SESSION_INVALID;
    return PANGU_INVALID;
  }
  size_t len = strlen(s->path);
  if (len > SIZE_MAX-192) return PANGU_NOMEM;
  char *key = malloc(len+192);
  if (!key) return PANGU_NOMEM;
  pg_durable_tool *tools = cfg->tool_count ? calloc(cfg->tool_count,sizeof(*tools)) : NULL;
  if (cfg->tool_count && !tools) { free(key); return PANGU_NOMEM; }
  for (size_t i=0;i<cfg->tool_count;++i)
    tools[i] = (pg_durable_tool){.tool=cfg->tools[i],.replay=PG_TOOL_REPLAY_UNSAFE};
  pangu_status rc = mapped(pg_durable_set_execution(d,cfg,tools,cfg->tool_count,NULL));
  if (!rc) {
    do {
      rc = batch(d,s,m,n,key,len);
      if (rc || s->cancel_requested) break;
      m = NULL;
      n = 0;
    } while (pangu_core_queue_count(s->accepted,PANGU_STEERING) ||
             pangu_core_queue_count(s->accepted,PANGU_FOLLOW_UP));
    if (!rc && s->cancel_requested) rc = PANGU_CANCELLED;
    if (rc == PANGU_INVALID) s->run_error = PG_SESSION_INVALID;
    d->driver_session = NULL;
    d->driver_conversation = 0;
    d->tools = NULL;
    d->tool_count = 0;
    d->has_loop_cfg = 0;
    d->loop_cfg = (pangu_loop_config){0};
  }
  free(tools);
  free(key);
  return rc;
}
static pg_status create(void *ctx, pg_scope *scope, const pg_session_options *o,
                         pg_execution_driver *out) {
  (void)scope;
  const pg_durable *d = ctx;
  if (!o || !out || !d || d->readonly || d->backend == PG_DURABLE_STORE_MEMORY ||
      o->backend == PG_STORE_MEMORY || !o->path.data || !o->path.len ||
      o->path.len == SIZE_MAX || memchr(o->path.data, 0, o->path.len))
    return PG_INVALID;
  *out = (pg_execution_driver){ctx,run,cancel};
  return PG_OK;
}
static pg_status install(pg_scope *scope,const void *config,size_t size) {
  if (config || size) return PG_INVALID;
  const pg_lease *lease = pg_scope_dependency(scope,0);
  if (!pg_d_is_native(pg_lease_table(lease))) return PG_ABI;
  static const pg_driver_factory factory = {sizeof(factory),create};
  return pg_service_register(scope,PG_NAME(PG_DRIVER_SERVICE),PG_DRIVER_ABI,
                             &factory,pg_lease_context(lease));
}
const pg_plugin *pg_agent_durable_driver_plugin(void) {
  static const pg_dependency dep = {
      {PG_DURABLE_SERVICE,sizeof(PG_DURABLE_SERVICE)-1},PG_DURABLE_ABI};
  static const pg_plugin plugin = {PANGU_SERVICES_ABI,sizeof(plugin),
      {"pangu.driver.durable",sizeof("pangu.driver.durable")-1},&dep,1,install};
  return &plugin;
}
