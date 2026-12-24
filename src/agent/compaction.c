#include "../core/sampling.h"
/* Source: Pi Durable harness/compaction.ts, d5b3de22 (MIT). Prompt text and
 * summary wrapping preserved. Synchronous Core model consumer, no task
 * scheduler. */
#include "internal.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>
#include <pangu/agent/compaction.h>
typedef struct {
  char *data;
  size_t len, capacity;
} text_buffer;
static int write_text(text_buffer *b, const char *p, size_t n) {
  if (n > SIZE_MAX - b->len - 1)
    return 0;
  size_t required = b->len + n + 1;
  if (required > b->capacity) {
    size_t cap = b->capacity ? b->capacity : 256;
    while (cap < required) {
      if (cap > SIZE_MAX / 2) {
        cap = required;
        break;
      }
      cap *= 2;
    }
    char *next = realloc(b->data, cap);
    if (!next)
      return 0;
    b->data = next;
    b->capacity = cap;
  }
  if (n)
    memcpy(b->data + b->len, p, n);
  b->len += n;
  b->data[b->len] = 0;
  return 1;
}
#define TEXT(b, s) write_text(b, s, sizeof(s) - 1)
static const char system_prompt[] =
    "You are a context summarization assistant. Your task is to read a "
    "conversation between a user and an AI assistant, then produce a "
    "structured summary following the exact format specified.\n\nDo NOT "
    "continue the conversation. Do NOT respond to any questions in the "
    "conversation. ONLY output the structured summary.";
static const char summary_prompt[] =
    "The messages above are a conversation to summarize. Create a structured "
    "context checkpoint summary that another LLM will use to continue the "
    "work. If the conversation starts with an earlier summary, preserve its "
    "information and fold the newer messages into it.\n\nUse this EXACT "
    "format:\n\n## Goal\n[What is the user trying to accomplish? Can be "
    "multiple items if the session covers different tasks.]\n\n## Constraints "
    "& Preferences\n- [Any constraints, preferences, or requirements mentioned "
    "by user]\n- [Or \"(none)\" if none were mentioned]\n\n## Progress\n### "
    "Done\n- [x] [Completed tasks/changes]\n\n### In Progress\n- [ ] [Current "
    "work]\n\n### Blocked\n- [Issues preventing progress, if any]\n\n## Key "
    "Decisions\n- **[Decision]**: [Brief rationale]\n\n## Next Steps\n1. "
    "[Ordered list of what should happen next]\n\n## Critical Context\n- [Any "
    "data, examples, or references needed to continue]\n- [Or \"(none)\" if "
    "not applicable]\n\nKeep each section concise. Preserve exact file paths, "
    "function names, and error messages.";
static int candidate(const pangu_core *c, size_t index) {
  const pangu_message *m = pangu_core_message_at(c, index);
  if (m->role == PANGU_ASSISTANT)
    return 1;
  if (m->role != PANGU_USER)
    return 0;
  size_t prev = index;
  while (prev && pangu_core_message_at(c, prev - 1)->role != PANGU_ASSISTANT)
    prev--;
  const pangu_message *a = prev ? pangu_core_message_at(c, prev - 1) : NULL;
  for (size_t j = index + 1;
       a && j < pangu_core_message_count(c) &&
       pangu_core_message_at(c, j)->role != PANGU_ASSISTANT;
       j++) {
    const pangu_message *r = pangu_core_message_at(c, j);
    if (r->role != PANGU_TOOL_RESULT)
      continue;
    for (size_t k = 0; k < a->content_count; k++)
      if (a->content[k].kind == PANGU_TOOL_CALL &&
          a->content[k].id.len == r->tool_call_id.len &&
          !memcmp(a->content[k].id.data, r->tool_call_id.data,
                  r->tool_call_id.len))
        return 0;
  }
  return 1;
}
static size_t select_cut(const pangu_core *c, const uint64_t *ids,
                         const pg_tree *tree, size_t keep) {
  size_t total = pangu_core_message_count(c), start = 0;
  while (start < total && pangu_core_message_at(c, start)->role == PANGU_SYSTEM)
    start++;
  if (start < total && ids[start] &&
      tree->nodes[ids[start] - 1].kind == PG_ENTRY_COMPACTION)
    start++;
  size_t tokens = 0, cut = total;
  for (size_t i = total; i > start; i--) {
    size_t add = pg_estimate_tokens(pangu_core_message_at(c, i - 1));
    tokens = add > SIZE_MAX - tokens ? SIZE_MAX : tokens + add;
    if (tokens < keep)
      continue;
    for (size_t j = i - 1; j < total; j++)
      if (candidate(c, j) && ids[j]) {
        cut = j;
        break;
      }
    if (cut == total) {
      for (size_t j = total; j > start; j--)
        if (candidate(c, j - 1) && ids[j - 1]) {
          cut = j - 1;
          break;
        }
    }
    break;
  }
  if (cut == total)
    return total;
  for (size_t i = 0; i < cut; i++)
    if (pangu_core_message_at(c, i)->role != PANGU_SYSTEM)
      return cut;
  return total;
}
static int serialize(text_buffer *b, const pangu_core *c, size_t cut) {
  for (size_t i = 0; i < cut; i++) {
    const pangu_message *m = pangu_core_message_at(c, i);
    if (m->role == PANGU_SYSTEM || m->role == PANGU_CUSTOM)
      continue;
    const char *label = m->role == PANGU_USER        ? "[User]: "
                        : m->role == PANGU_ASSISTANT ? "[Assistant]: "
                                                     : "[Tool result]: ";
    int labelled = 0;
    size_t tool_chars = 0;
    for (size_t j = 0; j < m->content_count; j++) {
      const pangu_content *v = &m->content[j];
      if (v->kind != PANGU_TEXT && v->kind != PANGU_TOOL_CALL)
        continue;
      if (!labelled) {
        if (!write_text(b, label, strlen(label)))
          return 0;
        labelled = 1;
      }
      if (v->kind == PANGU_TOOL_CALL) {
        if (!TEXT(b, "\n[Assistant tool calls]: ") ||
            !write_text(b, v->name.data, v->name.len) || !TEXT(b, "(") ||
            !write_text(b, v->data.data, v->data.len) || !TEXT(b, ")"))
          return 0;
      } else {
        size_t n = v->data.len;
        if (m->role == PANGU_TOOL_RESULT) {
          if (tool_chars >= 2000)
            continue;
          if (n > 2000 - tool_chars)
            n = 2000 - tool_chars;
          /* Do not split an encoded UTF-8 scalar at the truncation boundary. */
          while (n && n < v->data.len &&
                 ((unsigned char)v->data.data[n] & 0xc0) == 0x80)
            n--;
          tool_chars += n;
        }
        if (!write_text(b, v->data.data, n) || !TEXT(b, "\n"))
          return 0;
        if (n < v->data.len && !TEXT(b, "[... tool result truncated]\n"))
          return 0;
      }
    }
    if (labelled && !TEXT(b, "\n"))
      return 0;
  }
  return TEXT(b, "\n") &&
         write_text(b, summary_prompt, sizeof(summary_prompt) - 1);
}
static pangu_turn_decision end_summary(void *ctx, pangu_core *core,
                                       const pangu_message *m) {
  (void)ctx;
  (void)core;
  (void)m;
  return PANGU_TURN_END_RUN;
}

typedef struct { char *text, *details; } summary_owner;
static void release_summary(void *owner) {
  summary_owner *o = owner;
  free(o->text);
  free(o->details);
  free(o);
}
static pg_session_status generate(void *ctx, const pangu_session *session,
    const pangu_core *view, const uint64_t *ids, size_t keep,
    const pangu_loop_config *cfg, pg_compaction_result *out) {
  (void)ctx;
  pangu_session *s = (pangu_session *)session;
  pg_session_status status = PG_SESSION_OK;
  size_t cut = select_cut(view, ids, &s->tree, keep);
  if (cut == pangu_core_message_count(view)) return PG_SESSION_OK;
  uint64_t first_kept = ids[cut];
  text_buffer prompt = {0};
  if (!serialize(&prompt, view, cut)) {
    free(prompt.data);
    return PG_SESSION_NOMEM;
  }
  pangu_core *summary = NULL;
  if (pangu_core_create(NULL, &summary) != PANGU_OK) {
    free(prompt.data);
    return PG_SESSION_NOMEM;
  }
  pangu_content system = {.kind = PANGU_TEXT,
                          .data = {system_prompt, sizeof(system_prompt) - 1}},
                user = {.kind = PANGU_TEXT, .data = {prompt.data, prompt.len}};
  pangu_message system_message = {.role = PANGU_SYSTEM,
                                  .content = &system,
                                  .content_count = 1},
                question = {
                    .role = PANGU_USER, .content = &user, .content_count = 1};
  if (pangu_core_append(summary, &system_message) != PANGU_OK) {
    pangu_core_destroy(summary);
    free(prompt.data);
    return PG_SESSION_NOMEM;
  }
  yyjson_mut_doc *options = yyjson_mut_doc_new(NULL);
  yyjson_doc *original = cfg->request_options_json.len
                             ? yyjson_read(cfg->request_options_json.data,
                                           cfg->request_options_json.len, 0)
                             : NULL;
  if (!options ||
      (cfg->request_options_json.len &&
       (!original || !yyjson_is_obj(yyjson_doc_get_root(original))))) {
    pg_session_status error = options ? PG_SESSION_INVALID : PG_SESSION_NOMEM;
    yyjson_mut_doc_free(options);
    yyjson_doc_free(original);
    pangu_core_destroy(summary);
    free(prompt.data);
    return error;
  }
  yyjson_mut_val *root =
      original ? yyjson_val_mut_copy(options, yyjson_doc_get_root(original))
               : yyjson_mut_obj(options);
  yyjson_doc_free(original);
  if (!root) {
    yyjson_mut_doc_free(options);
    pangu_core_destroy(summary);
    free(prompt.data);
    return PG_SESSION_NOMEM;
  }
  yyjson_mut_doc_set_root(options, root);
  yyjson_mut_obj_remove_key(root, "tool_choice");
  int added = yyjson_mut_obj_add_str(options, root, "tool_choice", "none");
  size_t option_len = 0;
  char *encoded = added ? yyjson_mut_write(options, 0, &option_len) : NULL;
  yyjson_mut_doc_free(options);
  if (!encoded) {
    pangu_core_destroy(summary);
    free(prompt.data);
    return PG_SESSION_NOMEM;
  }
  pangu_loop_config config = *cfg;
  config.request_options_json = (pangu_slice){encoded, option_len};
  /* Same provider/auth/context adapters, but no executable tools, hooks, queue
   * mutation or session event/save callbacks in the summarization operation. */
  config.event = NULL;
  config.tools = NULL;
  config.tool_count = 0;
  config.before_tool = NULL;
  config.after_tool = NULL;
  config.before_tool_context = NULL;
  config.after_tool_patch = NULL;
  config.prepare_request = NULL;
  config.prepare_request_update = NULL;
  config.prepare_next_turn = NULL;
  config.prepare_next_turn_update = NULL;
  config.finish_turn = end_summary;
  config.finish_turn_context = NULL;
  s->compaction_core = summary;
  s->running_flag = 1;
  pangu_status code = pg_run_summary(s, summary, &question, &config);
  s->running_flag = 0;
  s->compaction_core = NULL;
  free(prompt.data);
  free(encoded);
  if (code != PANGU_OK) {
    pangu_core_destroy(summary);
    return code == PANGU_CANCELLED ? PG_SESSION_CANCELLED
           : code == PANGU_NOMEM   ? PG_SESSION_NOMEM
                                   : PG_SESSION_CORE_ERROR;
  }
  size_t count = pangu_core_message_count(summary);
  const pangu_message *answer =
      count ? pangu_core_message_at(summary, count - 1) : NULL;
  if (!answer || answer->role != PANGU_ASSISTANT ||
      answer->stop_reason != PANGU_STOP) {
    status = answer && answer->stop_reason == PANGU_ABORTED
                 ? PG_SESSION_CANCELLED
                 : PG_SESSION_CORE_ERROR;
    pangu_core_destroy(summary);
    return status;
  }
  text_buffer text = {0};
  for (size_t i = 0; i < answer->content_count; i++) {
    const pangu_content *c = &answer->content[i];
    if (c->kind == PANGU_TOOL_CALL) {
      free(text.data);
      pangu_core_destroy(summary);
      return PG_SESSION_CORE_ERROR;
    }
    if (c->kind == PANGU_TEXT) {
      if (text.len && !TEXT(&text, "\n")) {
        status = PG_SESSION_NOMEM;
        break;
      }
      if (!write_text(&text, c->data.data, c->data.len)) {
        status = PG_SESSION_NOMEM;
        break;
      }
    }
  }
  size_t start = 0, end = text.len;
  while (start < end && isspace((unsigned char)text.data[start]))
    start++;
  while (end > start && isspace((unsigned char)text.data[end - 1]))
    end--;
  if (s->cancel_requested && s->operation)
    status = PG_SESSION_CANCELLED;
  char *suffix = NULL, *details = NULL;
  size_t suffix_len = 0, details_len = 0;
  if (status == PG_SESSION_OK && end == start)
    status = PG_SESSION_CORE_ERROR;

  if (status == PG_SESSION_OK)
    status = pg_compaction_file_metadata(&s->tree, view, ids, cut, &suffix,
                                        &suffix_len, &details, &details_len);
  text.len = end;
  if (status == PG_SESSION_OK && !write_text(&text, suffix, suffix_len))
    status = PG_SESSION_NOMEM;
  free(suffix);
  summary_owner *owner = status == PG_SESSION_OK ? malloc(sizeof(*owner)) : NULL;
  if (owner) {
    *owner = (summary_owner){text.data, details};
    *out = (pg_compaction_result){first_kept, {text.data + start, text.len - start},
        {details, details_len}, answer->usage, release_summary, owner};
  } else {
    free(details);
    free(text.data);
    if (status == PG_SESSION_OK) status = PG_SESSION_NOMEM;
  }
  pangu_core_destroy(summary);
  return status;
}
const pg_compaction_service pg_pi_compaction = {sizeof(pg_compaction_service), generate};
