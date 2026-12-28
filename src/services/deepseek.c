#ifdef PG_CODEX_ZSTD
#include <zstd.h>
#endif
#include "curl-lazy.h"
#include <limits.h>
#include <math.h>
#include <time.h>
#include <pangu/core/transcript.h>
#include <pangu/core/proxy.h>
#include "chat-internal.h"
#include "chat-hash.h"
#include "bedrock-role.h"
#include "codex-claim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../byte-search.h"
#include <uv.h>
#include <yyjson.h>
#define SL(s) ((pangu_slice){s, sizeof(s) - 1})
int pg_chat_reserve(buffer *b, size_t n) {
  if (n > SIZE_MAX - b->len - 1)
    return 0;
  size_t required = b->len + n + 1;
  if (required > b->capacity) {
    size_t capacity = b->capacity ? b->capacity : 128;
    while (capacity < required) {
      if (capacity > SIZE_MAX / 2) {
        capacity = required;
        break;
      }
      capacity *= 2;
    }
    char *q = realloc(b->data, capacity);
    if (!q)
      return 0;
    b->data = q;
    b->capacity = capacity;
  }
  return 1;
}
int pg_chat_append(buffer *b, const char *p, size_t n) {
  if ((b->len>=b->capacity || n>=b->capacity-b->len) && !pg_chat_reserve(b,n)) return 0;
  if (n)
    memcpy(b->data + b->len, p, n);
  b->len += n;
  b->data[b->len] = 0;
  return 1;
}
static yyjson_mut_val *str(yyjson_mut_doc *d, pangu_slice s) {
  return yyjson_mut_strncpy(d, s.data ? s.data : "", s.len);
}
static int put(yyjson_mut_doc *d, yyjson_mut_val *o, const char *k,
               yyjson_mut_val *v) {
  return v && yyjson_mut_obj_add_val(d, o, k, v);
}
static int text(yyjson_mut_doc *d, yyjson_mut_val *o, const char *k,
                pangu_slice v) {
  return put(d, o, k, str(d, v));
}
static yyjson_mut_val *json(yyjson_mut_doc *d, pangu_slice s) {
  yyjson_doc *v = yyjson_read(s.data, s.len, 0);
  if (!v)
    return NULL;
  yyjson_mut_val *r = yyjson_val_mut_copy(d, yyjson_doc_get_root(v));
  yyjson_doc_free(v);
  return r;
}
static pangu_slice slice(yyjson_val *v) {
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v), yyjson_get_len(v)} : (pangu_slice){0};
}
static int is(pangu_slice s, const char *v) {
  return s.data && s.len == strlen(v) && !memcmp(s.data, v, s.len);
}
int pg_chat_image(yyjson_mut_doc *d, yyjson_mut_val *part, const pangu_content *b, int flat) {
  if (b->kind != PANGU_IMAGE || b->mime_type.len < 7 ||
      memcmp(b->mime_type.data, "image/", 6) || !b->data.len) return 0;
  buffer url = {0};
  yyjson_mut_val *image = yyjson_mut_obj(d);
  int ok = pg_chat_append(&url, "data:", 5) &&
      pg_chat_append(&url, b->mime_type.data, b->mime_type.len) &&
      pg_chat_append(&url, ";base64,", 8) && pg_chat_append(&url, b->data.data, b->data.len) &&
      yyjson_mut_obj_add_str(d, part, "type", "image_url") &&
      (flat ? text(d,part,"image_url",(pangu_slice){url.data,url.len}) :
       put(d, part, "image_url", image) && text(d, image, "url", (pangu_slice){url.data, url.len}));
  free(url.data);
  if (!ok) return 0;
  return 1;
}
static int image_parts(yyjson_mut_doc *d, yyjson_mut_val *o, const pangu_message *msg) {
  yyjson_mut_val *parts = yyjson_mut_arr(d);
  if (!put(d, o, "content", parts)) return 0;
  for (size_t i = 0; i < msg->content_count; i++) {
    const pangu_content *b = &msg->content[i];
    yyjson_mut_val *part = yyjson_mut_arr_add_obj(d, parts);
    if (!part) return 0;
    if (b->kind == PANGU_TEXT) {
      if (!yyjson_mut_obj_add_str(d, part, "type", "text") ||
          !text(d, part, "text", b->data)) return 0;
    } else {
      if (!pg_chat_image(d,part,b,0)) return 0;
    }
  }
  return 1;
}
static int same_slice(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
/* Pi openai-completions.ts normalizeToolCallId: Responses item IDs
 * disambiguate calls with the same call_id across model switches. */
static int chat_id(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,pangu_slice id,
                   const pangu_message *source,const pangu_model_config *model) {
  if (!source || (same_slice(source->model,model->id) && same_slice(source->provider,model->provider) &&
                  same_slice(source->api,model->api))) return text(d,o,key,id);
  const char *pipe=id.len ? memchr(id.data,'|',id.len) : NULL;
  if (!pipe) {
    if (is(model->provider,"openai") && id.len>40) {
      size_t bytes=0,units=0;
      while (bytes<id.len && units<40) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t n=utf8proc_iterate((const unsigned char *)id.data+bytes,
                                            id.len-bytes>4 ? 4 : (utf8proc_ssize_t)(id.len-bytes),&cp);
        if (n<1) return 0;
        units+=cp>=65536 ? 2 : 1;
        if (units>40) break;
        bytes+=(size_t)n;
      }
      id.len=bytes;
    }
    return text(d,o,key,id);
  }
  char out[41];
  size_t len=0,prefix=40;
  for (size_t i=0;i<id.len && len<=40;) {
    if (id.data+i==pipe) {
      prefix=len;
      if (i+1==id.len) break;
    }
    utf8proc_int32_t c;
    utf8proc_ssize_t n=utf8proc_iterate((const unsigned char *)id.data+i,
                                        id.len-i>4 ? 4 : (utf8proc_ssize_t)(id.len-i),&c);
    if (n<1) return 0;
    i+=(size_t)n;
    out[len++]=(c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c=='-' ? (char)c : '_';
    if (c>=65536 && len<=40) out[len++]='_';
  }
  if (len>40) {
    uint32_t a=0xdeadbeef,b=0x41c6ce57;
    if (!hash_units(&a,&b,id)) return 0;
    char hash[16];
    size_t n=finish_hash(hash,a,b);
    if (n>8) n=8;
    len=prefix<39-n ? prefix : 39-n;
    out[len++]='_';
    memcpy(out+len,hash,n);
    len+=n;
  }
  return text(d,o,key,(pangu_slice){out,len});
}
/* Pi convertMessages places tool images after the entire adjacent result
 * group. Interleaving a user attachment would split parallel tool responses. */
static int tool_results(yyjson_mut_doc *d, yyjson_mut_val *messages,
                        const pangu_core *request, size_t *index, int images,
                        const pangu_message *source,const pangu_model_config *model) {
  yyjson_mut_val *attachments = NULL;
  for (size_t i = *index; i < pangu_core_message_count(request); ++i) {
    const pangu_message *m = pangu_core_message_at(request,i);
    if (m->role != PANGU_TOOL_RESULT) break;
    *index = i;
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,messages);
    if (!o || !yyjson_mut_obj_add_str(d,o,"role","tool") ||
        !chat_id(d,o,"tool_call_id",m->tool_call_id,source,model)) return 0;
    buffer content = {0};
    int has_image = 0, ok = 1;
    for (size_t j = 0; ok && j < m->content_count; ++j) {
      const pangu_content *b = &m->content[j];
      if (b->kind == PANGU_TEXT) {
        ok = (!content.len || pg_chat_append(&content,"\n",1)) &&
             pg_chat_append(&content,b->data.data,b->data.len);
      } else if (b->kind == PANGU_IMAGE) {
        has_image = 1;
        if (!images) continue;
        if (!attachments) {
          attachments = yyjson_mut_arr(d);
          yyjson_mut_val *intro = yyjson_mut_arr_add_obj(d,attachments);
          ok = intro && yyjson_mut_obj_add_str(d,intro,"type","text") &&
               yyjson_mut_obj_add_str(d,intro,"text","Attached image(s) from tool result:");
        }
        yyjson_mut_val *part = yyjson_mut_arr_add_obj(d,attachments);
        ok = ok && part && pg_chat_image(d,part,b,0);
      }
    }
    pangu_slice value = content.len ? (pangu_slice){content.data,content.len} :
        has_image ? SL("(see attached image)") : SL("(no tool output)");
    ok = ok && text(d,o,"content",value);
    free(content.data);
    if (!ok) return 0;
  }
  if (!attachments) return 1;
  yyjson_mut_val *user = yyjson_mut_arr_add_obj(d,messages);
  return user && yyjson_mut_obj_add_str(d,user,"role","user") &&
         put(d,user,"content",attachments);
}
static pangu_status payload(pangu_core *owner, int deepseek, int subscription, const pg_model_entry *entry,
                            const pangu_core *request, yyjson_val *env, char **out,
                            size_t *len) {
  *out = NULL;
  const pangu_model_config *m = pangu_core_active_model(owner);
  if (!m || !m->id.len)
    return PANGU_INVALID;
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return PANGU_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(d), *messages = yyjson_mut_arr(d);
  int azure_responses = entry && is(entry->model.api,"azure-openai-responses");
  int azure = azure_responses || (entry && is(entry->model.provider,"azure") &&
                                  is(entry->model.api,"openai-completions"));
  int responses = azure_responses || (entry && is(entry->model.api,"openai-codex-responses")) || (entry && is(entry->model.api,"openai-responses"));
  int ok = root && messages;
  yyjson_mut_doc_set_root(d, root);
  int gemini = entry && (is(entry->model.api,"google-generative-ai") || is(entry->model.api,"google-vertex"));
  int bedrock=entry && is(entry->model.api,"bedrock-converse-stream");
  int pi=entry && is(entry->model.api,"pi-messages");
  if (gemini)
    ok = ok && put(d,root,"contents",messages);
  else if (!pi && !bedrock) ok = ok && (azure ? pg_azure_fields(d,root,owner,entry,responses) :
                           text(d, root, "model", m->id)) &&
       put(d, root, responses ? "input" : "messages", messages) &&
       yyjson_mut_obj_add_bool(d, root, "stream", true);
  int images = entry && entry->images;
  if (bedrock) ok=ok && pg_bedrock_payload(d,owner,request,entry,env);
  else if (pi) ok=ok && pg_pi_payload(d,owner,request);
  else if (gemini) {
    ok = ok && pg_gemini_payload(d,messages,owner,request,entry);
  } else if (responses) {
    ok = ok && pg_responses_payload(d, messages, owner, request, entry, subscription);
  } else if (entry && is(entry->model.api, "anthropic-messages")) {
    ok = ok && pg_anthropic_payload(d, messages, owner, request, entry);
  } else {
    int mistral = entry && is(entry->model.api,"mistral-conversations");
    int grammar=mistral ? 0 : pg_chat_capability(entry,"supportsOpenAIGrammarTools",0);
    if (grammar<0) ok=0;
    if (mistral) {
      ok = ok && pg_mistral_payload(d,messages,owner,request,entry);
    } else {
      yyjson_mut_val *stream = yyjson_mut_obj(d);
      ok = ok && put(d, root, "stream_options", stream) &&
           yyjson_mut_obj_add_bool(d, stream, "include_usage", true);
      const pangu_model_config *target=entry ? &entry->model : m;
      const pangu_message *source=NULL;
      for (size_t i = 0; ok && i < pangu_core_message_count(request); i++) {
        const pangu_message *msg = pangu_core_message_at(request, i);
        if (msg->role == PANGU_CUSTOM || (msg->role==PANGU_SYSTEM && !msg->content_count))
          continue;
        if (msg->role==PANGU_ASSISTANT) source=msg;
        if (msg->role==PANGU_USER) source=NULL;
        if (msg->role == PANGU_TOOL_RESULT) {
          ok = tool_results(d,messages,request,&i,images,source,target);
          continue;
        }
        const char *role = msg->role == PANGU_USER          ? "user"
                           : msg->role == PANGU_ASSISTANT   ? "assistant"
                                                            : "system";
        /* The request (including a projected history) outlives yyjson_mut_write.
         * Borrow single text blocks, preserving embedded NULs and empty content.
         * Mixed messages still need concatenation and provider-specific fields. */
        if (msg->content_count == 1 && msg->content[0].kind == PANGU_TEXT &&
            !(azure && msg->role == PANGU_ASSISTANT && is(m->id,"deepseek-v4-pro"))) {
          pangu_slice value = msg->content[0].data;
          yyjson_mut_val *item = yyjson_mut_obj(d);
          ok = item && yyjson_mut_obj_add_str(d, item, "role", role) &&
               yyjson_mut_obj_add_strn(d, item, "content", value.data ? value.data : "", value.len) &&
               yyjson_mut_arr_append(messages, item);
          continue;
        }
        yyjson_mut_val *o = yyjson_mut_obj(d), *calls = yyjson_mut_arr(d);
        buffer content = {0}, thinking = {0};
        size_t nc = 0;
        int multipart = 0;
        ok = o && calls && yyjson_mut_obj_add_str(d, o, "role", role);
        for (size_t j = 0; ok && j < msg->content_count; j++) {
          const pangu_content *b = &msg->content[j];
          if (b->kind == PANGU_TEXT)
            ok = pg_chat_append(&content, b->data.data, b->data.len);
          else if (b->kind == PANGU_IMAGE && images && msg->role == PANGU_USER)
            multipart = 1;
          else if (b->kind == PANGU_THINKING) {
            if (!b->redacted && ((deepseek && is(msg->provider,"deepseek")) ||
                (azure && is(msg->provider,"azure") && msg->model.len==m->id.len &&
                 !memcmp(msg->model.data,m->id.data,m->id.len))))
              ok = pg_chat_append(&thinking, b->data.data, b->data.len);
          }
          else if (b->kind == PANGU_TOOL_CALL) {
            yyjson_mut_val *call = yyjson_mut_obj(d), *fn = yyjson_mut_obj(d);
            const pangu_tool *custom=pg_grammar_custom_tool(owner,grammar,b->name);
            const char *kind=custom ? "custom" : "function";
            ok = call && fn && chat_id(d,call,"id",b->id,msg,target) &&
                 yyjson_mut_obj_add_str(d,call,"type",kind) &&
                 put(d,call,kind,fn) && text(d, fn, "name", b->name) &&
                 (custom ? pg_grammar_replay_input(d,fn,custom,b->data) : text(d,fn,"arguments",b->data)) &&
                 yyjson_mut_arr_append(calls, call);
            nc++;
          } else
            ok = 0;
        }
        ok = ok && (multipart ? image_parts(d, o, msg) :
            text(d, o, "content", (pangu_slice){content.data, content.len}));
        if (thinking.len || (azure && msg->role==PANGU_ASSISTANT && is(m->id,"deepseek-v4-pro")))
          ok = ok && text(d, o, "reasoning_content",
                          (pangu_slice){thinking.data, thinking.len});
        if (nc)
          ok = ok && put(d, o, "tool_calls", calls);
        ok = ok && yyjson_mut_arr_append(messages, o);
        free(content.data);
        free(thinking.data);
      }
    }
    size_t tool_count = pangu_core_active_tool_count(owner);
    if (tool_count) {
      yyjson_mut_val *tools = yyjson_mut_arr(d);
      ok = ok && put(d, root, "tools", tools);
      for (size_t i = 0; ok && i < tool_count; i++) {
        const pangu_tool *t = pangu_core_active_tool_at(owner, i);
        if (!t) { ok = 0; break; }
        yyjson_mut_val *o = yyjson_mut_obj(d), *fn = yyjson_mut_obj(d);
        if (grammar && t->sampling.kind==PANGU_SAMPLING_GRAMMAR) {
          yyjson_doc *schema=yyjson_read(t->schema_json.data,t->schema_json.len,0);
          ok=o && fn && schema && yyjson_mut_obj_add_str(d,o,"type","custom") &&
             put(d,o,"custom",fn) && text(d,fn,"name",t->name) && text(d,fn,"description",t->description) &&
             pg_grammar_format(d,fn,t,schema,1) && yyjson_mut_arr_append(tools,o);
          yyjson_doc_free(schema);
          continue;
        }
        int strict=0;
        int supports=mistral ? 1 : pg_chat_capability(entry,"supportsStrictMode",1);
        yyjson_mut_val *params=json(d,t->schema_json);
        ok = o && fn && pg_sample_schema(d,&params,t,supports,0,&strict) &&
             yyjson_mut_obj_add_str(d, o, "type", "function") &&
             put(d, o, "function", fn) && text(d, fn, "name", t->name) &&
             text(d, fn, "description", t->description) &&
             (!(strict || mistral || azure) || yyjson_mut_obj_add_bool(d,fn,"strict",strict)) &&
             put(d,fn,"parameters",params) &&
             yyjson_mut_arr_append(tools, o);
      }
    }
    pangu_slice opts = pangu_core_active_options(owner);
    if (!mistral && opts.len) {
      yyjson_doc *o = yyjson_read(opts.data, opts.len, 0);
      if (!o || !yyjson_is_obj(yyjson_doc_get_root(o)))
        ok = 0;
      else {
        const char *keys[] = {
            "temperature",      "top_p", "max_tokens", "frequency_penalty",
            "presence_penalty", "seed",  "tool_choice"};
        for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
          yyjson_val *v = yyjson_obj_get(yyjson_doc_get_root(o), keys[i]);
          if (v)
            ok = ok && put(d, root, keys[i], yyjson_val_mut_copy(d, v));
        }
      }
      yyjson_doc_free(o);
    }
    if (deepseek) {
      yyjson_mut_val *think = yyjson_mut_obj(d);
      ok = ok && put(d, root, "thinking", think) &&
           yyjson_mut_obj_add_str(
               d, think, "type",
               pangu_core_active_thinking(owner) == PANGU_THINKING_OFF ? "disabled"
                                                                       : "enabled");
    }
  }
  char *raw = ok ? yyjson_mut_write(d, 0, len) : NULL;
  yyjson_mut_doc_free(d);
  if (!raw)
    return ok ? PANGU_NOMEM : PANGU_INVALID;
  pangu_core *prepared = NULL;
  pangu_status status =
      pangu_core_prepare_payload_override(owner, (pangu_slice){raw, *len}, &prepared);
  if (status==PANGU_OK && !prepared) {
    *out=raw;
    return PANGU_OK;
  }
  free(raw);
  if (status != PANGU_OK)
    return status;
  const pangu_message *pm = pangu_core_message_at(prepared, 0);
  pangu_slice data = pm->content[0].data;
  *out = malloc(data.len + 1);
  if (*out) {
    memcpy(*out, data.data, data.len);
    (*out)[data.len] = 0;
    *len = data.len;
  }
  pangu_core_destroy(prepared);
  return *out ? PANGU_OK : PANGU_NOMEM;
}
void pg_chat_snapshot(stream_state *s) {
  for (size_t i = 0; i < s->count; i++) {
    block *b = &s->blocks[i];
    b->value.data = (pangu_slice){b->data.data, b->data.len};
    b->value.id = (pangu_slice){b->id.data, b->id.len};
    b->value.name = (pangu_slice){b->name.data, b->name.len};
    if (b->signature.data)
      b->value.signature = (pangu_slice){b->signature.data,b->signature.len};
    if (b->tool_namespace.data)
      b->value.tool_namespace = (pangu_slice){b->tool_namespace.data,b->tool_namespace.len};
    s->view[i] = b->value;
  }
  s->message.response_id = (pangu_slice){s->response_id.data,s->response_id.len};
  s->message.response_model = (pangu_slice){s->response_model.data,s->response_model.len};
  s->message.raw_stop_reason = (pangu_slice){s->raw_stop_reason.data,s->raw_stop_reason.len};
  s->message.content = s->view;
  s->message.content_count = s->count;
}
pangu_status pg_chat_emit(stream_state *s, pangu_assistant_kind kind,
                         size_t index, pangu_slice delta) {
  if (s->status)
    return s->status;
  pg_chat_snapshot(s);
  pangu_assistant_event e = {.kind = kind,
                             .content_index = index,
                             .delta = delta,
                             .reason = s->message.stop_reason};
  if (index < s->count) {
    if (kind == PANGU_ASSISTANT_TOOL_END)
      e.tool_call = &s->view[index];
    else if (kind == PANGU_ASSISTANT_TEXT_END ||
             kind == PANGU_ASSISTANT_THINKING_END)
      e.content = s->view[index].data;
  }
  /* Native text/thinking deltas follow pg_chat_append. A closing event
   * may replace the whole block, as may an external Pi snapshot. */
  if (!index && (kind == PANGU_ASSISTANT_TEXT_DELTA ||
                 kind == PANGU_ASSISTANT_THINKING_DELTA))
    s->status = pg_chat_forward_append(s->sink, s->sink_ctx, &s->message, &e);
  else
    s->status = s->sink(s->sink_ctx, &s->message, &e);
  return s->status;
}
block *pg_chat_new_block(stream_state *s, pangu_content_kind kind,
                        size_t tool_index) {
  if (s->count >= SIZE_MAX / sizeof(block) - 1) {
    s->status = PANGU_NOMEM;
    return NULL;
  }
  block *b = realloc(s->blocks, (s->count + 1) * sizeof(*b));
  if (!b) {
    s->status = PANGU_NOMEM;
    return NULL;
  }
  s->blocks = b;
  pangu_content *v = realloc(s->view, (s->count + 1) * sizeof(*v));
  if (!v) {
    s->status = PANGU_NOMEM;
    return NULL;
  }
  s->view = v;
  b = &s->blocks[s->count++];
  memset(b, 0, sizeof(*b));
  b->value.kind = kind;
  b->tool_index = tool_index;
  if (kind == PANGU_THINKING && !s->bedrock && !s->mistral && !s->anthropic && !s->responses && !s->gemini)
    b->value.signature = SL("reasoning_content");
  return b;
}
static void content_delta(stream_state *s, pangu_content_kind kind,
                          pangu_slice value, size_t ti, pangu_slice id,
                          pangu_slice name) {
  if (s->status || (!value.len && kind != PANGU_TOOL_CALL))
    return;
  if (s->mistral && s->count) {
    block *prev = &s->blocks[s->count-1];
    if (!prev->closed && prev->value.kind != PANGU_TOOL_CALL && prev->value.kind != kind) {
      prev->closed = 1;
      if (pg_chat_emit(s,prev->value.kind == PANGU_TEXT ? PANGU_ASSISTANT_TEXT_END :
          PANGU_ASSISTANT_THINKING_END,s->count-1,(pangu_slice){0})) return;
    }
  }
  size_t i;
  for (i = 0; i < s->count; i++)
    if (!s->blocks[i].closed && s->blocks[i].value.kind == kind &&
        (kind != PANGU_TOOL_CALL || s->blocks[i].tool_index == ti))
      break;
  int fresh = i == s->count;
  block *b = fresh ? pg_chat_new_block(s, kind, ti) : &s->blocks[i];
  if (!b)
    return;
  if ((!b->id.len && id.len && !pg_chat_append(&b->id, id.data, id.len)) ||
      (!b->name.len && name.len && !pg_chat_append(&b->name, name.data, name.len))) {
    s->status = PANGU_NOMEM;
    return;
  }
  if (fresh)
    pg_chat_emit(s,
         kind == PANGU_TEXT       ? PANGU_ASSISTANT_TEXT_START
         : kind == PANGU_THINKING ? PANGU_ASSISTANT_THINKING_START
                                  : PANGU_ASSISTANT_TOOL_START,
         i, (pangu_slice){0});
  if (!pg_chat_append(&b->data, value.data, value.len)) {
    s->status = PANGU_NOMEM;
    return;
  }
  pg_chat_emit(s,
       kind == PANGU_TEXT       ? PANGU_ASSISTANT_TEXT_DELTA
       : kind == PANGU_THINKING ? PANGU_ASSISTANT_THINKING_DELTA
                                : PANGU_ASSISTANT_TOOL_DELTA,
       i, value);
}
static void chunk(stream_state *s) {
  if (s->mistral || s->pi)
    while (s->event.len && strchr(" \t\r\n",s->event.data[s->event.len-1])) s->event.len--;
  if (!s->event.len || s->status || s->done)
    return;
  if (is((pangu_slice){s->event.data, s->event.len}, "[DONE]")) {
    if (!s->pi) s->done = 1;
    return;
  }
  yyjson_doc *d = yyjson_read(s->event.data, s->event.len, 0);
  if (!d) {
    s->status = PANGU_MODEL_ERROR;
    return;
  }
  yyjson_val *r = yyjson_doc_get_root(d);
  s->status = pangu_core_observe_provider_event(
      s->owner, (pangu_slice){s->event.data, s->event.len});
  if (s->status) {
    yyjson_doc_free(d);
    return;
  }
  if (s->pi) {
    s->status=pg_pi_chunk(s,r);
    yyjson_doc_free(d);
    return;
  }
  if (yyjson_obj_get(r, "error") || (s->mistral && !yyjson_is_arr(yyjson_obj_get(r,"choices")))) {
    s->status = PANGU_MODEL_ERROR;
    yyjson_doc_free(d);
    return;
  }
  if (s->gemini || s->anthropic || s->responses) {
    s->status = s->gemini ? pg_gemini_chunk(s,r) : s->responses ? pg_responses_chunk(s,r) : pg_anthropic_chunk(s, r);
    yyjson_doc_free(d);
    return;
  }
  /* Pi openai-completions: first nonempty response id, and first nonempty
   * model different from the requested model. Own bytes beyond JSON lifetime. */
  pangu_slice response_id = slice(yyjson_obj_get(r,"id"));
  pangu_slice response_model = slice(yyjson_obj_get(r,"model"));
  if ((!s->response_id.len && response_id.len &&
       !pg_chat_append(&s->response_id,response_id.data,response_id.len)) ||
      (!s->response_model.len && response_model.len &&
       !(response_model.len==s->message.model.len &&
         !memcmp(response_model.data,s->message.model.data,response_model.len)) &&
       !pg_chat_append(&s->response_model,response_model.data,response_model.len))) {
    s->status=PANGU_NOMEM;yyjson_doc_free(d);return;
  }
  yyjson_val *u = yyjson_obj_get(r, "usage");
  if (u) {
    s->message.usage.input =
        yyjson_get_uint(yyjson_obj_get(u, "prompt_tokens"));
    s->message.usage.output =
        yyjson_get_uint(yyjson_obj_get(u, "completion_tokens"));
    s->message.usage.total = yyjson_get_uint(yyjson_obj_get(u, "total_tokens"));
    s->message.usage.cache_read =
        yyjson_get_uint(yyjson_obj_get(u, "prompt_cache_hit_tokens"));
    yyjson_val *cached = yyjson_obj_get(yyjson_obj_get(u, "prompt_tokens_details"), "cached_tokens");
    if (yyjson_is_uint(cached))
      s->message.usage.cache_read = yyjson_get_uint(cached);
    if (s->mistral) s->message.usage.cache_read = pg_mistral_cached(u,s->message.usage.input);
    if (s->message.usage.input >= s->message.usage.cache_read)
      s->message.usage.input -= s->message.usage.cache_read;
    yyjson_val *details = yyjson_obj_get(u, "completion_tokens_details");
    yyjson_val *reasoning = yyjson_obj_get(details, "reasoning_tokens");
    if (yyjson_is_uint(reasoning)) {
      s->message.usage.has_reasoning = 1;
      s->message.usage.reasoning = yyjson_get_uint(reasoning);
    }
    yyjson_val *total = yyjson_obj_get(u, "total_tokens");
    if (!yyjson_is_uint(total) || (s->mistral && !s->message.usage.total))
      s->message.usage.total = s->message.usage.input + s->message.usage.cache_read +
                               s->message.usage.output;
    if (yyjson_is_uint(total)) {
      s->message.usage.has_total_from_provider = 1;
      s->message.usage.total_from_provider = 1;
    }
  }
  yyjson_val *choice = yyjson_arr_get_first(yyjson_obj_get(r, "choices")),
             *delta = yyjson_obj_get(choice, "delta");
  pangu_slice reason = slice(yyjson_obj_get(choice, "finish_reason"));
  if (reason.len) {
    s->raw_stop_reason.len=0;
    if(!pg_chat_append(&s->raw_stop_reason,reason.data,reason.len)) {
      s->status=PANGU_NOMEM;yyjson_doc_free(d);return;
    }
    s->finished = 1;
    s->message.stop_reason = is(reason, "stop")         ? PANGU_STOP
                             : (is(reason, "length") || (s->mistral && is(reason,"model_length"))) ? PANGU_LENGTH
                             : is(reason, "tool_calls") ? PANGU_TOOL_USE
                                                        : PANGU_ERROR;
  }
  yyjson_val *parts = yyjson_obj_get(delta,"content");
  if (s->mistral && yyjson_is_arr(parts)) {
    yyjson_val *p,*piece;
    size_t i,n,j,m;
    yyjson_arr_foreach(parts,i,n,p) {
      if (yyjson_equals_str(yyjson_obj_get(p,"type"),"thinking")) {
        buffer joined={0};
        yyjson_val *items=yyjson_obj_get(p,"thinking");
        yyjson_arr_foreach(items,j,m,piece) {
          pangu_slice value=slice(yyjson_obj_get(piece,"text"));
          if (value.len && !pg_chat_append(&joined,value.data,value.len)) { s->status=PANGU_NOMEM; break; }
        }
        content_delta(s,PANGU_THINKING,(pangu_slice){joined.data,joined.len},0,(pangu_slice){0},(pangu_slice){0});
        free(joined.data);
      } else {
        content_delta(s,PANGU_TEXT,slice(yyjson_is_str(p) ? p : yyjson_obj_get(p,"text")),
                      0,(pangu_slice){0},(pangu_slice){0});
      }
    }
  }
  content_delta(s, PANGU_THINKING,
                slice(yyjson_obj_get(delta, "reasoning_content")), 0,
                (pangu_slice){0}, (pangu_slice){0});
  if (yyjson_is_str(parts)) content_delta(s, PANGU_TEXT, slice(parts), 0,
                (pangu_slice){0}, (pangu_slice){0});
  yyjson_val *calls = yyjson_obj_get(delta, "tool_calls");
  size_t i, max;
  yyjson_val *c;
  yyjson_arr_foreach(calls, i, max, c) {
    yyjson_val *fn = yyjson_obj_get(c, "function"),
               *idx = yyjson_obj_get(c, "index");
    if (s->mistral) {
      pangu_slice id=slice(yyjson_obj_get(c,"id"));
      size_t index=(size_t)yyjson_get_uint(idx);
      char fallback[10];
      if (!id.len || is(id,"null")) {
        if (!pg_mistral_fallback_id(fallback,index)) { s->status=PANGU_MODEL_ERROR; break; }
        id=(pangu_slice){fallback,strlen(fallback)};
      }
      if (!yyjson_is_uint(idx)) {
        index=SIZE_MAX-s->count;
        for (size_t j=0; j<s->count; ++j) {
          block *prev=&s->blocks[j];
          if (prev->id.len==id.len && !memcmp(prev->id.data,id.data,id.len)) {
            index=prev->tool_index;
            break;
          }
        }
      }
      yyjson_val *args=yyjson_obj_get(fn,"arguments");
      size_t len=0;
      char *raw=NULL;
      pangu_slice value=SL("{}");
      if (yyjson_is_str(args)) value=slice(args);
      else if (args && !yyjson_is_null(args)) {
        raw=yyjson_val_write(args,0,&len);
        if (!raw) { s->status=PANGU_NOMEM; break; }
        value=(pangu_slice){raw,len};
      }
      content_delta(s,PANGU_TOOL_CALL,value,index,id,slice(yyjson_obj_get(fn,"name")));
      free(raw);
      continue;
    }
    if (!yyjson_is_uint(idx)) {
      s->status = PANGU_MODEL_ERROR;
      break;
    }
    yyjson_val *custom=yyjson_obj_get(c,"custom");
    if (!fn && custom) {
      size_t index=(size_t)yyjson_get_uint(idx),slot=0;
      while (slot<s->count && (s->blocks[slot].value.kind!=PANGU_TOOL_CALL ||
             s->blocks[slot].tool_index!=index)) slot++;
      pangu_slice name=slice(yyjson_obj_get(custom,"name")),id=slice(yyjson_obj_get(c,"id"));
      int fresh=slot==s->count;
      block *b=fresh ? pg_chat_new_block(s,PANGU_TOOL_CALL,index) : s->blocks+slot;
      if (!b) break;
      if ((!b->id.len && id.len && !pg_chat_append(&b->id,id.data,id.len)) ||
          (!b->name.len && name.len && !pg_chat_append(&b->name,name.data,name.len))) {
        s->status=PANGU_NOMEM;
        break;
      }
      if (!b->custom) {
        if (b->data.len) { s->status=PANGU_MODEL_ERROR; break; }
        s->status=pg_grammar_custom_start(s,b,(pangu_slice){0},(pangu_slice){b->name.data,b->name.len});
        if (s->status || (fresh && pg_chat_emit(s,PANGU_ASSISTANT_TOOL_START,slot,(pangu_slice){0}))) break;
      }
      pangu_slice input=slice(yyjson_obj_get(custom,"input"));
      if (input.len) s->status=pg_grammar_custom_delta(s,slot,input,0);
      if (s->status) break;
      continue;
    }
    content_delta(s, PANGU_TOOL_CALL, slice(yyjson_obj_get(fn, "arguments")),
                  (size_t)yyjson_get_uint(idx), slice(yyjson_obj_get(c, "id")),
                  slice(yyjson_obj_get(fn, "name")));
  }
  yyjson_doc_free(d);
}
static void line(stream_state *s) {
  size_t n = s->line.len;
  if (n && s->line.data[n - 1] == '\r')
    n--;
  if (!n) {
    chunk(s);
    s->event.len = 0;
    if (s->event.data)
      s->event.data[0] = 0;
  } else if ((!s->pi || !s->event.len) && n >= 5 && !memcmp(s->line.data, "data:", 5)) {
    size_t off = 5;
    while (off < n && (s->line.data[off] == ' ' || s->line.data[off] == '\t'))
      off++;
    if (s->event.len && !pg_chat_append(&s->event, "\n", 1))
      s->status = PANGU_NOMEM;
    if (!pg_chat_append(&s->event, s->line.data + off, n - off))
      s->status = PANGU_NOMEM;
  }
  s->line.len = 0;
  if (s->line.data)
    s->line.data[0] = 0;
}
static size_t body(char *p, size_t a, size_t b, void *ctx) {
  stream_state *s = ctx;
  size_t n = a * b;
  if (!s->status && s->config->poll)
    s->status = s->config->poll(s->config->poll_ctx, s->owner);
  if (s->status)
    return 0;
  if (s->http_status < 200 || s->http_status >= 300) {
    if ((s->codex || s->pi || s->bedrock) && s->error_body.len<65536) {
      size_t left=65536-s->error_body.len;
      if (!pg_chat_append(&s->error_body,p,n<left ? n : left)) { s->status=PANGU_NOMEM; return 0; }
    }
    return n;
  }
  if (s->bedrock) {
    pangu_status st=pg_bedrock_feed(s,p,n);
    if (!s->status && st==PANGU_MODEL_ERROR) { s->bedrock_bad=1; return 0; }
    s->status=st;
    return s->status ? 0 : n;
  }
  /* Keep CRLF state across curl callbacks. Bound scans between cancellation
   * checks, including unterminated lines. */
  for (size_t i = 0; i < n && !s->status && !s->done;) {
    if (pangu_core_is_cancelled(s->owner)) {
      s->status = PANGU_CANCELLED;
      break;
    }
    if (s->after_cr) {
      s->after_cr = 0;
      if (p[i]=='\n') { ++i; continue; }
    }
    if (p[i]=='\n' || p[i]=='\r') {
      s->after_cr = p[i++]=='\r';
      line(s);
      continue;
    }
    if (n-i==1) {
      if (s->line.capacity-s->line.len>1) {
        s->line.data[s->line.len++]=p[i];
        s->line.data[s->line.len]=0;
      } else if (!pg_chat_append(&s->line,p+i,1)) s->status=PANGU_NOMEM;
      break;
    }
    size_t span = n-i > 256 ? 256 : n-i;
    const char *lf = memchr(p+i,'\n',span);
    size_t run = lf ? (size_t)(lf-(p+i)) : span;
    const char *cr = memchr(p+i,'\r',run);
    if (cr) run = (size_t)(cr-(p+i));
    if (run && !pg_chat_append(&s->line,p+i,run)) {
      s->status = PANGU_NOMEM;
      break;
    }
    i += run;
    if (run < span) {
      s->after_cr = p[i++]=='\r';
      line(s);
    }
  }
  return s->status ? 0 : n;
}
static void clear_headers(stream_state *s) {
  for (size_t i = 0; i < s->header_count; i++) {
    free((void *)s->headers[i].name.data);
    free((void *)s->headers[i].value.data);
  }
  free(s->headers);
  s->headers = NULL;
  s->header_count = 0;
}
static size_t header(char *p, size_t a, size_t b, void *ctx) {
  stream_state *s = ctx;
  size_t n = a * b;
  if (n >= 5 && !memcmp(p, "HTTP/", 5)) {
    clear_headers(s);
    const char *space = memchr(p, ' ', n);
    s->http_status = space ? strtol(space + 1, NULL, 10) : 0;
  } else if (n == 2 && p[0] == '\r' && p[1] == '\n') {
    if (s->http_status >= 200) {
      if (s->header_timeout && (uv_hrtime()-s->header_start)/1000000 >= s->header_timeout)
        return 0;
      s->header_timeout = 0;
      if (s->defer_failure && s->http_status>=300) return n;
      pangu_provider_response r = {(unsigned)s->http_status, s->headers,
                                   s->header_count};
      s->status = pangu_core_observe_response(s->owner, &r);
    }
  } else {
    char *colon = memchr(p, ':', n);
    if (colon) {
      size_t key = (size_t)(colon - p), off = key + 1, end = n;
      while (off < end && (p[off] == ' ' || p[off] == '\t'))
        off++;
      while (end > off &&
             (p[end - 1] == '\r' || p[end - 1] == '\n' || p[end - 1] == ' '))
        end--;
      pangu_response_header *h =
          realloc(s->headers, (s->header_count + 1) * sizeof(*h));
      if (!h) {
        s->status = PANGU_NOMEM;
        return 0;
      }
      s->headers = h;
      buffer k = {0}, v = {0};
      if (!pg_chat_append(&k, p, key) || !pg_chat_append(&v, p + off, end - off)) {
        free(k.data);
        free(v.data);
        s->status = PANGU_NOMEM;
        return 0;
      }
      h[s->header_count++] =
          (pangu_response_header){{k.data, k.len}, {v.data, v.len}};
    }
  }
  return s->status ? 0 : n;
}
static int progress(void *ctx, curl_off_t a, curl_off_t b, curl_off_t c,
                    curl_off_t d) {
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  stream_state *s = ctx;
  if (s->header_timeout && (uv_hrtime()-s->header_start)/1000000 >= s->header_timeout)
    return 1;
  if (!s->status && s->config->poll)
    s->status = s->config->poll(s->config->poll_ctx, s->owner);
  return s->status || pangu_core_is_cancelled(s->owner);
}
/* Bound the header wait and poll cancellation even on a silent connection.
 * Once headers arrive the Mistral body has no fixed wall-clock deadline. */
static CURLcode stream_perform(CURL *easy, stream_state *s) {
  CURLM *multi=curl_multi_init();
  if (!multi) return CURLE_OUT_OF_MEMORY;
  CURLcode result=CURLE_FAILED_INIT;
  if (curl_multi_add_handle(multi,easy)==CURLM_OK) {
    int running=1;
    while (curl_multi_perform(multi,&running)==CURLM_OK) {
      if (s->done) { result=CURLE_OK; break; }
      if (!running) {
        int remaining;
        CURLMsg *msg=curl_multi_info_read(multi,&remaining);
        if (msg && msg->msg==CURLMSG_DONE) result=msg->data.result;
        break;
      }
      if (progress(s,0,0,0,0)) { result=CURLE_ABORTED_BY_CALLBACK; break; }
      if (curl_multi_poll(multi,NULL,0,20,NULL)!=CURLM_OK) break;
    }
    curl_multi_remove_handle(multi,easy);
  }
  curl_multi_cleanup(multi);
  return result;
}
/* Pi provider-retry.ts and the separate Codex policy. A successful stream
 * is never replayed, including malformed output or interrupted tool calls. */
static int retryable(stream_state *s,CURLcode result) {
  if (s->bedrock) {
    if (s->http_status) return pg_bedrock_retryable(s);
    return result==CURLE_COULDNT_CONNECT || result==CURLE_COULDNT_RESOLVE_HOST ||
           result==CURLE_OPERATION_TIMEDOUT || result==CURLE_SEND_ERROR ||
           result==CURLE_RECV_ERROR || result==CURLE_GOT_NOTHING;
  }
  const char *text=s->error_body.data ? s->error_body.data : "";
  long code=s->http_status;
  if (!s->codex) {
    for (size_t i=0;i<s->header_count;++i) {
      const pangu_response_header *h=s->headers+i;
      if (!curl_strequal(h->name.data,"x-should-retry")) continue;
      if (!strcmp(h->value.data,"true")) return 1;
      if (!strcmp(h->value.data,"false")) return 0;
    }
    return !code || code==408 || code==409 || code==429 || code>=500;
  }
  if (code==429) {
    const char *terminal[]={"GoUsageLimitError","FreeUsageLimitError","monthly usage limit reached",
        "available balance","insufficient_quota","out of budget","quota exceeded","billing"};
    for (size_t i=0; i<sizeof(terminal)/sizeof(*terminal); ++i)
      for (const char *p=text; *p; ++p)
        if (curl_strnequal(p,terminal[i],strlen(terminal[i]))) return 0;
    return 1;
  }
  if (code==500 || code==502 || code==503 || code==504 || !code) return 1;
  const char *transient[]={"rate limit","rate_limit","overloaded","service unavailable",
                            "upstream connect","connection refused"};
  for (size_t i=0; i<sizeof(transient)/sizeof(*transient); ++i)
    for (const char *p=text; *p; ++p)
      if (curl_strnequal(p,transient[i],strlen(transient[i]))) return 1;
  return 0;
}
static int retry_delay(stream_state *s,uint64_t attempt,uint64_t limit,uint64_t *ms) {
  for (int pass=0; pass<2; ++pass) {
    for (size_t i=0; i<s->header_count; ++i) {
      const pangu_response_header *h=&s->headers[i];
      if (!curl_strequal(h->name.data,pass ? "retry-after" : "retry-after-ms")) continue;
      const char *v=h->value.data;
      char *end=NULL;
      double value=strtod(v,&end);
      if (end==v || *end || !isfinite(value)) {
        if (!pass) continue;
        time_t date=curl_getdate(v,NULL);
        if (date==(time_t)-1) continue;
        value=difftime(date,time(NULL));
      }
      if (pass) value*=1000;
      if (value>=(double)UINT64_MAX || (limit && value>(double)limit)) {
        double seconds=value/1000;
        if (seconds<(double)UINT64_MAX) {
          uint64_t whole=(uint64_t)seconds;
          s->delay_seconds=(double)whole+(seconds>(double)whole);
        }
        s->limit_seconds=(double)(limit/1000+(limit%1000!=0));
        return 0;
      }
      *ms=value>0 ? (uint64_t)value : 0;
      return 1;
    }
  }
  if (!s->codex) {
    unsigned base=500u<<(attempt>4 ? 4 : (unsigned)attempt);
    *ms=base*(1000-uv_hrtime()%250)/1000;
    return 1;
  }
  if (attempt>53) return 0;
  *ms=UINT64_C(1000)<<attempt;
  return 1;
}
static CURLcode provider_perform(CURL *curl,stream_state *s) {
  pangu_slice raw=pangu_core_active_options(s->owner);
  yyjson_doc *options=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  if (raw.len && !options) { s->status=PANGU_INVALID; return CURLE_FAILED_INIT; }
  yyjson_val *opts=yyjson_doc_get_root(options);
  yyjson_val *retry=yyjson_obj_get(opts,"maxRetries");
  uint64_t retries=yyjson_get_uint(retry);
  if (s->bedrock && !retry) {
    retries=2;
    const char *max=pg_bedrock_env(s->bedrock_env,"AWS_MAX_ATTEMPTS");
    if (max && *max && strspn(max,"0123456789")==strlen(max)) {
      unsigned long count=strtoul(max,NULL,10);
      if (count && count<ULONG_MAX) retries=count-1;
    }
  }
  yyjson_val *cap=yyjson_obj_get(opts,"maxRetryDelayMs"), *timeout=yyjson_obj_get(opts,"timeoutMs");
  uint64_t limit=cap ? yyjson_get_uint(cap) : 60000;
  double duration=timeout ? yyjson_get_num(timeout) :
      s->config->timeout_ms ? (double)s->config->timeout_ms : 120000;
  if ((retry && !yyjson_is_uint(retry)) || (cap && !yyjson_is_uint(cap)) ||
      (timeout && !yyjson_is_num(timeout)) || !isfinite(duration) || duration<0 || duration>=(double)UINT64_MAX)
    s->status=PANGU_INVALID;
  int has_timeout=timeout!=NULL;
  yyjson_doc_free(options);
  if (s->status) return CURLE_FAILED_INIT;
  if (!s->codex && has_timeout) {
    if (duration>=(double)LONG_MAX) { s->status=PANGU_INVALID; return CURLE_FAILED_INIT; }
    if (curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,(long)duration)!=CURLE_OK) return CURLE_FAILED_INIT;
  }
  for (uint64_t attempt=0;; ++attempt) {
    s->defer_failure=!s->codex && attempt<retries;
    s->header_timeout=s->codex ? (uint64_t)duration : 0;
    s->header_start=uv_hrtime();
    s->http_status=0;
    s->error_body.len=0;
    if (s->error_body.data) s->error_body.data[0]=0;
    clear_headers(s);
    CURLcode rc=s->codex ? stream_perform(curl,s) : curl_easy_perform(curl);
    if (s->status || pangu_core_is_cancelled(s->owner) || attempt>=retries ||
        (s->http_status>=200 && s->http_status<300) || !retryable(s,rc)) return rc;
    uint64_t delay;
    if (!retry_delay(s,attempt,limit,&delay)) return rc;
    s->header_timeout=0;
    uint64_t start=uv_hrtime();
    for (;;) {
      if (progress(s,0,0,0,0)) return CURLE_ABORTED_BY_CALLBACK;
      uint64_t elapsed=(uv_hrtime()-start)/1000000;
      if (elapsed>=delay) break;
      uv_sleep(delay-elapsed>20 ? 20 : (unsigned)(delay-elapsed));
    }
  }
}
static pangu_status codex_header(struct curl_slist **headers,const char *prefix,pangu_slice value) {
  for (size_t i=0; i<value.len; ++i)
    if ((unsigned char)value.data[i]<32 || value.data[i]==127) return PANGU_INVALID;
  buffer line={0};
  struct curl_slist *next=NULL;
  if (pg_chat_append(&line,prefix,strlen(prefix)) && pg_chat_append(&line,value.data,value.len))
    next=curl_slist_append(*headers,line.data);
  free(line.data);
  if (!next) return PANGU_NOMEM;
  *headers=next;
  return PANGU_OK;
}
static pangu_status codex_headers(stream_state *s,struct curl_slist **headers,
                                   pangu_slice key,const char *data,size_t len) {
  pangu_slice id;
  yyjson_doc *claim=pg_codex_claim(key,&id);
  if (!claim) return PANGU_MODEL_ERROR;
  pangu_status st=codex_header(headers,"chatgpt-account-id: ",id);
  yyjson_doc_free(claim);
  if (!st) st=codex_header(headers,"originator: ",SL("pangu"));
  if (!st) st=codex_header(headers,"OpenAI-Beta: ",SL("responses=experimental"));
  if (!st) st=codex_header(headers,"Accept: ",SL("text/event-stream"));
  if (st) return st;
  yyjson_doc *wire=yyjson_read(data,len,0);
  if (!wire) return PANGU_INVALID;
  yyjson_val *root=yyjson_doc_get_root(wire);
  pangu_slice session=slice(yyjson_obj_get(root,"prompt_cache_key"));
  if (session.len) {
    st=codex_header(headers,"session-id: ",session);
    if (!st) st=codex_header(headers,"x-client-request-id: ",session);
  }
  pangu_slice tier=slice(yyjson_obj_get(root,"service_tier"));
  if (s->multiplier) *s->multiplier=is(tier,"flex") ? 0.5 : is(tier,"priority") ?
      (is(s->message.model,"gpt-5.5") ? 2.5 : 2.0) : 1.0;
  yyjson_doc_free(wire);
  return st;
}
pangu_status pg_chat_completions(const pg_deepseek_config *cfg, int deepseek,
                                   const pg_model_entry *entry, pangu_slice key, pangu_core *owner,
                                   const pangu_core *request,
                                   pangu_model_event_sink sink,
                                   void *sink_ctx, double *multiplier, int vertex_adc,const pg_provider_headers *defaults) {
  int bedrock=entry && is(entry->model.api,"bedrock-converse-stream");
  yyjson_val *env=bedrock && defaults ? defaults->env : NULL;
  const char *skip=bedrock ? pg_bedrock_env(env,"AWS_BEDROCK_SKIP_AUTH") : NULL;
  int dummy=skip && !strcmp(skip,"1");
  int sign=bedrock && (!key.len || dummy);
  pg_bedrock_role role={0};
  int header_only=!key.len && entry && is(entry->model.provider,"anthropic") &&
      is(entry->model.api,"anthropic-messages") &&
      pg_header_auth(defaults,pangu_core_active_options(owner))==1;
  if (!key.len && !sign && !header_only) return PANGU_MODEL_ERROR;
  if (sign || header_only) key=SL("");
  if (memchr(key.data, '\r', key.len) || memchr(key.data, '\n', key.len) ||
      memchr(key.data, 0, key.len))
    return PANGU_INVALID;
  char *data = NULL;
  size_t len = 0;
  int subscription = entry && is(entry->model.provider,"openai") &&
      is(cfg->endpoint,"https://api.openai.com/v1/responses") &&
      (key.len < 3 || memcmp(key.data,"sk-",3));
  pangu_core *projection=NULL;
  pangu_status status = entry && is(entry->model.api,"pi-messages") ? PANGU_OK :
      pg_chat_history(request,entry ? &entry->model : pangu_core_active_model(owner),entry && entry->images,&projection);
  if (!status) status=payload(owner,deepseek,subscription,entry,projection ? projection : request,env,&data,&len);
  pangu_core_destroy(projection);
  if (status)
    return status;
  stream_state s = {
      .owner = owner, .config = cfg, .sink = sink, .sink_ctx = sink_ctx};
  const pangu_model_config *m = pangu_core_active_model(owner);
  s.message =
      (pangu_message){.role = PANGU_ASSISTANT,
                      .stop_reason = PANGU_PENDING,
                      .model = m->id,
                      .provider = m->provider,
                      .api = m->api,
                      .thinking_level = pangu_core_active_thinking(owner)};
  s.bedrock=bedrock;
  s.grammar=pg_chat_capability(entry,"supportsOpenAIGrammarTools",0)>0;
  s.mistral = entry && is(entry->model.api,"mistral-conversations");
  s.gemini = entry && (is(entry->model.api,"google-generative-ai") || is(entry->model.api,"google-vertex"));
  int azure_responses = entry && is(entry->model.api,"azure-openai-responses");
  s.bedrock_env=env;
  s.codex = entry && is(entry->model.api,"openai-codex-responses");
  s.multiplier=multiplier;
  s.responses = s.codex || azure_responses || (entry && is(entry->model.api,"openai-responses"));
  s.anthropic = entry && is(entry->model.api,"anthropic-messages");
  if (entry) s.message.api = entry->model.api;
  CURL *curl = curl_easy_init();
  struct curl_slist *headers = NULL;
  buffer auth = {0}, url = {0};
  int gateway = entry && is(entry->model.provider,"cloudflare-ai-gateway");
  int copilot = entry && is(entry->model.provider,"github-copilot");
  int bearer=s.anthropic && defaults->bearer;
  int oauth=0;
  if (!copilot && !gateway && !bearer && s.anthropic && key.len>=10) {
    oauth=pg_find_bytes(key.data,key.len,"sk-ant-oat",10)!=SIZE_MAX;
  }
  const char *prefix = gateway ? "cf-aig-authorization: Bearer " :
                       azure_responses ? "api-key: " : s.gemini && !vertex_adc ? "x-goog-api-key: " : s.anthropic && !oauth && !bearer && !copilot ? "x-api-key: " : "Authorization: Bearer ";
  if (!curl || !pg_chat_append(&auth, prefix, strlen(prefix)) ||
      !pg_chat_append(&auth, key.data, key.len) ||
      !pg_chat_append(&url,
              cfg->endpoint.len ? cfg->endpoint.data
                                : "https://api.deepseek.com/chat/completions",
              cfg->endpoint.len
                  ? cfg->endpoint.len
                  : strlen("https://api.deepseek.com/chat/completions"))) {
    status = PANGU_NOMEM;
    goto cleanup;
  }
  struct curl_slist *next=NULL;
  int shared_headers=entry && !bedrock && !copilot && !s.codex && !is(entry->model.api,"pi-messages");
  if (shared_headers) {
    pangu_slice raw=pangu_core_active_options(owner);
    yyjson_doc *options=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
    if (raw.len && !options) { status=PANGU_INVALID; goto cleanup; }
    const char *auth_name=gateway ? "cf-aig-authorization" : azure_responses ? "api-key" :
        s.gemini && !vertex_adc ? "x-goog-api-key" : s.anthropic && !oauth && !bearer ? "x-api-key" : "authorization";
    status=pg_request_headers(&headers,defaults,yyjson_doc_get_root(options),0,header_only ? NULL : auth.data,
                              auth_name,m->provider,url.data,0);
    if (!status) status=pg_chat_identity(&headers,defaults,yyjson_doc_get_root(options),
                                          pangu_core_active_identity(owner),&entry->model,url.data);
    yyjson_doc_free(options);
    if (status) goto cleanup;
  } else {
    headers=curl_slist_append(NULL,"Content-Type: application/json");
    if (!headers) { status=PANGU_NOMEM; goto cleanup; }
    if (!sign) {
      next=curl_slist_append(headers,auth.data);
      if (!next) { status=PANGU_NOMEM; goto cleanup; }
      headers=next;
    }
  }
  if (s.codex) {
    status=codex_headers(&s,&headers,key,data,len);
    if (status) goto cleanup;
  }
  if (copilot && !pg_copilot_headers(&headers,request,s.anthropic)) {
    status=PANGU_NOMEM;
    goto cleanup;
  }
  if (s.mistral) {
    next = curl_slist_append(headers,"Accept: text/event-stream");
    if (!next) { status=PANGU_NOMEM; goto cleanup; }
    headers = next;
    yyjson_doc *wire = yyjson_read(data,len,0);
    if (!wire) { status=PANGU_INVALID; goto cleanup; }
    pangu_slice session = slice(yyjson_obj_get(yyjson_doc_get_root(wire),"prompt_cache_key"));
    if (session.len) {
      buffer affinity={0};
      if (!session.data || memchr(session.data,0,session.len) ||
          memchr(session.data,'\n',session.len) || memchr(session.data,'\r',session.len))
        status=PANGU_INVALID;
      else if (!pg_chat_append(&affinity,"x-affinity: ",12) ||
               !pg_chat_append(&affinity,session.data,session.len) ||
               !(next=curl_slist_append(headers,affinity.data))) status=PANGU_NOMEM;
      else headers=next;
      free(affinity.data);
    }
    yyjson_doc_free(wire);
    if (status) goto cleanup;
    s.header_timeout=cfg->timeout_ms>0 ? (uint64_t)cfg->timeout_ms : 120000;
    pangu_slice raw=pangu_core_active_options(owner);
    if (raw.len) {
      yyjson_doc *options=yyjson_read(raw.data,raw.len,0);
      if (!options) { status=PANGU_NOMEM; goto cleanup; }
      uint64_t timeout=yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(options),"timeoutMs"));
      if (timeout) s.header_timeout=timeout;
      yyjson_doc_free(options);
    }
  }
  if (s.anthropic) {
    if (oauth) {
      next = curl_slist_append(headers,"anthropic-beta: oauth-2025-04-20");
      if (!next) { status = PANGU_NOMEM; goto cleanup; }
      headers = next;
    }
    next = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    if (!next) { status = PANGU_NOMEM; goto cleanup; }
    headers = next;
  }
  if (entry && is(entry->model.api,"pi-messages")) {
    next=curl_slist_append(headers,"Accept: text/event-stream");
    if (!next) { status=PANGU_NOMEM; goto cleanup; }
    headers=next;
    status=pangu_proxy_create_events(owner,pg_pi_sink,&s,&s.pi);
    if (status) goto cleanup;
  } else if (bedrock) {
    status=pg_bedrock_headers(&headers,pangu_core_active_options(owner));
    if (status) goto cleanup;
    next=curl_slist_append(headers,"Accept: application/vnd.amazon.eventstream");
    if (!next) { status=PANGU_NOMEM; goto cleanup; }
    headers=next;
  } else {
    if (s.codex && defaults && defaults->ws) {
      int handled=0;
      status=pg_codex_ws(&s,defaults,url.data,headers,data,len,&handled);
      if (status) goto cleanup;
      if (handled) goto finish_stream;
    }
    pg_chat_emit(&s, PANGU_ASSISTANT_START, 0, (pangu_slice){0});
  }
  if (s.status) {
    status = s.status;
    goto cleanup;
  }
#define SET(k, v)                                                              \
  do {                                                                         \
    if (curl_easy_setopt(curl, k, v) != CURLE_OK) {                            \
      status = PANGU_MODEL_ERROR;                                              \
      goto cleanup;                                                            \
    }                                                                          \
  } while (0)
  SET(CURLOPT_URL, url.data);
  if (bedrock || s.codex) {
    buffer proxy={0};
    status=pg_proxy_url(url.data,defaults->env,&proxy);
    if (!status && (curl_easy_setopt(curl,CURLOPT_PROXY,proxy.len ? proxy.data : "") ||
                    curl_easy_setopt(curl,CURLOPT_NOPROXY,""))) status=PANGU_MODEL_ERROR;
    free(proxy.data);
    if (status) goto cleanup;
  }
  const char *force_http1=bedrock ? pg_bedrock_env(env,"AWS_BEDROCK_FORCE_HTTP1") : NULL;
  if (force_http1 && !strcmp(force_http1,"1")) SET(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
  if (sign) {
    const char *access=pg_bedrock_env(env,"AWS_ACCESS_KEY_ID"),*secret=pg_bedrock_env(env,"AWS_SECRET_ACCESS_KEY");
    const char *token=pg_bedrock_env(env,"AWS_SESSION_TOKEN");
    if (dummy) { access="dummy-access-key"; secret="dummy-secret-key"; token=NULL; }
    char region[64],algorithm[96];
    if (!pg_bedrock_region(region,cfg->endpoint,pangu_core_active_options(owner),entry->model.id,env)) {
      status=PANGU_MODEL_ERROR; goto cleanup;
    }
    if ((!access || !*access) && (!secret || !*secret)) {
      status=pg_bedrock_role_resolve(&role,&s,region,url.data,stream_perform);
      if (status) goto cleanup;
      access=role.access.data;
      secret=role.secret.data;
      token=role.token.data;
    }
    if (!access || !*access || !secret || !*secret || strpbrk(access,"\r\n")) {
      status=PANGU_MODEL_ERROR; goto cleanup;
    }
    snprintf(algorithm,sizeof(algorithm),"aws:amz:%s:bedrock",region);
    SET(CURLOPT_AWS_SIGV4,algorithm);
    SET(CURLOPT_USERNAME,access);
    SET(CURLOPT_PASSWORD,secret);
    if (token && *token) {
      if (strpbrk(token,"\r\n")) { status=PANGU_INVALID; goto cleanup; }
      auth.len=0;
      if (!pg_chat_append(&auth,"X-Amz-Security-Token: ",22) ||
          !pg_chat_append(&auth,token,strlen(token)) || !(next=curl_slist_append(headers,auth.data))) {
        status=PANGU_NOMEM; goto cleanup;
      }
      headers=next;
    }
  }
  if (s.mistral) SET(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
#ifdef PG_CODEX_ZSTD
  /* Compress once after payload observers and header derivation. Retries
   * reuse the same binary body, including any embedded NUL bytes. */
  if (s.codex) {
    size_t bound=ZSTD_compressBound(len);
    char *encoded=bound && !ZSTD_isError(bound) ? malloc(bound) : NULL;
    if (encoded) {
      size_t size=ZSTD_compress(encoded,bound,data,len,3);
      if (!ZSTD_isError(size)) {
        struct curl_slist *updated=curl_slist_append(headers,"Content-Encoding: zstd");
        if (!updated) { free(encoded); status=PANGU_NOMEM; goto cleanup; }
        headers=updated;
        free(data);
        data=encoded;
        len=size;
      } else free(encoded);
    }
  }
#endif
  SET(CURLOPT_HTTPHEADER, headers);
  SET(CURLOPT_POSTFIELDS, data);
  SET(CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)len);
  SET(CURLOPT_WRITEFUNCTION, body);
  SET(CURLOPT_WRITEDATA, &s);
  SET(CURLOPT_HEADERFUNCTION, header);
  SET(CURLOPT_HEADERDATA, &s);
  SET(CURLOPT_XFERINFOFUNCTION, progress);
  SET(CURLOPT_XFERINFODATA, &s);
  SET(CURLOPT_NOPROGRESS, 0L);
  SET(CURLOPT_NOSIGNAL, 1L);
  SET(CURLOPT_TIMEOUT_MS, (s.mistral || s.codex) ? 0L : cfg->timeout_ms ? cfg->timeout_ms : 120000L);
  SET(CURLOPT_CONNECTTIMEOUT_MS, 30000L);
  SET(CURLOPT_PROTOCOLS_STR, "http,https");
  SET(CURLOPT_FOLLOWLOCATION, 0L);
  SET(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
  if (!shared_headers) {
    const pangu_client_identity *identity = pangu_core_active_identity(owner);
    buffer ua = {0};
    pangu_slice user_agent =
        identity && identity->user_agent == PANGU_USER_AGENT_CUSTOM
            ? identity->custom_user_agent
            : SL("PanGu/0.1");
    if (!pg_chat_append(&ua, user_agent.data, user_agent.len)) {
      status = PANGU_NOMEM;
      goto cleanup;
    }
    CURLcode user_agent_status =
        curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.data);
    free(ua.data);
    if (user_agent_status != CURLE_OK) {
      status = PANGU_MODEL_ERROR;
      goto cleanup;
    }
  }
  if (!s.status) {
    s.header_start=uv_hrtime();
    CURLcode rc = (s.mistral || s.pi) ? stream_perform(curl,&s) :
                  provider_perform(curl,&s);
    if (s.defer_failure && s.http_status>=300 && !s.status && !pangu_core_is_cancelled(owner)) {
      pangu_provider_response final={(unsigned)s.http_status,s.headers,s.header_count};
      s.status=pangu_core_observe_response(owner,&final);
    }
    if (s.status)
      status = s.status;
    else if (pangu_core_is_cancelled(owner))
      status = PANGU_CANCELLED;
    else if (rc != CURLE_OK || s.http_status < 200 || s.http_status >= 300)
      status = PANGU_MODEL_ERROR;
  }
finish_stream:
  if (bedrock && s.line.len && !status) status=PANGU_MODEL_ERROR;
  if (!status && s.line.len)
    line(&s);
  if (!status && s.event.len)
    chunk(&s);
  if (s.status)
    status = s.status;
  if (s.pi && s.done) {
    if (!status && s.message.stop_reason==PANGU_ERROR) status=PANGU_MODEL_ERROR;
    if (!status && s.message.stop_reason==PANGU_ABORTED) status=PANGU_CANCELLED;
    goto cleanup;
  }
  if (!status && (!s.finished || s.message.stop_reason == PANGU_ERROR))
    status = PANGU_MODEL_ERROR;
  if (!status) {
    for (size_t i = 0; i < s.count && !s.status; i++) {
      block *b = &s.blocks[i];
      if (b->closed) continue;
      if (b->value.kind == PANGU_TOOL_CALL) {
        if (b->custom && (status=pg_grammar_custom_delta(&s,i,(pangu_slice){0},1))) break;
        yyjson_doc *args = yyjson_read(b->data.data, b->data.len, 0);
        if (!args || !b->id.len || !b->name.len) {
          yyjson_doc_free(args);
          status = PANGU_MODEL_ERROR;
          break;
        }
        yyjson_doc_free(args);
      }
      pg_chat_emit(&s,
           b->value.kind == PANGU_TEXT       ? PANGU_ASSISTANT_TEXT_END
           : b->value.kind == PANGU_THINKING ? PANGU_ASSISTANT_THINKING_END
                                             : PANGU_ASSISTANT_TOOL_END,
           i, (pangu_slice){0});
    }
    if (!status)
      status = pg_chat_emit(&s, PANGU_ASSISTANT_DONE, 0, (pangu_slice){0});
  }
cleanup:
  if (status && !s.status && !(s.pi && s.done)) {
    s.message.stop_reason =
        status == PANGU_CANCELLED ? PANGU_ABORTED : PANGU_ERROR;
    char diagnostic[192];
    /* Pi formatProviderError's provider/status prefix is consumed by overflow
     * recovery. HTTP 413 is unambiguous; never expose response body or keys. */
    int written = s.delay_seconds && !s.codex
        ? snprintf(diagnostic,sizeof(diagnostic),
                   "Server requested %.0fs retry delay (max: %.0fs). HTTP %ld",
                   s.delay_seconds,s.limit_seconds,s.http_status)
        : s.http_status == 413
        ? snprintf(diagnostic, sizeof(diagnostic),
                   "%s API error (413): request too large", deepseek ? "deepseek" : s.anthropic ? "anthropic" : "openai")
        : snprintf(diagnostic, sizeof(diagnostic),
                   "%s request failed (HTTP %ld)", deepseek ? "DeepSeek" : s.anthropic ? "Anthropic" : "Chat", s.http_status);
    s.message.error =
        status == PANGU_CANCELLED
            ? SL("Request aborted")
            : s.mistral && is((pangu_slice){s.raw_stop_reason.data,s.raw_stop_reason.len},"error")
            ? SL("Provider stopped with: error (server error)")
            : (pangu_slice){diagnostic, written > 0 && (size_t)written<sizeof(diagnostic) ? (size_t)written : 0};
    if (s.pi) {
      if (s.http_status==200 && !s.done && status==PANGU_MODEL_ERROR)
        s.message.error=SL("Stream ended without a terminal event");
      pangu_assistant_event e={.kind=PANGU_ASSISTANT_ERROR,.reason=s.message.stop_reason};
      if (s.http_status>=400) pg_pi_http_error(&s,key,&e);
      else s.sink(s.sink_ctx,&s.message,&e);
    } else if (bedrock && status==PANGU_MODEL_ERROR) {
      if (role.access.len) pg_bedrock_role_failure(&s,key,&role);
      else pg_bedrock_failure(&s,key);
    }
    else pg_chat_emit(&s, PANGU_ASSISTANT_ERROR, 0, (pangu_slice){0});
  }
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  pg_bedrock_role_clear(&role);
  if (auth.data) {
    volatile char *p = auth.data;
    for (size_t i = 0; i < auth.len; i++)
      p[i] = 0;
  }
  free(auth.data);
  free(url.data);
  free(data);
  for (size_t i = 0; i < s.count; i++) {
    free(s.blocks[i].data.data);
    free(s.blocks[i].id.data);
    free(s.blocks[i].name.data);
    free(s.blocks[i].signature.data);
    free(s.blocks[i].tool_namespace.data);
    free(s.blocks[i].opaque.data);
  }
  if (s.pi) pangu_proxy_destroy(s.pi);
  free(s.blocks);
  free(s.view);
  free(s.line.data);
  free(s.event.data);
  free(s.error_body.data);
  free(s.response_id.data);
  free(s.response_model.data);
  free(s.raw_stop_reason.data);
  clear_headers(&s);
  return status ? status : s.status;
}
static uv_once_t curl_once = UV_ONCE_INIT;
static CURLcode curl_init_status;
static void initialize_curl(void) {
  curl_init_status = curl_global_init(CURL_GLOBAL_DEFAULT);
}
pg_status pg_chat_init(void) {
  uv_once(&curl_once, initialize_curl);
  return curl_init_status == CURLE_OK ? PG_OK : PG_FAILED;
}
static pg_status install(pg_scope *s, const void *cfg, size_t size) {
  if (!cfg || size != sizeof(pg_deepseek_config))
    return PG_INVALID;
  const pg_deepseek_config *c = cfg;
  if ((!c->endpoint.data && c->endpoint.len) ||
      c->timeout_ms < 0)
    return PG_INVALID;
  if (c->endpoint.len && memchr(c->endpoint.data, 0, c->endpoint.len))
    return PG_INVALID;
  return pg_catalog_install(s,&(pg_catalog_config){0},c);
}
const pg_plugin pg_deepseek_plugin = {
    1,
    sizeof(pg_plugin),
    {"pangu.model.deepseek", sizeof("pangu.model.deepseek") - 1},
    NULL,
    0,
    install};
