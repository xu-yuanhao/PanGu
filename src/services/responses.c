/* Pi d5b3de22 api/openai-responses.ts and openai-responses-shared.ts.
 * The index on the wire identifies a slot, not its position in the transcript. */
#include "chat-internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>

size_t pg_prompt_key_len(const char *key, size_t len) {
  if (len <= 64) return len;
  /* A complete ASCII prefix is already 64 scalars. memcpy permits unaligned keys. */
  size_t n = 0;
  while (n < 64) {
    uint64_t word;
    memcpy(&word,key+n,sizeof word);
    if (word & UINT64_C(0x8080808080808080)) break;
    n += sizeof word;
  }
  for (size_t count = n; count < 64 && n < len; ++count)
    n += (size_t)utf8proc_utf8class[(unsigned char)key[n]];
  return n;
}
#define SL(s) ((pangu_slice){s,sizeof(s)-1})

static int same(pangu_slice a, pangu_slice b) {
  return a.len == b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}
static int field(yyjson_mut_doc *d, yyjson_mut_val *o, const char *name, pangu_slice s) {
  return yyjson_mut_obj_add_strncpy(d,o,name,s.data ? s.data : "",s.len);
}
static pangu_slice get(yyjson_val *o, const char *key) {
  yyjson_val *v = yyjson_obj_get(o,key);
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)} : (pangu_slice){0};
}
static int identifier(yyjson_mut_doc *d, yyjson_mut_val *o, pangu_slice id, int replay) {
  if (!id.len) return 0;
  const char *sep = memchr(id.data,'|',id.len);
  if (sep) {
    size_t n = (size_t)(sep - id.data);
    pangu_slice item = {sep+1,id.len-n-1};
    if (((replay==1 && item.len>=3 && !memcmp(item.data,"fc_",3)) ||
         (replay==2 && item.len>=4 && !memcmp(item.data,"ctc_",4))) && !field(d,o,"id",item)) return 0;
    id.len = n;
  }
  return id.len && field(d,o,"call_id",id);
}
static int assistant(yyjson_mut_doc *d, yyjson_mut_val *input, const pangu_content *b,
                     int replay, size_t turn, size_t part,pangu_core *owner,int grammar) {
  if (b->kind == PANGU_THINKING) {
    if (!replay || !b->signature.len) return 1;
    yyjson_doc *doc = yyjson_read(b->signature.data,b->signature.len,0);
    yyjson_val *v = yyjson_doc_get_root(doc);
    int ok = yyjson_equals_str(yyjson_obj_get(v,"type"),"reasoning") &&
             yyjson_mut_arr_append(input,yyjson_val_mut_copy(d,v));
    yyjson_doc_free(doc);
    return ok;
  }
  yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,input);
  if (!o) return 0;
  if (b->kind == PANGU_TOOL_CALL) {
    const pangu_tool *custom=pg_grammar_custom_tool(owner,grammar,b->name);
    return yyjson_mut_obj_add_str(d,o,"type",custom ? "custom_tool_call" : "function_call") &&
           identifier(d,o,b->id,replay ? (custom ? 2 : 1) : 0) && field(d,o,"name",b->name) &&
           (custom ? pg_grammar_replay_input(d,o,custom,b->data) : field(d,o,"arguments",b->data)) &&
           (!replay || !b->tool_namespace.len || field(d,o,"namespace",b->tool_namespace));
  }
  if (b->kind != PANGU_TEXT) return 0;
  yyjson_mut_val *parts = yyjson_mut_obj_add_arr(d,o,"content");
  yyjson_mut_val *text = yyjson_mut_arr_add_obj(d,parts);
  if (!text || !yyjson_mut_obj_add_str(d,o,"type","message") ||
      !yyjson_mut_obj_add_str(d,o,"role","assistant") ||
      !yyjson_mut_obj_add_str(d,o,"status","completed") ||
      !yyjson_mut_obj_add_str(d,text,"type","output_text") ||
      !field(d,text,"text",b->data) || !yyjson_mut_obj_add_arr(d,text,"annotations")) return 0;
  yyjson_doc *sig = replay && b->signature.len ? yyjson_read(b->signature.data,b->signature.len,0) : NULL;
  pangu_slice id = get(yyjson_doc_get_root(sig),"id");
  pangu_slice phase = get(yyjson_doc_get_root(sig),"phase");
  char fallback[64];
  if (!id.len || id.len > 64) {
    int n = snprintf(fallback,sizeof(fallback),"msg_pangu_%zu_%zu",turn,part);
    if (n < 0 || (size_t)n >= sizeof(fallback)) { yyjson_doc_free(sig); return 0; }
    id = (pangu_slice){fallback,(size_t)n};
  }
  int ok = field(d,o,"id",id) && (!phase.len || field(d,o,"phase",phase));
  yyjson_doc_free(sig);
  return ok;
}
static int input_part(yyjson_mut_doc *d, yyjson_mut_val *parts, const pangu_content *b, int images) {
  yyjson_mut_val *part = yyjson_mut_arr_add_obj(d,parts);
  if (!part) return 0;
  if (b->kind == PANGU_TEXT)
    return yyjson_mut_obj_add_str(d,part,"type","input_text") && field(d,part,"text",b->data);
  if (b->kind != PANGU_IMAGE || !images || !b->data.len || b->mime_type.len < 7 ||
      memcmp(b->mime_type.data,"image/",6)) return 0;
  buffer url = {0};
  int ok = pg_chat_append(&url,"data:",5) && pg_chat_append(&url,b->mime_type.data,b->mime_type.len) &&
      pg_chat_append(&url,";base64,",8) && pg_chat_append(&url,b->data.data,b->data.len) &&
      yyjson_mut_obj_add_str(d,part,"type","input_image") && yyjson_mut_obj_add_str(d,part,"detail","auto") &&
      field(d,part,"image_url",(pangu_slice){url.data,url.len});
  free(url.data);
  return ok;
}
/* Pi openai-codex-responses.ts buildRequestBody and utils/text.ts. */
static int instructions(yyjson_mut_doc *d, yyjson_mut_val *root, const pangu_core *request) {
  const pangu_message *m=pangu_core_message_count(request) ? pangu_core_message_at(request,0) : NULL;
  buffer text={0};
  int ok=1;
  if (m && m->role==PANGU_SYSTEM) {
    for (size_t i=0; ok && i<m->content_count; ++i) {
      const pangu_content *b=&m->content[i];
      if (b->kind==PANGU_TEXT)
        ok=(!text.len || pg_chat_append(&text,"\n",1)) && pg_chat_append(&text,b->data.data,b->data.len);
    }
    for (size_t i=0; ok && i<m->section_count; ++i) {
      const pangu_system_section *section=&m->sections[i];
      if (!section->removed && section->value.len)
        ok=(!text.len || pg_chat_append(&text,"\n\n",2)) &&
           pg_chat_append(&text,section->value.data,section->value.len);
    }
  }
  ok=ok && field(d,root,"instructions",text.len ? (pangu_slice){text.data,text.len} :
                 SL("You are a helpful assistant."));
  free(text.data);
  return ok;
}
static int codex_fields(yyjson_mut_doc *d,yyjson_mut_val *root,yyjson_val *v) {
  pangu_slice verbosity=get(v,"textVerbosity");
  yyjson_mut_val *text=yyjson_mut_obj_add_obj(d,root,"text");
  yyjson_mut_val *include=yyjson_mut_obj_add_arr(d,root,"include");
  if (!text || !field(d,text,"verbosity",verbosity.len ? verbosity : SL("low")) ||
      !include || !yyjson_mut_arr_add_str(d,include,"reasoning.encrypted_content") ||
      !yyjson_mut_obj_add_bool(d,root,"parallel_tool_calls",true)) return 0;
  if (!yyjson_mut_obj_get(root,"tool_choice") && !yyjson_mut_obj_add_str(d,root,"tool_choice","auto"))
    return 0;
  pangu_slice session=get(v,"sessionId");
  if (session.len && !same(get(v,"cacheRetention"),SL("none"))) {
    size_t n=pg_prompt_key_len(session.data,session.len);
    return field(d,root,"prompt_cache_key",(pangu_slice){session.data,n});
  }
  return 1;
}
static int options(yyjson_mut_doc *d, yyjson_mut_val *root, pangu_core *owner, const pg_model_entry *entry, int subscription, int *strict) {
  pangu_slice raw = pangu_core_active_options(owner);
  yyjson_doc *doc = raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *v = yyjson_doc_get_root(doc);
  int ok = !raw.len || yyjson_is_obj(v);
  yyjson_val *limit = yyjson_obj_get(v,"maxTokens");
  int codex=same(entry->model.api,SL("openai-codex-responses"));
  if (limit && !subscription && !codex) {
    uint64_t n = yyjson_get_uint(limit);
    ok = ok && n && yyjson_mut_obj_add_uint(d,root,"max_output_tokens",n < 16 ? 16 : n);
  }
  const char *names[] = {"temperature","serviceTier","toolChoice","text"};
  const char *keys[] = {"temperature","service_tier","tool_choice","text"};
  for (size_t i = subscription ? 1 : 0; i < (codex ? 3u : 4u); i++) {
    yyjson_val *value = yyjson_obj_get(v,names[i]);
    if (value) ok = ok && yyjson_mut_obj_add_val(d,root,keys[i],yyjson_val_mut_copy(d,value));
  }
  if (codex) ok=ok && codex_fields(d,root,v);
  pangu_slice meta=entry->model.metadata_json;
  yyjson_doc *model=yyjson_read(meta.data,meta.len,0);
  if (!model) { yyjson_doc_free(doc); return 0; }
  yyjson_val *metadata=yyjson_doc_get_root(model);
  yyjson_val *compat=yyjson_obj_get(metadata,"compat");
  yyjson_val *cap=yyjson_obj_get(compat,"supportsStrictMode");
  *strict=yyjson_is_bool(cap) ? yyjson_get_bool(cap) : codex || same(entry->model.api,SL("azure-openai-responses"));
  if (entry->reasoning) {
    static const char *levels[] = {"off","minimal","low","medium","high","xhigh","max"};
    unsigned level=(unsigned)pangu_core_active_thinking(owner);
    yyjson_val *map=yyjson_obj_get(metadata,"thinkingLevelMap");
    pangu_slice effort=get(v,"reasoningEffort"), summary=get(v,"reasoningSummary");
    if (level>=7) ok=0;
    if (!codex && !effort.len && !level && summary.len) effort=SL("medium");
    if (!effort.len && level && ok) {
      /* Pi models.ts clampThinkingLevel: prefer the next supported level. */
      for (unsigned i=0; i<7; ++i) {
        unsigned j=i<7-level ? level+i : 6-i;
        yyjson_val *mapped=yyjson_obj_get(map,levels[j]);
        if (yyjson_is_null(mapped) || (j>=5 && !mapped)) continue;
        if (j) effort=(pangu_slice){levels[j],strlen(levels[j])};
        break;
      }
    }
    if (effort.len) {
      yyjson_val *mapped=codex && same(effort,SL("none")) ? yyjson_obj_get(map,"off") :
          yyjson_obj_getn(map,effort.data,effort.len);
      if (codex && yyjson_is_null(mapped) && same(effort,SL("none"))) effort=(pangu_slice){0};
      if (yyjson_is_str(mapped)) effort=(pangu_slice){yyjson_get_str(mapped),yyjson_get_len(mapped)};
    } else if (!same(entry->model.provider,SL("github-copilot")) && !yyjson_is_null(yyjson_obj_get(map,"off"))) {
      effort=get(map,"off");
      if (!effort.len) effort=SL("none");
    }
    if (effort.len) {
      yyjson_mut_val *r=yyjson_mut_obj_add_obj(d,root,"reasoning");
      ok=ok && r && field(d,r,"effort",effort);
      if (!same(effort,SL("none"))) {
        if (!codex) {
          yyjson_mut_val *include=yyjson_mut_obj_add_arr(d,root,"include");
          ok=ok && include && yyjson_mut_arr_add_str(d,include,"reasoning.encrypted_content");
        }
        ok=ok && field(d,r,"summary",summary.len ? summary : SL("auto"));
      }
    }
  }
  yyjson_doc_free(model);
  yyjson_doc_free(doc);
  return ok;
}
int pg_responses_replay(stream_state *s,yyjson_mut_doc *d,yyjson_mut_val *input,const pangu_message *m,size_t turn) {
  for (size_t j=0;j<m->content_count;j++)
    if (!assistant(d,input,&m->content[j],1,turn,j,s->owner,s->grammar)) return 0;
  return 1;
}
int pg_responses_payload(yyjson_mut_doc *d, yyjson_mut_val *input, pangu_core *owner,
                         const pangu_core *request, const pg_model_entry *entry, int subscription) {
  yyjson_mut_val *root = yyjson_mut_doc_get_root(d);
  int grammar=pg_chat_capability(entry,"supportsOpenAIGrammarTools",0);
  if (grammar<0) return 0;
  int strict=0;
  int codex=same(entry->model.api,SL("openai-codex-responses"));
  if (codex && !instructions(d,root,request)) return 0;
  if (!yyjson_mut_obj_add_bool(d,root,"store",false) ||
      !options(d,root,owner,entry,subscription,&strict)) return 0;
  for (size_t i = 0; i < pangu_core_message_count(request); ++i) {
    const pangu_message *m = pangu_core_message_at(request,i);
    if (codex && i==0 && m->role==PANGU_SYSTEM) continue;
    if (m->role == PANGU_CUSTOM || (m->role == PANGU_SYSTEM &&
        (!m->content_count || (m->content_count == 1 && !m->content[0].data.len)))) continue;
    if (m->role == PANGU_ASSISTANT) {
      int replay = same(m->provider,entry->model.provider) && same(m->api,entry->model.api) &&
                   same(m->model,entry->model.id);
      for (size_t j = 0; j < m->content_count; ++j)
        if (!assistant(d,input,&m->content[j],replay,i,j,owner,grammar)) return 0;
      continue;
    }
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,input);
    if (!o) return 0;
    int tool = m->role == PANGU_TOOL_RESULT;
    if (tool) {
      if (!yyjson_mut_obj_add_str(d,o,"type",pg_grammar_custom_tool(owner,grammar,m->tool_name) ?
                                  "custom_tool_call_output" : "function_call_output") ||
          !identifier(d,o,m->tool_call_id,0)) return 0;
      if (m->content_count == 1 && m->content[0].kind == PANGU_TEXT) {
        if (!field(d,o,"output",m->content[0].data)) return 0;
        continue;
      }
    } else {
      const char *role = m->role == PANGU_SYSTEM ? (entry->reasoning ? "developer" : "system") : "user";
      if (!yyjson_mut_obj_add_str(d,o,"role",role)) return 0;
    }
    yyjson_mut_val *parts = yyjson_mut_obj_add_arr(d,o,tool ? "output" : "content");
    if (!parts) return 0;
    for (size_t j = 0; j < m->content_count; j++)
      if (!input_part(d,parts,&m->content[j],entry->images)) return 0;
  }
  size_t n = pangu_core_active_tool_count(owner);
  yyjson_mut_val *tools = n ? yyjson_mut_obj_add_arr(d,root,"tools") : NULL;
  for (size_t i = 0; i < n; ++i) {
    const pangu_tool *t = pangu_core_active_tool_at(owner,i);
    if (!tools || !t) return 0;
    yyjson_mut_val *tool = yyjson_mut_arr_add_obj(d,tools);
    yyjson_doc *schema = yyjson_read(t->schema_json.data,t->schema_json.len,0);
    int ok=tool && schema && field(d,tool,"name",t->name) && field(d,tool,"description",t->description);
    if (ok && grammar && t->sampling.kind==PANGU_SAMPLING_GRAMMAR) {
      ok=yyjson_mut_obj_add_str(d,tool,"type","custom") && pg_grammar_format(d,tool,t,schema,0);
    } else if (ok) {
      yyjson_mut_val *params=yyjson_val_mut_copy(d,yyjson_doc_get_root(schema));
      int enabled=0;
      ok=pg_sample_schema(d,&params,t,strict,0,&enabled) &&
         yyjson_mut_obj_add_str(d,tool,"type","function") &&
         yyjson_mut_obj_add_val(d,tool,"parameters",params) &&
         (!strict || (codex && !enabled ? yyjson_mut_obj_add_null(d,tool,"strict") :
                                         yyjson_mut_obj_add_bool(d,tool,"strict",enabled)));
    }
    yyjson_doc_free(schema);
    if (!ok) return 0;
  }
  return 1;
}

static int add(buffer *b, pangu_slice value) {
  return pg_chat_append(b,value.data,value.len);
}
static int save_item(buffer *dst, yyjson_val *item) {
  size_t len;
  char *raw = yyjson_val_write(item,0,&len);
  if (!raw) return 0;
  free(dst->data);
  *dst = (buffer){raw,len,len+1};
  return 1;
}
static int save_text(buffer *dst, yyjson_val *item) {
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d) return 0;
  yyjson_mut_val *o = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d,o);
  pangu_slice phase = get(item,"phase");
  int ok = o && yyjson_mut_obj_add_int(d,o,"v",1) && field(d,o,"id",get(item,"id")) &&
      (!phase.len || field(d,o,"phase",phase));
  if (ok) dst->data = yyjson_mut_write(d,0,&dst->len);
  yyjson_mut_doc_free(d);
  return dst->data != NULL;
}
static pangu_status open_item(stream_state *s, size_t index, yyjson_val *item) {
  pangu_slice type = get(item,"type");
  pangu_content_kind kind;
  pangu_assistant_kind event;
  if (same(type,SL("reasoning"))) {
    kind = PANGU_THINKING;
    event = PANGU_ASSISTANT_THINKING_START;
  } else if (same(type,SL("message"))) {
    kind = PANGU_TEXT;
    event = PANGU_ASSISTANT_TEXT_START;
  } else if (same(type,SL("function_call")) || same(type,SL("custom_tool_call"))) {
    kind = PANGU_TOOL_CALL;
    event = PANGU_ASSISTANT_TOOL_START;
  } else return PANGU_MODEL_ERROR;
  block *b = pg_chat_new_block(s,kind,index);
  if (!b) return s->status;
  if (kind == PANGU_TOOL_CALL) {
    pangu_slice call = get(item,"call_id"), name = get(item,"name"), id = get(item,"id");
    if (!call.len || !name.len) return PANGU_MODEL_ERROR;
    if (same(type,SL("custom_tool_call"))) {
      pangu_status st=pg_grammar_custom_start(s,b,get(item,"input"),name);
      if (st) return st;
    }
    if (!add(&b->id,call) || !add(&b->name,name) ||
        (id.len && (!add(&b->id,SL("|")) || !add(&b->id,id)))) return PANGU_NOMEM;
  }
  return pg_chat_emit(s,event,s->count-1,(pangu_slice){0});
}
static pangu_status close_item(stream_state *s, size_t i, yyjson_val *item) {
  block *b = &s->blocks[i];
  pangu_slice type = get(item,"type");
  pangu_assistant_kind event;
  if (b->value.kind == PANGU_TOOL_CALL) {
    if (b->custom) {
      if (!same(type,SL("custom_tool_call"))) return PANGU_MODEL_ERROR;
      pangu_status st=pg_grammar_custom_delta(s,i,get(item,"input"),1);
      if (st) return st;
    } else {
      if (!same(type,SL("function_call"))) return PANGU_MODEL_ERROR;
      pangu_slice args = get(item,"arguments");
      if (args.len) {
        b->data.len = 0;
        if (!add(&b->data,args)) return PANGU_NOMEM;
      }
    }
    yyjson_doc *d = yyjson_read(b->data.data,b->data.len,0);
    int valid = d && yyjson_is_obj(yyjson_doc_get_root(d));
    yyjson_doc_free(d);
    if (!valid) return PANGU_MODEL_ERROR;
    pangu_slice ns = get(item,"namespace");
    if (ns.len && !add(&b->tool_namespace,ns)) return PANGU_NOMEM;
    event = PANGU_ASSISTANT_TOOL_END;
  } else {
    int thinking = b->value.kind == PANGU_THINKING;
    if (!same(type,thinking ? SL("reasoning") : SL("message"))) return PANGU_MODEL_ERROR;
    yyjson_val *parts = thinking ? yyjson_obj_get(item,"summary") : NULL, *part;
    if (!yyjson_arr_size(parts)) parts = yyjson_obj_get(item,"content");
    if (yyjson_arr_size(parts)) {
      b->data.len = 0;
      size_t j,n;
      yyjson_arr_foreach(parts,j,n,part) {
        pangu_slice text = get(part,"text");
        if (!text.data) text = get(part,"refusal");
        if ((j && thinking && !add(&b->data,SL("\n\n"))) || !add(&b->data,text)) return PANGU_NOMEM;
      }
    }
    if (thinking ? !save_item(&b->signature,item) : !save_text(&b->signature,item)) return PANGU_NOMEM;
    event = thinking ? PANGU_ASSISTANT_THINKING_END : PANGU_ASSISTANT_TEXT_END;
  }
  b->closed = 1;
  return pg_chat_emit(s,event,i,(pangu_slice){0});
}
static pangu_status finish(stream_state *s, yyjson_val *response) {
  if (!yyjson_is_obj(response)) return PANGU_MODEL_ERROR;
  int tool = 0;
  for (size_t i = 0; i < s->count; ++i) {
    block *b = &s->blocks[i];
    if (!b->closed) return PANGU_MODEL_ERROR;
    if (b->value.kind == PANGU_TOOL_CALL) tool = 1;
    if (b->value.kind == PANGU_THINKING) {
      yyjson_val *item = yyjson_arr_get(yyjson_obj_get(response,"output"),b->tool_index);
      if (get(item,"encrypted_content").len) {
        yyjson_doc *prior = yyjson_read(b->signature.data,b->signature.len,0);
        yyjson_val *old = yyjson_doc_get_root(prior);
        int replace = old && !get(old,"encrypted_content").len &&
                      same(get(old,"id"),get(item,"id"));
        yyjson_doc_free(prior);
        if (replace && !save_item(&b->signature,item)) return PANGU_NOMEM;
      }
    }
  }
  pangu_slice status = get(response,"status");
  pangu_slice reason = get(yyjson_obj_get(response,"incomplete_details"),"reason");
  if (!add(&s->response_id,get(response,"id")) || !add(&s->raw_stop_reason,status) ||
      (reason.len && (!add(&s->raw_stop_reason,SL(".")) || !add(&s->raw_stop_reason,reason))))
    return PANGU_NOMEM;
  yyjson_val *u = yyjson_obj_get(response,"usage");
  if (u) {
    yyjson_val *details = yyjson_obj_get(u,"input_tokens_details");
    pangu_usage *usage = &s->message.usage;
    usage->cache_read = yyjson_get_uint(yyjson_obj_get(details,"cached_tokens"));
    usage->cache_write = yyjson_get_uint(yyjson_obj_get(details,"cache_write_tokens"));
    uint64_t input = yyjson_get_uint(yyjson_obj_get(u,"input_tokens"));
    input = input >= usage->cache_read ? input-usage->cache_read : 0;
    usage->input = input >= usage->cache_write ? input-usage->cache_write : 0;
    usage->output = yyjson_get_uint(yyjson_obj_get(u,"output_tokens"));
    usage->has_reasoning = 1;
    usage->reasoning = yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(u,"output_tokens_details"),"reasoning_tokens"));
    usage->total = yyjson_get_uint(yyjson_obj_get(u,"total_tokens"));
  }
  if (s->codex) {
    yyjson_val *end=yyjson_obj_get(response,"end_turn");
    s->message.has_end_turn=yyjson_is_bool(end);
    s->message.end_turn=yyjson_get_bool(end);
    pangu_slice tier=get(response,"service_tier");
    if (tier.len && !same(tier,SL("default")) && s->multiplier)
      *s->multiplier=same(tier,SL("flex")) ? 0.5 : same(tier,SL("priority")) ?
          (same(s->message.model,SL("gpt-5.5")) ? 2.5 : 2.0) : 1.0;
    s->done=1;
  }
  s->finished = 1;
  if (!status.len || same(status,SL("completed")) || same(status,SL("in_progress")) ||
      same(status,SL("queued"))) s->message.stop_reason = tool ? PANGU_TOOL_USE : PANGU_STOP;
  else if (same(status,SL("incomplete")) && same(reason,SL("max_output_tokens")))
    s->message.stop_reason = PANGU_LENGTH;
  else s->message.stop_reason = PANGU_ERROR;
  return PANGU_OK;
}
pangu_status pg_responses_chunk(stream_state *s, yyjson_val *r) {
  pangu_slice type = get(r,"type");
  if (s->finished || same(type,SL("error")) || same(type,SL("response.failed"))) return PANGU_MODEL_ERROR;
  if ((s->codex && same(type,SL("response.done"))) || same(type,SL("response.completed")) || same(type,SL("response.incomplete")))
    return finish(s,yyjson_obj_get(r,"response"));
  yyjson_val *index = yyjson_obj_get(r,"output_index");
  if (!yyjson_is_uint(index)) return PANGU_OK;
  if (yyjson_get_uint(index) > SIZE_MAX) return PANGU_MODEL_ERROR;
  size_t wire = (size_t)yyjson_get_uint(index), i = 0;
  while (i < s->count && s->blocks[i].tool_index != wire) ++i;
  yyjson_val *item = yyjson_obj_get(r,"item");
  int done = same(type,SL("response.output_item.done"));
  if (same(type,SL("response.output_item.added")) || done) {
    if (i == s->count) {
      pangu_status st = open_item(s,wire,item);
      if (st) return st;
    }
    if (s->blocks[i].closed) return PANGU_MODEL_ERROR;
    return done ? close_item(s,i,item) : PANGU_OK;
  }
  if (i == s->count || s->blocks[i].closed) return PANGU_OK;
  block *b = &s->blocks[i];
  pangu_slice delta = get(r,"delta");
  pangu_assistant_kind event;
  if (same(type,SL("response.output_text.delta")) || same(type,SL("response.refusal.delta"))) {
    if (b->value.kind != PANGU_TEXT) return PANGU_MODEL_ERROR;
    event = PANGU_ASSISTANT_TEXT_DELTA;
  } else if (same(type,SL("response.reasoning_summary_text.delta")) ||
             same(type,SL("response.reasoning_text.delta")) ||
             same(type,SL("response.reasoning_summary_part.done"))) {
    if (b->value.kind != PANGU_THINKING) return PANGU_MODEL_ERROR;
    if (same(type,SL("response.reasoning_summary_part.done"))) delta = SL("\n\n");
    event = PANGU_ASSISTANT_THINKING_DELTA;
  } else if (same(type,SL("response.custom_tool_call_input.delta"))) {
    return pg_grammar_custom_delta(s,i,delta,0);
  } else if (same(type,SL("response.custom_tool_call_input.done"))) {
    return pg_grammar_custom_delta(s,i,get(r,"input"),1);
  } else if (same(type,SL("response.function_call_arguments.done"))) {
    if (b->custom || b->value.kind != PANGU_TOOL_CALL) return PANGU_MODEL_ERROR;
    b->data.len = 0;
    return add(&b->data,get(r,"arguments")) ? PANGU_OK : PANGU_NOMEM;
  } else if (same(type,SL("response.function_call_arguments.delta"))) {
    if (b->custom || b->value.kind != PANGU_TOOL_CALL) return PANGU_MODEL_ERROR;
    event = PANGU_ASSISTANT_TOOL_DELTA;
  } else return PANGU_OK;
  if (!delta.data) return PANGU_MODEL_ERROR;
  if (!add(&b->data,delta)) return PANGU_NOMEM;
  return pg_chat_emit(s,event,i,delta);
}
