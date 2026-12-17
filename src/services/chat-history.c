/* Pi d5b3de22 api/transform-messages.ts. Project only the provider request.
 * Keep the Core transcript intact for persistence and session replay. */
#include "chat-internal.h"
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>

#define SL(s) ((pangu_slice){s,sizeof(s)-1})

typedef struct {
  const pangu_core *input;
  const pangu_model_config *model;
  int images;
  size_t prefix;
  pangu_core **copy;
} history;

static int same(pangu_slice a,pangu_slice b) {
  return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}

static int whitespace(pangu_slice text) {
  for (size_t i=0;i<text.len;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t n=utf8proc_iterate((const unsigned char *)text.data+i,
                                       text.len-i>4 ? 4 : (utf8proc_ssize_t)(text.len-i),&cp);
    if (n<1) return 0;
    if (!(cp>=9 && cp<=13) && cp!=0xfeff && cp!=0x2028 && cp!=0x2029 &&
        utf8proc_category(cp)!=UTF8PROC_CATEGORY_ZS) return 0;
    i+=(size_t)n;
  }
  return 1;
}

/* Materialize the prefix only at the first altered, skipped or moved message. */
static pangu_status materialize(history *h) {
  if (*h->copy) return PANGU_OK;
  pangu_status st=pangu_core_create(NULL,h->copy);
  for (size_t i=0;!st && i<h->prefix;i++)
    st=pangu_core_append(*h->copy,pangu_core_message_at(h->input,i));
  return st;
}

static pangu_status emit(history *h,const pangu_message *m) {
  int assistant=m->role==PANGU_ASSISTANT;
  int foreign=assistant && (!same(m->provider,h->model->provider) || !same(m->api,h->model->api) ||
                            !same(m->model,h->model->id));
  int downgrade=!h->images && (m->role==PANGU_USER || m->role==PANGU_TOOL_RESULT);
  pangu_slice note=m->role==PANGU_USER ? SL("(image omitted: model does not support images)") :
                                         SL("(tool image omitted: model does not support images)");
  pangu_content *parts=NULL;
  size_t count=0;
  for (size_t i=0;(assistant || downgrade) && i<m->content_count;i++) {
    pangu_content b=m->content[i];
    int image=downgrade && b.kind==PANGU_IMAGE;
    int drop=assistant && b.kind==PANGU_THINKING &&
             (foreign || (!b.redacted && !b.signature.len && whitespace(b.data)));
    int strip=foreign && b.signature.data && (b.kind==PANGU_TEXT || b.kind==PANGU_TOOL_CALL);
    if (!parts && (image || drop || strip)) {
      if (m->content_count>SIZE_MAX/sizeof(*parts)) return PANGU_NOMEM;
      parts=malloc(m->content_count*sizeof(*parts));
      if (!parts) return PANGU_NOMEM;
      memcpy(parts,m->content,i*sizeof(*parts));
      count=i;
    }
    if (!parts || drop) continue;
    if (image) {
      if (count && parts[count-1].kind==PANGU_TEXT && same(parts[count-1].data,note)) continue;
      b=(pangu_content){.kind=PANGU_TEXT,.data=note};
    }
    if (strip) b.signature=(pangu_slice){0};
    parts[count++]=b;
  }
  if (!parts && !*h->copy && m==pangu_core_message_at(h->input,h->prefix)) {
    h->prefix++;
    return PANGU_OK;
  }
  pangu_status st=materialize(h);
  pangu_message out=*m;
  if (parts) { out.content=parts; out.content_count=count; }
  if (!st) st=pangu_core_append(*h->copy,&out);
  free(parts);
  return st;
}

static int answered(const pangu_core *input,size_t begin,size_t end,pangu_slice id) {
  for (size_t i=begin;i<end;i++) {
    const pangu_message *m=pangu_core_message_at(input,i);
    if (m->role==PANGU_TOOL_RESULT && same(id,m->tool_call_id)) return 1;
  }
  return 0;
}

pangu_status pg_chat_history(const pangu_core *input,const pangu_model_config *model,
                             int images,pangu_core **copy) {
  if (!model) return PANGU_INVALID;
  history h={input,model,images,0,copy};
  size_t n=pangu_core_message_count(input);
  pangu_status st=PANGU_OK;
  for (size_t i=0;!st && i<n;) {
    const pangu_message *m=pangu_core_message_at(input,i++);
    if (m->role==PANGU_ASSISTANT && (m->stop_reason==PANGU_ABORTED || m->stop_reason==PANGU_ERROR))
      continue;
    st=emit(&h,m);
    if (st || m->role!=PANGU_ASSISTANT) continue;
    size_t first=0;
    while (first<m->content_count && m->content[first].kind!=PANGU_TOOL_CALL) first++;
    if (first==m->content_count) continue;
    size_t begin=i;
    /* Hold interleaved systems until real and synthetic results are complete. */
    while (!st && i<n) {
      const pangu_message *next=pangu_core_message_at(input,i);
      if (next->role==PANGU_ASSISTANT || next->role==PANGU_USER) break;
      if (next->role!=PANGU_SYSTEM) st=emit(&h,next);
      i++;
    }
    for (size_t j=first;!st && j<m->content_count;j++) {
      const pangu_content *call=&m->content[j];
      if (call->kind!=PANGU_TOOL_CALL || answered(input,begin,i,call->id)) continue;
      pangu_content text={.kind=PANGU_TEXT,.data=SL("No result provided")};
      pangu_message missing={.role=PANGU_TOOL_RESULT,.tool_call_id=call->id,.tool_name=call->name,
                             .is_error=1,.content=&text,.content_count=1};
      st=emit(&h,&missing);
    }
    for (size_t j=begin;!st && j<i;j++) {
      const pangu_message *next=pangu_core_message_at(input,j);
      if (next->role==PANGU_SYSTEM) st=emit(&h,next);
    }
  }
  if (!st && h.prefix<n) st=materialize(&h);
  return st;
}
