/* Pi api/constrained-sampling.ts. Custom calls transport a single string
 * but the Core sees a validated JSON object, including during streaming. */
#include "chat-internal.h"
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
static int add(buffer *b,pangu_slice v) {
  return pg_chat_append(b,v.data,v.len);
}
static int field(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,pangu_slice v) {
  return yyjson_mut_obj_add_strncpy(d,o,key,v.data,v.len);
}
static int nonblank(pangu_slice v) {
  for (size_t i=0;i<v.len;i++) if (!memchr(" \t\r\n\v\f",v.data[i],6)) return 1;
  return 0;
}
const pangu_tool *pg_grammar_custom_tool(pangu_core *owner,int grammar,pangu_slice name) {
  if (grammar) for (size_t i=0;i<pangu_core_active_tool_count(owner);i++) {
    const pangu_tool *t=pangu_core_active_tool_at(owner,i);
    if (t->sampling.kind==PANGU_SAMPLING_GRAMMAR && t->name.len==name.len && name.len && !memcmp(t->name.data,name.data,name.len)) return t;
  }
  return NULL;
}
static yyjson_val *property(yyjson_doc *doc) {
  yyjson_val *root=yyjson_doc_get_root(doc),*required=yyjson_obj_get(root,"required");
  if (!yyjson_equals_str(yyjson_obj_get(root,"type"),"object") || yyjson_arr_size(required)!=1) return NULL;
  yyjson_val *key=yyjson_arr_get_first(required);
  if (!yyjson_is_str(key)) return NULL;
  yyjson_val *v=yyjson_obj_getn(yyjson_obj_get(root,"properties"),yyjson_get_str(key),yyjson_get_len(key));
  return yyjson_equals_str(yyjson_obj_get(v,"type"),"string") ? key : NULL;
}
int pg_grammar_replay_input(yyjson_mut_doc *d,yyjson_mut_val *o,const pangu_tool *t,pangu_slice data) {
  yyjson_doc *schema=yyjson_read(t->schema_json.data,t->schema_json.len,0);
  yyjson_doc *args=yyjson_read(data.data,data.len,0);
  yyjson_val *key=property(schema);
  yyjson_val *v=key ? yyjson_obj_getn(yyjson_doc_get_root(args),yyjson_get_str(key),yyjson_get_len(key)) : NULL;
  int ok=yyjson_is_str(v) && yyjson_mut_obj_add_strncpy(d,o,"input",yyjson_get_str(v),yyjson_get_len(v));
  yyjson_doc_free(args);
  yyjson_doc_free(schema);
  return ok;
}
int pg_grammar_format(yyjson_mut_doc *d,yyjson_mut_val *tool,const pangu_tool *t,yyjson_doc *schema,int nested) {
  pangu_slice lark=t->sampling.openai_lark, regex=t->sampling.openai_regex;
  int use_lark=nonblank(lark);
  pangu_slice definition=use_lark ? lark : regex;
  yyjson_mut_val *format=yyjson_mut_obj_add_obj(d,tool,"format");
  if (!format || !yyjson_mut_obj_add_str(d,format,"type","grammar")) return 0;
  if (nested) format=yyjson_mut_obj_add_obj(d,format,"grammar");
  return property(schema) && nonblank(definition) &&
     format && yyjson_mut_obj_add_str(d,format,"syntax",use_lark ? "lark" : "regex") &&
     field(d,format,"definition",definition);
}
/* Emit escaped JSON fragments while keeping each visible snapshot a complete
 * object. The final input may extend the received prefix, never rewrite it. */
static int quoted(buffer *out,pangu_slice value,int strip) {
  yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
  if (!d) return 0;
  yyjson_mut_val *v=yyjson_mut_strn(d,value.data ? value.data : "",value.len);
  size_t n=0;
  char *raw=v ? yyjson_mut_val_write(v,0,&n) : NULL;
  int ok=raw && n>=2 && pg_chat_append(out,raw+strip,n-2*(size_t)strip);
  free(raw);
  yyjson_mut_doc_free(d);
  return ok;
}
pangu_status pg_grammar_custom_start(stream_state *s,block *b,pangu_slice initial,pangu_slice name) {
  const pangu_tool *tool=pg_grammar_custom_tool(s->owner,s->grammar,name);
  yyjson_doc *schema=tool ? yyjson_read(tool->schema_json.data,tool->schema_json.len,0) : NULL;
  yyjson_val *key=property(schema);
  pangu_slice property_name=key ? (pangu_slice){yyjson_get_str(key),yyjson_get_len(key)} : SL("input");
  b->custom=1;
  int ok=(!tool || key) && add(&b->data,SL("{")) && quoted(&b->data,property_name,0) &&
         add(&b->data,SL(":\"")) && quoted(&b->data,initial,1) && add(&b->data,SL("\"}")) &&
         (!initial.len || add(&b->opaque,initial));
  yyjson_doc_free(schema);
  return ok ? PANGU_OK : PANGU_NOMEM;
}
pangu_status pg_grammar_custom_delta(stream_state *s,size_t i,pangu_slice input,int done) {
  block *b=&s->blocks[i];
  if (!b->custom || (!done && !input.data)) return PANGU_MODEL_ERROR;
  if (done && input.data) {
    if (input.len<b->opaque.len || (b->opaque.len && memcmp(input.data,b->opaque.data,b->opaque.len)))
      return PANGU_MODEL_ERROR;
    input.data+=b->opaque.len;
    input.len-=b->opaque.len;
  }
  if (b->input_done) return !input.len ? PANGU_OK : PANGU_MODEL_ERROR;
  if (input.len) {
    if (!add(&b->opaque,input)) return PANGU_NOMEM;
    b->data.len-=2;
    if (!quoted(&b->data,input,1) || !add(&b->data,SL("\"}"))) return PANGU_NOMEM;
  }
  b->input_done=done;
  size_t end=b->data.len-(done ? 0 : 2);
  if (end==b->sent || (!done && !b->opaque.len)) return PANGU_OK;
  pangu_slice delta={b->data.data+b->sent,end-b->sent};
  b->sent=end;
  return pg_chat_emit(s,PANGU_ASSISTANT_TOOL_DELTA,i,delta);
}
