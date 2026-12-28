/* AWS event-stream framing and Pi d5b3de22 handleContentBlock* / handleMetadata.
 * A messageStop is followed by usage metadata, so EOF commits the response. */
#include "bedrock-role.h"
#include <stdlib.h>
#ifdef PG_BEDROCK_EVP
#include "crypto-lazy.h"
#include <limits.h>
#endif
#include "curl-lazy.h"
#include <uv.h>
#ifdef PG_BEDROCK_ZLIB
#include <zlib.h>
#endif
#include <stdio.h>
#include <string.h>
#include "../byte-search.h"
#define SL(x) ((pangu_slice){x,sizeof(x)-1})
static uint32_t be32(const unsigned char *p) {
  return ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
}
static uint32_t checksum(const unsigned char *p,size_t n) {
#ifdef PG_BEDROCK_ZLIB
  return (uint32_t)crc32_z(0,p,n);
#else
#ifdef PG_LAZY_CURL
  pg_crc32_fn system_crc = pg_curl_crc32();
  if (system_crc) return (uint32_t)system_crc(0,p,n);
#endif
  /* Embedded curl builds may omit zlib. */
  uint32_t crc=UINT32_MAX;
  while (n--) {
    crc^=*p++;
    for (unsigned i=0; i<8; ++i) crc=(crc>>1)^((crc&1) ? UINT32_C(0xedb88320) : 0);
  }
  return ~crc;
#endif
}
static pangu_slice field(yyjson_val *o,const char *name) {
  yyjson_val *v=yyjson_obj_get(o,name);
  return yyjson_is_str(v) ? (pangu_slice){yyjson_get_str(v),yyjson_get_len(v)} : (pangu_slice){0};
}
static int is(pangu_slice v,const char *str) {
  return v.len==strlen(str) && !memcmp(v.data,str,v.len);
}
static int append(buffer *b,pangu_slice v) { return pg_chat_append(b,v.data,v.len); }
static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
/* Chunks are separately padded. Keep the decoded bytes private until block end. */
static pangu_status encrypted(buffer *bytes,pangu_slice chunk) {
  unsigned bits=0,value=0;
  if (chunk.len%4) return PANGU_MODEL_ERROR;
  if (!chunk.len) return PANGU_OK;
  size_t cap=chunk.len/4*3;
  if (!pg_chat_reserve(bytes,cap)) return PANGU_NOMEM;
#ifdef PG_BEDROCK_EVP
  /* yyjson strings are terminated. Reject embedded NUL, whitespace and
   * internal padding before passing the exact span to EVP. */
  if (chunk.len>=32 && chunk.len<=INT_MAX) {
    size_t digits=strspn(chunk.data,alphabet);
    if (digits>chunk.len || chunk.len-digits>2) return PANGU_MODEL_ERROR;
    for (size_t i=digits;i<chunk.len;i++)
      if (chunk.data[i]!='=') return PANGU_MODEL_ERROR;
    int got=EVP_DecodeBlock((unsigned char *)bytes->data+bytes->len,
                            (const unsigned char *)chunk.data,(int)chunk.len);
    if (got==(int)cap) {
      bytes->len+=cap-(chunk.len-digits);
      bytes->data[bytes->len]=0;
      return PANGU_OK;
    }
  }
#endif
  size_t used=bytes->len;
  for (size_t i=0; i<chunk.len; ++i) {
    char c=chunk.data[i];
    if (c=='=') {
      if (chunk.len-i>2 || (i+1<chunk.len && chunk.data[i+1]!='=')) return PANGU_MODEL_ERROR;
      break;
    }
    const char *digit=strchr(alphabet,c);
    if (!digit || !c) return PANGU_MODEL_ERROR;
    value=(value<<6)|(unsigned)(digit-alphabet);
    bits+=6;
    if (bits>=8) {
      bits-=8;
      bytes->data[used++]=(char)(value>>bits);
    }
  }
  bytes->len=used;
  bytes->data[used]=0;
  return PANGU_OK;
}
static int flush(block *b) {
  if (!b->value.redacted || !b->opaque.len) return 1;
  unsigned char *p=(unsigned char *)b->opaque.data;
  if (b->opaque.len>SIZE_MAX/4*3) return 0;
  size_t cap=4*((b->opaque.len+2)/3);
  if (!pg_chat_reserve(&b->signature,cap)) return 0;
  char *out=b->signature.data+b->signature.len;
#ifdef PG_BEDROCK_EVP
  if (b->opaque.len>=24 && b->opaque.len<=INT_MAX/2) {
    if (EVP_EncodeBlock((unsigned char *)out,p,(int)b->opaque.len)==(int)cap) {
      b->signature.len+=cap;
      goto complete;
    }
  }
#endif
  for (size_t i=0; i<b->opaque.len; i+=3) {
    size_t left=b->opaque.len-i;
    unsigned v=((unsigned)p[i]<<16) | (left>1 ? (unsigned)p[i+1]<<8 : 0) | (left>2 ? p[i+2] : 0);
    char group[4]={alphabet[v>>18],alphabet[(v>>12)&63],left>1 ? alphabet[(v>>6)&63] : '=',
                   left>2 ? alphabet[v&63] : '='};
    memcpy(out,group,4);
    out+=4;
  }
  b->signature.len+=cap;
  *out=0;
#ifdef PG_BEDROCK_EVP
complete:
#endif
  free(b->opaque.data);
  b->opaque=(buffer){0};
  return 1;
}
static pangu_status close_block(stream_state *s,size_t i) {
  block *b=&s->blocks[i];
  if (!flush(b)) return PANGU_NOMEM;
  if (b->value.kind==PANGU_TOOL_CALL) {
    if (!b->data.len && !append(&b->data,SL("{}"))) return PANGU_NOMEM;
    yyjson_doc *doc=yyjson_read(b->data.data,b->data.len,0);
    int ok=yyjson_is_obj(yyjson_doc_get_root(doc));
    yyjson_doc_free(doc);
    if (!ok) return PANGU_MODEL_ERROR;
  }
  b->closed=1;
  return pg_chat_emit(s,b->value.kind==PANGU_TEXT ? PANGU_ASSISTANT_TEXT_END :
      b->value.kind==PANGU_THINKING ? PANGU_ASSISTANT_THINKING_END : PANGU_ASSISTANT_TOOL_END,i,(pangu_slice){0});
}
static pangu_status content(stream_state *s,pangu_slice name,yyjson_val *o) {
  yyjson_val *index=yyjson_obj_get(o,"contentBlockIndex");
  if (!yyjson_is_uint(index) || yyjson_get_uint(index)>SIZE_MAX) return PANGU_MODEL_ERROR;
  size_t wire=(size_t)yyjson_get_uint(index),i=0;
  while (i<s->count && (s->blocks[i].closed || s->blocks[i].tool_index!=wire)) ++i;
  if (is(name,"contentBlockStop")) return i<s->count ? close_block(s,i) : PANGU_OK;
  int start=is(name,"contentBlockStart");
  yyjson_val *delta=yyjson_obj_get(o,start ? "start" : "delta");
  yyjson_val *tool=yyjson_obj_get(delta,"toolUse"),*reason=yyjson_obj_get(delta,"reasoningContent");
  pangu_slice text=field(delta,"text");
  if ((start && !tool) || (!tool && !reason && !text.data)) return PANGU_OK;
  pangu_content_kind kind=tool ? PANGU_TOOL_CALL : reason ? PANGU_THINKING : PANGU_TEXT;
  if (i==s->count) {
    if (tool && !start) return PANGU_MODEL_ERROR;
    block *b=pg_chat_new_block(s,kind,wire);
    if (!b) return PANGU_NOMEM;
    if (tool) {
      if (!append(&b->id,field(tool,"toolUseId")) || !append(&b->name,field(tool,"name"))) return PANGU_NOMEM;
      if (!b->id.len || !b->name.len) return PANGU_MODEL_ERROR;
    }
    pangu_status st=pg_chat_emit(s,tool ? PANGU_ASSISTANT_TOOL_START :
        reason ? PANGU_ASSISTANT_THINKING_START : PANGU_ASSISTANT_TEXT_START,i,(pangu_slice){0});
    if (st || start) return st;
  }
  block *b=&s->blocks[i];
  if (kind!=b->value.kind || start) return PANGU_MODEL_ERROR;
  if (tool) text=field(tool,"input");
  if (reason) text=field(reason,"text");
  if (text.len) {
    if (!append(&b->data,text)) return PANGU_NOMEM;
    pangu_status st=pg_chat_emit(s,tool ? PANGU_ASSISTANT_TOOL_DELTA :
        reason ? PANGU_ASSISTANT_THINKING_DELTA : PANGU_ASSISTANT_TEXT_DELTA,i,text);
    if (st) return st;
  }
  if (reason) {
    pangu_slice opaque=field(reason,"redactedContent"),sig=field(reason,"signature");
    if (opaque.len) {
      if (!b->value.redacted) {
        b->value.has_redacted=b->value.redacted=1;
        b->signature.len=0;
        pangu_slice placeholder=SL("[Reasoning redacted]");
        if (!append(&b->data,placeholder)) return PANGU_NOMEM;
        pangu_status st=pg_chat_emit(s,PANGU_ASSISTANT_THINKING_DELTA,i,placeholder);
        if (st) return st;
      }
      return encrypted(&b->opaque,opaque);
    }
    if (sig.len && !b->value.redacted && !append(&b->signature,sig)) return PANGU_NOMEM;
  }
  return PANGU_OK;
}
static pangu_status event(stream_state *s,pangu_slice name,yyjson_val *o) {
  if (is(name,"messageStart")) {
    if (s->started || !yyjson_equals_str(yyjson_obj_get(o,"role"),"assistant")) return PANGU_MODEL_ERROR;
    s->started=1;
    return pg_chat_emit(s,PANGU_ASSISTANT_START,0,(pangu_slice){0});
  }
  if (is(name,"metadata")) {
    yyjson_val *v=yyjson_obj_get(o,"usage"),*details=yyjson_obj_get(v,"cacheDetails"),*item;
    if (!v) return PANGU_OK;
    pangu_usage *u=&s->message.usage;
    u->input=yyjson_get_uint(yyjson_obj_get(v,"inputTokens"));
    u->output=yyjson_get_uint(yyjson_obj_get(v,"outputTokens"));
    u->cache_read=yyjson_get_uint(yyjson_obj_get(v,"cacheReadInputTokens"));
    u->cache_write=yyjson_get_uint(yyjson_obj_get(v,"cacheWriteInputTokens"));
    u->total=yyjson_get_uint(yyjson_obj_get(v,"totalTokens"));
    if (!u->total) u->total=u->input+u->output;
    u->has_cache_write_1h=yyjson_is_arr(details);
    u->cache_write_1h=0;
    size_t i,n;
    yyjson_arr_foreach(details,i,n,item)
      if (yyjson_equals_str(yyjson_obj_get(item,"ttl"),"1h"))
        u->cache_write_1h+=yyjson_get_uint(yyjson_obj_get(item,"inputTokens"));
    return PANGU_OK;
  }
  if (!s->started || s->finished) return PANGU_MODEL_ERROR;
  if (is(name,"messageStop")) {
    pangu_slice reason=field(o,"stopReason");
    if (!append(&s->raw_stop_reason,reason)) return PANGU_NOMEM;
    for (size_t i=0; i<s->count; ++i) if (!flush(&s->blocks[i])) return PANGU_NOMEM;
    s->message.stop_reason=(is(reason,"end_turn") || is(reason,"stop_sequence")) ? PANGU_STOP :
      (is(reason,"max_tokens") || is(reason,"model_context_window_exceeded")) ? PANGU_LENGTH :
      is(reason,"tool_use") ? PANGU_TOOL_USE : PANGU_ERROR;
    s->finished=1;
    return PANGU_OK;
  }
  if (is(name,"contentBlockDelta") || is(name,"contentBlockStart") || is(name,"contentBlockStop"))
    return content(s,name,o);
  return PANGU_OK;
}

/* AWS JSON protocol names may have a namespace and a URL suffix. */
static int bedrock_error_name(char out[201],pangu_slice raw,int exception_only) {
  if (!raw.len || raw.len>512 || memchr(raw.data,0,raw.len)) return 0;
  const char *p=raw.data,*end=p+raw.len;
  const char *hash=memchr(p,'#',raw.len);
  if (hash) p=hash+1;
  const char *colon=memchr(p,':',(size_t)(end-p));
  if (colon) end=colon;
  size_t n=(size_t)(end-p);
  if (!n || n>200 || (exception_only && (n<=9 || memcmp(end-9,"Exception",9)))) return 0;
  for (size_t i=0;i<n;++i)
    if (!(p[i]>='A' && p[i]<='Z') && !(p[i]>='a' && p[i]<='z') &&
        !(i && p[i]>='0' && p[i]<='9')) return 0;
  memcpy(out,p,n);
  if (*out>='a' && *out<='z') *out=(char)(*out-'a'+'A');
  out[n]=0;
  return 1;
}
static int bedrock_exception_code(char out[201],pangu_slice raw) {
  return bedrock_error_name(out,raw,1);
}
static pangu_status exception_frame(stream_state *s,pangu_slice code,pangu_slice message,int modeled) {
  if (!bedrock_exception_code(s->bedrock_exception,code)) return PANGU_MODEL_ERROR;
  s->bedrock_modeled=modeled;
  if (message.len && message.len<=8192 && !memchr(message.data,0,message.len) &&
      !append(&s->error_body,message)) return PANGU_NOMEM;
  return PANGU_MODEL_ERROR;
}
static pangu_status frame(stream_state *s,const unsigned char *p,size_t len) {
  if (checksum(p,len-4)!=be32(p+len-4)) return PANGU_MODEL_ERROR;
  size_t end=12+be32(p+4);
  pangu_slice name={0},type={0},exception={0},code={0},message={0};
  for (size_t i=12; i<end;) {
    size_t n=p[i++];
    if (!n || n+3>end-i) return PANGU_MODEL_ERROR;
    pangu_slice k={(const char *)p+i,n};
    i+=n;
    if (p[i++]!=7) return PANGU_MODEL_ERROR;
    size_t size=(size_t)p[i]*256+p[i+1];
    i+=2;
    if (size>end-i) return PANGU_MODEL_ERROR;
    pangu_slice v={(const char *)p+i,size};
    i+=size;
    if (is(k,":event-type")) name=v;
    if (is(k,":message-type")) type=v;
    if (is(k,":exception-type")) exception=v;
    if (is(k,":error-code")) code=v;
    if (is(k,":error-message")) message=v;
  }
  if (is(type,"error")) return exception_frame(s,code,message,0);
  if (is(type,"exception")) {
    yyjson_doc *doc=yyjson_read((const char *)p+end,len-end-4,0);
    if (!doc) return PANGU_MODEL_ERROR;
    yyjson_val *root=yyjson_doc_get_root(doc);
    pangu_status result=exception_frame(s,exception,field(root,"message"),1);
    yyjson_doc_free(doc);
    return result;
  }
  if (!is(type,"event") || !name.len || name.len>128) return PANGU_MODEL_ERROR;
  for (size_t i=0; i<name.len; ++i) {
    char c=name.data[i];
    if (!(c>='A' && c<='Z') && !(c>='a' && c<='z')) return PANGU_MODEL_ERROR;
  }
  buffer wire={0};
  int ok=append(&wire,SL("{\"")) && append(&wire,name) && append(&wire,SL("\":")) &&
         pg_chat_append(&wire,(const char *)p+end,len-end-4) && append(&wire,SL("}"));
  yyjson_doc *doc=ok ? yyjson_read(wire.data,wire.len,0) : NULL;
  yyjson_val *root=yyjson_doc_get_root(doc),*o=yyjson_obj_getn(root,name.data,name.len);
  pangu_status st=!ok ? PANGU_NOMEM : !yyjson_is_obj(o) || yyjson_obj_size(root)!=1 ? PANGU_MODEL_ERROR :
      pangu_core_observe_provider_event(s->owner,(pangu_slice){wire.data,wire.len});
  if (!st && name.len>9 && !memcmp(name.data+name.len-9,"Exception",9))
    st=exception_frame(s,name,field(o,"message"),1);
  else if (!st) st=event(s,name,o);
  yyjson_doc_free(doc);
  free(wire.data);
  return st;
}
pangu_status pg_bedrock_feed(stream_state *s,const char *p,size_t n) {
  buffer *b=&s->line;
  while (n) {
    if (pangu_core_is_cancelled(s->owner)) return PANGU_CANCELLED;
    size_t target=b->len<12 ? 12 : be32((unsigned char *)b->data);
    size_t take=n<target-b->len ? n : target-b->len;
    if (!pg_chat_append(b,p,take)) return PANGU_NOMEM;
    p+=take;
    n-=take;
    if (b->len<target) break;
    const unsigned char *bytes=(unsigned char *)b->data;
    if (target==12) {
      uint32_t total=be32(bytes),headers=be32(bytes+4);
      if (checksum(bytes,8)!=be32(bytes+8) || total<16 || total>16*1024*1024 ||
          headers>128*1024 || headers>total-16) return PANGU_MODEL_ERROR;
    } else {
      pangu_status st=frame(s,bytes,target);
      b->len=0;
      if (st) return st;
    }
  }
  return PANGU_OK;
}

static int safe(const char *text,pangu_slice key,yyjson_val *env,const pg_bedrock_role *role) {
  if (!text || !*text) return 0;
  size_t len=strlen(text);
  if (len>8192) return 0;
  if (key.len && pg_find_bytes(text,len,key.data,key.len)!=SIZE_MAX) return 0;
  for (size_t i=0;i<len;++i)
    if ((unsigned char)text[i]<32 || text[i]==127) return 0;
  if (role) {
    const buffer *values[]={&role->access,&role->secret,&role->token,&role->proof};
    for (size_t i=0;i<sizeof(values)/sizeof(*values);i++)
      if (values[i]->len && strstr(text,values[i]->data)) return 0;
  }
  const char *vars[]={"AWS_ACCESS_KEY_ID","AWS_SECRET_ACCESS_KEY","AWS_SESSION_TOKEN","AWS_BEARER_TOKEN_BEDROCK",
                      "AWS_CONTAINER_AUTHORIZATION_TOKEN","AWS_CONTAINER_CREDENTIALS_FULL_URI",
                      "AWS_WEB_IDENTITY_TOKEN_FILE","AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE"};
  for (size_t i=0;i<sizeof(vars)/sizeof(*vars);++i) {
    const char *value=pg_bedrock_env(env,vars[i]);
    if (value && *value && strstr(text,value)) return 0;
    value=getenv(vars[i]);
    if (value && *value && strstr(text,value)) return 0;
  }
  return 1;
}
static const char *prefix(const char *code) {
  static const struct { const char *name,*text; } errors[]={
    {"InternalServerException","Internal server error"},{"ModelStreamErrorException","Model stream error"},
    {"ValidationException","Validation error"},{"ThrottlingException","Throttling error"},
    {"ServiceUnavailableException","Service unavailable"}
  };
  for (size_t i=0;i<sizeof(errors)/sizeof(*errors);++i)
    if (!strcmp(errors[i].name,code)) return errors[i].text;
  return *code ? code : "Bedrock";
}
static char *diagnostic(stream_state *s,const char *request,const char *code,size_t *len) {
  long status=s->http_status>=300 ? s->http_status : 0;
  if (!status && !request && !code) return NULL;
  yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  yyjson_mut_val *array=yyjson_mut_arr(doc);
  yyjson_mut_doc_set_root(doc,array);
  yyjson_mut_val *item=array ? yyjson_mut_arr_add_obj(doc,array) : NULL;
  yyjson_mut_val *details=item ? yyjson_mut_obj_add_obj(doc,item,"details") : NULL;
  uv_timeval64_t now;
  int ok=details && !uv_gettimeofday(&now) &&
    yyjson_mut_obj_add_str(doc,item,"type","bedrock_response_failure") &&
    yyjson_mut_obj_add_uint(doc,item,"timestamp",(uint64_t)now.tv_sec*1000+now.tv_usec/1000) &&
    (!status || yyjson_mut_obj_add_int(doc,details,"status",status)) &&
    (!request || yyjson_mut_obj_add_str(doc,details,"requestId",request)) &&
    (!code || yyjson_mut_obj_add_str(doc,details,"errorCode",code));
  char *raw=ok ? yyjson_mut_write(doc,0,len) : NULL;
  yyjson_mut_doc_free(doc);
  return raw;
}
/* Smithy standard strategy. Only classify failures before the event stream. */
int pg_bedrock_retryable(const stream_state *s) {
  long status=s->http_status;
  if (status==429 || status==500 || status==502 || status==503 || status==504) return 1;
  if (status<400) return 0;
  char code[201]={0};
  for (size_t i=0;i<s->header_count;++i) {
    pangu_response_header h=s->headers[i];
    if (curl_strequal(h.name.data,"x-amzn-errortype")) bedrock_error_name(code,h.value,0);
  }
  if (!*code && s->error_body.len) {
    yyjson_doc *doc=yyjson_read(s->error_body.data,s->error_body.len,0);
    yyjson_val *root=yyjson_doc_get_root(doc);
    if (!bedrock_error_name(code,field(root,"__type"),0)) bedrock_error_name(code,field(root,"code"),0);
    yyjson_doc_free(doc);
  }
  static const char *const names[]={
    "BandwidthLimitExceeded","EC2ThrottledException","LimitExceededException","PriorRequestNotComplete",
    "ProvisionedThroughputExceededException","RequestLimitExceeded","RequestThrottled","RequestThrottledException",
    "SlowDown","ThrottledException","Throttling","ThrottlingException","TooManyRequestsException",
    "TransactionInProgressException","TimeoutError","RequestTimeout","RequestTimeoutException","ModelNotReadyException"
  };
  for (size_t i=0;i<sizeof(names)/sizeof(*names);++i) if (!strcmp(code,names[i])) return 1;
  return 0;
}
void pg_bedrock_failure(stream_state *s,pangu_slice key) {
  pg_bedrock_role_failure(s,key,NULL);
}
void pg_bedrock_role_failure(stream_state *s,pangu_slice key,const pg_bedrock_role *role) {
  char summary[8704];
  const char *request=NULL,*message=NULL;
  char *code=s->bedrock_exception;
  yyjson_doc *doc=NULL;
  for (size_t i=0;i<s->header_count;++i) {
    pangu_response_header h=s->headers[i];
    if (curl_strequal(h.name.data,"x-amzn-requestid") && h.value.len<=200 &&
        strlen(h.value.data)==h.value.len && safe(h.value.data,key,s->bedrock_env,role)) request=h.value.data;
    if (s->http_status>=300 && curl_strequal(h.name.data,"x-amzn-errortype"))
      bedrock_exception_code(code,h.value);
  }
  if (s->http_status>=300 && s->error_body.len) {
    doc=yyjson_read(s->error_body.data,s->error_body.len,0);
    yyjson_val *root=yyjson_doc_get_root(doc);
    if (!*code && !bedrock_exception_code(code,field(root,"__type"))) bedrock_exception_code(code,field(root,"code"));
    pangu_slice msg=field(root,"message");
    if (!msg.len) msg=field(root,"Message");
    if (msg.len && strlen(msg.data)==msg.len) message=msg.data;
  } else if (*code) message=s->error_body.data;
  if (!safe(code,key,s->bedrock_env,role)) *code=0;
  if (!safe(message,key,s->bedrock_env,role)) message=NULL;
  size_t len=0;
  char *raw=diagnostic(s,request,*code && !s->bedrock_modeled ? code : NULL,&len);
  if (raw) s->message.diagnostics_json=(pangu_slice){raw,len};
  int n=0;
  if (s->http_status!=413 && (*code || message)) {
    const char *hint="";
    if (message) {
      for (const char *p=message;*p;++p)
        if (curl_strnequal(p,"data retention mode",19)) {
          hint=" See https://docs.aws.amazon.com/bedrock/latest/userguide/data-retention.html for supported data retention modes.";
          break;
        }
    }
    n=snprintf(summary,sizeof(summary),"%s: %s%s",prefix(code),message ? message : "Request failed",hint);
  } else if (s->bedrock_bad || s->line.len) s->message.error=SL("Invalid or incomplete Bedrock event stream");
  else if (s->http_status==200 && !s->finished) s->message.error=SL("Bedrock stream ended without a stop reason");
  else if (s->raw_stop_reason.len && s->raw_stop_reason.len<120 && safe(s->raw_stop_reason.data,key,s->bedrock_env,role))
    n=snprintf(summary,sizeof(summary),"Provider stopped with: %s",s->raw_stop_reason.data);
  if (n>0 && (size_t)n<sizeof(summary)) s->message.error=(pangu_slice){summary,(size_t)n};
  for (size_t i=0;i<s->count;++i) if (!flush(&s->blocks[i])) break;
  pg_chat_emit(s,PANGU_ASSISTANT_ERROR,0,(pangu_slice){0});
  free(raw);
  yyjson_doc_free(doc);
}
