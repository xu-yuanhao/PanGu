/* Pi d5b3de22 api/anthropic-messages.ts: convertMessages, buildParams,
 * indexed content blocks, message_delta and mapStopReason. */
#include "chat-internal.h"
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})

static int same(pangu_slice a, pangu_slice b) {
  return a.len == b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static int field(yyjson_mut_doc *d, yyjson_mut_val *o, const char *name, pangu_slice s) {
  return yyjson_mut_obj_add_strncpy(d,o,name,s.data ? s.data : "",s.len);
}
static int call_id(yyjson_mut_doc *d, yyjson_mut_val *o, const char *name, pangu_slice id) {
  char normalized[64];
  size_t n = 0;
  for (size_t i = 0; i < id.len && n < sizeof(normalized); i++) {
    unsigned char c = (unsigned char)id.data[i];
    if ((c & 0xc0) == 0x80) continue;
    normalized[n++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' ? (char)c : '_';
  }
  return n && field(d,o,name,(pangu_slice){normalized,n});
}
static int parts(yyjson_mut_doc *d, yyjson_mut_val *array, const pangu_message *m,
                 const pg_model_entry *entry) {
  int replay = same(m->provider,entry->model.provider) &&
               same(m->model,entry->model.id) && same(m->api,entry->model.api);
  for (size_t i = 0; i < m->content_count; ++i) {
    const pangu_content *b = &m->content[i];
    if (b->kind == PANGU_THINKING && b->redacted && !replay) continue;
    if ((b->kind == PANGU_TEXT || b->kind == PANGU_THINKING) &&
        !b->data.len && !(replay && b->signature.len)) continue;
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,array);
    if (!o) return 0;
    if (b->kind == PANGU_TOOL_CALL) {
      yyjson_doc *args = yyjson_read(b->data.data,b->data.len,0);
      int ok = args && yyjson_is_obj(yyjson_doc_get_root(args)) &&
          yyjson_mut_obj_add_str(d,o,"type","tool_use") &&
          call_id(d,o,"id",b->id) && field(d,o,"name",b->name) &&
          yyjson_mut_obj_add_val(d,o,"input",yyjson_val_mut_copy(d,yyjson_doc_get_root(args)));
      yyjson_doc_free(args);
      if (!ok) return 0;
    } else if (b->kind == PANGU_IMAGE) {
      if (!entry->images || !b->data.len || b->mime_type.len < 7 ||
          memcmp(b->mime_type.data,"image/",6)) return 0;
      yyjson_mut_val *src = yyjson_mut_obj_add_obj(d,o,"source");
      if (!src || !yyjson_mut_obj_add_str(d,o,"type","image") ||
          !yyjson_mut_obj_add_str(d,src,"type","base64") ||
          !field(d,src,"media_type",b->mime_type) || !field(d,src,"data",b->data)) return 0;
    } else if (b->kind == PANGU_THINKING && replay && b->signature.len) {
      if (b->redacted) {
        if (!yyjson_mut_obj_add_str(d,o,"type","redacted_thinking") ||
            !field(d,o,"data",b->signature)) return 0;
      } else if (!yyjson_mut_obj_add_str(d,o,"type","thinking") ||
                 !field(d,o,"thinking",b->data) || !field(d,o,"signature",b->signature)) return 0;
    } else if (b->kind == PANGU_TEXT || b->kind == PANGU_THINKING) {
      if (!yyjson_mut_obj_add_str(d,o,"type","text") || !field(d,o,"text",b->data)) return 0;
    } else return 0;
  }
  return 1;
}
static int options(yyjson_mut_doc *d, yyjson_mut_val *root, pangu_core *owner,
                   const pg_model_entry *entry) {
  pangu_slice raw = pangu_core_active_options(owner);
  yyjson_doc *doc = raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *opts = yyjson_doc_get_root(doc);
  int ok = !raw.len || yyjson_is_obj(opts);
  yyjson_val *limit = yyjson_obj_get(opts,"maxTokens");
  if (!limit) limit = yyjson_obj_get(opts,"max_tokens");
  uint64_t max = limit ? yyjson_get_uint(limit) : entry->max_tokens;
  if (!limit && !max) max = 4096;
  yyjson_val *budget = yyjson_obj_get(opts,"thinkingBudgetTokens");
  int thinking = entry->reasoning && pangu_core_active_thinking(owner) != PANGU_THINKING_OFF;
  if (yyjson_is_bool(yyjson_obj_get(opts,"thinkingEnabled")))
    thinking = yyjson_get_bool(yyjson_obj_get(opts,"thinkingEnabled"));
  if (thinking) {
    uint64_t tokens = budget ? yyjson_get_uint(budget) : 1024;
    yyjson_mut_val *t = yyjson_mut_obj_add_obj(d,root,"thinking");
    ok = ok && tokens >= 1024 && tokens < max && t &&
         yyjson_mut_obj_add_str(d,t,"type","enabled") &&
         yyjson_mut_obj_add_uint(d,t,"budget_tokens",tokens);
  }
  yyjson_val *temp = yyjson_obj_get(opts,"temperature");
  if (!thinking && temp)
    ok = ok && yyjson_is_num(temp) && yyjson_mut_obj_add_real(d,root,"temperature",yyjson_get_num(temp));
  yyjson_val *choice = yyjson_obj_get(opts,"toolChoice");
  if (choice) {
    if (yyjson_is_str(choice)) {
      yyjson_mut_val *v = yyjson_mut_obj_add_obj(d,root,"tool_choice");
      ok = ok && v && yyjson_mut_obj_add_strcpy(d,v,"type",yyjson_get_str(choice));
    } else ok = ok && yyjson_is_obj(choice) &&
        yyjson_mut_obj_add_val(d,root,"tool_choice",yyjson_val_mut_copy(d,choice));
  }
  yyjson_doc_free(doc);
  return ok && max && yyjson_mut_obj_add_uint(d,root,"max_tokens",max);
}
int pg_anthropic_payload(yyjson_mut_doc *d, yyjson_mut_val *messages, pangu_core *owner,
                         const pangu_core *request, const pg_model_entry *entry) {
  yyjson_mut_val *root = yyjson_mut_doc_get_root(d), *system = NULL, *results = NULL;
  if (!options(d,root,owner,entry)) return 0;
  for (size_t i = 0; i < pangu_core_message_count(request); i++) {
    const pangu_message *m = pangu_core_message_at(request,i);
    if (m->role == PANGU_CUSTOM || (m->role == PANGU_SYSTEM &&
        (!m->content_count || (m->content_count == 1 && !m->content[0].data.len)))) continue;
    if (m->role == PANGU_SYSTEM) {
      if (!system) system = yyjson_mut_obj_add_arr(d,root,"system");
      if (!system || !parts(d,system,m,entry)) return 0;
      continue;
    }
    yyjson_mut_val *content = NULL;
    if (m->role == PANGU_TOOL_RESULT && results) content = results;
    else {
      yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,messages);
      if (!o || !yyjson_mut_obj_add_str(d,o,"role",m->role == PANGU_ASSISTANT ? "assistant" : "user"))
        return 0;
      content = yyjson_mut_obj_add_arr(d,o,"content");
      if (!content) return 0;
    }
    results = NULL;
    if (m->role == PANGU_TOOL_RESULT) {
      results = content;
      yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,content);
      if (!o || !yyjson_mut_obj_add_str(d,o,"type","tool_result") ||
          !call_id(d,o,"tool_use_id",m->tool_call_id) ||
          !yyjson_mut_obj_add_bool(d,o,"is_error",m->is_error)) return 0;
      content = yyjson_mut_obj_add_arr(d,o,"content");
    }
    if (!content || !parts(d,content,m,entry)) return 0;
    if (!yyjson_mut_arr_size(content) && !results) yyjson_mut_arr_remove_last(messages);
  }
  size_t n = pangu_core_active_tool_count(owner);
  yyjson_mut_val *tools = n ? yyjson_mut_obj_add_arr(d,root,"tools") : NULL;
  for (size_t i = 0; i < n; i++) {
    const pangu_tool *t = pangu_core_active_tool_at(owner,i);
    if (!t || !tools) return 0;
    yyjson_doc *schema = yyjson_read(t->schema_json.data,t->schema_json.len,0);
    yyjson_mut_val *tool = yyjson_mut_arr_add_obj(d,tools);
    yyjson_mut_val *params=yyjson_val_mut_copy(d,yyjson_doc_get_root(schema));
    int strict=0;
    int ok = tool && schema && pg_sample_schema(d,&params,t,
        pg_chat_capability(entry,"supportsStrictTools",0),1,&strict) &&
        (!strict || yyjson_mut_obj_add_bool(d,tool,"strict",true)) &&
        field(d,tool,"name",t->name) &&
        field(d,tool,"description",t->description) &&
        yyjson_mut_obj_add_val(d,tool,"input_schema",params);
    yyjson_doc_free(schema);
    if (!ok) return 0;
  }
  return 1;
}

static pangu_slice get(yyjson_val *o, const char *key) {
  yyjson_val *v = yyjson_obj_get(o,key);
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)} : (pangu_slice){0};
}
static int copy_field(buffer *buf, pangu_slice v) {
  return pg_chat_append(buf,v.data,v.len);
}
static void read_tokens(yyjson_val *o, const char *key, uint64_t *out) {
  yyjson_val *v = yyjson_obj_get(o,key);
  if (yyjson_is_uint(v)) *out = yyjson_get_uint(v);
}
static void usage(pangu_usage *u, yyjson_val *v) {
  read_tokens(v,"input_tokens",&u->input);
  read_tokens(v,"output_tokens",&u->output);
  read_tokens(v,"cache_read_input_tokens",&u->cache_read);
  read_tokens(v,"cache_creation_input_tokens",&u->cache_write);
  yyjson_val *cache = yyjson_obj_get(v,"cache_creation");
  if (yyjson_is_uint(yyjson_obj_get(cache,"ephemeral_1h_input_tokens"))) {
    u->has_cache_write_1h = 1;
    read_tokens(cache,"ephemeral_1h_input_tokens",&u->cache_write_1h);
  }
  yyjson_val *details = yyjson_obj_get(v,"output_tokens_details");
  if (yyjson_is_uint(yyjson_obj_get(details,"thinking_tokens"))) {
    u->has_reasoning = 1;
    read_tokens(details,"thinking_tokens",&u->reasoning);
  }
  u->total = u->input + u->output + u->cache_read + u->cache_write;
}
static pangu_status start_block(stream_state *s, size_t index, yyjson_val *o) {
  pangu_slice type = get(o,"type");
  int redacted = same(type,SL("redacted_thinking"));
  pangu_content_kind kind;
  pangu_assistant_kind event;
  if (same(type,SL("text"))) {
    kind = PANGU_TEXT;
    event = PANGU_ASSISTANT_TEXT_START;
  } else if (same(type,SL("thinking")) || redacted) {
    kind = PANGU_THINKING;
    event = PANGU_ASSISTANT_THINKING_START;
  } else if (same(type,SL("tool_use"))) {
    kind = PANGU_TOOL_CALL;
    event = PANGU_ASSISTANT_TOOL_START;
  } else return PANGU_MODEL_ERROR;
  block *b = pg_chat_new_block(s,kind,index);
  if (!b) return s->status;
  if (kind == PANGU_TOOL_CALL) {
    if (!copy_field(&b->id,get(o,"id")) || !copy_field(&b->name,get(o,"name"))) return PANGU_NOMEM;
    if (!b->id.len || !b->name.len) return PANGU_MODEL_ERROR;
    yyjson_val *input = yyjson_obj_get(o,"input");
    if (yyjson_obj_size(input)) {
      size_t n;
      char *raw = yyjson_val_write(input,0,&n);
      if (!raw) return PANGU_NOMEM;
      int ok = pg_chat_append(&b->data,raw,n);
      free(raw);
      if (!ok) return PANGU_NOMEM;
    }
  } else if (kind == PANGU_THINKING) {
    b->value.has_redacted = b->value.redacted = redacted;
    if (!copy_field(&b->signature,get(o,redacted ? "data" : "signature")) ||
        !copy_field(&b->data,redacted ? SL("[Reasoning redacted]") : get(o,"thinking")))
      return PANGU_NOMEM;
  } else if (!copy_field(&b->data,get(o,"text"))) return PANGU_NOMEM;
  return pg_chat_emit(s,event,index,(pangu_slice){0});
}
static pangu_status change_block(stream_state *s, size_t i, yyjson_val *delta) {
  block *b = &s->blocks[i];
  pangu_slice type = get(delta,"type"), data;
  pangu_assistant_kind event;
  if (same(type,SL("signature_delta")) && b->value.kind == PANGU_THINKING)
    return copy_field(&b->signature,get(delta,"signature")) ? PANGU_OK : PANGU_NOMEM;
  if (same(type,SL("text_delta")) && b->value.kind == PANGU_TEXT) {
    data = get(delta,"text");
    event = PANGU_ASSISTANT_TEXT_DELTA;
  } else if (same(type,SL("thinking_delta")) && b->value.kind == PANGU_THINKING) {
    data = get(delta,"thinking");
    event = PANGU_ASSISTANT_THINKING_DELTA;
  } else if (same(type,SL("input_json_delta")) && b->value.kind == PANGU_TOOL_CALL) {
    data = get(delta,"partial_json");
    event = PANGU_ASSISTANT_TOOL_DELTA;
  } else return PANGU_MODEL_ERROR;
  if (!data.data) return PANGU_MODEL_ERROR;
  if (!copy_field(&b->data,data)) return PANGU_NOMEM;
  return pg_chat_emit(s,event,i,data);
}
pangu_status pg_anthropic_chunk(stream_state *s, yyjson_val *r) {
  pangu_slice type = get(r,"type");
  if (same(type,SL("ping"))) return PANGU_OK;
  if (same(type,SL("message_start"))) {
    if (s->started) return PANGU_MODEL_ERROR;
    s->started = 1;
    yyjson_val *m = yyjson_obj_get(r,"message");
    pangu_slice model = get(m,"model");
    if (!copy_field(&s->response_id,get(m,"id")) ||
        (!same(s->message.model,model) && !copy_field(&s->response_model,model)))
      return PANGU_NOMEM;
    usage(&s->message.usage,yyjson_obj_get(m,"usage"));
    return PANGU_OK;
  }
  if (!s->started || s->done) return PANGU_MODEL_ERROR;
  if (same(type,SL("message_stop"))) {
    s->done = 1;
    return s->finished ? PANGU_OK : PANGU_MODEL_ERROR;
  }
  yyjson_val *delta = yyjson_obj_get(r,"delta");
  if (same(type,SL("message_delta"))) {
    usage(&s->message.usage,yyjson_obj_get(r,"usage"));
    if (s->message.usage.cache_write_1h > s->message.usage.cache_write) return PANGU_MODEL_ERROR;
    pangu_slice reason = get(delta,"stop_reason");
    if (!reason.len) return PANGU_OK;
    if (s->finished) return PANGU_MODEL_ERROR;
    for (size_t j = 0; j < s->count; j++)
      if (!s->blocks[j].closed) return PANGU_MODEL_ERROR;
    if (!copy_field(&s->raw_stop_reason,reason)) return PANGU_NOMEM;
    s->message.stop_reason = same(reason,SL("tool_use")) ? PANGU_TOOL_USE :
        same(reason,SL("max_tokens")) ? PANGU_LENGTH :
        same(reason,SL("end_turn")) || same(reason,SL("pause_turn")) ||
        same(reason,SL("stop_sequence")) ? PANGU_STOP : PANGU_ERROR;
    s->finished = 1;
    return PANGU_OK;
  }
  yyjson_val *index = yyjson_obj_get(r,"index");
  if (!yyjson_is_uint(index) || yyjson_get_uint(index) > s->count || s->finished)
    return PANGU_MODEL_ERROR;
  size_t i = (size_t)yyjson_get_uint(index);
  if (same(type,SL("content_block_start")))
    return i == s->count ? start_block(s,i,yyjson_obj_get(r,"content_block")) : PANGU_MODEL_ERROR;
  if (i == s->count || s->blocks[i].closed) return PANGU_MODEL_ERROR;
  if (same(type,SL("content_block_delta"))) return change_block(s,i,delta);
  if (!same(type,SL("content_block_stop"))) return PANGU_MODEL_ERROR;
  block *b = &s->blocks[i];
  if (b->value.kind == PANGU_TOOL_CALL) {
    if (!b->data.len && !copy_field(&b->data,SL("{}"))) return PANGU_NOMEM;
    yyjson_doc *args = yyjson_read(b->data.data,b->data.len,0);
    int valid = args && yyjson_is_obj(yyjson_doc_get_root(args));
    yyjson_doc_free(args);
    if (!valid) return PANGU_MODEL_ERROR;
  }
  b->closed = 1;
  return pg_chat_emit(s,b->value.kind == PANGU_TOOL_CALL ? PANGU_ASSISTANT_TOOL_END :
      b->value.kind == PANGU_TEXT ? PANGU_ASSISTANT_TEXT_END : PANGU_ASSISTANT_THINKING_END,
      i,(pangu_slice){0});
}
