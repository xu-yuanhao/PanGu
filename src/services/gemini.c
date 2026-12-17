/* Pi d5b3de22 google-shared.ts convertMessages/convertTools and
 * google-generative-ai.ts buildParams. Use REST Content objects directly. */
#include "chat-internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

static int same(pangu_slice a, pangu_slice b) {
  return a.len == b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static int field(yyjson_mut_doc *d, yyjson_mut_val *o, const char *name, pangu_slice s) {
  return yyjson_mut_obj_add_strncpy(d,o,name,s.data ? s.data : "",s.len);
}
/* Only descend through schema keywords. Property names and literal defaults
 * can themselves contain "const", and must remain unchanged. */
static int rewrite(yyjson_mut_doc *d, yyjson_mut_val *v, int names, unsigned depth) {
  if (depth > 128) return 0;
  size_t i,n;
  yyjson_mut_val *key, *item;
  if (yyjson_mut_is_arr(v)) {
    yyjson_mut_arr_foreach(v,i,n,item)
      if (!rewrite(d,item,0,depth+1)) return 0;
  }
  if (!yyjson_mut_is_obj(v)) return 1;
  static const char *const maps[] = {"properties","patternProperties","$defs","definitions",
                                     "dependentSchemas","dependencies"};
  static const char *const children[] = {"additionalProperties","unevaluatedProperties","propertyNames",
      "items","prefixItems","additionalItems","unevaluatedItems","contains","allOf","anyOf",
      "oneOf","not","if","then","else","contentSchema"};
  yyjson_mut_obj_foreach(v,i,n,key,item) {
    int map = 0, descend = names;
    if (!names) {
      for (size_t j=0; j<sizeof(maps)/sizeof(*maps); ++j)
        if (yyjson_mut_equals_str(key,maps[j])) map = 1;
      for (size_t j=0; j<sizeof(children)/sizeof(*children); ++j)
        if (yyjson_mut_equals_str(key,children[j])) descend = 1;
    }
    if ((map || descend) && !rewrite(d,item,map,depth+1)) return 0;
  }
  yyjson_mut_val *c = yyjson_mut_obj_get(v,"const");
  if (!names && !yyjson_mut_obj_get(v,"enum") && (yyjson_mut_is_num(c) || yyjson_mut_is_str(c))) {
    yyjson_mut_val *values = yyjson_mut_obj_add_arr(d,v,"enum");
    if (!values || !yyjson_mut_arr_append(values,yyjson_mut_obj_remove_key(v,"const"))) return 0;
  }
  return 1;
}
static int object(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, pangu_slice raw) {
  yyjson_doc *doc = yyjson_read(raw.data,raw.len,0);
  yyjson_val *v = yyjson_doc_get_root(doc);
  yyjson_mut_val *value = yyjson_is_obj(v) ? yyjson_val_mut_copy(d,v) : NULL;
  int ok = value && (strcmp(key,"parametersJsonSchema") || rewrite(d,value,0,0)) &&
           yyjson_mut_obj_add_val(d,o,key,value);
  yyjson_doc_free(doc);
  return ok;
}
static int image(yyjson_mut_doc *d, yyjson_mut_val *parts, const pangu_content *b) {
  yyjson_mut_val *part = yyjson_mut_arr_add_obj(d,parts);
  yyjson_mut_val *src = yyjson_mut_obj_add_obj(d,part,"inlineData");
  return src && b->data.len && b->mime_type.len > 6 && !memcmp(b->mime_type.data,"image/",6) &&
      field(d,src,"mimeType",b->mime_type) && field(d,src,"data",b->data);
}
static int result(yyjson_mut_doc *d, yyjson_mut_val *parts, const pangu_message *m,
                  int ids, int images) {
  yyjson_mut_val *part = yyjson_mut_arr_add_obj(d,parts);
  yyjson_mut_val *fn = yyjson_mut_obj_add_obj(d,part,"functionResponse");
  yyjson_mut_val *response = yyjson_mut_obj_add_obj(d,fn,"response"), *files = NULL;
  if (!response || !field(d,fn,"name",m->tool_name) ||
      (ids && !field(d,fn,"id",m->tool_call_id))) return 0;
  buffer text = {0};
  int ok = 1;
  for (size_t i=0; ok && i<m->content_count; ++i) {
    const pangu_content *b = &m->content[i];
    if (b->kind == PANGU_IMAGE) {
      if (!files) files = ids ? yyjson_mut_obj_add_arr(d,fn,"parts") : parts;
      ok = images && files && image(d,files,b);
    } else if (b->kind == PANGU_TEXT)
      ok = (!text.len || pg_chat_append(&text,"\n",1)) &&
           pg_chat_append(&text,b->data.data,b->data.len);
  }
  if (files && !text.len) ok = ok && pg_chat_append(&text,"(see attached image)",20);
  ok = ok && field(d,response,m->is_error ? "error" : "output",(pangu_slice){text.data,text.len});
  free(text.data);
  return ok;
}
static int options(yyjson_mut_doc *d, yyjson_mut_val *root, pangu_core *owner,
                   const pg_model_entry *entry, int modern) {
  pangu_slice raw = pangu_core_active_options(owner);
  yyjson_doc *doc = raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *opts = yyjson_doc_get_root(doc);
  yyjson_mut_val *cfg = yyjson_mut_obj_add_obj(d,root,"generationConfig");
  int ok = cfg && (!raw.len || yyjson_is_obj(opts));
  const char *keys[] = {"temperature","topP","topK","maxTokens","seed","responseMimeType","responseJsonSchema"};
  for (size_t i=0; ok && i<sizeof(keys)/sizeof(*keys); ++i) {
    yyjson_val *v = yyjson_obj_get(opts,keys[i]);
    if (!v && i==3) v = yyjson_obj_get(opts,"max_tokens");
    if (v) ok = yyjson_mut_obj_add_val(d,cfg,i==3 ? "maxOutputTokens" : keys[i],yyjson_val_mut_copy(d,v));
  }
  if (entry->reasoning && ok) {
    pangu_thinking_level level = pangu_core_active_thinking(owner);
    yyjson_mut_val *t = yyjson_mut_obj_add_obj(d,cfg,"thinkingConfig");
    ok = t && yyjson_mut_obj_add_bool(d,t,"includeThoughts",level != PANGU_THINKING_OFF);
    if (modern) {
      int pro = strstr(entry->model.id.data,"-pro") != NULL;
      const char *name = level >= PANGU_THINKING_HIGH ? "HIGH" :
          level == PANGU_THINKING_MEDIUM && !pro ? "MEDIUM" :
          level >= PANGU_THINKING_LOW || pro ? "LOW" : "MINIMAL";
      ok = ok && yyjson_mut_obj_add_str(d,t,"thinkingLevel",name);
    } else {
      yyjson_val *budget = yyjson_obj_get(opts,"thinkingBudgetTokens");
      const char *id = entry->model.id.data;
      int pro = strstr(id,"2.5-pro") != NULL;
      int flash = strstr(id,"2.5-flash") != NULL;
      int64_t n = !level ? (pro ? 128 : 0) : budget ? yyjson_get_sint(budget) :
          !flash && !pro ? -1 : level >= PANGU_THINKING_HIGH ? (pro ? 32768 : 24576) :
          level == PANGU_THINKING_MEDIUM ? 8192 : level == PANGU_THINKING_LOW ? 2048 :
          strstr(id,"2.5-flash-lite") ? 512 : 128;
      ok = ok && yyjson_mut_obj_add_sint(d,t,"thinkingBudget",n);
    }
  }
  yyjson_doc_free(doc);
  return ok;
}
int pg_gemini_payload(yyjson_mut_doc *d, yyjson_mut_val *messages, pangu_core *owner,
                      const pangu_core *request, const pg_model_entry *entry) {
  yyjson_mut_val *root = yyjson_mut_doc_get_root(d), *results = NULL;
  const char *id = entry->model.id.data;
  int modern = !strncmp(id,"gemini-",7) && strtoul(id+7,NULL,10)>=3;
  int ids = modern || !strncmp(id,"claude-",7) || !strncmp(id,"gpt-oss-",8);
  for (size_t i=0; i<pangu_core_message_count(request); ++i) {
    const pangu_message *m = pangu_core_message_at(request,i);
    if (m->role == PANGU_CUSTOM) continue;
    if (m->role == PANGU_TOOL_RESULT && results) {
      if (!result(d,results,m,ids,entry->images)) return 0;
      continue;
    }
    results = NULL;
    yyjson_mut_val *o = yyjson_mut_obj(d), *parts = yyjson_mut_obj_add_arr(d,o,"parts");
    if (!parts) return 0;
    if (m->role == PANGU_TOOL_RESULT) {
      results = parts;
      if (!result(d,parts,m,ids,entry->images)) return 0;
    }
    int replay = same(m->provider,entry->model.provider) && same(m->model,entry->model.id)
                 && same(m->api,entry->model.api);
    for (size_t j=0; !results && j<m->content_count; ++j) {
      const pangu_content *b = &m->content[j];
      if (b->redacted || (!b->data.len && !(replay && b->signature.len))) continue;
      if (b->kind == PANGU_IMAGE) {
        if (!entry->images || !image(d,parts,b)) return 0;
        continue;
      }
      yyjson_mut_val *p = yyjson_mut_arr_add_obj(d,parts);
      if (!p || (replay && b->signature.len && !field(d,p,"thoughtSignature",b->signature))) return 0;
      if (b->kind == PANGU_TOOL_CALL) {
        yyjson_mut_val *fn = yyjson_mut_obj_add_obj(d,p,"functionCall");
        if (!fn || !field(d,fn,"name",b->name) || (ids && !field(d,fn,"id",b->id)) ||
            !object(d,fn,"args",b->data)) return 0;
      } else if (!field(d,p,"text",b->data) || (replay && b->kind == PANGU_THINKING &&
                 !yyjson_mut_obj_add_bool(d,p,"thought",true))) return 0;
    }
    if (!yyjson_mut_arr_size(parts)) continue;
    if (!i && m->role == PANGU_SYSTEM) {
      if (!yyjson_mut_obj_add_val(d,root,"systemInstruction",o)) return 0;
    } else if (!yyjson_mut_obj_add_str(d,o,"role",m->role == PANGU_ASSISTANT ? "model" : "user") ||
               !yyjson_mut_arr_append(messages,o)) return 0;
  }
  size_t n = pangu_core_active_tool_count(owner);
  if (n) {
    yyjson_mut_val *tools = yyjson_mut_obj_add_arr(d,root,"tools");
    yyjson_mut_val *group = yyjson_mut_arr_add_obj(d,tools);
    yyjson_mut_val *items = yyjson_mut_obj_add_arr(d,group,"functionDeclarations");
    int validated=0;
    if (!items) return 0;
    for (size_t i=0; i<n; ++i) {
      const pangu_tool *t = pangu_core_active_tool_at(owner,i);
      yyjson_mut_val *fn = yyjson_mut_arr_add_obj(d,items);
      if (!t || !fn || !field(d,fn,"name",t->name) || !field(d,fn,"description",t->description) ||
          !object(d,fn,"parametersJsonSchema",t->schema_json)) return 0;
      yyjson_mut_val *params=yyjson_mut_obj_remove_key(fn,"parametersJsonSchema");
      int strict=0;
      if (!pg_sample_schema(d,&params,t,modern,0,&strict) ||
          !yyjson_mut_obj_add_val(d,fn,"parametersJsonSchema",params)) return 0;
      validated|=strict;
    }
    if (validated) {
      pangu_slice raw=pangu_core_active_options(owner);
      yyjson_doc *opts=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
      if (raw.len && !opts) return 0;
      yyjson_val *choice=yyjson_obj_get(yyjson_doc_get_root(opts),"toolChoice");
      const char *mode=yyjson_equals_str(choice,"none") ? "NONE" :
                       yyjson_equals_str(choice,"any") ? "ANY" : "VALIDATED";
      yyjson_doc_free(opts);
      yyjson_mut_val *config=yyjson_mut_obj_add_obj(d,root,"toolConfig");
      if (!config || !yyjson_mut_obj_add_str(d,yyjson_mut_obj_add_obj(d,config,"functionCallingConfig"),"mode",mode)) return 0;
    }
  }
  int discrete = modern || !strcmp(id,"gemini-flash-latest") ||
      !strcmp(id,"gemini-flash-lite-latest") || strstr(id,"gemma-4") || strstr(id,"gemma4");
  return options(d,root,owner,entry,discrete);
}

static int copy(buffer *out, yyjson_val *v) {
  return !yyjson_is_str(v) || !yyjson_get_len(v) ||
         pg_chat_append(out,yyjson_get_str(v),yyjson_get_len(v));
}
static pangu_status close_last(stream_state *s) {
  if (!s->count) return PANGU_OK;
  block *b = &s->blocks[s->count-1];
  if (b->closed) return PANGU_OK;
  b->closed = 1;
  return pg_chat_emit(s,b->value.kind == PANGU_TOOL_CALL ? PANGU_ASSISTANT_TOOL_END :
      b->value.kind == PANGU_TEXT ? PANGU_ASSISTANT_TEXT_END : PANGU_ASSISTANT_THINKING_END,
      s->count-1,(pangu_slice){0});
}
static pangu_status part(stream_state *s, yyjson_val *p) {
  yyjson_val *fn = yyjson_obj_get(p,"functionCall"), *text = yyjson_obj_get(p,"text");
  yyjson_val *sig = yyjson_obj_get(p,"thoughtSignature");
  block *b = s->count ? &s->blocks[s->count-1] : NULL;
  if (!fn && !text && sig && b && !b->closed) {
    b->signature.len = 0;
    return copy(&b->signature,sig) ? PANGU_OK : PANGU_NOMEM;
  }
  if (!fn && !yyjson_is_str(text)) return PANGU_MODEL_ERROR;
  pangu_content_kind k = fn ? PANGU_TOOL_CALL :
      yyjson_get_bool(yyjson_obj_get(p,"thought")) ? PANGU_THINKING : PANGU_TEXT;
  int fresh = !b || b->closed || b->value.kind != k || fn;
  if (fresh) {
    if (close_last(s)) return s->status;
    b = pg_chat_new_block(s,k,s->count);
    if (!b) return s->status;
  }
  if (yyjson_is_str(sig) && yyjson_get_len(sig)) {
    b->signature.len = 0;
    if (!copy(&b->signature,sig)) return PANGU_NOMEM;
  }
  if (fn) {
    yyjson_val *name = yyjson_obj_get(fn,"name"), *id = yyjson_obj_get(fn,"id");
    yyjson_val *args = yyjson_obj_get(fn,"args");
    if (!yyjson_is_str(name) || !yyjson_get_len(name) || (args && !yyjson_is_obj(args)))
      return PANGU_MODEL_ERROR;
    if (!copy(&b->name,name)) return PANGU_NOMEM;
    if (yyjson_is_str(id) && yyjson_get_len(id)) {
      for (size_t i=0; i+1<s->count; ++i) {
        buffer prev = s->blocks[i].id;
        if (prev.len == yyjson_get_len(id) && !memcmp(prev.data,yyjson_get_str(id),prev.len)) {
          id = NULL;
          break;
        }
      }
    }
    if (yyjson_is_str(id) && yyjson_get_len(id)) {
      if (!copy(&b->id,id)) return PANGU_NOMEM;
    } else {
      char generated[64];
      int n = snprintf(generated,sizeof(generated),"call_%llu_%zu",
                       (unsigned long long)uv_hrtime(),s->count);
      if (n<1 || (size_t)n>=sizeof(generated) || !pg_chat_append(&b->id,generated,(size_t)n))
        return PANGU_NOMEM;
    }
    if (pg_chat_emit(s,PANGU_ASSISTANT_TOOL_START,s->count-1,(pangu_slice){0})) return s->status;
    size_t len = 0;
    char *json = args ? yyjson_val_write(args,0,&len) : NULL;
    int ok = args ? json && pg_chat_append(&b->data,json,len) : pg_chat_append(&b->data,"{}",2);
    free(json);
    if (!ok) return PANGU_NOMEM;
    if (pg_chat_emit(s,PANGU_ASSISTANT_TOOL_DELTA,s->count-1,(pangu_slice){b->data.data,b->data.len}))
      return s->status;
    return close_last(s);
  }
  if (fresh && pg_chat_emit(s,k == PANGU_TEXT ? PANGU_ASSISTANT_TEXT_START :
      PANGU_ASSISTANT_THINKING_START,s->count-1,(pangu_slice){0})) return s->status;
  if (!copy(&b->data,text)) return PANGU_NOMEM;
  return pg_chat_emit(s,k == PANGU_TEXT ? PANGU_ASSISTANT_TEXT_DELTA :
      PANGU_ASSISTANT_THINKING_DELTA,s->count-1,(pangu_slice){yyjson_get_str(text),yyjson_get_len(text)});
}
pangu_status pg_gemini_chunk(stream_state *s, yyjson_val *r) {
  if ((!s->response_id.len && !copy(&s->response_id,yyjson_obj_get(r,"responseId"))) ||
      (!s->response_model.len && !copy(&s->response_model,yyjson_obj_get(r,"modelVersion"))))
    return PANGU_NOMEM;
  yyjson_val *v = yyjson_obj_get(r,"usageMetadata");
  if (v) {
    pangu_usage *u = &s->message.usage;
    uint64_t prompt = yyjson_get_uint(yyjson_obj_get(v,"promptTokenCount"));
    u->cache_read = yyjson_get_uint(yyjson_obj_get(v,"cachedContentTokenCount"));
    u->input = prompt > u->cache_read ? prompt-u->cache_read : 0;
    u->output = yyjson_get_uint(yyjson_obj_get(v,"candidatesTokenCount"));
    u->reasoning = yyjson_get_uint(yyjson_obj_get(v,"thoughtsTokenCount"));
    if (u->output > UINT64_MAX-u->reasoning) return PANGU_MODEL_ERROR;
    u->output += u->reasoning;
    u->has_reasoning = 1;
    u->total = yyjson_get_uint(yyjson_obj_get(v,"totalTokenCount"));
    u->has_total_from_provider = u->total_from_provider = yyjson_is_uint(yyjson_obj_get(v,"totalTokenCount"));
  }
  yyjson_val *c = yyjson_arr_get_first(yyjson_obj_get(r,"candidates"));
  if (!c) return yyjson_obj_get(yyjson_obj_get(r,"promptFeedback"),"blockReason") ?
      PANGU_MODEL_ERROR : PANGU_OK;
  if (s->finished) return PANGU_MODEL_ERROR;
  yyjson_val *parts = yyjson_obj_get(yyjson_obj_get(c,"content"),"parts"), *p;
  size_t i,n;
  yyjson_arr_foreach(parts,i,n,p) {
    pangu_status status = part(s,p);
    if (status) return status;
  }
  yyjson_val *reason = yyjson_obj_get(c,"finishReason");
  if (reason) {
    if (!copy(&s->raw_stop_reason,reason)) return PANGU_NOMEM;
    if (close_last(s)) return s->status;
    s->finished = 1;
    s->message.stop_reason = yyjson_equals_str(reason,"STOP") ? PANGU_STOP :
        yyjson_equals_str(reason,"MAX_TOKENS") ? PANGU_LENGTH : PANGU_ERROR;
    if (s->message.stop_reason == PANGU_STOP)
      for (size_t j=0; j<s->count; ++j)
        if (s->blocks[j].value.kind == PANGU_TOOL_CALL) s->message.stop_reason = PANGU_TOOL_USE;
  }
  return PANGU_OK;
}
