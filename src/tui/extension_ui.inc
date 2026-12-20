/* pg_ui_service visits borrow everything. Retain only copied strings and
 * monotonically assigned item IDs, never extension function pointers. */
typedef struct {
  presentation *p;
  uint64_t request, notification;
  pg_overlay *next;
  char *panel;
  size_t len;
} ui_frame;

static char *ui_copy(pg_name s) {
  if (s.size == SIZE_MAX) return NULL;
  char *text = malloc(s.size+1);
  if (text) {
    if (s.size) memcpy(text,s.data,s.size);
    text[s.size] = 0;
  }
  return text;
}

static pg_status ui_visit(void *ctx, const pg_ui_item *item) {
  ui_frame *f = ctx;
  if (item->kind >= PG_UI_SELECT && item->kind <= PG_UI_INPUT) {
    if (f->request) return PG_OK;
    f->request = item->id;
    if (f->p->question == item->id) return PG_OK;
    pg_overlay *o = f->next = calloc(1,sizeof *o);
    if (!o) return PG_NOMEM;
    o->id = item->id;
    o->confirm = item->kind == PG_UI_CONFIRM;
    o->editor = pg_editor_create();
    o->count = o->confirm ? 2 : item->count;
    const char *hint = o->confirm ? " [y/n, Esc]" :
                       o->count ? " [Up/Down, Enter, Esc]" : " [Enter, Esc]";
    if (!o->editor || item->text.size > SIZE_MAX - strlen(hint) - 1) return PG_NOMEM;
    o->label = malloc(item->text.size + strlen(hint) + 1);
    if (!o->label) return PG_NOMEM;
    if (item->text.size) memcpy(o->label,item->text.data,item->text.size);
    strcpy(o->label+item->text.size,hint);
    if (o->count) {
      o->choices = calloc(o->count,sizeof *o->choices);
      if (!o->choices) return PG_NOMEM;
      for (size_t i = 0; i < o->count; i++) {
        pg_name value = o->confirm ? (i ? PG_NAME("yes") : PG_NAME("no")) : item->choices[i];
        o->choices[i] = ui_copy(value);
        if (!o->choices[i]) return PG_NOMEM;
      }
    }
    return PG_OK;
  }
  if (item->kind == PG_UI_NOTIFY) {
    if (f->notification) return PG_OK;
    f->notification = item->id;
  }
  const char *tag = item->kind == PG_UI_STATUS ? "Status" :
                    item->kind == PG_UI_TOOL ? "Tool" :
                    item->kind == PG_UI_PANEL ? "Panel" : "Notice";
  pg_name parts[] = {{tag,strlen(tag)},PG_NAME(" "),item->owner,
                     PG_NAME("/"),item->key,PG_NAME(": "),item->text,PG_NAME("\n")};
  size_t n = f->len;
  for (size_t i=0;i<sizeof parts/sizeof *parts;i++) {
    if (parts[i].size >= SIZE_MAX-n) return PG_NOMEM;
    n += parts[i].size;
  }
  char *buf = realloc(f->panel,n+1);
  if (!buf) return PG_NOMEM;
  f->panel = buf;
  for (size_t i=0;i<sizeof parts/sizeof *parts;i++) {
    if (parts[i].size) memcpy(buf+f->len,parts[i].data,parts[i].size);
    f->len += parts[i].size;
  }
  buf[n] = 0;
  return PG_OK;
}

static void ui_poll(presentation *p, int stopping) {
  pg_lease *lease = NULL;
  ui_frame f = {.p=p};
  const pg_ui_service *api = NULL;
  void *ctx = NULL;
  if (pg_service_acquire(p->scope,PG_NAME(PG_UI_SERVICE),1,&lease) == PG_OK) {
    api = pg_lease_table(lease);
    ctx = pg_lease_context(lease);
    if (!stopping && api && api->list && api->answer &&
        api->list(ctx,ui_visit,&f) != PG_OK) {
      pg_overlay_free(f.next);
      free(f.panel);
      pg_lease_release(lease);
      return;
    }
  }
  pg_overlay *o = pg_overlay_take(p->chat,f.request);
  if (o) {
    p->question = 0;
    if (api && api->answer && (stopping || o->id == f.request)) {
      pg_name response = {0};
      int cancel = stopping || o->done < 0;
      if (!cancel) {
        if (o->count) {
          response.data = o->choices[o->selected];
          response.size = strlen(response.data);
        } else response.data = pg_editor_text(o->editor,&response.size);
      }
      pg_status z = api->answer(ctx,o->id,cancel,response);
      if (z && !stopping) diagnostic(p,"Extension reply failed",z);
    }
    pg_overlay_free(o);
  }
  pg_overlay_panel(p->chat,f.panel);
  if (f.next) {
    if (pg_overlay_open(p->chat,f.next)) p->question = f.next->id;
    else pg_overlay_free(f.next);
  }
  if (f.notification && !p->question && api && api->answer) {
    if (p->notification != f.notification) {
      p->notification = f.notification;
      p->notification_at = uv_hrtime();
    } else if (uv_hrtime()-p->notification_at >= 2500000000ull) {
      api->answer(ctx,f.notification,0,(pg_name){0});
    }
  }
  if (lease) pg_lease_release(lease);
}

typedef struct {
  presentation *p;
  const pangu_event *event;
  int rendered;
} tool_view;

static pg_status render_tool(void *ctx, const pg_ui_item *item) {
  tool_view *v = ctx;
  if (v->rendered || item->kind != PG_UI_TOOL) return PG_OK;
  pangu_content call = *v->event->tool_call;
  if (call.name.len != item->key.size || memcmp(call.name.data,item->key.data,call.name.len))
    return PG_OK;
  /* Preserve the canonical tool name on the persisted result and approval.
   * The extension title is only valid for the duration of this event. */
  pangu_event display = *v->event;
  call.name = (pangu_slice){item->text.data,item->text.size};
  display.tool_call = &call;
  pg_tui_core_event(v->p->chat,NULL,&display);
  v->rendered = 1;
  return PG_OK;
}

static void display_event(presentation *p, const pangu_event *event) {
  tool_view v = {p,event,0};
  pg_lease *lease = NULL;
  if (event->tool_call && (event->kind == PANGU_TOOL_START || event->kind == PANGU_TOOL_UPDATE) &&
      pg_service_acquire(p->scope,PG_NAME(PG_UI_SERVICE),1,&lease) == PG_OK) {
    const pg_ui_service *api = pg_lease_table(lease);
    if (api && api->list) api->list(pg_lease_context(lease),render_tool,&v);
    pg_lease_release(lease);
  }
  if (!v.rendered) pg_tui_core_event(p->chat,NULL,event);
}
