/* Pi d5b3de22 api/pi-messages.ts. Core owns transcript serialization and
 * incremental tool arguments. The gateway's end events override previews. */
#include "chat-internal.h"
#include <pangu/core/proxy_request.h>
#include <stdlib.h>
#include <stdio.h>
#include <uv.h>
#include <string.h>

int pg_pi_payload(yyjson_mut_doc *d,pangu_core *owner,const pangu_core *request) {
  const pangu_model_config *model=pangu_core_active_model(owner);
  pangu_core *wire=NULL;
  if (pangu_proxy_request_json(owner,request,model,(pangu_slice){0},&wire)) return 0;
  pangu_slice body=pangu_core_message_at(wire,0)->content[0].data;
  yyjson_doc *doc=yyjson_read(body.data,body.len,0);
  pangu_core_destroy(wire);
  pangu_slice raw=pangu_core_active_options(owner);
  yyjson_doc *opts=raw.len ? yyjson_read(raw.data,raw.len,0) : NULL;
  yyjson_val *input=yyjson_doc_get_root(opts);
  yyjson_mut_val *root=yyjson_mut_doc_get_root(d),*options=yyjson_mut_obj_add_obj(d,root,"options");
  yyjson_val *context=yyjson_obj_get(yyjson_doc_get_root(doc),"context");
  int ok=options && context && (!raw.len || yyjson_is_obj(input)) &&
      yyjson_mut_obj_add_strn(d,root,"model",model->id.data,model->id.len) &&
      yyjson_mut_obj_add_val(d,root,"context",yyjson_val_mut_copy(d,context));
  static const char *keys[]={"temperature","maxTokens","reasoning","cacheRetention","sessionId","toolChoice"};
  for (size_t i=0; ok && i<sizeof(keys)/sizeof(*keys); ++i) {
    yyjson_val *v=yyjson_obj_get(input,keys[i]);
    if (v) ok=yyjson_mut_obj_add_val(d,options,keys[i],yyjson_val_mut_copy(d,v));
  }
  const char *cache=getenv("PI_CACHE_RETENTION");
  if (ok && !yyjson_obj_get(input,"cacheRetention") && cache && !strcmp(cache,"long"))
    ok=yyjson_mut_obj_add_str(d,options,"cacheRetention","long");
  static const char *levels[]={"off","minimal","low","medium","high","xhigh","max"};
  unsigned level=(unsigned)pangu_core_active_thinking(owner);
  if (ok && !yyjson_obj_get(input,"reasoning") && level && level<sizeof(levels)/sizeof(*levels))
    ok=yyjson_mut_obj_add_str(d,options,"reasoning",levels[level]);
  yyjson_doc_free(opts);
  yyjson_doc_free(doc);
  return ok;
}
static pangu_slice field(yyjson_val *obj,const char *name) {
  yyjson_val *v=yyjson_obj_get(obj,name);
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)} : (pangu_slice){0};
}
static char *rewrite_json(yyjson_val *rewrite,size_t *len) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  yyjson_mut_val *arr=yyjson_mut_arr(doc),*item=yyjson_mut_arr_add_obj(doc,arr);
  yyjson_mut_doc_set_root(doc,arr);
  char *raw=NULL;
  uv_timeval64_t now={0};
  if (!uv_gettimeofday(&now) && item && yyjson_mut_obj_add_str(doc,item,"type","pi_messages_rewrite") &&
      yyjson_mut_obj_add_sint(doc,item,"timestamp",now.tv_sec*1000+now.tv_usec/1000) &&
      yyjson_mut_obj_add_val(doc,item,"details",yyjson_val_mut_copy(doc,rewrite)))
    raw=yyjson_mut_write(doc,0,len);
  yyjson_mut_doc_free(doc);
  return raw;
}
pangu_status pg_pi_sink(void *ctx,const pangu_message *msg,const pangu_assistant_event *event) {
  stream_state *s=ctx;
  pangu_message m=*msg;
  pangu_assistant_event e=*event;
  m.api=s->message.api;
  m.thinking_level=s->message.thinking_level;
  while (s->count<m.content_count)
    if (!pg_chat_new_block(s,PANGU_TEXT,s->count)) return PANGU_NOMEM;
  if (e.content_index<m.content_count) {
    block *b=s->blocks+e.content_index;
    if (e.kind==PANGU_ASSISTANT_TEXT_START || e.kind==PANGU_ASSISTANT_THINKING_START ||
        e.kind==PANGU_ASSISTANT_TOOL_START) b->closed=0;
    if (e.kind==PANGU_ASSISTANT_TEXT_END || e.kind==PANGU_ASSISTANT_THINKING_END) {
      pangu_slice text=field(s->pi_event,"content");
      if (text.data) {
        b->data.len=0;
        if (!pg_chat_append(&b->data,text.data,text.len)) return PANGU_NOMEM;
        b->closed=1;
        e.content=(pangu_slice){b->data.data,b->data.len};
        yyjson_val *redacted=yyjson_obj_get(s->pi_event,"redacted");
        b->value.has_redacted=e.kind==PANGU_ASSISTANT_THINKING_END && yyjson_is_bool(redacted);
        b->value.redacted=yyjson_get_bool(redacted);
      }
    }
  }
  for (size_t i=0; i<m.content_count; ++i) {
    s->view[i]=msg->content[i];
    block *b=&s->blocks[i];
    if (b->closed) {
      s->view[i].data=(pangu_slice){b->data.data,b->data.len};
      s->view[i].has_redacted=b->value.has_redacted;
      s->view[i].redacted=b->value.redacted;
    }
  }
  m.content=s->view;
  char *diagnostics=NULL;
  if (e.kind==PANGU_ASSISTANT_DONE || e.kind==PANGU_ASSISTANT_ERROR) {
    m.response_id=field(s->pi_event,"responseId");
    m.response_model=field(s->pi_event,"responseModel");
    yyjson_val *rewrite=yyjson_obj_get(s->pi_event,"rewrite");
    if (yyjson_is_obj(rewrite)) {
      size_t len=0;
      diagnostics=rewrite_json(rewrite,&len);
      if (!diagnostics) return PANGU_NOMEM;
      m.diagnostics_json=(pangu_slice){diagnostics,len};
    }
    s->message.stop_reason=m.stop_reason;
    s->done=1;
  }
  pangu_status result=s->sink(s->sink_ctx,&m,&e);
  free(diagnostics);
  return result;
}
pangu_status pg_pi_chunk(stream_state *s,yyjson_val *event) {
  s->pi_event=event;
  pangu_status st=pangu_proxy_feed(s->pi,(pangu_slice){"data: ",6});
  if (!st) st=pangu_proxy_feed(s->pi,(pangu_slice){s->event.data,s->event.len});
  if (!st) st=pangu_proxy_feed(s->pi,(pangu_slice){"\n",1});
  s->pi_event=NULL;
  return st;
}

/* Only expose structured error fields, never the raw body or request URL. */
static int safe_error(pangu_slice text,pangu_slice key) {
  if (!text.len || text.len>8192 || memchr(text.data,0,text.len)) return 0;
  for (size_t i=0; i+key.len<=text.len; ++i)
    if (!memcmp(text.data+i,key.data,key.len)) return 0;
  return 1;
}
void pg_pi_http_error(stream_state *s,pangu_slice key,const pangu_assistant_event *event) {
  yyjson_doc *doc=yyjson_read(s->error_body.data,s->error_body.len,0);
  yyjson_val *error=yyjson_obj_get(yyjson_doc_get_root(doc),"error");
  pangu_slice message=field(error,"message"),code=field(error,"code");
  char details[180],summary[16448];
  int n=snprintf(details,sizeof(details),
      "[{\"type\":\"pi_messages_response_failure\",\"details\":{\"version\":1,\"status\":%ld}}]",
      s->http_status);
  pangu_message m=s->message;
  if (n>0 && (size_t)n<sizeof(details)) m.diagnostics_json=(pangu_slice){details,(size_t)n};
  if (s->http_status!=413 && safe_error(message,key)) {
    int with_code=safe_error(code,key);
    n=snprintf(summary,sizeof(summary),"HTTP %ld: %s%s%s%s",s->http_status,message.data,
               with_code ? " (" : "",with_code ? code.data : "",with_code ? ")" : "");
    if (n>0 && (size_t)n<sizeof(summary)) m.error=(pangu_slice){summary,(size_t)n};
  }
  s->sink(s->sink_ctx,&m,event);
  yyjson_doc_free(doc);
}
