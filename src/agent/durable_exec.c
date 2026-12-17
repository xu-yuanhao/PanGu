/* Built-in Durable tasks: pi.generation (v1) and pi.tool (v2 with v1->v2
 * migration), nested tool execution (NestedCallDoc), Core/services execution
 * bridge, and pg_agent_durable_plugin() host registration.
 * Reference: Pi Durable commit d5b3de22 harness/{generation,tool,provider}.ts */
#include "durable_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SL(s) ((pangu_slice){(s), sizeof(s) - 1})

static int slice_eq(pangu_slice a, pangu_slice b) {
  return a.len == b.len &&
         (!a.len || (a.data && b.data && !memcmp(a.data, b.data, a.len)));
}

static int contains_ci(pangu_slice hay, const char *needle) {
  size_t nlen = strlen(needle);
  if (!hay.data || hay.len < nlen)
    return 0;
  for (size_t i = 0; i + nlen <= hay.len; i++) {
    size_t j = 0;
    while (j < nlen && tolower((unsigned char)hay.data[i + j]) ==
                           tolower((unsigned char)needle[j]))
      j++;
    if (j == nlen)
      return 1;
  }
  return 0;
}

static int is_retryable_error(const pangu_message *m) {
  if (!m || m->stop_reason != PANGU_ERROR)
    return 0;
  return contains_ci(m->error, "429") || contains_ci(m->error, "rate limit") ||
         contains_ci(m->error, "overloaded") || contains_ci(m->error, "503") ||
         contains_ci(m->error, "502") || contains_ci(m->error, "timeout") ||
         contains_ci(m->error, "temporarily");
}

static const pg_durable_tool *find_tool(const pg_durable *d, pangu_slice name) {
  for (size_t i = 0; i < d->tool_count; i++)
    if (slice_eq(d->tools[i].tool.name, name))
      return &d->tools[i];
  return NULL;
}

/* ---------- Core model call bridge for pi.generation ---------- */
typedef struct {
  pg_durable *d;
  uint64_t conv_id;
  uint64_t task_id;
  pangu_core *captured;
} model_bridge;

static void model_live_cb(void *ctx, pangu_core *core, const pangu_event *e) {
  model_bridge *b = ctx;
  pg_d_emit(b->d, (pg_durable_event){.kind = PG_DURABLE_EVENT_LIVE,
                                     .id = b->task_id,
                                     .conversation_id = b->conv_id,
                                     .live = e});
  if (e->kind == PANGU_MESSAGE_END && e->message &&
      e->message->role == PANGU_ASSISTANT &&
      !pangu_core_message_count(b->captured)) {
    pangu_core_append(b->captured, e->message);
    /* Durable executes tool calls via durable pi.tool tasks, never inside Core. */
    for (size_t i = 0; i < e->message->content_count; i++) {
      if (e->message->content[i].kind == PANGU_TOOL_CALL) {
        pangu_core_cancel(core);
        break;
      }
    }
  }
}

static pangu_turn_decision finish_one_turn(void *ctx, pangu_core *core,
                                           const pangu_message *asst) {
  (void)ctx;
  (void)core;
  (void)asst;
  return PANGU_TURN_END_RUN;
}

static pg_durable_status invoke_model_once(pg_durable *d, uint64_t conv_id,
                                           uint64_t task_id, size_t cutoff,
                                           pangu_core **out_assistant) {
  *out_assistant = NULL;
  if (!d->has_loop_cfg ||
      (!d->loop_cfg.request_events && !d->loop_cfg.request &&
       !d->loop_cfg.model))
    return PG_DURABLE_FAILED;
  pg_d_conv *conv = pg_d_find_conv(d, conv_id);
  if (!conv)
    return PG_DURABLE_NOT_FOUND;
  pangu_core *core = NULL, *res = NULL;
  if (pangu_core_create(NULL, &core) != PANGU_OK ||
      pangu_core_create(NULL, &res) != PANGU_OK) {
    pangu_core_destroy(core);
    pangu_core_destroy(res);
    return PG_DURABLE_NOMEM;
  }
  size_t total = pangu_core_message_count(conv->messages);
  if (cutoff > total)
    cutoff = total;
  for (size_t i = 0; i < cutoff; i++) {
    if (pangu_core_append(core, pangu_core_message_at(conv->messages, i)) !=
        PANGU_OK) {
      pangu_core_destroy(res);
      pangu_core_destroy(core);
      return PG_DURABLE_NOMEM;
    }
  }
  pangu_loop_config cfg = d->loop_cfg;
  cfg.tools = NULL;
  cfg.tool_count = 0;
  cfg.finish_turn = finish_one_turn;
  model_bridge mb = {d, conv_id, task_id, res};
  uint64_t sub_id = 0;
  pangu_core_subscribe(core, model_live_cb, &mb, &sub_id);
  pangu_status z = pangu_core_run(core, NULL, 0, &cfg);
  pangu_core_unsubscribe(core, sub_id);
  pangu_core_destroy(core);
  if (!pangu_core_message_count(res)) {
    pangu_core_destroy(res);
    return z == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_FAILED;
  }
  *out_assistant = res;
  return PG_DURABLE_OK;
}

/* ---------- pi.generation (v1) ---------- */
static pg_durable_status spawn_tool_task(pg_durable *d, uint64_t conv_id,
                                         uint64_t owner_task_id,
                                         uint64_t assistant_entry,
                                         pangu_slice call_id,
                                         uint64_t *out_tid) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc)
    return PG_DURABLE_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  if (!root || !yyjson_mut_obj_add_str(doc, root, "kind", "model") ||
      !yyjson_mut_obj_add_uint(doc, root, "assistant", assistant_entry) ||
      !yyjson_mut_obj_add_strncpy(doc, root, "callId",
                                  call_id.data ? call_id.data : "",
                                  call_id.len)) {
    yyjson_mut_doc_free(doc);
    return PG_DURABLE_NOMEM;
  }
  size_t ilen = 0;
  char *in_json = yyjson_mut_write(doc, 0, &ilen);
  yyjson_mut_doc_free(doc);
  if (!in_json)
    return PG_DURABLE_NOMEM;
  pg_durable_task_create_options to = {.kind = SL("pi.tool"),
                                       .conversation_id = conv_id,
                                       .owner_task_id = owner_task_id,
                                       .background = 0,
                                       .input_json = {in_json, ilen}};
  pg_durable_status z = pg_durable_task_create(d, &to, out_tid);
  free(in_json);
  return z;
}

static pg_durable_status gen_run_phase(void *ctx,
                                       const pg_durable_task_info *task,
                                       pg_durable_runtime *rt) {
  (void)ctx;
  pg_durable *d = pg_durable_runtime_owner(rt);
  uint64_t cid = task->conversation_id;
  yyjson_doc *cp =
      yyjson_read(task->checkpoint_json.data, task->checkpoint_json.len, 0);
  if (!cp)
    return PG_DURABLE_CORRUPT;
  yyjson_val *root = yyjson_doc_get_root(cp);
  uint64_t attempt = 1;
  yyjson_val *av = yyjson_obj_get(root, "attempt");
  if (yyjson_is_uint(av))
    attempt = yyjson_get_uint(av);

  if (slice_eq(task->phase, SL("prepare"))) {
    yyjson_doc_free(cp);
    pg_d_conv *conv = pg_d_find_conv(d, cid);
    if (!conv || !pangu_core_message_count(conv->messages))
      return pg_durable_runtime_fail(rt, SL("no messages to send"));
    size_t cutoff = pangu_core_message_count(conv->messages);
    char buf[128];
    int n = snprintf(
        buf, sizeof(buf),
        "{\"phase\":\"request\",\"attempt\":%llu,\"cutoff\":%zu}",
        (unsigned long long)attempt, cutoff);
    pg_durable_status z = pg_durable_runtime_checkpoint(
        rt, SL("request"), (pangu_slice){buf, (size_t)n});
    if (z == PG_DURABLE_OK)
      pg_d_boundary(d, PG_BOUNDARY_MODEL_REQUEST, task->id);
    return z;
  }

  if (slice_eq(task->phase, SL("retry"))) {
    yyjson_doc_free(cp);
    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "{\"phase\":\"prepare\",\"attempt\":%llu}",
                     (unsigned long long)(attempt + 1));
    return pg_durable_runtime_checkpoint(rt, SL("prepare"),
                                         (pangu_slice){buf, (size_t)n});
  }

  if (slice_eq(task->phase, SL("request"))) {
    yyjson_val *cv = yyjson_obj_get(root, "cutoff");
    size_t cutoff = yyjson_is_uint(cv) ? (size_t)yyjson_get_uint(cv) : 0;
    yyjson_doc_free(cp);
    pangu_core *asst_box = NULL;
    pg_durable_status mz =
        invoke_model_once(d, cid, task->id, cutoff, &asst_box);
    if (mz != PG_DURABLE_OK)
      return pg_durable_runtime_fail(rt, SL("model request failed"));
    const pangu_message *asst = pangu_core_message_at(asst_box, 0);
    pg_durable_runtime_add_usage(rt, &asst->usage);
    pg_d_conv *conv = pg_d_find_conv(d, cid);
    pg_d_add_usage(&conv->usage, &asst->usage);

    /* Retryable error -> durable sleep with exponential backoff */
    if (is_retryable_error(asst) && attempt <= d->max_model_retries) {
      uint64_t shift = attempt > 1 ? (attempt - 1) : 0;
      if (shift > 10)
        shift = 10;
      uint64_t delay = d->retry_base_delay_ms << shift;
      uint64_t until = pg_d_now(d) + delay;
      pangu_core_destroy(asst_box);
      char buf[128];
      int n = snprintf(buf, sizeof(buf),
                       "{\"phase\":\"retry\",\"attempt\":%llu,\"until\":%llu}",
                       (unsigned long long)attempt, (unsigned long long)until);
      return pg_durable_runtime_sleep(rt, SL("retry"),
                                      (pangu_slice){buf, (size_t)n}, until);
    }

    /* Commit assistant message to conversation */
    if (pangu_core_append(conv->messages, asst) != PANGU_OK) {
      pangu_core_destroy(asst_box);
      return PG_DURABLE_NOMEM;
    }
    uint64_t asst_entry = pangu_core_message_count(conv->messages);
    /* Collect tool calls from assistant message */
    size_t tc_count = 0;
    for (size_t i = 0; i < asst->content_count; i++)
      if (asst->content[i].kind == PANGU_TOOL_CALL)
        tc_count++;

    if (!tc_count) {
      int is_err = asst->stop_reason == PANGU_ERROR;
      pangu_slice err_msg = asst->error;
      char res_buf[64];
      int rn = snprintf(res_buf, sizeof(res_buf), "{\"entryId\":%llu}",
                        (unsigned long long)asst_entry);
      pg_durable_status z =
          is_err ? pg_durable_runtime_fail(
                       rt, err_msg.len ? err_msg : SL("assistant error"))
                 : pg_durable_runtime_complete(
                       rt, (pangu_slice){res_buf, (size_t)rn});
      pangu_core_destroy(asst_box);
      if (z == PG_DURABLE_OK)
        pg_d_boundary(d, PG_BOUNDARY_OUTPUT_COMMIT, task->id);
      return z;
    }

    /* Spawn tool tasks (sequential tools run one-by-one via pending[], others
     * in batch). */
    int any_seq = 0;
    for (size_t i = 0; i < asst->content_count; i++) {
      if (asst->content[i].kind == PANGU_TOOL_CALL) {
        const pg_durable_tool *dt = find_tool(d, asst->content[i].name);
        if (dt && dt->sequential)
          any_seq = 1;
      }
    }
    uint64_t *spawned = calloc(tc_count, sizeof(uint64_t));
    if (!spawned) {
      pangu_core_destroy(asst_box);
      return PG_DURABLE_NOMEM;
    }
    size_t spawned_count = 0;
    yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *troot = tdoc ? yyjson_mut_obj(tdoc) : NULL,
                   *tarr = tdoc ? yyjson_mut_arr(tdoc) : NULL,
                   *parr = tdoc ? yyjson_mut_arr(tdoc) : NULL;
    if (!tdoc || !troot || !tarr || !parr) {
      free(spawned);
      yyjson_mut_doc_free(tdoc);
      pangu_core_destroy(asst_box);
      return PG_DURABLE_NOMEM;
    }
    yyjson_mut_doc_set_root(tdoc, troot);
    pg_durable_status z = PG_DURABLE_OK;
    for (size_t i = 0; i < asst->content_count && z == PG_DURABLE_OK; i++) {
      if (asst->content[i].kind != PANGU_TOOL_CALL)
        continue;
      if (any_seq && spawned_count > 0) {
        if (!yyjson_mut_arr_add_strncpy(tdoc, parr, asst->content[i].id.data,
                                        asst->content[i].id.len))
          z = PG_DURABLE_NOMEM;
      } else {
        uint64_t tid = 0;
        z = spawn_tool_task(d, cid, task->id, asst_entry, asst->content[i].id,
                            &tid);
        if (z == PG_DURABLE_OK) {
          spawned[spawned_count++] = tid;
          if (!yyjson_mut_arr_add_uint(tdoc, tarr, tid))
            z = PG_DURABLE_NOMEM;
        }
      }
    }
    pangu_core_destroy(asst_box);
    if (z == PG_DURABLE_OK &&
        (!yyjson_mut_obj_add_str(tdoc, troot, "phase", "tools") ||
         !yyjson_mut_obj_add_uint(tdoc, troot, "assistant", asst_entry) ||
         !yyjson_mut_obj_add_val(tdoc, troot, "tools", tarr) ||
         !yyjson_mut_obj_add_val(tdoc, troot, "pending", parr)))
      z = PG_DURABLE_NOMEM;
    size_t cp_len = 0;
    char *cp_str = z == PG_DURABLE_OK ? yyjson_mut_write(tdoc, 0, &cp_len) : NULL;
    yyjson_mut_doc_free(tdoc);
    if (z == PG_DURABLE_OK && !cp_str)
      z = PG_DURABLE_NOMEM;
    if (z == PG_DURABLE_OK)
      z = pg_durable_runtime_wait(rt, SL("tools"), (pangu_slice){cp_str, cp_len},
                                  spawned, spawned_count, PG_JOIN_ALL_SETTLED);
    free(cp_str);
    free(spawned);
    return z;
  }

  if (slice_eq(task->phase, SL("tools"))) {
    yyjson_val *av_e = yyjson_obj_get(root, "assistant"),
               *parr = yyjson_obj_get(root, "pending"),
               *tarr = yyjson_obj_get(root, "tools");
    uint64_t asst_entry = yyjson_is_uint(av_e) ? yyjson_get_uint(av_e) : 0;
    size_t pending_n = yyjson_is_arr(parr) ? yyjson_arr_size(parr) : 0;
    if (pending_n > 0) {
      yyjson_val *first = yyjson_arr_get_first(parr);
      pangu_slice next_call = {yyjson_get_str(first), yyjson_get_len(first)};
      uint64_t next_tid = 0;
      pg_durable_status z =
          spawn_tool_task(d, cid, task->id, asst_entry, next_call, &next_tid);
      if (z != PG_DURABLE_OK) {
        yyjson_doc_free(cp);
        return z;
      }
      yyjson_mut_doc *nd = yyjson_mut_doc_new(NULL);
      yyjson_mut_val *nr = nd ? yyjson_mut_obj(nd) : NULL,
                     *nt = nd ? yyjson_mut_arr(nd) : NULL,
                     *np = nd ? yyjson_mut_arr(nd) : NULL;
      if (!nd || !nr || !nt || !np) {
        yyjson_mut_doc_free(nd);
        yyjson_doc_free(cp);
        return PG_DURABLE_NOMEM;
      }
      yyjson_mut_doc_set_root(nd, nr);
      size_t idx, max;
      yyjson_val *it;
      if (yyjson_is_arr(tarr))
        yyjson_arr_foreach(tarr, idx, max, it)
            yyjson_mut_arr_add_uint(nd, nt, yyjson_get_uint(it));
      yyjson_mut_arr_add_uint(nd, nt, next_tid);
      yyjson_arr_foreach(parr, idx, max, it) {
        if (idx > 0)
          yyjson_mut_arr_add_strncpy(nd, np, yyjson_get_str(it),
                                     yyjson_get_len(it));
      }
      yyjson_mut_obj_add_str(nd, nr, "phase", "tools");
      yyjson_mut_obj_add_uint(nd, nr, "assistant", asst_entry);
      yyjson_mut_obj_add_val(nd, nr, "tools", nt);
      yyjson_mut_obj_add_val(nd, nr, "pending", np);
      size_t nlen = 0;
      char *nstr = yyjson_mut_write(nd, 0, &nlen);
      yyjson_mut_doc_free(nd);
      yyjson_doc_free(cp);
      if (!nstr)
        return PG_DURABLE_NOMEM;
      z = pg_durable_runtime_wait(rt, SL("tools"), (pangu_slice){nstr, nlen},
                                  &next_tid, 1, PG_JOIN_ALL_SETTLED);
      free(nstr);
      return z;
    }
    yyjson_doc_free(cp);
    /* Check steering inbox items at tool-round boundary */
    pg_d_conv *conv = pg_d_find_conv(d, cid);
    if (conv) {
      size_t k = 0;
      while (k < conv->inbox_count) {
        pg_d_sub *s = pg_d_find_sub(d, conv->inbox_ids[k]);
        if (s && s->status == PG_SUBMISSION_QUEUED &&
            s->when_busy == PG_DURABLE_WHEN_BUSY_STEER && s->message &&
            pangu_core_message_count(s->message)) {
          if (pangu_core_append(conv->messages,
                                pangu_core_message_at(s->message, 0)) !=
              PANGU_OK)
            return PG_DURABLE_NOMEM;
          s->entry_id = pangu_core_message_count(conv->messages);
          s->status = PG_SUBMISSION_PLACED;
          s->generation_task_id = task->id;
          for (size_t j = k + 1; j < conv->inbox_count; j++)
            conv->inbox_ids[j - 1] = conv->inbox_ids[j];
          conv->inbox_count--;
        } else {
          k++;
        }
      }
    }
    return pg_durable_runtime_checkpoint(
        rt, SL("prepare"), SL("{\"phase\":\"prepare\",\"attempt\":1}"));
  }

  yyjson_doc_free(cp);
  return PG_DURABLE_CORRUPT;
}

/* ---------- pi.tool (v2 with v1->v2 migration + NestedCallDoc) ---------- */
typedef struct {
  int is_nested;
  uint64_t assistant_entry;
  uint64_t parent_task_id;
  size_t nested_key_len;
  char *nested_key;
  char *call_id;
  char *tool_name;
  char *args_json;
} parsed_tool_input;

static void free_tool_input(parsed_tool_input *p) {
  free(p->nested_key);
  free(p->call_id);
  free(p->tool_name);
  free(p->args_json);
  *p = (parsed_tool_input){0};
}

static pg_durable_status parse_tool_input(const pg_durable *d, uint64_t conv_id,
                                          pangu_slice input_json,
                                          parsed_tool_input *out) {
  *out = (parsed_tool_input){0};
  yyjson_doc *doc = yyjson_read(input_json.data, input_json.len, 0);
  if (!doc)
    return PG_DURABLE_CORRUPT;
  yyjson_val *r = yyjson_doc_get_root(doc);
  yyjson_val *kv = yyjson_obj_get(r, "kind");
  if (kv && yyjson_equals_str(kv, "nested")) {
    yyjson_val *pt = yyjson_obj_get(r, "parent"),
               *nk = yyjson_obj_get(r, "key"),
               *ci = yyjson_obj_get(r, "callId"),
               *tn = yyjson_obj_get(r, "name"),
               *aj = yyjson_obj_get(r, "arguments");
    if (!yyjson_is_uint(pt) || !yyjson_is_str(nk) || !yyjson_is_str(ci) ||
        !yyjson_is_str(tn) || !yyjson_is_str(aj)) {
      yyjson_doc_free(doc);
      return PG_DURABLE_CORRUPT;
    }
    out->is_nested = 1;
    out->parent_task_id = yyjson_get_uint(pt);
    out->nested_key_len = yyjson_get_len(nk);
    out->nested_key = pg_d_strdup(yyjson_get_str(nk), yyjson_get_len(nk));
    out->call_id = pg_d_strdup(yyjson_get_str(ci), yyjson_get_len(ci));
    out->tool_name = pg_d_strdup(yyjson_get_str(tn), yyjson_get_len(tn));
    out->args_json = pg_d_strdup(yyjson_get_str(aj), yyjson_get_len(aj));
    yyjson_doc_free(doc);
    if (!out->nested_key || !out->call_id || !out->tool_name || !out->args_json) {
      free_tool_input(out);
      return PG_DURABLE_NOMEM;
    }
    return PG_DURABLE_OK;
  }
  yyjson_val *ae = yyjson_obj_get(r, "assistant"),
             *ci = yyjson_obj_get(r, "callId");
  if (!yyjson_is_uint(ae) || !yyjson_is_str(ci)) {
    yyjson_doc_free(doc);
    return PG_DURABLE_CORRUPT;
  }
  out->assistant_entry = yyjson_get_uint(ae);
  out->call_id = pg_d_strdup(yyjson_get_str(ci), yyjson_get_len(ci));
  yyjson_doc_free(doc);
  if (!out->call_id)
    return PG_DURABLE_NOMEM;
  const pg_d_conv *conv = pg_d_find_conv(d, conv_id);
  if (!conv || !out->assistant_entry ||
      out->assistant_entry > pangu_core_message_count(conv->messages)) {
    free_tool_input(out);
    return PG_DURABLE_CORRUPT;
  }
  const pangu_message *asst =
      pangu_core_message_at(conv->messages, out->assistant_entry - 1);
  pangu_slice cid_sl = {out->call_id, strlen(out->call_id)};
  for (size_t i = 0; i < asst->content_count; i++) {
    if (asst->content[i].kind == PANGU_TOOL_CALL &&
        slice_eq(asst->content[i].id, cid_sl)) {
      out->tool_name =
          pg_d_strdup(asst->content[i].name.data, asst->content[i].name.len);
      out->args_json =
          pg_d_strdup(asst->content[i].data.data, asst->content[i].data.len);
      if (!out->tool_name || !out->args_json) {
        free_tool_input(out);
        return PG_DURABLE_NOMEM;
      }
      return PG_DURABLE_OK;
    }
  }
  free_tool_input(out);
  return PG_DURABLE_NOT_FOUND;
}

typedef struct {
  pangu_core *result;
  pangu_status status;
} tool_capture;

/* Tool-owned slices expire when the sink returns, including image data and
 * JSON. Use the same deep copy as the transcript for every content kind. */
static pangu_status capture_tool_sink(void *ctx, const pangu_message *m,
                                      int final) {
  tool_capture *cap = ctx;
  if (!final || cap->status != PANGU_OK)
    return cap->status;
  if (!m || cap->result)
    return cap->status = PANGU_INVALID;
  cap->status = pangu_core_create(NULL, &cap->result);
  if (cap->status == PANGU_OK) {
    pangu_message result = *m;
    result.role = PANGU_TOOL_RESULT;
    cap->status = pangu_core_append(cap->result, &result);
  }
  return cap->status;
}

static pg_d_nested *find_nested(pg_durable *d, uint64_t caller_id,
                                pangu_slice key) {
  for (size_t i = 0; i < d->nested_count; i++)
    if (d->nested[i].caller_task_id == caller_id &&
        slice_eq((pangu_slice){d->nested[i].key, d->nested[i].key_len}, key))
      return &d->nested[i];
  return NULL;
}

pg_durable_status pg_durable_codemode_store(const pg_durable *d, uint64_t id,
                                            pangu_slice *out) {
  if (!out) return PG_DURABLE_INVALID;
  *out = (pangu_slice){0};
  if (!d || d->closed || !id) return PG_DURABLE_INVALID;
  const pg_d_conv *c = pg_d_find_conv(d, id);
  if (!c) return PG_DURABLE_NOT_FOUND;
  *out = c->codemode_store
             ? (pangu_slice){c->codemode_store, strlen(c->codemode_store)}
             : SL("{}");
  return PG_DURABLE_OK;
}

static pg_durable_status active_task(pg_durable *d, uint64_t tid, pg_d_task **out) {
  if (!d || d->closed || !tid)
    return PG_DURABLE_INVALID;
  if (d->readonly) return PG_DURABLE_READ_ONLY;
  if (!d->active_tool || d->active_tool->task_id != tid || d->dispatching)
    return PG_DURABLE_BUSY;
  pg_d_task *t = pg_d_find_task(d, tid);
  if (!t || t->abort_requested) return PG_DURABLE_CANCELLED;
  *out = t;
  return PG_DURABLE_OK;
}

static pg_durable_status copy_object(pangu_slice json, char **out) {
  if (!json.data || !json.len) return PG_DURABLE_INVALID;
  yyjson_read_err err;
  yyjson_doc *doc = yyjson_read_opts((char *)json.data, json.len, 0, NULL, &err);
  if (!doc)
    return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION
               ? PG_DURABLE_NOMEM : PG_DURABLE_INVALID;
  int valid = yyjson_is_obj(yyjson_doc_get_root(doc));
  yyjson_doc_free(doc);
  if (!valid) return PG_DURABLE_INVALID;
  char *copy = pg_d_strdup(json.data, json.len);
  if (!copy) return PG_DURABLE_NOMEM;
  *out = copy;
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_read_tool_replay(pg_durable *d, uint64_t tid,
                                             pangu_slice *out) {
  if (!out) return PG_DURABLE_INVALID;
  pg_d_task *t;
  pg_durable_status z = active_task(d, tid, &t);
  if (z != PG_DURABLE_OK) return z;
  const char *p = t->tool_replay_json;
  *out = (pangu_slice){p, p ? strlen(p) : 0};
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_write_tool_replay(pg_durable *d, uint64_t tid,
                                              pangu_slice json) {
  pg_d_task *t;
  pg_durable_status z = active_task(d, tid, &t);
  if (z != PG_DURABLE_OK) return z;
  char *copy;
  z = copy_object(json, &copy);
  if (z != PG_DURABLE_OK) return z;
  char *old = t->tool_replay_json;
  t->tool_replay_json = copy;
  z = pg_d_store_persist(d);
  if (z != PG_DURABLE_OK) t->tool_replay_json = old;
  free(z == PG_DURABLE_OK ? old : copy);
  return z;
}

pg_durable_status pg_durable_stage_codemode_store(pg_durable *d, uint64_t tid,
                                                  pangu_slice json) {
  pg_d_task *task;
  pg_durable_status status = active_task(d, tid, &task);
  if (status != PG_DURABLE_OK) return status;
  char *copy;
  status = copy_object(json, &copy);
  if (status != PG_DURABLE_OK) return status;
  free(d->active_tool->store_draft);
  d->active_tool->store_draft = copy;
  return PG_DURABLE_OK;
}

static pg_durable_status finish_tool(pg_durable_runtime *rt, pangu_slice receipt,
                                     const char *fail_msg) {
  if (rt->tool_cancelled)
    return pg_durable_runtime_cancel(rt, SL("tool cancelled"));
  if (fail_msg)
    return pg_durable_runtime_fail(rt, (pangu_slice){fail_msg, strlen(fail_msg)});
  return rt->store_draft ? pg_d_commit_tool_store(rt, receipt)
                         : pg_durable_runtime_complete(rt, receipt);
}

static pg_durable_status settle_tool_result(pg_durable *d,
                                            pg_durable_runtime *rt,
                                            uint64_t conv_id,
                                            const parsed_tool_input *in,
                                            const pangu_message *result,
                                            const char *fail_msg) {
  pangu_message tr = *result;
  tr.tool_call_id = (pangu_slice){in->call_id, strlen(in->call_id)};
  tr.tool_name = (pangu_slice){in->tool_name, strlen(in->tool_name)};
  if (in->is_nested) {
    pg_d_nested *n = find_nested(d, in->parent_task_id,
                                 (pangu_slice){in->nested_key, in->nested_key_len});
    if (!n || n->settled || n->child_task_id != pg_durable_runtime_task_id(rt))
      return PG_DURABLE_CORRUPT;
    pangu_core *owned = NULL;
    if (pangu_core_create(NULL, &owned) != PANGU_OK)
      return PG_DURABLE_NOMEM;
    pangu_status copied = pangu_core_append(owned, &tr);
    if (copied != PANGU_OK) {
      pangu_core_destroy(owned);
      return copied == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_INVALID;
    }
    n->result = owned;
    n->settled = 1;
    pg_durable_status z = finish_tool(rt, SL("{\"kind\":\"nested\"}"), fail_msg);
    if (z == PG_DURABLE_OK) {
      pg_d_boundary(d, PG_BOUNDARY_OUTPUT_COMMIT, pg_durable_runtime_task_id(rt));
    } else {
      /* Do not expose a failed output commit as a replay cache hit. */
      n = find_nested(d, in->parent_task_id,
                      (pangu_slice){in->nested_key, in->nested_key_len});
      if (n && n->result == owned) {
        n->result = NULL;
        n->settled = 0;
        pangu_core_destroy(owned);
      }
    }
    return z;
  }
  pg_d_conv *conv = pg_d_find_conv(d, conv_id);
  if (!conv)
    return PG_DURABLE_NOT_FOUND;
  /* With a staged write, keep the prior transcript for allocation-free
   * rollback if persistence fails. No callbacks run until commit. */
  pangu_core *next = conv->messages;
  pangu_core *previous = NULL;
  if (rt->store_draft) {
    previous = conv->messages;
    if (pangu_core_create(NULL, &next) != PANGU_OK) return PG_DURABLE_NOMEM;
    for (size_t i = 0; i < pangu_core_message_count(previous); ++i) {
      if (pangu_core_append(next, pangu_core_message_at(previous, i)) != PANGU_OK) {
        pangu_core_destroy(next);
        return PG_DURABLE_NOMEM;
      }
    }
  }
  pangu_status appended = pangu_core_append(next, &tr);
  if (appended != PANGU_OK) {
    if (previous) pangu_core_destroy(next);
    return appended == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_INVALID;
  }
  conv->messages = next;
  uint64_t eid = pangu_core_message_count(conv->messages);
  char buf[96];
  int n = snprintf(buf, sizeof(buf), "{\"kind\":\"model\",\"entryId\":%llu}",
                   (unsigned long long)eid);
  pg_durable_status z = finish_tool(rt, (pangu_slice){buf, (size_t)n}, fail_msg);
  if (previous) {
    if (z != PG_DURABLE_OK) {
      conv->messages = previous;
      pangu_core_destroy(next);
    } else {
      pangu_core_destroy(previous);
    }
  }
  if (z == PG_DURABLE_OK)
    pg_d_boundary(d, PG_BOUNDARY_OUTPUT_COMMIT, pg_durable_runtime_task_id(rt));
  return z;
}

static pg_durable_status settle_tool_error(pg_durable *d, pg_durable_runtime *rt,
                                           uint64_t conv_id,
                                           const parsed_tool_input *in,
                                           const char *text, int fail_task) {
  pangu_content c = {.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  pangu_message m = {.role = PANGU_TOOL_RESULT, .content = &c,
                     .content_count = 1, .is_error = 1};
  return settle_tool_result(d, rt, conv_id, in, &m, fail_task ? text : NULL);
}

typedef struct nested_op {
  struct nested_op *next;
  pg_durable_runtime *parent;
  pg_durable_runtime child;
  uint64_t order, conv_id;
  pangu_slice key;
  parsed_tool_input input;
  pangu_content call;
  tool_capture capture;
  const pangu_tool *tool;
  void *handle;
  const pangu_message *result;
  int sequential;
} nested_op;

static pangu_status nested_sink(void *ctx, const pangu_message *m, int final) {
  nested_op *op = ctx;
  pangu_status st = capture_tool_sink(&op->capture, m, final);
  if ((final || st) && !op->order)
    op->order = ++op->parent->completion_seq;
  return st;
}

static pg_durable_status finish_capture(pg_durable *d, pg_durable_runtime *rt,
                                        uint64_t task_id, uint64_t conv_id,
                                        const parsed_tool_input *in,
                                        pangu_content call, tool_capture cap,
                                        pangu_status tz) {
  const pg_d_task *task = pg_d_find_task(d, task_id);
  char *repl = NULL;
  pangu_content *blocks = NULL;
  pg_durable_status z = PG_DURABLE_NOMEM;
  if (tz == PANGU_CANCELLED || (task && task->abort_requested)) goto cancelled;
  if (cap.status != PANGU_OK || tz == PANGU_NOMEM) {
    if (cap.status != PANGU_NOMEM && tz != PANGU_NOMEM)
      z = PG_DURABLE_INVALID;
    goto done;
  }
  pangu_content fallback = {.kind = PANGU_TEXT,
                            .data = tz == PANGU_OK ? SL("") : SL("tool execution failed")};
  pangu_message rm = {.role = PANGU_TOOL_RESULT, .content = &fallback,
                      .content_count = 1, .is_error = tz != PANGU_OK};
  if (cap.result)
    rm = *pangu_core_message_at(cap.result, 0);
  int successful = tz == PANGU_OK && cap.result && !rm.is_error;
  if (tz != PANGU_OK) rm.is_error = 1;
  rm.tool_call_id = call.id;
  rm.tool_name = call.name;
  if (d->has_hooks && d->hooks.after_tool) {
    int err = rm.is_error;
    pg_durable_status hook =
        d->hooks.after_tool(d->hooks.ctx, task_id, &call, &rm, &repl, &err);
    if (hook == PG_DURABLE_CANCELLED) goto cancelled;
    if (hook != PG_DURABLE_OK) {
      successful = 0;
      rm.is_error = 1;
    } else {
      rm.is_error = err;
      if (repl) {
        size_t i = 0;
        while (i < rm.content_count && rm.content[i].kind != PANGU_TEXT)
          ++i;
        size_t prepend = i == rm.content_count;
        if (rm.content_count >= SIZE_MAX / sizeof(*blocks)) goto done;
        blocks = calloc(rm.content_count + prepend, sizeof(*blocks));
        if (!blocks) goto done;
        if (rm.content_count)
          memcpy(blocks + prepend, rm.content, rm.content_count * sizeof(*blocks));
        if (prepend) i = 0;
        blocks[i].kind = PANGU_TEXT;
        blocks[i].data = (pangu_slice){repl, strlen(repl)};
        rm.content = blocks;
        rm.content_count += prepend;
      }
    }
  }
  task = pg_d_find_task(d, task_id);
  if (task && task->abort_requested) goto cancelled;
  if (!successful || rm.is_error) {
    free(rt->store_draft);
    rt->store_draft = NULL;
  }
  z = settle_tool_result(d, rt, conv_id, in, &rm, NULL);
  goto done;
cancelled:
  /* Pair the model's call with an error result, never a staged success. */
  rt->tool_cancelled = 1;
  free(rt->store_draft);
  rt->store_draft = NULL;
  z = settle_tool_error(d, rt, conv_id, in, "tool cancelled", 0);
done:
  free(rt->store_draft);
  rt->store_draft = NULL;
  free(blocks);
  free(repl);
  pangu_core_destroy(cap.result);
  return z;
}

static pg_durable_status execute_tool_now(pg_durable *d, pg_durable_runtime *rt,
                                          uint64_t task_id, uint64_t conv_id,
                                          parsed_tool_input *in,
                                          const pg_durable_tool *dt,
                                          const char *args_json) {
  pangu_content call = {.kind = PANGU_TOOL_CALL,
                        .id = {in->call_id, strlen(in->call_id)},
                        .name = {in->tool_name, strlen(in->tool_name)},
                        .data = {args_json, strlen(args_json)}};
  tool_capture cap = {0};
  pg_durable_runtime *prev_active = d->active_tool;
  d->active_tool = rt;
  nested_op *op = rt->starting;
  if (op && dt->tool.start && dt->tool.release && d->loop_cfg.pump) {
    char *args = pg_d_strdup(args_json, call.data.len);
    if (!args) {
      d->active_tool = prev_active;
      return PG_DURABLE_NOMEM;
    }
    op->input = *in;
    *in = (parsed_tool_input){0};
    free(op->input.args_json);
    op->input.args_json = args;
    op->call = call;
    op->call.data.data = args;
    op->conv_id = conv_id;
    op->tool = &dt->tool;
    /* start owns one operation, not a second nested event loop. */
    rt->pumping = 1;
    pangu_status st = dt->tool.start(dt->tool.ctx, NULL, &op->call,
                                     nested_sink, op, &op->handle);
    rt->pumping = 0;
    d->active_tool = prev_active;
    if (st == PANGU_OK && op->handle) return PG_DURABLE_OK;
    if (op->handle) dt->tool.release(dt->tool.ctx, op->handle);
    op->handle = NULL;
    cap = op->capture;
    op->capture = (tool_capture){0};
    return finish_capture(d, rt, task_id, conv_id, &op->input, op->call, cap,
                          st == PANGU_OK ? PANGU_INVALID : st);
  }
  pangu_status tz = dt->tool.execute
      ? dt->tool.execute(dt->tool.ctx, NULL, &call, capture_tool_sink, &cap)
      : PANGU_INVALID;
  pg_durable_status cleanup = pg_durable_nested_release(d, task_id);
  d->active_tool = prev_active;
  pg_durable_status z = finish_capture(d, rt, task_id, conv_id, in, call, cap,
                                        cleanup ? PANGU_CANCELLED : tz);
  return cleanup ? cleanup : z;
}

static pg_durable_status tool_migrate_v1_to_v2(void *ctx, uint32_t from_version,
                                              pangu_slice input_json,
                                              pangu_slice checkpoint_json,
                                              char **out_in, char **out_cp) {
  (void)ctx;
  (void)from_version;
  yyjson_doc *doc = yyjson_read(input_json.data, input_json.len, 0);
  if (!doc)
    return PG_DURABLE_CORRUPT;
  yyjson_mut_doc *md = yyjson_doc_mut_copy(doc, NULL);
  yyjson_doc_free(doc);
  if (!md)
    return PG_DURABLE_NOMEM;
  yyjson_mut_val *r = yyjson_mut_doc_get_root(md);
  if (!yyjson_mut_is_obj(r) || !yyjson_mut_obj_add_str(md, r, "kind", "model")) {
    yyjson_mut_doc_free(md);
    return PG_DURABLE_CORRUPT;
  }
  *out_in = yyjson_mut_write(md, 0, NULL);
  yyjson_mut_doc_free(md);
  *out_cp = pg_d_strdup(checkpoint_json.data, checkpoint_json.len);
  return (*out_in && *out_cp) ? PG_DURABLE_OK : PG_DURABLE_NOMEM;
}

static pg_durable_status tool_run_phase(void *ctx,
                                        const pg_durable_task_info *task,
                                        pg_durable_runtime *rt) {
  (void)ctx;
  pg_durable *d = pg_durable_runtime_owner(rt);
  parsed_tool_input in = {0};
  pg_durable_status z =
      parse_tool_input(d, task->conversation_id, task->input_json, &in);
  if (z != PG_DURABLE_OK)
    return z;
  const pg_durable_tool *dt =
      find_tool(d, (pangu_slice){in.tool_name, strlen(in.tool_name)});

  if (slice_eq(task->phase, SL("call"))) {
    if (!dt) {
      char msg[128];
      snprintf(msg, sizeof(msg), "Tool %s is not available",
                       in.tool_name);
      z = settle_tool_error(d, rt, task->conversation_id, &in, msg, 0);
      free_tool_input(&in);
      return z;
    }
    char *final_args = pg_d_strdup(in.args_json, strlen(in.args_json));
    if (!final_args) {
      free_tool_input(&in);
      return PG_DURABLE_NOMEM;
    }
    /* Schema validation before hook */
    if (dt->tool.validate && dt->tool.schema_json.len) {
      if (dt->tool.validate(dt->tool.ctx, dt->tool.schema_json,
                            (pangu_slice){final_args, strlen(final_args)}) !=
          PANGU_OK) {
        free(final_args);
        z = settle_tool_error(d, rt, task->conversation_id, &in,
                               "Invalid tool arguments", 0);
        free_tool_input(&in);
        return z;
      }
    }
    /* beforeTool hook (may rewrite args or block) */
    if (d->has_hooks && d->hooks.before_tool) {
      pangu_content call = {.kind = PANGU_TOOL_CALL,
                            .id = {in.call_id, strlen(in.call_id)},
                            .name = {in.tool_name, strlen(in.tool_name)},
                            .data = {final_args, strlen(final_args)}};
      char *rewritten = NULL, *block = NULL;
      pg_durable_status hz = d->hooks.before_tool(
          d->hooks.ctx, task->id, &call, &rewritten, &block);
      if (hz != PG_DURABLE_OK) {
        pg_d_report(d, PG_REPORT_HOOK, task->id, "beforeTool",
                    "beforeTool hook failed");
        free(rewritten);
        free(block);
        free(final_args);
        z = settle_tool_error(d, rt, task->conversation_id, &in,
                               "Tool call blocked: hook error", 0);
        free_tool_input(&in);
        return z;
      }
      if (block) {
        char bmsg[256];
        snprintf(bmsg, sizeof(bmsg), "Tool call blocked: %s", block);
        free(rewritten);
        free(block);
        free(final_args);
        z = settle_tool_error(d, rt, task->conversation_id, &in, bmsg, 0);
        free_tool_input(&in);
        return z;
      }
      if (rewritten) {
        free(final_args);
        final_args = rewritten;
      }
    }

    /* DURABLE INTENT CHECKPOINT before executing side effects! */
    yyjson_mut_doc *cd = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *cr = cd ? yyjson_mut_obj(cd) : NULL;
    if (!cd || !cr || !yyjson_mut_obj_add_str(cd, cr, "phase", "execute") ||
        !yyjson_mut_obj_add_str(cd, cr, "arguments", final_args) ||
        !yyjson_mut_obj_add_str(
            cd, cr, "replay",
            dt->replay == PG_TOOL_REPLAY_SAFE ? "safe" : "unsafe")) {
      yyjson_mut_doc_free(cd);
      free(final_args);
      free_tool_input(&in);
      return PG_DURABLE_NOMEM;
    }
    yyjson_mut_doc_set_root(cd, cr);
    size_t clen = 0;
    char *cstr = yyjson_mut_write(cd, 0, &clen);
    yyjson_mut_doc_free(cd);
    if (!cstr) {
      free(final_args);
      free_tool_input(&in);
      return PG_DURABLE_NOMEM;
    }
    z = pg_durable_runtime_checkpoint(rt, SL("execute"),
                                      (pangu_slice){cstr, clen});
    free(cstr);
    if (z != PG_DURABLE_OK) {
      free(final_args);
      free_tool_input(&in);
      return z;
    }
    /* Process-crash boundary RIGHT AFTER durable intent, BEFORE tool run! */
    pg_d_boundary(d, PG_BOUNDARY_TOOL_INTENT, task->id);

    z = execute_tool_now(d, rt, task->id, task->conversation_id, &in, dt,
                         final_args);
    free(final_args);
    free_tool_input(&in);
    return z;
  }

  /* Recovery phase "execute": rerun ONLY when BOTH stored replay AND current
   * registered tool policy say SAFE! Otherwise fail as interrupted! */
  if (slice_eq(task->phase, SL("execute"))) {
    yyjson_doc *cp =
        yyjson_read(task->checkpoint_json.data, task->checkpoint_json.len, 0);
    if (!cp) {
      free_tool_input(&in);
      return PG_DURABLE_CORRUPT;
    }
    yyjson_val *r = yyjson_doc_get_root(cp);
    yyjson_val *rv = yyjson_obj_get(r, "replay"),
               *av = yyjson_obj_get(r, "arguments");
    int stored_safe = rv && yyjson_equals_str(rv, "safe");
    char *args = av && yyjson_is_str(av)
                     ? pg_d_strdup(yyjson_get_str(av), yyjson_get_len(av))
                     : pg_d_strdup(in.args_json, strlen(in.args_json));
    yyjson_doc_free(cp);
    if (!args) {
      free_tool_input(&in);
      return PG_DURABLE_NOMEM;
    }
    if (stored_safe && dt && dt->replay == PG_TOOL_REPLAY_SAFE) {
      z = execute_tool_now(d, rt, task->id, task->conversation_id, &in, dt,
                           args);
    } else {
      char msg[192];
      snprintf(msg, sizeof(msg),
                       "Tool %s was interrupted and may have partially run",
                       in.tool_name);
      z = settle_tool_error(d, rt, task->conversation_id, &in, msg, 1);
    }
    free(args);
    free_tool_input(&in);
    return z;
  }

  free_tool_input(&in);
  return PG_DURABLE_CORRUPT;
}

/* Nested durable tool execution (NestedCallDoc) */
uint64_t pg_durable_active_tool_task(const pg_durable *d) {
  return d && !d->closed && d->active_tool ? d->active_tool->task_id : 0;
}

static pg_durable_status create_nested(pg_durable *d, uint64_t caller_task_id,
                                       uint64_t conv_id, pangu_slice key,
                                       const pangu_content *call, uint64_t *id) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  yyjson_mut_val *r = doc ? yyjson_mut_obj(doc) : NULL;
  if (!doc || !r || !yyjson_mut_obj_add_str(doc, r, "kind", "nested") ||
      !yyjson_mut_obj_add_uint(doc, r, "parent", caller_task_id) ||
      !yyjson_mut_obj_add_strncpy(doc, r, "key", key.data, key.len) ||
      !yyjson_mut_obj_add_strncpy(doc, r, "callId",
                                  call->id.data ? call->id.data : "",
                                  call->id.len) ||
      !yyjson_mut_obj_add_strncpy(doc, r, "name",
                                  call->name.data ? call->name.data : "",
                                  call->name.len) ||
      !yyjson_mut_obj_add_strncpy(doc, r, "arguments",
                                  call->data.len ? call->data.data : "{}",
                                  call->data.len ? call->data.len : 2)) {
    yyjson_mut_doc_free(doc);
    return PG_DURABLE_NOMEM;
  }
  yyjson_mut_doc_set_root(doc, r);
  size_t ilen = 0;
  char *in_json = yyjson_mut_write(doc, 0, &ilen);
  yyjson_mut_doc_free(doc);
  if (!in_json)
    return PG_DURABLE_NOMEM;

  pg_durable_task_create_options to = {.kind = SL("pi.tool"),
                                       .conversation_id = conv_id,
                                       .owner_task_id = caller_task_id,
                                       .background = 0,
                                       .input_json = {in_json, ilen}};
  pg_durable_status z = pg_d_create_indexed_task(d, &to, key, id);
  free(in_json);
  return z;
}

static pg_durable_status check_nested_call(const pg_d_task *child,
                                           const pangu_content *call) {
  yyjson_doc *doc = yyjson_read(child->input_json, strlen(child->input_json), 0);
  if (!doc) return PG_DURABLE_CORRUPT;
  yyjson_val *root = yyjson_doc_get_root(doc);
  yyjson_val *name = yyjson_obj_get(root, "name");
  yyjson_val *args = yyjson_obj_get(root, "arguments");
  pg_durable_status z = PG_DURABLE_CORRUPT;
  if (yyjson_is_str(name) && yyjson_is_str(args)) {
    pangu_slice requested = call->data.len ? call->data : SL("{}");
    yyjson_doc *a = yyjson_read(yyjson_get_str(args), yyjson_get_len(args), 0);
    yyjson_doc *b = yyjson_read(requested.data, requested.len, 0);
    int same = a && b && yyjson_equals(yyjson_doc_get_root(a), yyjson_doc_get_root(b)) &&
               slice_eq(call->name, (pangu_slice){yyjson_get_str(name), yyjson_get_len(name)});
    z = same ? PG_DURABLE_OK : PG_DURABLE_INVALID;
    yyjson_doc_free(a);
    yyjson_doc_free(b);
  }
  yyjson_doc_free(doc);
  return z;
}

static pg_durable_status run_nested(nested_op *op,
    pg_durable *d, uint64_t caller_task_id, pangu_slice key,
    const pangu_content *call, const pangu_message **out_result) {
  if (out_result) *out_result = NULL;
  if (!d || d->closed || !caller_task_id || !key.data || !key.len || !call ||
      !out_result || (call->id.len && !call->id.data) ||
      (call->name.len && !call->name.data) || (call->data.len && !call->data.data))
    return PG_DURABLE_INVALID;
  if (d->readonly)
    return PG_DURABLE_READ_ONLY;
  pg_d_task *caller = pg_d_find_task(d, caller_task_id);
  if (!caller)
    return PG_DURABLE_NOT_FOUND;

  if (d->active_tool && d->active_tool->task_id == caller_task_id)
    for (nested_op *p = d->active_tool->pending; p; p = p->next)
      if (slice_eq(p->key, key)) return PG_DURABLE_BUSY;
  pg_d_nested *existing = find_nested(d, caller_task_id, key);
  uint64_t child_tid = 0;
  pg_durable_status z;
  if (existing) {
    child_tid = existing->child_task_id;
    pg_d_task *child = pg_d_find_task(d, child_tid);
    if (!child || child->owner_task_id != caller_task_id)
      return PG_DURABLE_CORRUPT;
    z = check_nested_call(child, call);
    if (z != PG_DURABLE_OK) return z;
    if (existing->settled) {
      *out_result = pangu_core_message_at(existing->result, 0);
      return PG_DURABLE_OK;
    }
    /* Reattach to the recorded intent, preserving the unsafe replay guard. */
    if (pg_d_task_is_terminal(child->status)) return PG_DURABLE_FAILED;
    if ((child->status != PG_TASK_PENDING && child->status != PG_TASK_RUNNING) ||
        child->abort_requested || pg_d_blocked_reason(d, child) != PG_BLOCKED_NONE ||
        pg_durable_active_tool_task(d) == child_tid)
      return PG_DURABLE_BUSY;
  } else {
    z = create_nested(d, caller_task_id, caller->conversation_id, key, call, &child_tid);
    if (z != PG_DURABLE_OK) return z;
  }
  pg_durable_task_info info = {0};
  z = pg_durable_task_get(d, child_tid, &info);
  if (z != PG_DURABLE_OK) return z;
  pg_durable_runtime rt = {.d = d, .task_id = child_tid, .transitioned = 0};
  rt.starting = op;
  pg_durable_runtime *child = &rt;
  if (op) {
    op->child = rt;
    child = &op->child;
  }
  z = tool_run_phase(NULL, &info, child);
  if (op && op->handle) return z;
  if (z != PG_DURABLE_OK) return z;

  existing = find_nested(d, caller_task_id, key);
  if (!existing || !existing->settled)
    return PG_DURABLE_FAILED;
  *out_result = pangu_core_message_at(existing->result, 0);
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_execute_nested_tool_result(
    pg_durable *d, uint64_t id, pangu_slice key, const pangu_content *call,
    const pangu_message **out) {
  return run_nested(NULL, d, id, key, call, out);
}

static pg_durable_status settle_op(nested_op *op) {
  if (!op->handle) return PG_DURABLE_OK;
  pg_durable *d = op->parent->d;
  op->tool->release(op->tool->ctx, op->handle);
  op->handle = NULL;
  pg_durable_status z = finish_capture(d, &op->child, op->child.task_id, op->conv_id,
                                        &op->input, op->call, op->capture,
                                        op->order ? PANGU_OK : PANGU_CANCELLED);
  op->capture = (tool_capture){0};
  if (z) return z;
  pg_d_nested *n = find_nested(d, op->parent->task_id, op->key);
  if (!n || !n->settled) return PG_DURABLE_FAILED;
  op->result = pangu_core_message_at(n->result, 0);
  return PG_DURABLE_OK;
}

static pg_durable_status remove_op(nested_op **slot, const pangu_message **out) {
  nested_op *op = *slot;
  *slot = op->next;
  pg_durable_status z = settle_op(op);
  if (!z && out) *out = op->result;
  free_tool_input(&op->input);
  free(op);
  return z;
}

static pg_durable_runtime *nested_owner(pg_durable *d, uint64_t id) {
  if (!d || d->closed || d->dispatching || !d->active_tool ||
      d->active_tool->task_id != id || d->active_tool->pumping) return NULL;
  return d->active_tool;
}

pg_durable_status pg_durable_nested_release(pg_durable *d, uint64_t id) {
  pg_durable_runtime *rt = nested_owner(d, id);
  if (!rt) return PG_DURABLE_BUSY;
  rt->pumping = 1;
  pg_durable_status result = PG_DURABLE_OK;
  while (rt->pending) {
    pg_durable_status z = remove_op(&rt->pending, NULL);
    if (!result) result = z;
  }
  rt->pumping = 0;
  return result;
}

pg_durable_status pg_durable_nested_cancel(pg_durable *d, uint64_t id,
                                            pangu_slice key) {
  if (!key.data || !key.len) return PG_DURABLE_INVALID;
  pg_durable_runtime *rt = nested_owner(d, id);
  if (!rt) return PG_DURABLE_BUSY;
  nested_op **p = &rt->pending;
  while (*p && !slice_eq((*p)->key, key)) p = &(*p)->next;
  if (!*p) return PG_DURABLE_NOT_FOUND;
  rt->pumping = 1;
  pg_durable_status z = remove_op(p, NULL);
  rt->pumping = 0;
  return z;
}

pg_durable_status pg_durable_nested_start(pg_durable *d, uint64_t id,
                                           pangu_slice key, const pangu_content *call) {
  if (!call || !call->name.data || !call->name.len) return PG_DURABLE_INVALID;
  pg_durable_runtime *rt = nested_owner(d, id);
  if (!rt) return PG_DURABLE_BUSY;
  pg_d_task *task;
  pg_durable_status z = active_task(d, id, &task);
  if (z) return z;
  const pg_durable_tool *dt = find_tool(d, call->name);
  int serial = d->loop_cfg.tool_execution == PANGU_TOOLS_SEQUENTIAL ||
               (dt && dt->tool.execution_mode == PANGU_TOOLS_SEQUENTIAL);
  if (rt->pending && (serial || rt->pending->sequential)) return PG_DURABLE_BUSY;
  nested_op *op = calloc(1, sizeof(*op));
  if (!op) return PG_DURABLE_NOMEM;
  op->parent = rt;
  op->sequential = serial;
  rt->pumping = 1;
  z = run_nested(op, d, id, key, call, &op->result);
  rt->pumping = 0;
  if (z) {
    free_tool_input(&op->input);
    free(op);
    return z;
  }
  pg_d_nested *n = find_nested(d, id, key);
  op->key = (pangu_slice){n->key, n->key_len};
  if (op->result && !op->order) op->order = ++rt->completion_seq;
  op->next = rt->pending;
  rt->pending = op;
  return PG_DURABLE_OK;
}

static nested_op **first_ready(pg_durable_runtime *rt, int uncommitted) {
  nested_op **best = NULL;
  for (nested_op **p = &rt->pending; *p; p = &(*p)->next)
    if ((*p)->order && (!uncommitted || (*p)->handle) &&
        (!best || (*p)->order < (*best)->order)) best = p;
  return best;
}

pg_durable_status pg_durable_nested_next(pg_durable *d, uint64_t id,
                                          pangu_slice *key, const pangu_message **out) {
  if (!key || !out) return PG_DURABLE_INVALID;
  *key = (pangu_slice){0};
  *out = NULL;
  pg_durable_runtime *rt = nested_owner(d, id);
  if (!rt) return PG_DURABLE_BUSY;
  if (!rt->pending) return PG_DURABLE_NOT_FOUND;
  pg_d_task *task;
  pg_durable_status z = active_task(d, id, &task);
  nested_op **ready = first_ready(rt, 0);
  if (!z && !ready) {
    rt->pumping = 1;
    pangu_status st = d->loop_cfg.pump(d->loop_cfg.ctx, NULL);
    rt->pumping = 0;
    z = active_task(d, id, &task);
    if (!z && st) z = st == PANGU_CANCELLED ? PG_DURABLE_CANCELLED :
                      st == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_FAILED;
    ready = first_ready(rt, 0);
  }
  if (z) {
    pg_durable_nested_release(d, id);
    return z;
  }
  if (!ready) return PG_DURABLE_BUSY;
  /* A single pump may complete several calls. Persist the whole ready
   * prefix before handing control back to a potentially crashing caller. */
  rt->pumping = 1;
  nested_op **done;
  while ((done = first_ready(rt, 1))) {
    z = settle_op(*done);
    if (z) {
      rt->pumping = 0;
      pg_durable_nested_release(d, id);
      return z;
    }
  }
  pangu_slice completed = (*ready)->key;
  z = remove_op(ready, out);
  rt->pumping = 0;
  if (!z) *key = completed;
  return z;
}

pg_durable_status pg_durable_execute_nested_tool(
    pg_durable *d, uint64_t caller_task_id, pangu_slice key,
    const pangu_content *call, char **out_result_text, int *out_is_error) {
  if (out_is_error) *out_is_error = 0;
  if (!out_result_text) return PG_DURABLE_INVALID;
  *out_result_text = NULL;
  const pangu_message *result = NULL;
  pg_durable_status z = pg_durable_execute_nested_tool_result(
      d, caller_task_id, key, call, &result);
  if (z != PG_DURABLE_OK) return z;
  pangu_slice text = SL("");
  for (size_t i = 0; i < result->content_count; ++i)
    if (result->content[i].kind == PANGU_TEXT) {
      text = result->content[i].data;
      break;
    }
  *out_result_text = pg_d_strdup(text.data, text.len);
  if (!*out_result_text) return PG_DURABLE_NOMEM;
  if (out_is_error) *out_is_error = result->is_error;
  return PG_DURABLE_OK;
}

pg_durable_status pg_d_register_builtins(pg_durable *d) {
  pg_durable_task_def gen = {
      .name = SL("pi.generation"),
      .version = 1,
      .initial_checkpoint_json = SL("{\"phase\":\"prepare\",\"attempt\":1}"),
      .run_phase = gen_run_phase};
  pg_durable_task_def tool = {
      .name = SL("pi.tool"),
      .version = 2,
      .initial_checkpoint_json = SL("{\"phase\":\"call\"}"),
      .migrate = tool_migrate_v1_to_v2,
      .run_phase = tool_run_phase};
  pg_durable_status z = pg_durable_register_task(d, &gen);
  if (z == PG_DURABLE_OK)
    z = pg_durable_register_task(d, &tool);
  return z;
}

/* ---------- Host plugin registration (pg_agent_durable_plugin) ---------- */
static void durable_cleanup(void *ctx) { pg_durable_destroy(ctx); }

static const pg_durable_service durable_service_table = {
    .abi = PG_DURABLE_ABI,
    .size = sizeof(pg_durable_service),
    .submit = pg_durable_submit,
    .submission_get = pg_durable_submission_get,
    .submission_abort = pg_durable_submission_abort,
    .set_execution = pg_durable_set_execution,
    .register_task = pg_durable_register_task,
    .unregister_task = pg_durable_unregister_task,
    .task_create = pg_durable_task_create,
    .step = pg_durable_step,
    .drain = pg_durable_drain,
    .wake_timers = pg_durable_wake_timers,
    .cancel_task = pg_durable_cancel_task,
    .cancel_wait = pg_durable_cancel_wait,
    .task_retry = pg_durable_task_retry,
    .task_count = pg_durable_task_count,
    .task_at = pg_durable_task_at,
    .task_get = pg_durable_task_get,
    .messages = pg_durable_messages,
    .usage = pg_durable_usage,
    .subscribe = pg_durable_subscribe,
    .unsubscribe = pg_durable_unsubscribe,
    .active_tool_task = pg_durable_active_tool_task,
    .codemode_store = pg_durable_codemode_store,
    .stage_codemode_store = pg_durable_stage_codemode_store,
    .read_tool_replay = pg_durable_read_tool_replay,
    .write_tool_replay = pg_durable_write_tool_replay,
    .nested_start = pg_durable_nested_start,
    .nested_next = pg_durable_nested_next,
    .nested_cancel = pg_durable_nested_cancel,
    .nested_release = pg_durable_nested_release};

static pg_status durable_plugin_apply(pg_scope *scope, const void *config,
                                      size_t size) {
  if (!config || size != sizeof(pg_durable_options))
    return PG_INVALID;
  pg_durable *d = NULL;
  pg_durable_status z = pg_durable_open(config, &d);
  if (z != PG_DURABLE_OK)
    return z == PG_DURABLE_NOMEM ? PG_NOMEM : PG_FAILED;
  pg_status rc = pg_scope_defer(scope, durable_cleanup, d);
  if (rc != PG_OK) {
    pg_durable_destroy(d);
    return rc;
  }
  return pg_service_register(scope, PG_NAME(PG_DURABLE_SERVICE), PG_DURABLE_ABI,
                             &durable_service_table, d);
}

const pg_plugin *pg_agent_durable_plugin(void) {
  static const pg_plugin plugin = {
      PANGU_SERVICES_ABI,
      sizeof(pg_plugin),
      {"pangu.agent.durable", sizeof("pangu.agent.durable") - 1},
      NULL,
      0,
      durable_plugin_apply};
  return &plugin;
}
