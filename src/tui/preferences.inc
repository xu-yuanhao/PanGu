/* Included in plugin.c. Only names survive a run. A fresh service lease
 * protects selected tool functions and contexts through the owner call. */
typedef struct {
  pg_lease *lease;
  pangu_tool *owned;
} tool_run;

static void tools_release(tool_run *run) {
  free(run->owned);
  if (run->lease) pg_lease_release(run->lease);
}

static int catalog(presentation *p, pangu_loop_config *loop, tool_run *run) {
  if (loop->tools || loop->tool_count || (loop->override_fields & PANGU_RUN_OVERRIDE_TOOLS))
    return !loop->tool_count || loop->tools;
  pg_status st = pg_service_acquire(p->scope, PG_NAME(PG_TOOLS_SERVICE), 1, &run->lease);
  if (st == PG_NOT_FOUND) return 1;
  if (st != PG_OK) return 0;
  const pg_tools_service *api = pg_lease_table(run->lease);
  if (!api || (api->count && !api->tools)) return 0;
  loop->tools = api->tools;
  loop->tool_count = api->count;
  return 1;
}

static int selection(presentation *p, const char *names, pangu_loop_config *loop, tool_run *run) {
  if (!names) return 1;
  if (*names) {
    if (!catalog(p, loop, run)) return 0;
    run->owned = calloc(loop->tool_count, sizeof *run->owned);
    if (!run->owned) return 0;
  }
  size_t used = 0;
  while (*names) {
    size_t n = strcspn(names, " ,\t");
    if (n) {
      size_t i = 0;
      while (i < loop->tool_count && (loop->tools[i].name.len != n ||
             memcmp(loop->tools[i].name.data, names, n))) i++;
      if (i == loop->tool_count || used == loop->tool_count) return 0;
      for (size_t j = 0; j < used; j++)
        if (run->owned[j].name.len == n && !memcmp(run->owned[j].name.data, names, n))
          return 0;
      run->owned[used++] = loop->tools[i];
    }
    names += n;
    if (*names) names++;
  }
  if (!used && run->owned) return 0;
  loop->tools = run->owned;
  loop->tool_count = used;
  loop->override_fields |= PANGU_RUN_OVERRIDE_TOOLS;
  return 1;
}

static const char *const themes[] = {"default","light","dark","mono"};
#ifdef PANGU_TUI_RESOURCES
#include <yyjson.h>
static pg_status save_pref(presentation *p, const char *key, const char *value) {
  pg_lease *lease = NULL;
  pg_status z = pg_service_acquire(p->scope, PG_NAME(PG_RESOURCES_SERVICE), 1, &lease);
  if (z == PG_NOT_FOUND) return PG_OK; /* embedded, terminal-local */
  if (z != PG_OK) return z;
  const pg_resources_service *api = pg_lease_table(lease);
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  yyjson_mut_val *prefs = root ? yyjson_mut_obj_add_obj(doc, root, "tui") : NULL;
  z = PG_NOMEM;
  if (!prefs) goto done;
  yyjson_mut_doc_set_root(doc,root);
  if (!strcmp(key,"tools") && value) {
    yyjson_mut_val *a = yyjson_mut_obj_add_arr(doc,prefs,key);
    if (!a) goto done;
    while (*value) {
      size_t n = strcspn(value," ,\t");
      if (n && !yyjson_mut_arr_add_strn(doc,a,value,n)) goto done;
      value += n;
      if (*value) value++;
    }
  } else if (!yyjson_mut_obj_add_str(doc,prefs,key,value ? value : "default")) goto done;
  size_t n;
  char *json = yyjson_mut_write(doc,0,&n);
  if (json) {
    z = api && api->patch_settings
      ? api->patch_settings(pg_lease_context(lease),0,(pangu_slice){json,n}) : PG_ABI;
    free(json);
  }
done:
  yyjson_mut_doc_free(doc);
  pg_lease_release(lease);
  return z;
}
static void load_prefs(presentation *p) {
  pg_lease *lease = NULL;
  if (pg_service_acquire(p->scope,PG_NAME(PG_RESOURCES_SERVICE),1,&lease) != PG_OK) return;
  const pg_resources_service *api = pg_lease_table(lease);
  pg_resource_snapshot *snap = NULL;
  if (api && api->snapshot && api->snapshot(pg_lease_context(lease),&snap) == PG_OK && snap) {
    pangu_slice raw = pg_resource_settings(snap);
    yyjson_doc *doc = yyjson_read(raw.data,raw.len,0);
    if (doc) {
      yyjson_val *obj = yyjson_obj_get(yyjson_doc_get_root(doc),"tui");
      yyjson_val *theme = yyjson_obj_get(obj,"theme");
      p->theme = 0;
      for (unsigned i = 0; i < 4; i++)
        if (yyjson_equals_str(theme,themes[i])) p->theme = i;
      p->ctrl_follow = yyjson_equals_str(yyjson_obj_get(obj,"followUpKey"),"ctrl");
      yyjson_val *names = yyjson_obj_get(obj,"tools");
      if (yyjson_is_arr(names)) {
        char *copy = malloc(raw.len + 1);
        if (copy) {
          size_t i, count, used = 0;
          yyjson_val *v;
          yyjson_arr_foreach(names,i,count,v) {
            const char *s = yyjson_get_str(v);
            if (!s || !*s || strlen(s) != yyjson_get_len(v) || strpbrk(s," ,\t\r\n")) {
              used = 0;
              break;
            }
            if (used) copy[used++] = ' ';
            memcpy(copy + used,s,strlen(s));
            used += strlen(s);
          }
          copy[used] = 0;
          free(p->tool_names);
          p->tool_names = copy;
        } else p->tools_off = 1;
      } else {
        free(p->tool_names);
        p->tool_names = NULL;
      }
      yyjson_doc_free(doc);
    }
  }
  if (snap) pg_resource_snapshot_release(snap);
  pg_lease_release(lease);
}
#else
static void load_prefs(presentation *p) { (void)p; }
static pg_status save_pref(presentation *p, const char *k, const char *v) {
  (void)p; (void)k; (void)v;
  return PG_OK;
}
#endif

static void preferences(presentation *p, int theme, const char *arg, size_t len) {
  unsigned index = 0;
  if (len) {
    if (theme) {
      while (index < 4 && !equals(arg,len,themes[index])) index++;
      if (index == 4) { notice(p,"Usage: /theme default|light|dark|mono"); return; }
    } else if (!equals(arg,len,"ctrl") && !equals(arg,len,"alt")) {
      notice(p,"Usage: /keys ctrl|alt");
      return;
    }
    int ctrl = equals(arg,len,"ctrl");
    pg_status z = save_pref(p,theme ? "theme" : "followUpKey",
                            theme ? themes[index] : ctrl ? "ctrl" : "alt");
    if (z != PG_OK) { diagnostic(p,"Settings update failed",z); return; }
    if (theme) p->theme = index;
    else p->ctrl_follow = ctrl;
    pg_tui_chat_preferences(p->chat,p->theme,p->ctrl_follow);
  }
  if (theme) {
    char line[48];
    snprintf(line,sizeof line,"Terminal theme: %s",themes[p->theme]);
    notice(p,line);
  } else notice(p,p->ctrl_follow ? "Follow-up: Ctrl+Enter" : "Follow-up: Alt+Enter");
}

static void tools_command(presentation *p, const char *arg, size_t len) {
  if (len) {
    char *names = NULL;
    if (!equals(arg,len,"default")) {
      if (memchr(arg,0,len) || memchr(arg,'\n',len)) { notice(p,"Invalid tool list"); return; }
      names = malloc(len + 1);
      if (!names) { notice(p,"Tool selection allocation failed"); return; }
      memcpy(names,arg,len);
      names[len] = 0;
      if (equals(arg,len,"off")) names[0] = 0;
      pangu_loop_config loop = p->loop;
      tool_run run = {0};
      int ok = selection(p,names,&loop,&run);
      tools_release(&run);
      if (!ok) { free(names); notice(p,"Unknown or duplicate tool; selection unchanged"); return; }
    }
    pg_status z = save_pref(p,"tools",names);
    if (z != PG_OK) { free(names); diagnostic(p,"Tool settings update failed",z); return; }
    free(p->tool_names);
    p->tool_names = names;
    p->tools_off = 0;
  }
  if (p->tools_off || (p->tool_names && !*p->tool_names)) {
    notice(p,"Tools disabled for this terminal");
    return;
  }
  if (p->tool_names) { notice(p,"Selected tools:"); notice(p,p->tool_names); }
  tool_run run = {0};
  pangu_loop_config loop = p->loop;
  if (!catalog(p,&loop,&run)) notice(p,"Tool catalog unavailable");
  else {
    notice(p,loop.tool_count ? "Host tools before settings filters:" : "No host tools");
    for (size_t i = 0; i < loop.tool_count; i++)
      pangu_tui_chat_append(p->chat,loop.tools[i].name.data,loop.tools[i].name.len);
  }
  tools_release(&run);
}
