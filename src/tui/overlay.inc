void pg_overlay_free(pg_overlay *o) {
  if (!o) return;
  if (o->choices)
    for (size_t i = 0; i < o->count; i++) free(o->choices[i]);
  free(o->choices);
  free(o->label);
  pg_editor_destroy(o->editor);
  free(o);
}

int pg_overlay_open(pangu_tui_chat *c, pg_overlay *o) {
  uv_mutex_lock(&c->mutex);
  int ok = c->started && !c->quit && !c->preview && !c->overlay &&
           !c->approval_id && !c->picker_on && !c->presult_set &&
           !c->menu && !c->completion && !c->tsearch && !c->head;
  if (ok) {
    c->overlay = o;
    c->t_dirty = 1;
    render(c);
  }
  uv_mutex_unlock(&c->mutex);
  return ok;
}

pg_overlay *pg_overlay_take(pangu_tui_chat *c, uint64_t current) {
  uv_mutex_lock(&c->mutex);
  pg_overlay *o = c->overlay;
  if (o && (o->done || o->id != current)) {
    c->overlay = NULL;
    c->t_dirty = 1;
    render(c);
  } else o = NULL;
  uv_mutex_unlock(&c->mutex);
  return o;
}

void pg_overlay_panel(pangu_tui_chat *c, char *owned) {
  uv_mutex_lock(&c->mutex);
  if ((owned || c->panel) && (!owned || !c->panel || strcmp(owned,c->panel))) {
    free(c->panel);
    c->panel = owned;
    owned = NULL;
    c->t_dirty = 1;
    render(c);
  }
  uv_mutex_unlock(&c->mutex);
  free(owned);
}

static size_t panel_rows(pangu_tui_chat *c, unsigned rows, unsigned cols, int draw) {
  size_t limit = rows > 4 ? (rows - 2) / 2 : 1;
  size_t n = 0;
  pg_overlay *o = c->overlay;
  if (o && !c->approval_id) {
    if (draw) {
      clip(c,o->label,strlen(o->label),cols-1);
      str(c,"\r\n");
      if (o->count) {
        str(c,"> ");
        const char *choice = o->choices[o->selected];
        clip(c,choice,strlen(choice),cols-3);
        str(c,"\r\n");
      }
    }
    return 1 + !!o->count;
  }
  const char *line = c->panel;
  while (line && *line && n < limit) {
    size_t len = strcspn(line,"\n");
    if (draw) { clip(c,line,len,cols-1); str(c,"\r\n"); }
    n++;
    line += len;
    if (*line) line++;
  }
  return n;
}

static void overlay_input(pangu_tui_chat *c, const uint8_t *d, size_t n, int paste) {
  pg_overlay *o = c->overlay;
  if (!n && !paste) { c->quit = c->cancel = 1; o->done = -1; return; }
  if (o->done) return;
#define KEY(k) (!paste && pangu_tui_matches_key(d,n,k))
  if (KEY("escape") || KEY("ctrl+c")) o->done = -1;
  else if (KEY("ctrl+d")) { o->done = -1; c->quit = c->cancel = 1; }
  else if (o->confirm && (KEY("y") || KEY("n"))) {
    o->selected = KEY("y") ? 1 : 0;
    o->done = 1;
  } else if (KEY("enter") || KEY("ctrl+m")) o->done = 1;
  else if (o->count) {
    if (KEY("up") || KEY("left")) o->selected = o->selected ? o->selected-1 : o->count-1;
    else if (KEY("down") || KEY("right") || KEY("tab")) o->selected = (o->selected+1)%o->count;
  } else if (paste) {
    if (pg_editor_insert(o->editor,(const char *)d,n) != PANGU_TUI_OK) o->done = -1;
  } else if (pg_editor_key(o->editor,d,n) == PG_EDIT_ERROR) o->done = -1;
#undef KEY
  render(c);
}
