/* Pi d5b3de22 mistral-conversations.ts, utils/hash.ts. Keep the mapping
 * local to a single transcript so calls and results share collision handling. */
#include "chat-internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "chat-hash.h"

typedef struct mapping {
  struct mapping *next;
  pangu_slice original;
  char id[10];
} mapping;

static int derive(char id[10], pangu_slice raw, size_t attempt) {
  uint32_t a = 0xdeadbeef, b = 0x41c6ce57;
  size_t count = 0;
  for (size_t i=0; i<raw.len; ++i) {
    unsigned char c = (unsigned char)raw.data[i];
    if ((c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9')) {
      if (count<9) id[count] = (char)c;
      count++;
      mix(&a,&b,c);
    }
  }
  if (count==9 && !attempt) { id[9]=0; return 1; }
  if (!count && !hash_units(&a,&b,raw)) return 0;
  if (attempt) {
    char suffix[32];
    int n = snprintf(suffix,sizeof(suffix),":%zu",attempt);
    if (n<1 || (size_t)n>=sizeof(suffix)) return 0;
    for (int i=0; i<n; ++i) mix(&a,&b,(unsigned)suffix[i]);
  }
  char hash[16];
  size_t n=finish_hash(hash,a,b);
  if (n>9) n=9;
  memcpy(id,hash,n);
  id[n]=0;
  return 1;
}
int pg_mistral_fallback_id(char id[10], size_t index) {
  char key[48];
  int n = snprintf(key,sizeof(key),"toolcall:%zu",index);
  return n>0 && (size_t)n<sizeof(key) && derive(id,(pangu_slice){key,(size_t)n},0);
}
static int put_id(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key,
                  mapping **head, pangu_slice raw) {
  mapping *m;
  for (m=*head; m; m=m->next)
    if (m->original.len==raw.len && (!raw.len || !memcmp(m->original.data,raw.data,raw.len)))
      return yyjson_mut_obj_add_strcpy(d,o,key,m->id);
  m = malloc(sizeof(*m));
  if (!m) return 0;
  for (size_t attempt=0;; ++attempt) {
    if (!derive(m->id,raw,attempt)) { free(m); return 0; }
    mapping *other = *head;
    while (other && strcmp(other->id,m->id)) other = other->next;
    if (!other) break;
  }
  m->original = raw;
  m->next = *head;
  *head = m;
  return yyjson_mut_obj_add_strcpy(d,o,key,m->id);
}
static int field(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, pangu_slice v) {
  return yyjson_mut_obj_add_strncpy(d,o,key,v.data ? v.data : "",v.len);
}
static int part(yyjson_mut_doc *d, yyjson_mut_val *parts, pangu_slice value) {
  yyjson_mut_val *p = yyjson_mut_arr_add_obj(d,parts);
  return p && yyjson_mut_obj_add_str(d,p,"type","text") && field(d,p,"text",value);
}
static int append(buffer *b, const char *s) { return pg_chat_append(b,s,strlen(s)); }
static pangu_slice trim(pangu_slice v) {
  while (v.len && strchr(" \r\n\t",v.data[0])) { v.data++; v.len--; }
  while (v.len && strchr(" \r\n\t",v.data[v.len-1])) v.len--;
  return v;
}
static int tool_output(yyjson_mut_doc *d, yyjson_mut_val *parts, const pangu_message *m, int images) {
  int has_image=0, ok=1;
  buffer out={0}, joined={0};
  for (size_t i=0; ok && i<m->content_count; ++i) {
    const pangu_content *b = &m->content[i];
    if (b->kind==PANGU_IMAGE) has_image=1;
    if (b->kind==PANGU_TEXT)
      ok = (!joined.len || append(&joined,"\n")) && pg_chat_append(&joined,b->data.data,b->data.len);
  }
  pangu_slice text = trim((pangu_slice){joined.data,joined.len});
  if (m->is_error) ok = ok && append(&out,"[tool error] ");
  if (text.len) ok = ok && pg_chat_append(&out,text.data,text.len) &&
      (!has_image || images || append(&out,"\n[tool image omitted: model does not support images]"));
  else ok = ok && append(&out,!has_image ? "(no tool output)" : images ?
                         "(see attached image)" : "(image omitted: model does not support images)");
  ok = ok && part(d,parts,(pangu_slice){out.data,out.len});
  free(out.data);
  free(joined.data);
  return ok;
}
static int message(yyjson_mut_doc *d, yyjson_mut_val *messages, mapping **ids,
                   const pangu_message *m, int images) {
  if (m->role==PANGU_CUSTOM) return 1;
  int assistant=m->role==PANGU_ASSISTANT, tool=m->role==PANGU_TOOL_RESULT;
  yyjson_mut_val *o=yyjson_mut_obj(d), *parts=yyjson_mut_arr(d), *calls=yyjson_mut_arr(d);
  const char *role=assistant ? "assistant" : tool ? "tool" : m->role==PANGU_SYSTEM ? "system" : "user";
  if (!o || !parts || !calls || !yyjson_mut_obj_add_str(d,o,"role",role)) return 0;
  if (assistant && !yyjson_mut_obj_add_bool(d,o,"prefix",false)) return 0;
  if (tool && (!put_id(d,o,"tool_call_id",ids,m->tool_call_id) ||
      !field(d,o,"name",m->tool_name) || !tool_output(d,parts,m,images))) return 0;
  int omitted=0;
  for (size_t i=0; i<m->content_count; ++i) {
    const pangu_content *b = &m->content[i];
    if (b->kind==PANGU_IMAGE) {
      if (!images) { omitted=1; continue; }
      yyjson_mut_val *p=yyjson_mut_arr_add_obj(d,parts);
      if (!p || !pg_chat_image(d,p,b,1)) return 0;
    } else if (tool || b->redacted) continue;
    else if (b->kind==PANGU_TOOL_CALL) {
      yyjson_mut_val *call=yyjson_mut_arr_add_obj(d,calls);
      yyjson_mut_val *fn=yyjson_mut_obj_add_obj(d,call,"function");
      if (!fn || !put_id(d,call,"id",ids,b->id) || !yyjson_mut_obj_add_str(d,call,"type","function") ||
          !yyjson_mut_obj_add_uint(d,call,"index",0) || !field(d,fn,"name",b->name) ||
          !field(d,fn,"arguments",b->data)) return 0;
    } else if (b->kind==PANGU_THINKING && trim(b->data).len) {
      yyjson_mut_val *p=yyjson_mut_arr_add_obj(d,parts);
      if (!p || !yyjson_mut_obj_add_str(d,p,"type","thinking") ||
          !part(d,yyjson_mut_obj_add_arr(d,p,"thinking"),b->data)) return 0;
    } else if (b->kind==PANGU_TEXT && (!assistant || trim(b->data).len) &&
               !part(d,parts,b->data)) return 0;
  }
  if (yyjson_mut_arr_size(calls) && !yyjson_mut_obj_add_val(d,o,"tool_calls",calls)) return 0;
  if (yyjson_mut_arr_size(parts)) {
    if (m->role==PANGU_SYSTEM) {
      buffer text={0};
      int ok=1;
      for (size_t i=0; ok && i<m->content_count; ++i)
        ok=pg_chat_append(&text,m->content[i].data.data,m->content[i].data.len);
      ok=ok && (!text.len || field(d,o,"content",(pangu_slice){text.data,text.len}));
      free(text.data);
      if (!ok || !text.len) return ok;
    } else if (!yyjson_mut_obj_add_val(d,o,"content",parts)) return 0;
  } else if (omitted) {
    if (!yyjson_mut_obj_add_str(d,o,"content","(image omitted: model does not support images)")) return 0;
  } else if (!yyjson_mut_arr_size(calls)) return 1;
  return yyjson_mut_arr_append(messages,o);
}

static int options(yyjson_mut_doc *d, yyjson_mut_val *root, pangu_core *owner,
                   const pg_model_entry *entry) {
  pangu_slice raw=pangu_core_active_options(owner), meta=entry->model.metadata_json;
  yyjson_doc *doc=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_doc *model=yyjson_read(meta.data,meta.len,0);
  yyjson_val *opts=yyjson_doc_get_root(doc);
  int ok=model && (!raw.len || yyjson_is_obj(opts));
  static const char *const keys[][2] = {
    {"temperature","temperature"},{"maxTokens","max_tokens"},{"topP","top_p"},
    {"toolChoice","tool_choice"},{"parallelToolCalls","parallel_tool_calls"},
    {"safePrompt","safe_prompt"},{"randomSeed","random_seed"},{"responseFormat","response_format"},
    {"presencePenalty","presence_penalty"},{"frequencyPenalty","frequency_penalty"},
    {"reasoningEffort","reasoning_effort"},{"promptMode","prompt_mode"}};
  for (size_t i=0; ok && i<sizeof(keys)/sizeof(*keys); ++i) {
    yyjson_val *v=yyjson_obj_get(opts,keys[i][0]);
    if (!v) v=yyjson_obj_get(opts,keys[i][1]);
    if (v) ok=yyjson_mut_obj_add_val(d,root,keys[i][1],yyjson_val_mut_copy(d,v));
  }
  yyjson_mut_val *format=yyjson_mut_obj_get(root,"response_format");
  if (yyjson_mut_obj_get(format,"jsonSchema"))
    ok=ok && yyjson_mut_obj_rename_key(d,format,"jsonSchema","json_schema");
  yyjson_mut_val *schema=yyjson_mut_obj_get(format,"json_schema");
  if (yyjson_mut_obj_get(schema,"schemaDefinition"))
    ok=ok && yyjson_mut_obj_rename_key(d,schema,"schemaDefinition","schema");
  yyjson_val *session=yyjson_obj_get(opts,"sessionId");
  if (yyjson_is_str(session) && yyjson_get_len(session) &&
      !yyjson_equals_str(yyjson_obj_get(opts,"cacheRetention"),"none"))
    ok=ok && yyjson_mut_obj_add_val(d,root,"prompt_cache_key",yyjson_val_mut_copy(d,session));
  if (entry->reasoning && !yyjson_mut_obj_get(root,"reasoning_effort") &&
      !yyjson_mut_obj_get(root,"prompt_mode")) {
    yyjson_val *map=yyjson_obj_get(yyjson_doc_get_root(model),"thinkingLevelMap");
    int level=(int)pangu_core_active_thinking(owner);
    if (yyjson_is_obj(map)) {
      static const char *const names[]={"off","minimal","low","medium","high","xhigh","max"};
      yyjson_val *effort=NULL;
      if (level<0 || level>6) level=0;
      for (int i=level; i<=6 && !yyjson_is_str(effort); ++i)
        effort=yyjson_obj_get(map,names[i]);
      for (int i=level-1; i>=0 && !yyjson_is_str(effort); --i)
        effort=yyjson_obj_get(map,names[i]);
      if (yyjson_is_str(effort))
        ok=ok && yyjson_mut_obj_add_val(d,root,"reasoning_effort",yyjson_val_mut_copy(d,effort));
    } else if (level) ok=ok && yyjson_mut_obj_add_str(d,root,"prompt_mode","reasoning");
  }
  yyjson_doc_free(doc);
  yyjson_doc_free(model);
  return ok;
}
int pg_mistral_payload(yyjson_mut_doc *d, yyjson_mut_val *messages, pangu_core *owner,
                       const pangu_core *request, const pg_model_entry *entry) {
  mapping *ids=NULL;
  int ok=1;
  for (size_t i=0; ok && i<pangu_core_message_count(request); ++i)
    ok=message(d,messages,&ids,pangu_core_message_at(request,i),entry->images);
  while (ids) {
    mapping *next=ids->next;
    free(ids);
    ids=next;
  }
  return ok && options(d,yyjson_mut_doc_get_root(d),owner,entry);
}
uint64_t pg_mistral_cached(yyjson_val *usage, uint64_t prompt) {
  const char *keys[]={"promptTokensDetails","prompt_tokens_details","promptTokenDetails","prompt_token_details"};
  yyjson_val *value=NULL;
  for (size_t i=0; i<4 && (!value || yyjson_is_null(value)); ++i)
    value=yyjson_obj_get(yyjson_obj_get(usage,keys[i]),i%2 ? "cached_tokens" : "cachedTokens");
  if (!value || yyjson_is_null(value)) value=yyjson_obj_get(usage,"numCachedTokens");
  if (!value || yyjson_is_null(value)) value=yyjson_obj_get(usage,"num_cached_tokens");
  uint64_t cached=yyjson_is_uint(value) ? yyjson_get_uint(value) : 0;
  return cached>prompt ? prompt : cached;
}
