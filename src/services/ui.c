/* Pi ExtensionUIContext adapted to synchronous owner-thread polling. */
#include <pangu/services/ui.h>
#include <stdlib.h>
#include <string.h>
typedef struct entry entry;
typedef struct { entry *head; uint64_t serial; int visiting; } hub;
typedef struct { hub *ui; pg_name owner; int closed; } channel;
struct entry {
  entry *next;
  channel *source;
  pg_ui_item item;
  pg_ui_reply reply;
  void *ctx;
  pg_name choices[];
};
static int valid(pg_name n) {
  return !n.size || (n.data && n.size < SIZE_MAX && !memchr(n.data,0,n.size));
}
static int same(pg_name a, pg_name b) {
  return a.size == b.size && (!a.size || !memcmp(a.data,b.data,a.size));
}
static pg_name copy(pg_name n) {
  char *s = malloc(n.size+1);
  if (!s) return (pg_name){0};
  if (n.size) memcpy(s,n.data,n.size);
  s[n.size] = 0;
  return (pg_name){s,n.size};
}
static void discard(entry *e) {
  for (size_t i=0;i<e->item.count;i++) free((void *)e->choices[i].data);
  free((void *)e->item.key.data);
  free((void *)e->item.text.data);
  free(e);
}
static void close_channel(void *arg) {
  channel *c=arg;
  c->closed=1;
  entry *pending=NULL;
  for (entry **p=&c->ui->head;*p;) {
    entry *e=*p;
    if (e->source!=c) { p=&e->next; continue; }
    *p=e->next;
    e->next=pending;
    pending=e;
  }
  while (pending) {
    entry *e=pending;
    pending=e->next;
    if (e->reply) e->reply(e->ctx,e->item.id,1,(pg_name){0});
    discard(e);
  }
  free((void *)c->owner.data);
  free(c);
}
static pg_status bind_channel(void *ctx,pg_scope *scope,pg_name owner,void **out) {
  if (!ctx || !scope || !out || !owner.size || !valid(owner)) return PG_INVALID;
  *out=NULL;
  channel *c=calloc(1,sizeof(*c));
  if (!c) return PG_NOMEM;
  c->ui=ctx;
  c->owner=copy(owner);
  pg_status st=c->owner.data ? pg_scope_defer(scope,close_channel,c) : PG_NOMEM;
  if (st) close_channel(c);
  else *out=c;
  return st;
}
static pg_status post(void *arg,const pg_ui_item *v,pg_ui_reply reply,void *ctx,uint64_t *id) {
  channel *c=arg;
  if (!c || !v || v->kind<PG_UI_NOTIFY || v->kind>PG_UI_TOOL ||
      !valid(v->text) || !valid(v->key) ||
      (v->kind>=PG_UI_STATUS && !v->key.size) ||
      ((v->kind>=PG_UI_SELECT && v->kind<=PG_UI_INPUT)!=!!reply) ||
      ((v->kind==PG_UI_SELECT)!=!!v->count) || (v->count && !v->choices) ||
      v->count>(SIZE_MAX-sizeof(entry))/sizeof(pg_name)) return PG_INVALID;
  if (c->closed) return PG_CLOSED;
  hub *h=c->ui;
  if (h->visiting || h->serial==UINT64_MAX) return PG_FAILED;
  entry **p=&h->head;
  while (*p) {
    if (v->kind>=PG_UI_STATUS && (*p)->source==c && (*p)->item.kind==v->kind &&
        same((*p)->item.key,v->key)) break;
    p=&(*p)->next;
  }
  entry *old=*p;
  if (v->kind>=PG_UI_STATUS && !v->text.size) {
    if (old) { *p=old->next; discard(old); }
    if (id) *id=0;
    return PG_OK;
  }
  entry *e=calloc(1,sizeof(*e)+v->count*sizeof(pg_name));
  if (!e) return PG_NOMEM;
  e->source=c;
  e->reply=reply;
  e->ctx=ctx;
  e->item=(pg_ui_item){++h->serial,v->kind,c->owner,copy(v->key),copy(v->text),e->choices,0};
  if (!e->item.key.data || !e->item.text.data) { discard(e); return PG_NOMEM; }
  for (size_t i=0;i<v->count;i++) {
    if (!valid(v->choices[i])) { discard(e); return PG_INVALID; }
    e->choices[i]=copy(v->choices[i]);
    if (!e->choices[i].data) { discard(e); return PG_NOMEM; }
    e->item.count++;
  }
  if (old) { e->next=old->next; discard(old); }
  *p=e;
  if (id) *id=e->item.id;
  return PG_OK;
}
static pg_status list(void *arg,pg_ui_visit visit,void *ctx) {
  hub *h=arg;
  if (!h || !visit || h->visiting) return PG_INVALID;
  h->visiting=1;
  pg_status st=PG_OK;
  for (entry *e=h->head;e && !st;e=e->next) st=visit(ctx,&e->item);
  h->visiting=0;
  return st;
}
static pg_status answer(void *arg,uint64_t id,int cancel,pg_name value) {
  hub *h=arg;
  if (!h || !valid(value) || h->visiting) return PG_INVALID;
  entry **p=&h->head;
  while (*p && (*p)->item.id!=id) p=&(*p)->next;
  entry *e=*p;
  if (!e) return PG_NOT_FOUND;
  if (e->item.kind>=PG_UI_STATUS) return PG_INVALID;
  if (!cancel && e->item.kind==PG_UI_CONFIRM &&
      !same(value,PG_NAME("yes")) && !same(value,PG_NAME("no"))) return PG_INVALID;
  if (!cancel && e->item.kind==PG_UI_SELECT) {
    size_t i=0;
    while (i<e->item.count && !same(e->choices[i],value)) i++;
    if (i==e->item.count) return PG_INVALID;
  }
  *p=e->next;
  if (e->reply) e->reply(e->ctx,id,cancel,cancel ? (pg_name){0} : value);
  discard(e);
  return PG_OK;
}
static pg_status install(pg_scope *scope,const void *cfg,size_t size) {
  static const pg_ui_service api={bind_channel,post,list,answer};
  if (cfg || size) return PG_INVALID;
  hub *h=calloc(1,sizeof(*h));
  if (!h) return PG_NOMEM;
  pg_status st=pg_scope_defer(scope,free,h);
  if (st) { free(h); return st; }
  return pg_service_register(scope,PG_NAME(PG_UI_SERVICE),1,&api,h);
}
const pg_plugin pg_ui_plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),{"pangu.ui",8},NULL,0,install};
