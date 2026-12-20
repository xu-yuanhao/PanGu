/* R06 Unified runtime extension registry & product operations for pg_agent_app.
 * Scope-owned prompt sections, tool hooks/wrappers, tool display observers,
 * unified user slash commands, task definitions, and task observation. */
#include "runtime_internal.h"
#include <ctype.h>
#include <errno.h>
#include <pangu/agent/approval.h>
#include <pangu/agent/tree.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SL(s) ((pangu_slice){(s), sizeof(s) - 1})

static char *dup_str(const char *s, size_t n) {
  if (n == SIZE_MAX)
    return NULL;
  char *p = malloc(n + 1);
  if (p) {
    if (n && s)
      memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}

static int slice_eq(pangu_slice a, pangu_slice b) {
  return a.len == b.len &&
         (!a.len || (a.data && b.data && !memcmp(a.data, b.data, a.len)));
}

typedef struct {
  uint64_t id;
  char *key;
  size_t key_len;
  int priority;
  char *content;
  size_t content_len;
  pg_status (*render)(void *, pangu_session *, char **, size_t *);
  void *ctx;
} rt_section;

typedef struct {
  uint64_t id;
  char *name;
  size_t name_len;
  pg_runtime_tool_hook hook;
} rt_hook;

typedef struct {
  uint64_t id;
  char *name;
  size_t name_len;
  char *desc;
  size_t desc_len;
  pg_user_command_fn run;
  void *ctx;
} rt_cmd;

typedef struct {
  uint64_t id;
  char *name;
  size_t name_len;
  char *init_cp;
  size_t init_cp_len;
  pg_durable_task_def def;
} rt_task_def;

typedef struct {
  uint64_t id;
  pg_tool_display_fn fn;
  void *ctx;
} rt_display;

struct pg_agent_runtime {
  pg_agent_app *app;
  pg_scope *root;
  uint64_t next_id;
  rt_section *sections;
  size_t section_count;
  rt_hook *hooks;
  size_t hook_count;
  rt_cmd *cmds;
  size_t cmd_count;
  rt_task_def *task_defs;
  size_t task_def_count;
  rt_display *displays;
  size_t display_count;
};

static const pg_agent_runtime_service rt_service_table = {
    PG_AGENT_RUNTIME_ABI, sizeof(pg_agent_runtime_service), pg_agent_register_command};

static void runtime_cleanup(void *ctx) {
  pg_agent_runtime *rt = ctx;
  if (!rt)
    return;
  for (size_t i = 0; i < rt->section_count; i++) {
    free(rt->sections[i].key);
    free(rt->sections[i].content);
  }
  free(rt->sections);
  for (size_t i = 0; i < rt->hook_count; i++)
    free(rt->hooks[i].name);
  free(rt->hooks);
  for (size_t i = 0; i < rt->cmd_count; i++) {
    free(rt->cmds[i].name);
    free(rt->cmds[i].desc);
  }
  free(rt->cmds);
  for (size_t i = 0; i < rt->task_def_count; i++) {
    free(rt->task_defs[i].name);
    free(rt->task_defs[i].init_cp);
  }
  free(rt->task_defs);
  free(rt->displays);
  free(rt);
}

pg_status pg_agent_runtime_install(pg_scope *root, pg_agent_app *app,
                                   pg_agent_runtime **out) {
  *out = NULL;
  pg_agent_runtime *rt = calloc(1, sizeof(*rt));
  if (!rt)
    return PG_NOMEM;
  rt->app = app;
  rt->root = root;
  pg_status z = pg_scope_defer(root, runtime_cleanup, rt);
  if (z != PG_OK) {
    free(rt);
    return z;
  }
  z = pg_service_register(root, PG_NAME(PG_AGENT_RUNTIME_SERVICE),
                          PG_AGENT_RUNTIME_ABI, &rt_service_table, rt);
  if (z != PG_OK)
    return z;
  *out = rt;
  return PG_OK;
}

static pg_status acquire_runtime(pg_scope *scope, pg_lease **lease,
                                 pg_agent_runtime **out) {
  *lease = NULL;
  *out = NULL;
  pg_status z = pg_service_acquire(scope, PG_NAME(PG_AGENT_RUNTIME_SERVICE),
                                   PG_AGENT_RUNTIME_ABI, lease);
  if (z != PG_OK)
    return z;
  *out = pg_lease_context(*lease);
  return *out ? PG_OK : PG_ABI;
}

/* ---------- Scope-owned registration & automatic unload cleanup ---------- */
typedef struct {
  pg_agent_runtime *rt;
  uint64_t id;
} reg_handle;

static void remove_section(void *ctx) {
  reg_handle *h = ctx;
  pg_agent_runtime *rt = h->rt;
  for (size_t i = 0; i < rt->section_count; i++) {
    if (rt->sections[i].id == h->id) {
      free(rt->sections[i].key);
      free(rt->sections[i].content);
      for (size_t j = i + 1; j < rt->section_count; j++)
        rt->sections[j - 1] = rt->sections[j];
      rt->section_count--;
      break;
    }
  }
  free(h);
}

pg_status pg_agent_register_prompt_section(pg_scope *scope,
                                           const pg_prompt_section *sec) {
  if (!scope || !sec || !sec->key.data || !sec->key.len ||
      (!sec->render && sec->content.len && !sec->content.data))
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(scope, &lease, &rt);
  if (z != PG_OK)
    return z;
  reg_handle *h = malloc(sizeof(*h));
  rt_section *arr =
      realloc(rt->sections, (rt->section_count + 1) * sizeof(*arr));
  if (!h || !arr) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->sections = arr;
  uint64_t id = ++rt->next_id;
  rt_section s = {.id = id,
                  .key = dup_str(sec->key.data, sec->key.len),
                  .key_len = sec->key.len,
                  .priority = sec->priority,
                  .content = sec->content.len
                                 ? dup_str(sec->content.data, sec->content.len)
                                 : NULL,
                  .content_len = sec->content.len,
                  .render = sec->render,
                  .ctx = sec->ctx};
  if (!s.key || (sec->content.len && !s.content)) {
    free(s.key);
    free(s.content);
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->sections[rt->section_count++] = s;
  *h = (reg_handle){rt, id};
  z = pg_scope_defer(scope, remove_section, h);
  if (z != PG_OK)
    remove_section(h);
  pg_lease_release(lease);
  return z;
}

static void remove_hook(void *ctx) {
  reg_handle *h = ctx;
  pg_agent_runtime *rt = h->rt;
  for (size_t i = 0; i < rt->hook_count; i++) {
    if (rt->hooks[i].id == h->id) {
      free(rt->hooks[i].name);
      for (size_t j = i + 1; j < rt->hook_count; j++)
        rt->hooks[j - 1] = rt->hooks[j];
      rt->hook_count--;
      break;
    }
  }
  free(h);
}

pg_status pg_agent_register_tool_hook(pg_scope *scope,
                                      const pg_runtime_tool_hook *hook) {
  if (!scope || !hook || (!hook->before_tool && !hook->after_tool))
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(scope, &lease, &rt);
  if (z != PG_OK)
    return z;
  reg_handle *h = malloc(sizeof(*h));
  rt_hook *arr = realloc(rt->hooks, (rt->hook_count + 1) * sizeof(*arr));
  if (!h || !arr) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->hooks = arr;
  uint64_t id = ++rt->next_id;
  char *nm = hook->name.len ? dup_str(hook->name.data, hook->name.len) : NULL;
  if (hook->name.len && !nm) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->hooks[rt->hook_count++] =
      (rt_hook){.id = id, .name = nm, .name_len = hook->name.len, .hook = *hook};
  *h = (reg_handle){rt, id};
  z = pg_scope_defer(scope, remove_hook, h);
  if (z != PG_OK)
    remove_hook(h);
  pg_lease_release(lease);
  return z;
}

static void remove_cmd(void *ctx) {
  reg_handle *h = ctx;
  pg_agent_runtime *rt = h->rt;
  for (size_t i = 0; i < rt->cmd_count; i++) {
    if (rt->cmds[i].id == h->id) {
      free(rt->cmds[i].name);
      free(rt->cmds[i].desc);
      for (size_t j = i + 1; j < rt->cmd_count; j++)
        rt->cmds[j - 1] = rt->cmds[j];
      rt->cmd_count--;
      break;
    }
  }
  free(h);
}

pg_status pg_agent_register_command(pg_scope *scope,
                                    const pg_user_command *cmd) {
  if (!scope || !cmd || !cmd->name.data || !cmd->name.len || !cmd->run ||
      (cmd->description.len && !cmd->description.data) ||
      memchr(cmd->name.data, 0, cmd->name.len))
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(scope, &lease, &rt);
  if (z != PG_OK)
    return z;
  reg_handle *h = malloc(sizeof(*h));
  rt_cmd *arr = h ? realloc(rt->cmds, (rt->cmd_count + 1) * sizeof(*arr)) : NULL;
  if (!h || !arr) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->cmds = arr;
  uint64_t id = ++rt->next_id;
  char *nm = dup_str(cmd->name.data, cmd->name.len);
  char *ds = cmd->description.len
                 ? dup_str(cmd->description.data, cmd->description.len)
                 : dup_str("", 0);
  if (!nm || !ds) {
    free(nm);
    free(ds);
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->cmds[rt->cmd_count++] = (rt_cmd){.id = id,
                                       .name = nm,
                                       .name_len = cmd->name.len,
                                       .desc = ds,
                                       .desc_len = cmd->description.len,
                                       .run = cmd->run,
                                       .ctx = cmd->ctx};
  *h = (reg_handle){rt, id};
  z = pg_scope_defer(scope, remove_cmd, h);
  if (z != PG_OK)
    remove_cmd(h);
  pg_lease_release(lease);
  return z;
}

static pg_status map_durable_status(pg_durable_status s) {
  return s == PG_DURABLE_OK        ? PG_OK
         : s == PG_DURABLE_NOMEM   ? PG_NOMEM
         : s == PG_DURABLE_INVALID ? PG_INVALID
                                   : PG_FAILED;
}

static pg_status sync_one_task_to_durable(pg_scope *root,
                                          const pg_durable_task_def *def,
                                          int unregister) {
  pg_lease *dl = NULL;
  pg_status lz = pg_service_acquire(root, PG_NAME(PG_DURABLE_SERVICE),
                                    PG_DURABLE_ABI, &dl);
  if (lz != PG_OK)
    return (lz == PG_NOT_FOUND || lz == PG_CLOSED) ? PG_OK : lz;
  const pg_durable_service *ds = pg_lease_table(dl);
  pg_durable *d = pg_lease_context(dl);
  pg_status rz = PG_OK;
  if (ds && d) {
    if (unregister && ds->unregister_task) {
      pg_durable_status dz = ds->unregister_task(d, def->name);
      if (dz != PG_DURABLE_OK && dz != PG_DURABLE_NOT_FOUND)
        rz = map_durable_status(dz);
    } else if (!unregister && ds->register_task) {
      rz = map_durable_status(ds->register_task(d, def));
    }
  }
  pg_lease_release(dl);
  return rz;
}

static const rt_task_def *find_latest_task_def(const pg_agent_runtime *rt,
                                               pangu_slice name) {
  for (size_t i = rt->task_def_count; i > 0; i--) {
    const rt_task_def *td = &rt->task_defs[i - 1];
    if (slice_eq((pangu_slice){td->name, td->name_len}, name))
      return td;
  }
  return NULL;
}

void pg_agent_runtime_sync_durable(pg_agent_runtime *rt, pg_scope *root) {
  if (!rt || !root)
    return;
  for (size_t i = 0; i < rt->task_def_count; i++) {
    pangu_slice nm = {rt->task_defs[i].name, rt->task_defs[i].name_len};
    if (find_latest_task_def(rt, nm) == &rt->task_defs[i])
      sync_one_task_to_durable(root, &rt->task_defs[i].def, 0);
  }
}

static void remove_task_def(void *ctx) {
  reg_handle *h = ctx;
  pg_agent_runtime *rt = h->rt;
  for (size_t i = 0; i < rt->task_def_count; i++) {
    if (rt->task_defs[i].id == h->id) {
      rt_task_def removed = rt->task_defs[i];
      for (size_t j = i + 1; j < rt->task_def_count; j++)
        rt->task_defs[j - 1] = rt->task_defs[j];
      rt->task_def_count--;
      const rt_task_def *fallback = find_latest_task_def(
          rt, (pangu_slice){removed.name, removed.name_len});
      if (fallback)
        sync_one_task_to_durable(rt->root, &fallback->def, 0);
      else
        sync_one_task_to_durable(rt->root, &removed.def, 1);
      free(removed.name);
      free(removed.init_cp);
      break;
    }
  }
  free(h);
}

pg_status pg_agent_register_task_def(pg_scope *scope,
                                     const pg_durable_task_def *def) {
  if (!scope || !def || !def->name.data || !def->name.len || !def->version ||
      !def->run_phase ||
      (def->initial_checkpoint_json.len && !def->initial_checkpoint_json.data))
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(scope, &lease, &rt);
  if (z != PG_OK)
    return z;
  reg_handle *h = malloc(sizeof(*h));
  rt_task_def *arr =
      realloc(rt->task_defs, (rt->task_def_count + 1) * sizeof(*arr));
  if (!h || !arr) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->task_defs = arr;
  uint64_t id = ++rt->next_id;
  char *nm = dup_str(def->name.data, def->name.len);
  char *ic = def->initial_checkpoint_json.len
                 ? dup_str(def->initial_checkpoint_json.data,
                           def->initial_checkpoint_json.len)
                 : NULL;
  if (!nm || (def->initial_checkpoint_json.len && !ic)) {
    free(nm);
    free(ic);
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt_task_def td = {.id = id,
                    .name = nm,
                    .name_len = def->name.len,
                    .init_cp = ic,
                    .init_cp_len = def->initial_checkpoint_json.len,
                    .def = *def};
  td.def.name = (pangu_slice){nm, def->name.len};
  td.def.initial_checkpoint_json =
      (pangu_slice){ic, def->initial_checkpoint_json.len};
  rt->task_defs[rt->task_def_count++] = td;
  z = sync_one_task_to_durable(rt->root, &td.def, 0);
  if (z != PG_OK) {
    rt->task_def_count--;
    free(nm);
    free(ic);
    free(h);
    pg_lease_release(lease);
    return z;
  }
  *h = (reg_handle){rt, id};
  z = pg_scope_defer(scope, remove_task_def, h);
  if (z != PG_OK)
    remove_task_def(h);
  pg_lease_release(lease);
  return z;
}

static void remove_display(void *ctx) {
  reg_handle *h = ctx;
  pg_agent_runtime *rt = h->rt;
  for (size_t i = 0; i < rt->display_count; i++) {
    if (rt->displays[i].id == h->id) {
      for (size_t j = i + 1; j < rt->display_count; j++)
        rt->displays[j - 1] = rt->displays[j];
      rt->display_count--;
      break;
    }
  }
  free(h);
}

pg_status pg_agent_register_tool_display(pg_scope *scope, pg_tool_display_fn fn,
                                         void *ctx) {
  if (!scope || !fn)
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(scope, &lease, &rt);
  if (z != PG_OK)
    return z;
  reg_handle *h = malloc(sizeof(*h));
  rt_display *arr =
      realloc(rt->displays, (rt->display_count + 1) * sizeof(*arr));
  if (!h || !arr) {
    free(h);
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  rt->displays = arr;
  uint64_t id = ++rt->next_id;
  rt->displays[rt->display_count++] = (rt_display){id, fn, ctx};
  *h = (reg_handle){rt, id};
  z = pg_scope_defer(scope, remove_display, h);
  if (z != PG_OK)
    remove_display(h);
  pg_lease_release(lease);
  return z;
}

/* ---------- Prompt section rendering ---------- */
static int cmp_section_idx(const void *a, const void *b, void *ctx) {
  const rt_section *secs = ctx;
  size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
  if (secs[ia].priority != secs[ib].priority)
    return secs[ia].priority < secs[ib].priority ? -1 : 1;
  return ia < ib ? -1 : 1;
}

static void sort_indices(size_t *idx, size_t n, const rt_section *secs) {
  /* Simple stable insertion sort (portable C17, no qsort_r needed). */
  for (size_t i = 1; i < n; i++) {
    size_t v = idx[i];
    size_t j = i;
    while (j > 0 && cmp_section_idx(&v, &idx[j - 1], (void *)secs) < 0) {
      idx[j] = idx[j - 1];
      j--;
    }
    idx[j] = v;
  }
}

pg_status pg_agent_app_render_prompt_sections(pg_agent_app *app, char **out,
                                              size_t *out_len) {
  if (out)
    *out = NULL;
  if (out_len)
    *out_len = 0;
  if (!app || !out)
    return PG_INVALID;
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(pg_agent_app_scope(app), &lease, &rt);
  if (z != PG_OK)
    return z == PG_NOT_FOUND ? PG_OK : z;
  if (!rt->section_count) {
    pg_lease_release(lease);
    return PG_OK;
  }
  size_t n = rt->section_count;
  size_t *order = malloc(n * sizeof(size_t));
  if (!order) {
    pg_lease_release(lease);
    return PG_NOMEM;
  }
  for (size_t i = 0; i < n; i++)
    order[i] = i;
  sort_indices(order, n, rt->sections);

  char *buf = NULL;
  size_t len = 0;
  pangu_session *sess = pg_agent_app_session(app);
  for (size_t i = 0; i < n && z == PG_OK; i++) {
    const rt_section *s = &rt->sections[order[i]];
    char *dyn = NULL;
    size_t dlen = 0;
    const char *text = s->content;
    size_t tlen = s->content_len;
    if (s->render) {
      z = s->render(s->ctx, sess, &dyn, &dlen);
      if (z != PG_OK)
        break;
      text = dyn;
      tlen = dlen;
    }
    if (text && tlen) {
      size_t sep = len ? 2 : 0; /* "\n\n" between sections */
      char *nb = realloc(buf, len + sep + tlen + 1);
      if (!nb) {
        free(dyn);
        z = PG_NOMEM;
        break;
      }
      buf = nb;
      if (sep) {
        buf[len++] = '\n';
        buf[len++] = '\n';
      }
      memcpy(buf + len, text, tlen);
      len += tlen;
      buf[len] = 0;
    }
    free(dyn);
  }
  free(order);
  pg_lease_release(lease);
  if (z != PG_OK) {
    free(buf);
    return z;
  }
  *out = buf;
  if (out_len)
    *out_len = len;
  return PG_OK;
}

/* ---------- Per-run wiring (prompt sections + tool hooks + display) ---------- */
struct pg_agent_runtime_run {
  struct pg_agent_runtime_run *previous;
  pg_agent_runtime *rt;
  char *prompt_text;
  size_t prompt_len;
  pangu_context_fn orig_transform;
  void *orig_transform_ctx;
  pangu_before_update_fn orig_before;
  pangu_after_patch_fn orig_after;
  pangu_event_fn orig_event;
  void *orig_ctx;
};

static _Thread_local pg_agent_runtime_run *active_rt_run;

static pangu_status rt_transform_context(void *ctx, pangu_core *owner,
                                         const pangu_core *input,
                                         pangu_core *output) {
  pg_agent_runtime_run *run = active_rt_run;
  if (!run)
    return PANGU_INVALID;
  pangu_core *stage = NULL;
  if (run->orig_transform) {
    if (pangu_core_create(NULL, &stage) != PANGU_OK)
      return PANGU_NOMEM;
    pangu_status z = run->orig_transform(ctx, owner, input, stage);
    if (z != PANGU_OK) {
      pangu_core_destroy(stage);
      return z;
    }
    input = stage;
  }
  pangu_status z = PANGU_OK;
  if (run->prompt_text && run->prompt_len) {
    pangu_content c = {.kind = PANGU_TEXT,
                       .data = {run->prompt_text, run->prompt_len}};
    pangu_message sys = {
        .role = PANGU_SYSTEM, .content = &c, .content_count = 1};
    z = pangu_core_append(output, &sys);
  }
  for (size_t i = 0; z == PANGU_OK && i < pangu_core_message_count(input); i++)
    z = pangu_core_append(output, pangu_core_message_at(input, i));
  pangu_core_destroy(stage);
  return z;
}

static pangu_status rt_before_tool(void *ctx, pangu_core *core,
                                   const pangu_tool_context *tctx,
                                   pangu_before_update_sink sink,
                                   void *sink_ctx) {
  pg_agent_runtime_run *run = active_rt_run;
  if (!run || !run->rt)
    return PANGU_INVALID;
  char *cur_args =
      dup_str(tctx->args_json.data, tctx->args_json.len);
  if (!cur_args)
    return PANGU_NOMEM;
  int mutated = 0;
  for (size_t i = 0; i < run->rt->hook_count; i++) {
    const pg_runtime_tool_hook *h = &run->rt->hooks[i].hook;
    if (!h->before_tool)
      continue;
    char *rewritten = NULL, *block = NULL;
    pg_status hz = h->before_tool(
        h->ctx, tctx->call, (pangu_slice){cur_args, strlen(cur_args)},
        &rewritten, &block);
    if (hz != PG_OK) {
      free(rewritten);
      free(block);
      free(cur_args);
      pangu_before_update u = {
          .result = {.block = 1, .reason = SL("tool hook failed")}};
      return sink(sink_ctx, &u);
    }
    if (block) {
      pangu_before_update u = {
          .result = {.block = 1, .reason = {block, strlen(block)}}};
      pangu_status sz = sink(sink_ctx, &u);
      free(rewritten);
      free(block);
      free(cur_args);
      return sz;
    }
    if (rewritten) {
      free(cur_args);
      cur_args = rewritten;
      mutated = 1;
    }
  }
  if (run->orig_before) {
    pangu_tool_context next = *tctx;
    next.args_json = (pangu_slice){cur_args, strlen(cur_args)};
    pangu_status z = run->orig_before(ctx, core, &next, sink, sink_ctx);
    free(cur_args);
    return z;
  }
  pangu_status z = PANGU_OK;
  if (mutated) {
    pangu_before_update u = {.has_arguments = 1,
                             .arguments_json = {cur_args, strlen(cur_args)}};
    z = sink(sink_ctx, &u);
  }
  free(cur_args);
  return z;
}

static pangu_status rt_after_tool(void *ctx, pangu_core *core,
                                  const pangu_tool_context *tctx,
                                  pangu_patch_sink sink, void *sink_ctx) {
  pg_agent_runtime_run *run = active_rt_run;
  if (!run || !run->rt)
    return PANGU_INVALID;
  char *text = NULL, *details = NULL;
  int is_err = tctx->result ? tctx->result->is_error : 0;
  int patched = 0;
  for (size_t i = 0; i < run->rt->hook_count; i++) {
    const pg_runtime_tool_hook *h = &run->rt->hooks[i].hook;
    if (!h->after_tool)
      continue;
    char *nt = NULL, *nd = NULL;
    int ne = is_err;
    if (h->after_tool(h->ctx, tctx->call, tctx->result, &nt, &nd, &ne) ==
        PG_OK) {
      if (nt) {
        free(text);
        text = nt;
        patched = 1;
      }
      if (nd) {
        free(details);
        details = nd;
        patched = 1;
      }
      if (ne != is_err) {
        is_err = ne;
        patched = 1;
      }
    } else {
      free(nt);
      free(nd);
    }
  }
  pangu_status z = PANGU_OK;
  if (patched) {
    pangu_content c = {0};
    pangu_tool_patch patch = {.fields = PANGU_PATCH_ERROR, .is_error = is_err};
    if (text) {
      c = (pangu_content){.kind = PANGU_TEXT, .data = {text, strlen(text)}};
      patch.fields |= PANGU_PATCH_CONTENT;
      patch.content = &c;
      patch.content_count = 1;
    }
    if (details) {
      patch.fields |= PANGU_PATCH_DETAILS;
      patch.details_json = (pangu_slice){details, strlen(details)};
    }
    z = sink(sink_ctx, &patch);
  } else if (run->orig_after) {
    z = run->orig_after(ctx, core, tctx, sink, sink_ctx);
  }
  free(text);
  free(details);
  return z;
}

static void rt_event_observer(void *ctx, pangu_core *core,
                              const pangu_event *e) {
  pg_agent_runtime_run *run = active_rt_run;
  if (run && run->orig_event)
    run->orig_event(ctx, core, e);
  if (!run || !run->rt || !run->rt->display_count || !e)
    return;
  if (e->kind == PANGU_TOOL_START && e->tool_call) {
    pg_tool_display disp = {.call_id = e->tool_call->id,
                            .tool_name = e->tool_call->name,
                            .summary = SL("running"),
                            .completed = 0};
    for (size_t i = 0; i < run->rt->display_count; i++)
      run->rt->displays[i].fn(run->rt->displays[i].ctx, &disp);
  } else if (e->kind == PANGU_TOOL_END && e->tool_call) {
    pangu_slice summary = {0}, details = {0};
    int is_err = 0;
    if (e->message) {
      is_err = e->message->is_error;
      details = e->message->details_json;
      if (e->message->content_count && e->message->content[0].kind == PANGU_TEXT)
        summary = e->message->content[0].data;
    }
    pg_tool_display disp = {.call_id = e->tool_call->id,
                            .tool_name = e->tool_call->name,
                            .summary = summary,
                            .details_json = details,
                            .completed = 1,
                            .is_error = is_err,
                            .duration_ms = e->has_duration ? e->duration_ms : 0};
    for (size_t i = 0; i < run->rt->display_count; i++)
      run->rt->displays[i].fn(run->rt->displays[i].ctx, &disp);
  }
}

pg_status pg_agent_runtime_prepare_run(pg_agent_runtime *rt, pg_agent_app *app,
                                       pangu_loop_config *config,
                                       pg_agent_runtime_run **out) {
  *out = NULL;
  if (!rt || (!rt->section_count && !rt->hook_count && !rt->display_count))
    return PG_OK;
  pg_agent_runtime_run *run = calloc(1, sizeof(*run));
  if (!run)
    return PG_NOMEM;
  run->rt = rt;
  if (rt->section_count) {
    pg_status z =
        pg_agent_app_render_prompt_sections(app, &run->prompt_text,
                                            &run->prompt_len);
    if (z != PG_OK) {
      free(run);
      return z;
    }
    if (run->prompt_text && run->prompt_len &&
        (config->request || config->request_events)) {
      run->orig_transform = config->transform_context;
      config->transform_context = rt_transform_context;
    }
  }
  if (rt->hook_count) {
    int has_b = 0, has_a = 0;
    for (size_t i = 0; i < rt->hook_count; i++) {
      if (rt->hooks[i].hook.before_tool) has_b = 1;
      if (rt->hooks[i].hook.after_tool) has_a = 1;
    }
    if (has_b) {
      run->orig_before = config->before_tool_update;
      config->before_tool_update = rt_before_tool;
    }
    if (has_a) {
      run->orig_after = config->after_tool_patch;
      config->after_tool_patch = rt_after_tool;
    }
  }
  if (rt->display_count) {
    run->orig_event = config->event;
    config->event = rt_event_observer;
  }
  *out = run;
  return PG_OK;
}

void pg_agent_runtime_enter_run(pg_agent_runtime_run *run) {
  if (!run)
    return;
  run->previous = active_rt_run;
  active_rt_run = run;
}

void pg_agent_runtime_release_run(pg_agent_runtime_run *run) {
  if (!run)
    return;
  if (active_rt_run == run)
    active_rt_run = run->previous;
  free(run->prompt_text);
  free(run);
}

/* ---------- Unified Task Observation ---------- */
pg_status pg_agent_app_observe_tasks(pg_agent_app *app, pg_task_observe_fn sink,
                                     void *ctx) {
  if (!app || !sink)
    return PG_INVALID;
  pg_lease *dl = NULL;
  pg_status z = pg_service_acquire(pg_agent_app_scope(app),
                                   PG_NAME(PG_DURABLE_SERVICE), PG_DURABLE_ABI,
                                   &dl);
  if (z == PG_NOT_FOUND)
    return PG_OK;
  if (z != PG_OK)
    return z;
  const pg_durable_service *ds = pg_lease_table(dl);
  pg_durable *d = pg_lease_context(dl);
  if (ds && d && ds->task_count && ds->task_at) {
    size_t n = ds->task_count(d);
    for (size_t i = 0; i < n && z == PG_OK; i++) {
      pg_durable_task_info info = {0};
      if (ds->task_at(d, i, &info) == PG_DURABLE_OK)
        z = sink(ctx, &info);
    }
  }
  pg_lease_release(dl);
  return z;
}

/* ---------- Unified User Slash Commands (TUI + CLI + External API) ---------- */
typedef struct {
  const char *name;
  const char *desc;
} builtin_desc;

static const builtin_desc builtins[] = {
    {"name", "Set session display name"},
    {"model", "Switch branch model: /model PROVIDER MODEL_ID"},
    {"thinking", "Switch branch thinking level: /thinking off|minimal|low|medium|high|xhigh"},
    {"reset", "Reset conversation with optional handoff text"},
    {"compact", "Compact conversation keeping N recent tokens"},
    {"reload", "Reload resource snapshots (settings, prompts, skills)"},
    {"approve", "Reply to pending approval: /approve ID allow|reject|cancel"},
    {"task", "status|cancel|retry|resume ID"},
    {"tasks", "List durable task graph status"}};

static pangu_slice trim_slice(pangu_slice s) {
  while (s.len && isspace((unsigned char)s.data[0])) {
    s.data++;
    s.len--;
  }
  while (s.len && isspace((unsigned char)s.data[s.len - 1]))
    s.len--;
  return s;
}

static pangu_slice next_token(pangu_slice *rest) {
  *rest = trim_slice(*rest);
  size_t i = 0;
  while (i < rest->len && !isspace((unsigned char)rest->data[i]))
    i++;
  pangu_slice tok = {rest->data, i};
  rest->data += i;
  rest->len -= i;
  *rest = trim_slice(*rest);
  return tok;
}

typedef struct {
  char *buf;
  size_t len;
} task_fmt;

static pg_status fmt_task_line(void *ctx, const pg_durable_task_info *t) {
  task_fmt *f = ctx;
  char line[256];
  int n = snprintf(line, sizeof(line), "#%llu %.*s status=%d phase=%.*s blocked=%d abort_requested=%d\n",
                   (unsigned long long)t->id, (int)t->kind.len,
                   t->kind.data ? t->kind.data : "", (int)t->status,
                   (int)t->phase.len, t->phase.data ? t->phase.data : "",
                   (int)t->blocked, t->abort_requested);
  if (n <= 0)
    return PG_OK;
  if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
  char *nb = realloc(f->buf, f->len + (size_t)n + 1);
  if (!nb)
    return PG_NOMEM;
  f->buf = nb;
  memcpy(f->buf + f->len, line, (size_t)n);
  f->len += (size_t)n;
  f->buf[f->len] = 0;
  return PG_OK;
}

static pg_command_status map_sess_status(pg_session_status s) {
  return s == PG_SESSION_OK       ? PG_CMD_OK
         : s == PG_SESSION_BUSY   ? PG_CMD_BUSY
         : s == PG_SESSION_INVALID ? PG_CMD_INVALID
                                   : PG_CMD_FAILED;
}

pg_command_status pg_agent_app_execute_command(pg_agent_app *app,
                                               pangu_slice input,
                                               const pangu_loop_config *loop,
                                               pg_command_result *out) {
  if (out)
    *out = (pg_command_result){0};
  if (!app || (input.len && !input.data)) {
    if (out) out->status = PG_CMD_INVALID;
    return PG_CMD_INVALID;
  }
  pangu_slice trimmed = trim_slice(input);
  if (!trimmed.len || trimmed.data[0] != '/') {
    if (out) out->status = PG_CMD_NOT_COMMAND;
    return PG_CMD_NOT_COMMAND;
  }
  trimmed.data++;
  trimmed.len--;
  pangu_slice cmd = next_token(&trimmed);
  pangu_slice args = trimmed;
  if (!cmd.len) {
    if (out) out->status = PG_CMD_INVALID;
    return PG_CMD_INVALID;
  }

  /* 1. Plugin-registered commands (reverse order so newest override wins) */
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  if (acquire_runtime(pg_agent_app_scope(app), &lease, &rt) == PG_OK) {
    for (size_t i = rt->cmd_count; i > 0; i--) {
      rt_cmd *c = &rt->cmds[i - 1];
      if (slice_eq((pangu_slice){c->name, c->name_len}, cmd)) {
        char *txt = NULL;
        size_t tlen = 0;
        pg_command_status st = c->run(c->ctx, app, args, &txt, &tlen);
        pg_lease_release(lease);
        if (out) {
          out->status = st;
          out->output = txt;
          out->output_len = tlen;
        } else {
          free(txt);
        }
        return st;
      }
    }
    pg_lease_release(lease);
  }

  /* 2. Built-in product commands */
  pangu_session *sess = pg_agent_app_session(app);
  pg_command_status st = PG_CMD_NOT_FOUND;
  char *txt = NULL;
  size_t tlen = 0;
  if (slice_eq(cmd, SL("name"))) {
    st = map_sess_status(pg_session_set_name(sess, args));
  } else if (slice_eq(cmd, SL("model"))) {
    pangu_slice prov = next_token(&args);
    pangu_slice mid = next_token(&args);
    if (!prov.len || !mid.len)
      st = PG_CMD_INVALID;
    else {
      pg_session_model m = {.provider = prov, .model_id = mid};
      st = map_sess_status(pg_session_set_model(sess, &m));
    }
  } else if (slice_eq(cmd, SL("thinking"))) {
    pangu_thinking_level tl = PANGU_THINKING_OFF;
    if (slice_eq(args, SL("off"))) tl = PANGU_THINKING_OFF;
    else if (slice_eq(args, SL("minimal"))) tl = PANGU_THINKING_MINIMAL;
    else if (slice_eq(args, SL("low"))) tl = PANGU_THINKING_LOW;
    else if (slice_eq(args, SL("medium"))) tl = PANGU_THINKING_MEDIUM;
    else if (slice_eq(args, SL("high"))) tl = PANGU_THINKING_HIGH;
    else if (slice_eq(args, SL("xhigh"))) tl = PANGU_THINKING_XHIGH;
    else { st = PG_CMD_INVALID; goto done; }
    st = map_sess_status(pg_session_set_thinking_level(sess, tl));
  } else if (slice_eq(cmd, SL("reset"))) {
    st = map_sess_status(pg_session_reset(sess, args));
  } else if (slice_eq(cmd, SL("compact"))) {
    if (!loop || !args.len)
      st = PG_CMD_INVALID;
    else {
      char *num = dup_str(args.data, args.len);
      char *end = NULL;
      errno = 0;
      unsigned long long keep = num ? strtoull(num, &end, 10) : 0;
      int ok = num && !errno && end && !*end;
      free(num);
      st = ok ? map_sess_status(pg_agent_app_compact(app, (size_t)keep, loop))
              : PG_CMD_INVALID;
    }
  } else if (slice_eq(cmd, SL("reload"))) {
    st = pg_agent_app_reload_resources(app) == PG_OK ? PG_CMD_OK
                                                     : PG_CMD_FAILED;
  } else if (slice_eq(cmd, SL("approve"))) {
    pangu_slice idtok = next_token(&args);
    pangu_slice dec = next_token(&args);
    char *num = idtok.len ? dup_str(idtok.data, idtok.len) : NULL;
    char *end = NULL;
    errno = 0;
    unsigned long long aid = num ? strtoull(num, &end, 10) : 0;
    int ok = num && !errno && end && !*end && aid > 0;
    free(num);
    pg_approval_outcome outcome = PG_APPROVAL_UNAVAILABLE;
    if (slice_eq(dec, SL("allow"))) outcome = PG_APPROVAL_ALLOWED_ONCE;
    else if (slice_eq(dec, SL("reject"))) outcome = PG_APPROVAL_REJECTED;
    else if (slice_eq(dec, SL("cancel"))) outcome = PG_APPROVAL_CANCELLED;
    else ok = 0;
    st = ok ? map_sess_status(pg_session_approval_reply(sess, aid, outcome))
            : PG_CMD_INVALID;
  } else if (slice_eq(cmd, SL("task"))) {
    pangu_slice action = next_token(&args);
    uint64_t id = 0;
    st = PG_CMD_INVALID;
    for (size_t i = 0; i < args.len; i++) {
      unsigned digit = (unsigned)(args.data[i] - '0');
      if (digit > 9 || id > (UINT64_MAX - digit) / 10) goto done;
      id = id * 10 + digit;
    }
    if (!id) goto done;
    pg_lease *driver = NULL;
    st = PG_CMD_FAILED;
    if (pg_service_acquire(pg_agent_app_scope(app), PG_NAME(PG_DURABLE_SERVICE),
                           PG_DURABLE_ABI, &driver) != PG_OK) goto done;
    const pg_durable_service *ds = pg_lease_table(driver);
    pg_durable *d = pg_lease_context(driver);
    pg_durable_task_info info = {0};
    if (ds && d && ds->size >= offsetof(pg_durable_service, task_get) +
        sizeof(ds->task_get) && ds->task_get) {
      pg_durable_status z = PG_DURABLE_INVALID;
      if (slice_eq(action, SL("status"))) z = PG_DURABLE_OK;
      else if (slice_eq(action, SL("cancel")) && ds->cancel_task)
        z = ds->cancel_task(d, id, SL("user cancelled"));
      else if (slice_eq(action, SL("retry")) && ds->task_retry)
        z = ds->task_retry(d, id);
      else if (slice_eq(action, SL("resume")) && ds->cancel_wait)
        z = ds->cancel_wait(d, id);
      if (z == PG_DURABLE_OK && ds->task_get(d, id, &info) == PG_DURABLE_OK) {
        task_fmt f = {0};
        if (fmt_task_line(&f, &info) == PG_OK) {
          txt = f.buf;
          tlen = f.len;
          st = PG_CMD_OK;
        }
      }
    }
    pg_lease_release(driver);
  } else if (slice_eq(cmd, SL("tasks"))) {
    task_fmt f = {0};
    pg_status oz = pg_agent_app_observe_tasks(app, fmt_task_line, &f);
    if (oz == PG_OK) {
      txt = f.buf ? f.buf : dup_str("(no tasks)\n", 11);
      tlen = f.buf ? f.len : 11;
      st = PG_CMD_OK;
    } else {
      free(f.buf);
      st = PG_CMD_FAILED;
    }
  }
done:
  if (out) {
    out->status = st;
    out->output = txt;
    out->output_len = tlen;
  } else {
    free(txt);
  }
  return st;
}

void pg_command_result_free(pg_command_result *res) {
  if (!res)
    return;
  free(res->output);
  *res = (pg_command_result){0};
}

size_t pg_agent_app_command_count(const pg_agent_app *app) {
  if (!app)
    return 0;
  size_t total = sizeof(builtins) / sizeof(builtins[0]);
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  if (acquire_runtime(pg_agent_app_scope((pg_agent_app *)app), &lease, &rt) ==
      PG_OK) {
    total += rt->cmd_count;
    pg_lease_release(lease);
  }
  return total;
}

pg_status pg_agent_app_command_at(const pg_agent_app *app, size_t index,
                                  pg_user_command_info *out) {
  if (!app || !out)
    return PG_INVALID;
  size_t bn = sizeof(builtins) / sizeof(builtins[0]);
  if (index < bn) {
    *out = (pg_user_command_info){
        .name = {builtins[index].name, strlen(builtins[index].name)},
        .description = {builtins[index].desc, strlen(builtins[index].desc)},
        .builtin = 1};
    return PG_OK;
  }
  pg_lease *lease = NULL;
  pg_agent_runtime *rt = NULL;
  pg_status z = acquire_runtime(pg_agent_app_scope((pg_agent_app *)app), &lease,
                                &rt);
  if (z != PG_OK)
    return PG_NOT_FOUND;
  size_t ci = index - bn;
  if (ci >= rt->cmd_count) {
    pg_lease_release(lease);
    return PG_NOT_FOUND;
  }
  *out = (pg_user_command_info){
      .name = {rt->cmds[ci].name, rt->cmds[ci].name_len},
      .description = {rt->cmds[ci].desc, rt->cmds[ci].desc_len},
      .builtin = 0};
  pg_lease_release(lease);
  return PG_OK;
}
